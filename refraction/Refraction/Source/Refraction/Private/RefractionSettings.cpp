#include "RefractionSettings.h"
#include "PrismClient.h"
#include "AssetRegistry/AssetRegistryModule.h"

static TArray<FString> StringList(FRJ Arr)
{
	TArray<FString> Out;
	for (int32 I = 0; I < Arr.Num(); ++I)
	{
		FString S = Arr[I].AsString().TrimStartAndEnd();
		if (!S.IsEmpty()) Out.Add(MoveTemp(S));
	}
	return Out;
}

bool FRefractionSettings::Load(FString& OutError)
{
	FPrismResponse R = FPrismClient::Get().GetJson(TEXT("/v1/settings"));
	if (!R.Ok())
	{
		OutError = R.ErrorMessage();
		return false;
	}
	if (!Doc.Parse(R.Body.GetData(), R.Body.Num(), &OutError)) return false;

	const FRJ Root = Doc.Root();
	Profile = Root.GetString(TEXT("profile"));
	const FRJ Generic = Section(TEXT("generic"));
	bSaveOnImport = Generic.GetBool(TEXT("save_assets_on_import"), true);
	bImportReferences = Generic.GetBool(TEXT("import_references"), true);
	bOverwriteExisting = Generic.GetBool(TEXT("overwrite_existing"), false);
	bRedirectEngineContent = Generic.GetBool(TEXT("redirect_engine_content"), false);
	EngineContentFolder = Generic.GetString(TEXT("engine_content_folder"), TEXT("/Game/Engine"));
	bRedirectOnlyMissing = Generic.GetBool(TEXT("redirect_only_missing"), false);
	bKeepDirty = Generic.GetBool(TEXT("keep_packages_dirty"), false);

	const FRJ Black = Section(TEXT("blacklist"));
	BlacklistTypes = StringList(Black.Get(TEXT("types")));
	bBlacklistChildTypes = Black.GetBool(TEXT("include_child_types"), false);
	BlacklistAssets = StringList(Black.Get(TEXT("assets")));
	BlacklistFolders = StringList(Black.Get(TEXT("folders")));

	PathRules.Reset();
	PropertyRules.Reset();
	ClassRules.Reset();
	const FRJ Redirects = Root.Get(TEXT("redirects"));
	const FRJ Paths = Redirects.Get(TEXT("paths"));
	for (int32 I = 0; I < Paths.Num(); ++I)
	{
		const FString From = Paths[I].GetString(TEXT("from"));
		if (!From.IsEmpty()) PathRules.Add({ From, Paths[I].GetString(TEXT("to")) });
	}
	// Longest prefix first, so the first match wins.
	PathRules.Sort([](const FPathRule& A, const FPathRule& B) { return A.From.Len() > B.From.Len(); });

	const FRJ Props = Redirects.Get(TEXT("properties"));
	for (int32 I = 0; I < Props.Num(); ++I)
	{
		PropertyRules.Add({ Props[I].GetString(TEXT("class")), Props[I].GetString(TEXT("from")), Props[I].GetString(TEXT("to")) });
	}
	const FRJ Classes = Redirects.Get(TEXT("classes"));
	for (int32 I = 0; I < Classes.Num(); ++I)
	{
		ClassRules.Add(Classes[I].GetString(TEXT("from")), Classes[I].GetString(TEXT("to")));
	}
	return true;
}

FString FRefractionSettings::ContainerToPackage(const FString& InPath)
{
	FString Path = InPath;
	// Drop ".uasset", "ObjectPath.3" export suffixes and object names.
	int32 Dot;
	if (Path.FindLastChar('.', Dot))
	{
		int32 Slash = INDEX_NONE;
		Path.FindLastChar('/', Slash);
		if (Dot > Slash) Path.LeftInline(Dot);
	}
	if (Path.StartsWith(TEXT("/"))) return Path;

	const int32 Content = Path.Find(TEXT("/Content/"), ESearchCase::IgnoreCase);
	if (Content == INDEX_NONE) return TEXT("/") + Path;
	const FString Prefix = Path.Left(Content);
	const FString Rest = Path.Mid(Content + 9);
	FString Mount;
	if (Prefix.Equals(TEXT("Engine"), ESearchCase::IgnoreCase) || (Prefix.EndsWith(TEXT("/Engine")) && !Prefix.Contains(TEXT("Plugins"))))
	{
		Mount = TEXT("Engine");
	}
	else if (Prefix.Contains(TEXT("/")))
	{
		// Plugin content mounts at the plugin folder name.
		int32 Slash;
		Prefix.FindLastChar('/', Slash);
		Mount = Prefix.Mid(Slash + 1);
	}
	else
	{
		Mount = TEXT("Game");
	}
	return FString::Printf(TEXT("/%s/%s"), *Mount, *Rest);
}

static bool PackageExists(const FString& PackagePath)
{
	if (FindPackage(nullptr, *PackagePath)) return true;
	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
	TArray<FAssetData> Assets;
	Registry.GetAssetsByPackageName(FName(*PackagePath), Assets, true);
	return Assets.Num() > 0;
}

FString FRefractionSettings::Redirect(const FString& PackagePath) const
{
	FString Path = PackagePath;
	if (bRedirectEngineContent && Path.StartsWith(TEXT("/Engine/")))
	{
		Path = TEXT("/") + EngineContentFolder.TrimStartAndEnd().TrimChar('/') + TEXT("/") + PackagePath.Mid(8);
	}
	for (const FPathRule& Rule : PathRules)
	{
		if (Path.StartsWith(Rule.From, ESearchCase::IgnoreCase))
		{
			if (bRedirectOnlyMissing && PackageExists(Path)) return Path;
			return Rule.To + Path.Mid(Rule.From.Len());
		}
	}
	return Path;
}

FString FRefractionSettings::Unredirect(const FString& PackagePath) const
{
	const FPathRule* Best = nullptr;
	for (const FPathRule& Rule : PathRules)
	{
		if (PackagePath.StartsWith(Rule.To, ESearchCase::IgnoreCase) && (!Best || Rule.To.Len() > Best->To.Len())) Best = &Rule;
	}
	FString Path = Best ? Best->From + PackagePath.Mid(Best->To.Len()) : PackagePath;
	const FString Engine = TEXT("/") + EngineContentFolder.TrimChar('/') + TEXT("/");
	if (bRedirectEngineContent && Path.StartsWith(Engine, ESearchCase::IgnoreCase)) Path = TEXT("/Engine/") + Path.Mid(Engine.Len());
	return Path;
}

FString FRefractionSettings::MapProperty(const UClass* Class, const FString& Name) const
{
	for (const FPropertyRule& Rule : PropertyRules)
	{
		if (!Rule.From.Equals(Name, ESearchCase::IgnoreCase)) continue;
		if (Rule.Class.IsEmpty()) return Rule.To;
		for (const UClass* C = Class; C; C = C->GetSuperClass())
		{
			if (C->GetName().Equals(Rule.Class, ESearchCase::IgnoreCase)) return Rule.To;
		}
	}
	return Name;
}

FString FRefractionSettings::MapClass(const FString& Name) const
{
	if (const FString* To = ClassRules.Find(Name)) return *To;
	// Classes this engine replaced with another kind of asset that the builders rebuild.
	static const TMap<FString, FString> Replaced = {
		{ TEXT("CameraAnim"), TEXT("CameraAnimationSequence") }, // Matinee camera animation
		// CommonUI types renamed since UE4.
		{ TEXT("CommonInputActionData"), TEXT("CommonInputActionDataBase") },
		{ TEXT("CommonActivatablePanel"), TEXT("CommonActivatableWidget") },
		{ TEXT("CommonButton"), TEXT("CommonButtonBase") },
		// UE5 merged the blend space base class into the blend space.
		{ TEXT("BlendSpaceBase"), TEXT("BlendSpace") },
	};
	if (const FString* To = Replaced.Find(Name)) return *To;
	return Name;
}

bool FRefractionSettings::IsBlacklisted(const FString& PackagePath, const FString& TypeName, const UClass* Class) const
{
	for (const FString& A : BlacklistAssets)
	{
		if (PackagePath.Equals(A, ESearchCase::IgnoreCase) || PackagePath.Equals(ContainerToPackage(A), ESearchCase::IgnoreCase)) return true;
	}
	for (const FString& F : BlacklistFolders)
	{
		FString Folder = F.EndsWith(TEXT("/")) ? F : F + TEXT("/");
		if (PackagePath.StartsWith(Folder, ESearchCase::IgnoreCase)) return true;
	}
	for (const FString& T : BlacklistTypes)
	{
		if (TypeName.Equals(T, ESearchCase::IgnoreCase)) return true;
		if (bBlacklistChildTypes)
		{
			for (const UClass* C = Class; C; C = C->GetSuperClass())
			{
				if (C->GetName().Equals(T, ESearchCase::IgnoreCase)) return true;
			}
		}
	}
	return false;
}
