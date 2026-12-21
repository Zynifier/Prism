#include "ImportSession.h"

#include "Async/Async.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "FileHelpers.h"
#include "Misc/ScopedSlowTask.h"
#include "UObject/Package.h"
#include "UObject/UObjectHash.h"
#include "UObject/UObjectIterator.h"
#include "UObject/SavePackage.h"
#include "Misc/PackageName.h"
#include "UObject/Linker.h"
#include "Engine/World.h"
#include "PackageTools.h"

#define LOCTEXT_NAMESPACE "Refraction"

DEFINE_LOG_CATEGORY_STATIC(LogRefraction, Log, All);

// ------------------------------------------------------------------ registry

FBuilderRegistry& FBuilderRegistry::Get()
{
	static FBuilderRegistry Instance;
	return Instance;
}

void FBuilderRegistry::Register(const TCHAR* ClassName, TSharedRef<FRefractionBuilder> Builder)
{
	Builders.Add(FName(ClassName), Builder);
	bFrozen = false;
}

FRefractionBuilder* FBuilderRegistry::Find(const UClass* Class) const
{
	for (const UClass* C = Class; C; C = C->GetSuperClass())
	{
		if (const TSharedRef<FRefractionBuilder>* B = Builders.Find(C->GetFName())) return &B->Get();
	}
	return nullptr;
}

void FBuilderRegistry::Freeze()
{
	if (bFrozen) return;
	PayloadByType.Reset();
	for (TObjectIterator<UClass> It; It; ++It)
	{
		if (It->HasAnyClassFlags(CLASS_Deprecated | CLASS_NewerVersionExists)) continue;
		if (FRefractionBuilder* B = Find(*It))
		{
			if (const TCHAR* Op = B->PayloadOpForClass(*It)) PayloadByType.Add(It->GetName(), Op);
		}
	}
	bFrozen = true;
}

const TCHAR* FBuilderRegistry::PayloadOpFor(const FString& TypeName) const
{
	const TCHAR* const* Op = PayloadByType.Find(TypeName);
	return Op ? *Op : nullptr;
}

UObject* FRefractionBuilder::Create(FBuildContext& Ctx, UObject* Outer, UClass* Class, FName Name, EObjectFlags Flags)
{
	return NewObject<UObject>(Outer, Class, Name, Flags);
}

// ------------------------------------------------------------------ context

const FRefractionSettings& FBuildContext::Settings() const { return Session.Settings; }

const FPrismFrame* FBuildContext::Payload(const TCHAR* Op, const FString& ExtraJson)
{
	const FString Key = FString(Op) + ExtraJson;
	if (TSharedPtr<FPrismFrame>* Found = Package.Payloads.Find(Key)) return Found->Get();
	if (ExtraJson.IsEmpty() && Package.Payloads.Contains(Op)) return Package.Payloads[Op].Get();
	FString Error;
	TSharedPtr<FPrismFrame> Frame = Session.FetchPayload(Package.SourcePath, Slot().SourceName, Op, ExtraJson, Error);
	if (!Frame)
	{
		Warn(FString::Printf(TEXT("%s: %s"), Op, *Error));
		return nullptr;
	}
	Package.Payloads.Add(Key, Frame);
	return Frame.Get();
}

void FBuildContext::Warn(const FString& Message) const
{
	Session.Warn(FString::Printf(TEXT("%s: %s"), *Package.TargetPath, *Message));
}

// ------------------------------------------------------------------ helpers

void ParseObjectName(const FString& ObjectName, FString& OutClass, TArray<FString>& OutPath)
{
	OutClass.Reset();
	OutPath.Reset();
	FString Inner = ObjectName;
	int32 Quote;
	if (ObjectName.FindChar('\'', Quote))
	{
		OutClass = ObjectName.Left(Quote);
		Inner = ObjectName.Mid(Quote + 1);
		Inner.RemoveFromEnd(TEXT("'"));
	}
	// "Asset:Sub.Deeper" style separators.
	Inner.ReplaceCharInline(':', '.');
	Inner.ParseIntoArray(OutPath, TEXT("."), true);
}

/** "Game/Content/X.3" -> ("Game/Content/X", 3). Index is INDEX_NONE when absent. */
static void SplitObjectPath(const FString& ObjectPath, FString& OutPackage, int32& OutIndex)
{
	OutIndex = INDEX_NONE;
	OutPackage = ObjectPath;
	int32 Dot, Slash = INDEX_NONE;
	ObjectPath.FindLastChar('/', Slash);
	if (ObjectPath.FindLastChar('.', Dot) && Dot > Slash)
	{
		const FString Tail = ObjectPath.Mid(Dot + 1);
		OutPackage = ObjectPath.Left(Dot);
		if (Tail.IsNumeric()) OutIndex = FCString::Atoi(*Tail);
	}
}

/** Normalized package key: container and Unreal spellings of a package compare equal. */
static FString PathKey(const FString& Path)
{
	return FRefractionSettings::ContainerToPackage(Path).ToLower();
}

static FString ShortName(const FString& Path)
{
	int32 Slash;
	return Path.FindLastChar('/', Slash) ? Path.Mid(Slash + 1) : Path;
}

static bool PackageInProject(const FString& PackagePath)
{
	if (::FindPackage(nullptr, *PackagePath)) return true;
	if (FPackageName::DoesPackageExist(PackagePath)) return true;
	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
	TArray<FAssetData> Assets;
	Registry.GetAssetsByPackageName(FName(*PackagePath), Assets, true);
	return Assets.Num() > 0;
}

/**
 * Data the engine moves out of deprecated properties when it loads old assets.
 * Imported objects are never loaded, so the move happens here; otherwise the
 * engine performs it while saving, which breaks the save's name table.
 */
static void FixupDeprecated(UObject* Object)
{
	UClass* Class = Object->GetClass();
	// USoundBase: single concurrency object -> concurrency set.
	FObjectPropertyBase* OldConcurrency = FindFProperty<FObjectPropertyBase>(Class, TEXT("SoundConcurrencySettings")) /* UHT drops the _DEPRECATED suffix */;
	FSetProperty* ConcurrencySet = FindFProperty<FSetProperty>(Class, TEXT("ConcurrencySet"));
	if (OldConcurrency && ConcurrencySet)
	{
		void* OldValue = OldConcurrency->ContainerPtrToValuePtr<void>(Object);
		if (UObject* Concurrency = OldConcurrency->GetObjectPropertyValue(OldValue))
		{
			FScriptSetHelper Set(ConcurrencySet, ConcurrencySet->ContainerPtrToValuePtr<void>(Object));
			if (Set.FindElementIndex(&Concurrency) == INDEX_NONE)
			{
				const int32 Index = Set.AddDefaultValue_Invalid_NeedsRehash();
				CastFieldChecked<FObjectPropertyBase>(ConcurrencySet->ElementProp)->SetObjectPropertyValue(Set.GetElementPtr(Index), Concurrency);
				Set.Rehash();
			}
			OldConcurrency->SetObjectPropertyValue(OldValue, nullptr);
		}
	}
}

// ------------------------------------------------------------------ session

FImportSession::FImportSession() = default;
FImportSession::~FImportSession()
{
	// Worker tasks capture the session; never let them outlive it.
	if (ResolveFuture.IsValid()) ResolveFuture.Wait();
	for (TFuture<TSharedPtr<FPackageImport>>& F : Futures) if (F.IsValid()) F.Wait();
}

void FImportSession::Warn(const FString& Message)
{
	UE_LOG(LogRefraction, Warning, TEXT("%s"), *Message);
	if (Report.Warnings.Num() < 50000) Report.Warnings.Add(Message);

	// Builder warnings read "<package>: <message>"; the rest belong to the package being imported.
	FString Asset = ActiveAsset, Text = Message;
	int32 Colon = INDEX_NONE;
	if (Message.StartsWith(TEXT("/")) && Message.FindChar(TEXT(':'), Colon) && Colon + 1 < Message.Len() && Message[Colon + 1] == TEXT(' ') && !Message.Left(Colon).Contains(TEXT(" ")))
	{
		Asset = Message.Left(Colon);
		Text = Message.Mid(Colon + 2);
	}
	bool bSeen = false;
	IssueKeys.Add(Asset + TEXT("\n") + Text, &bSeen);
	if (!bSeen && Report.Issues.Num() < 100000) Report.Issues.Add({ Asset, Text });
}

void FImportSession::NoteUnplaced(const UStruct* Struct, const FString& Name)
{
	++Report.Unplaced;
	const FString Key = FString::Printf(TEXT("%s.%s"), Struct ? *Struct->GetName() : TEXT("?"), *Name);
	bool bAlready = false;
	Report.UnplacedNames.Add(Key, &bAlready);
	if (!bAlready) UE_LOG(LogRefraction, Verbose, TEXT("No property for %s"), *Key);
}

FPackageImport* FImportSession::FindPackage(const FString& SourcePath)
{
	FPackageImport** Found = ByPath.Find(PathKey(SourcePath));
	return Found ? *Found : nullptr;
}

FString FImportSession::RemapSoftPath(const FString& Path) const
{
	if (Path.IsEmpty() || Path.StartsWith(TEXT("/Script/"))) return Path;
	FString Package = Path, Rest;
	int32 Dot;
	if (Path.FindChar('.', Dot))
	{
		Package = Path.Left(Dot);
		Rest = Path.Mid(Dot);
	}
	return Settings.TargetPackage(Package) + Rest;
}

TSharedPtr<FPrismFrame> FImportSession::FetchPayload(const FString& SourcePath, const FString& ExportName, const TCHAR* Op, const FString& ExtraJson, FString& OutError) const
{
	const FRJ Meshes = Settings.Section(TEXT("meshes"));
	const FString Request = FString::Printf(TEXT("{\"op\":\"%s\",\"path\":\"%s\",\"export\":\"%s\",\"bestLodOnly\":%s,\"nanite\":\"%s\"%s%s}"),
		Op, *RJEscape(SourcePath), *RJEscape(ExportName),
		Meshes.GetBool(TEXT("best_lod_only"), false) ? TEXT("true") : TEXT("false"),
		Meshes.GetString(TEXT("nanite_source")) == TEXT("FallbackOnly") ? TEXT("none") : TEXT("first"),
		ExtraJson.IsEmpty() ? TEXT("") : TEXT(","), *ExtraJson);
	TSharedPtr<FPrismFrame> Frame = MakeShared<FPrismFrame>();
	if (!FPrismClient::Get().Call(Request, *Frame, OutError)) return nullptr;
	return Frame;
}

TSharedPtr<FPackageImport> FImportSession::FetchPackage(const FString& Source, bool bIsMap) const
{
	// Runs on a worker thread: only network, parsing and immutable lookups.
	TSharedPtr<FPackageImport> Pkg = MakeShared<FPackageImport>();
	Pkg->SourcePath = Source;
	Pkg->bIsMap = bIsMap;
	Pkg->Frame = MakeShared<FPrismFrame>();
	FString Error;
	const FString Request = FString::Printf(TEXT("{\"op\":\"package\",\"path\":\"%s\"}"), *RJEscape(Source));
	if (!FPrismClient::Get().Call(Request, *Pkg->Frame, Error))
	{
		Pkg->PayloadError = Error;
		Pkg->Frame.Reset();
		return Pkg;
	}
	const TArrayView<const uint8> Json = Pkg->Frame->Range(Pkg->Frame->Head().Get(TEXT("json")));
	Pkg->ExportsDoc = MakeShared<FRJDoc>();
	if (!Pkg->ExportsDoc->Parse(Json.GetData(), Json.Num(), &Error))
	{
		Pkg->PayloadError = FString::Printf(TEXT("Invalid package JSON: %s"), *Error);
		Pkg->Frame.Reset();
		return Pkg;
	}
	Pkg->Exports = Pkg->ExportsDoc->Root();

	// Prefetch the decoded payload (pixels, geometry, keys, audio) of the main export.
	const FString Short = ShortName(PathKey(Source));
	for (int32 I = 0; I < Pkg->Exports.Num(); ++I)
	{
		const FRJ E = Pkg->Exports[I];
		const FString Name = E.GetString(TEXT("Name"));
		if (!Name.Equals(Short, ESearchCase::IgnoreCase)) continue;
		if (const TCHAR* Op = FBuilderRegistry::Get().PayloadOpFor(E.GetString(TEXT("Type"))))
		{
			FString PayloadError;
			if (TSharedPtr<FPrismFrame> Payload = FetchPayload(Source, Name, Op, FString(), PayloadError))
				Pkg->Payloads.Add(Op, Payload);
			else
				Pkg->PayloadError = PayloadError;
		}
		break;
	}
	return Pkg;
}

UObject* FImportSession::FindInPackage(FPackageImport* Pkg, int32 ExportIndex, const FString& ObjectName)
{
	if (Pkg && !Pkg->bExisting && Pkg->Slots.IsValidIndex(ExportIndex))
	{
		CreateSlot(*Pkg, ExportIndex);
		FExportSlot& Slot = Pkg->Slots[ExportIndex];
		if (Slot.Object) return Slot.Object;
		if (Slot.bIsDefaultObject && Slot.Class) return Slot.Class->GetDefaultObject();
	}
	return nullptr;
}

UObject* FImportSession::ResolveReference(FRJ Ref, FPackageImport* Current, UClass* Expected)
{
	if (!Ref.IsObject()) return nullptr;
	const FString ObjectPath = Ref.GetString(TEXT("ObjectPath"));
	const FString ObjectName = Ref.GetString(TEXT("ObjectName"));
	if (ObjectPath.IsEmpty() && ObjectName.IsEmpty()) return nullptr;

	FString ClassName;
	TArray<FString> Names;
	ParseObjectName(ObjectName, ClassName, Names);
	FString PackagePath;
	int32 Index;
	SplitObjectPath(ObjectPath, PackagePath, Index);

	UObject* Result = nullptr;
	if (PackagePath.StartsWith(TEXT("/Script/")))
	{
		const FString Leaf = Names.Num() > 0 ? Names.Last() : FString();
		Result = StaticFindObject(UObject::StaticClass(), nullptr, *FString::Printf(TEXT("%s.%s"), *PackagePath, *FString::Join(Names, TEXT(":"))));
		if (!Result && !Leaf.IsEmpty())
		{
			Result = FindFirstObject<UObject>(*Leaf, EFindFirstObjectOptions::NativeFirst);
			// A native type this engine renamed.
			const FString Renamed = Settings.MapClass(Leaf);
			if (!Result && Renamed != Leaf) Result = FindFirstObject<UObject>(*Renamed, EFindFirstObjectOptions::NativeFirst);
		}
	}
	else
	{
		FPackageImport* Pkg = (Current && PathKey(Current->SourcePath) == PathKey(PackagePath)) ? Current : FindPackage(PackagePath);
		Result = FindInPackage(Pkg, Index, ObjectName);
		if (!Result)
		{
			// Not imported in this job: find it in the project (or the engine).
			const FString Target = Settings.TargetPackage(PackagePath);
			UPackage* Package = ::FindPackage(nullptr, *Target);
			if (!Package && PackageInProject(Target)) Package = LoadPackage(nullptr, *Target, LOAD_NoWarn | LOAD_Quiet);
			if (Package && Names.Num() > 0)
			{
				UObject* Outer = Package;
				for (const FString& N : Names)
				{
					UObject* Next = StaticFindObjectFast(UObject::StaticClass(), Outer, FName(*N));
					if (!Next) { Outer = nullptr; break; }
					Outer = Next;
				}
				Result = Outer;
				if (!Result && Names.Last().StartsWith(TEXT("Default__")))
				{
					if (UClass* Cls = FindObject<UClass>(Package, *Names.Last().Mid(9))) Result = Cls->GetDefaultObject();
				}
			}
			if (!Result && !Target.IsEmpty())
			{
				// Same package: an export the import skipped on purpose (level script, editor-only data).
				if (Current && Target.Equals(Current->TargetPath, ESearchCase::IgnoreCase))
				{
				}
				// Imported later in this run (reference cycle): the package is filled in again at the end.
				else if (!bRetrying && PendingTargets.Contains(Target.ToLower()))
				{
					if (Current) RetryPackages.Add(Current);
				}
				else if (!ReportedMissing.Contains(Target))
				{
					ReportedMissing.Add(Target);
					Warn(FString::Printf(TEXT("Missing reference %s (%s): not in the project or this import; turn on Import references in Prism to include it"), *Target, *ObjectName));
				}
			}
		}
	}

	if (Result && Expected && !Result->IsA(Expected))
	{
		// A class reference to a CDO, or the reverse.
		if (Expected->IsChildOf(UClass::StaticClass()) && Result->HasAnyFlags(RF_ClassDefaultObject)) return Result->GetClass();
		return nullptr;
	}
	return Result;
}

UClass* FImportSession::ResolveClass(const FString& ClassRef, FPackageImport* Current, FRJ Export, int32 ExportIndex)
{
	FString ClassKind;
	TArray<FString> Names;
	ParseObjectName(ClassRef, ClassKind, Names);
	FString Name = Names.Num() > 0 ? Names.Last() : ClassRef;
	Name = Settings.MapClass(Name);

	// Game classes nobody describes: an engine class inferred from how this export is used.
	// Depends on the export, so it is not cached by name.
	auto Infer = [&]() -> UClass*
	{
		if (!Current || ExportIndex == INDEX_NONE) return nullptr;
		UClass* Inferred = InferNativeClass(*Current, ExportIndex, false);
		if (Inferred)
		{
			const FString Note = FString::Printf(TEXT("Class %s is not in this project; using %s (inferred from its use)"), *Name, *Inferred->GetName());
			if (!ReportedMissing.Contains(Note)) { ReportedMissing.Add(Note); Warn(Note); }
		}
		return Inferred;
	};

	if (UClass** Cached = ClassCache.Find(Name))
	{
		return *Cached ? *Cached : Infer();
	}

	UClass* Result = nullptr;
	const bool bGenerated = ClassKind.Contains(TEXT("GeneratedClass")) || Name.EndsWith(TEXT("_C"));
	if (bGenerated)
	{
		// A Blueprint class imported in this job (any package).
		auto Search = [&](FPackageImport* Pkg) -> UClass*
		{
			if (!Pkg || Pkg->bExisting) return nullptr;
			for (int32 I = 0; I < Pkg->Slots.Num(); ++I)
			{
				if (Pkg->Slots[I].Name == Name && Pkg->Slots[I].Type.Contains(TEXT("GeneratedClass")))
				{
					CreateSlot(*Pkg, I);
					return Cast<UClass>(Pkg->Slots[I].Object);
				}
			}
			return nullptr;
		};
		Result = Search(Current);
		for (int32 I = 0; !Result && I < Packages.Num(); ++I) Result = Search(Packages[I].Get());
	}
	if (!Result) Result = FindFirstObject<UClass>(*Name, EFindFirstObjectOptions::NativeFirst | EFindFirstObjectOptions::EnsureIfAmbiguous);
	if (!Result)
	{
		// Game-specific class: walk its super chain (from the game's mappings) to the nearest engine class.
		FPrismFrame Frame;
		FString Error;
		if (FPrismClient::Get().Call(FString::Printf(TEXT("{\"op\":\"class\",\"name\":\"%s\"}"), *RJEscape(Name)), Frame, Error))
		{
			const FRJ Supers = Frame.Head().Get(TEXT("supers"));
			for (int32 I = 0; I < Supers.Num() && !Result; ++I)
			{
				Result = FindFirstObject<UClass>(*Settings.MapClass(Supers[I].AsString()), EFindFirstObjectOptions::NativeFirst);
			}
		}
		if (Result) Warn(FString::Printf(TEXT("Class %s is not in this project; using %s"), *Name, *Result->GetName()));
	}
	if (!Result && Export.IsObject())
	{
		// Blueprint-generated parent chain: SuperStruct points at the parent class export.
		FRJ Super = Export.Get(TEXT("Super"));
		if (!Super) Super = Export.Get(TEXT("SuperStruct"));
		if (Super)
		{
			if (UClass* Parent = Cast<UClass>(ResolveReference(Super, Current, UClass::StaticClass()))) Result = Parent;
		}
	}
	// A Blueprint class not found yet can still appear: its Blueprint is compiled later in this
	// job, or the class is asked for while its own package is being built. Only native and
	// found classes are remembered.
	if (Result || !bGenerated) ClassCache.Add(Name, Result);
	return Result ? Result : Infer();
}

bool FImportSession::CreateSlot(FPackageImport& Pkg, int32 Index)
{
	FExportSlot& Slot = Pkg.Slots[Index];
	if (Slot.bCreated || Slot.bSkip) return Slot.Object != nullptr;
	if (Slot.bVisiting) return false; // cycle through outers
	Slot.bVisiting = true;

	UObject* Outer = Pkg.Package;
	if (Slot.OuterIndex != INDEX_NONE && Pkg.Slots.IsValidIndex(Slot.OuterIndex))
	{
		CreateSlot(Pkg, Slot.OuterIndex);
		FExportSlot& OuterSlot = Pkg.Slots[Slot.OuterIndex];
		Outer = OuterSlot.Object;
		// Inside an export that was not made (refused by its owner or skipped): not made either.
		if (OuterSlot.bSkip && !OuterSlot.Object)
		{
			Slot.bVisiting = false;
			Slot.bCreated = true;
			Slot.bSkip = true;
			return false;
		}
		if (OuterSlot.Builder)
		{
			FBuildContext OuterCtx{ *this, Pkg, Slot.OuterIndex };
			if (!OuterSlot.Builder->AcceptSubobject(OuterCtx, Index))
			{
				Slot.bVisiting = false;
				Slot.bCreated = true;
				Slot.bSkip = true;
				return false;
			}
		}
	}
	Slot.bVisiting = false;
	Slot.bCreated = true;

	// UE4 packages store struct/class members as UProperty exports; their owners rebuild them.
	// Cooked metadata objects only exist in cooked builds; builders read them as data.
	if ((Slot.Type.EndsWith(TEXT("Property")) && Slot.Json.Has(TEXT("PropertyFlags"))) || Slot.Type.EndsWith(TEXT("CookedMetaData")))
	{
		Slot.bSkip = true;
		return false;
	}
	Slot.Class = ResolveClass(Slot.Json.GetString(TEXT("Class")), &Pkg, Slot.Json, Slot.bIsDefaultObject ? INDEX_NONE : Index);
	if (!Slot.bIsDefaultObject && (!Slot.Class || Slot.Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated))
		&& Pkg.Slots.IsValidIndex(Slot.OuterIndex) && Pkg.Slots[Slot.OuterIndex].Builder)
	{
		// A class this engine lacks: the owner may know something that stands in for it.
		FBuildContext OuterCtx{ *this, Pkg, Slot.OuterIndex };
		if (UClass* Substitute = Pkg.Slots[Slot.OuterIndex].Builder->SubstituteClass(OuterCtx, Index)) Slot.Class = Substitute;
	}
	if (!Slot.Class)
	{
		// Defaults of a class that is not rebuilt (level script) have nothing to apply to.
		if (!Slot.bIsDefaultObject) Warn(FString::Printf(TEXT("%s: unknown class %s for %s"), *Pkg.TargetPath, *Slot.Json.GetString(TEXT("Class")), *Slot.Name));
		Slot.bSkip = true;
		return false;
	}
	Slot.Builder = FBuilderRegistry::Get().Find(Slot.Class);

	if (Slot.bIsDefaultObject)
	{
		// Class defaults are applied by the class's own builder after compiling.
		return false;
	}
	if (!Outer)
	{
		Slot.bSkip = true;
		return false;
	}
	// Functions and properties of generated classes are rebuilt by the class builder.
	if (!Slot.Builder && Slot.Class->IsChildOf(UField::StaticClass()))
	{
		Slot.bSkip = true;
		return false;
	}
	if (Slot.Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated))
	{
		Warn(FString::Printf(TEXT("%s: %s is abstract in this engine; %s skipped"), *Pkg.TargetPath, *Slot.Class->GetName(), *Slot.Name));
		Slot.bSkip = true;
		return false;
	}

	const FName Name(*Slot.Name);
	UObject* Existing = StaticFindObjectFast(nullptr, Outer, Name);
	if (Existing && !Existing->IsA(Slot.Class))
	{
		// A different type sits at this path: move it aside so the import can take its place.
		Existing->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional | REN_ForceNoResetLoaders);
		Existing = nullptr;
	}
	if (Existing)
	{
		Slot.Object = Existing;
		return true;
	}

	const FString JsonFlags = Slot.Json.GetString(TEXT("Flags"));
	EObjectFlags Flags = RF_Transactional;
	if (Outer == Pkg.Package) Flags |= RF_Public | RF_Standalone;
	else if (JsonFlags.Contains(TEXT("RF_Public"))) Flags |= RF_Public;
	if (JsonFlags.Contains(TEXT("RF_ArchetypeObject"))) Flags |= RF_ArchetypeObject;

	FBuildContext Ctx{ *this, Pkg, Index };
	Slot.Object = Slot.Builder ? Slot.Builder->Create(Ctx, Outer, Slot.Class, Name, Flags) : NewObject<UObject>(Outer, Slot.Class, Name, Flags);
	return Slot.Object != nullptr;
}

/** Every "ObjectPath" string under `V`. */
static void CollectObjectPaths(FRJ V, TSet<FString>& Out)
{
	if (V.IsObject())
	{
		for (int32 I = 0; I < V.Num(); ++I)
		{
			if (V.KeyAt(I) == TEXT("ObjectPath") && V.At(I).IsString()) Out.Add(V.At(I).Str());
			else CollectObjectPaths(V.At(I), Out);
		}
	}
	else if (V.IsArray())
	{
		for (int32 I = 0; I < V.Num(); ++I) CollectObjectPaths(V.At(I), Out);
	}
}

void FImportSession::PreloadReferences(const FPackageImport& Pkg)
{
	// Loading a Blueprint compiles it, which can replace classes and structs in use. Loading the
	// project packages this one refers to now, before it is built, keeps that from happening
	// while its properties are being applied.
	TSet<FString> Paths;
	CollectObjectPaths(Pkg.Exports, Paths);
	TSet<FString> Done;
	for (const FString& ObjectPath : Paths)
	{
		FString PackagePath;
		int32 Index;
		SplitObjectPath(ObjectPath, PackagePath, Index);
		if (PackagePath.IsEmpty() || PackagePath.StartsWith(TEXT("/Script/")) || PathKey(PackagePath) == PathKey(Pkg.SourcePath)) continue;
		const FString Target = Settings.TargetPackage(PackagePath);
		if (Target.IsEmpty() || Done.Contains(Target)) continue;
		Done.Add(Target);
		// Packages still to come in this job are built from the game data, not loaded.
		if (PendingTargets.Contains(Target.ToLower()) || ::FindPackage(nullptr, *Target)) continue;
		if (PackageInProject(Target)) LoadPackage(nullptr, *Target, LOAD_NoWarn | LOAD_Quiet);
	}
}

bool FImportSession::ImportPackage(FPackageImport& Pkg)
{
	TGuardValue<FString> Active(ActiveAsset, Pkg.TargetPath);
	PreloadReferences(Pkg);
	Pkg.Package = CreatePackage(*Pkg.TargetPath);
	if (!Pkg.Package) return false;
	Pkg.Package->FullyLoad();

	const FString Short = ShortName(Pkg.TargetPath);
	const FString SourceShort = ShortName(PathKey(Pkg.SourcePath));
	Pkg.Slots.SetNum(Pkg.Exports.Num());
	for (int32 I = 0; I < Pkg.Exports.Num(); ++I)
	{
		FExportSlot& Slot = Pkg.Slots[I];
		Slot.Json = Pkg.Exports[I];
		Slot.Name = Slot.Json.GetString(TEXT("Name"));
		Slot.SourceName = Slot.Name;
		Slot.Type = Slot.Json.GetString(TEXT("Type"));
		Slot.bIsDefaultObject = Slot.Json.GetString(TEXT("Flags")).Contains(TEXT("RF_ClassDefaultObject")) || Slot.Name.StartsWith(TEXT("Default__"));
		if (FRJ Outer = Slot.Json.Get(TEXT("Outer")))
		{
			FString OuterPackage;
			int32 OuterIndex;
			SplitObjectPath(Outer.GetString(TEXT("ObjectPath")), OuterPackage, OuterIndex);
			if (PathKey(OuterPackage) == PathKey(Pkg.SourcePath)) Slot.OuterIndex = OuterIndex;
		}
		if (Slot.OuterIndex == INDEX_NONE && Pkg.MainIndex == INDEX_NONE && Slot.Name.Equals(SourceShort, ESearchCase::IgnoreCase))
		{
			Pkg.MainIndex = I;
		}
	}
	if (Pkg.MainIndex == INDEX_NONE)
	{
		for (int32 I = 0; I < Pkg.Slots.Num(); ++I)
		{
			if (Pkg.Slots[I].OuterIndex == INDEX_NONE && !Pkg.Slots[I].bIsDefaultObject) { Pkg.MainIndex = I; break; }
		}
	}

	// The main asset keeps the project-side short name when a redirect renamed it.
	if (Pkg.Slots.IsValidIndex(Pkg.MainIndex) && !Short.Equals(SourceShort, ESearchCase::IgnoreCase))
	{
		Pkg.Slots[Pkg.MainIndex].Name = Short;
	}

	if (Pkg.Slots.IsValidIndex(Pkg.MainIndex))
	{
		FExportSlot& Main = Pkg.Slots[Pkg.MainIndex];
		UClass* MainClass = ResolveClass(Main.Json.GetString(TEXT("Class")), &Pkg, Main.Json);
		if (Settings.IsBlacklisted(Pkg.TargetPath, Main.Type, MainClass))
		{
			++Report.Skipped;
			return true;
		}
	}

	for (int32 I = 0; I < Pkg.Slots.Num(); ++I) CreateSlot(Pkg, I);

	auto Apply = [&](int32 I)
	{
		FExportSlot& Slot = Pkg.Slots[I];
		if (!Slot.Object) return;
		if (FRJ Props = Slot.Json.Get(TEXT("Properties"))) ApplyProperties(Slot.Object, Props, &Pkg, Slot.Builder);
		ApplyRootFields(Slot.Object, Slot.Json, &Pkg);
	};
	auto Build = [&](int32 I) -> bool
	{
		FExportSlot& Slot = Pkg.Slots[I];
		if (!Slot.Builder || (!Slot.Object && !Slot.bIsDefaultObject)) return true;
		FBuildContext Ctx{ *this, Pkg, I };
		return Slot.Builder->Build(Ctx);
	};

	bool bOk = true;
	// Builders that create the data properties describe (LODs, tracks) run first.
	for (int32 I = 0; I < Pkg.Slots.Num(); ++I)
	{
		if (Pkg.Slots[I].Builder && !Pkg.Slots[I].Builder->ApplyPropertiesFirst() && !Build(I) && I == Pkg.MainIndex) bOk = false;
	}
	for (int32 I = 0; I < Pkg.Slots.Num(); ++I) Apply(I);
	for (FExportSlot& Slot : Pkg.Slots) if (Slot.Object) FixupDeprecated(Slot.Object);
	for (int32 I = 0; I < Pkg.Slots.Num(); ++I)
	{
		if (Pkg.Slots[I].Builder && Pkg.Slots[I].Builder->ApplyPropertiesFirst() && !Build(I) && I == Pkg.MainIndex) bOk = false;
	}
	for (int32 I = 0; I < Pkg.Slots.Num(); ++I)
	{
		FExportSlot& Slot = Pkg.Slots[I];
		if (Slot.Builder && (Slot.Object || Slot.bIsDefaultObject))
		{
			FBuildContext Ctx{ *this, Pkg, I };
			Slot.Builder->Finish(Ctx);
		}
	}
	// Package-wide fix-ups that need every export finished first (graph pins linked).
	for (int32 I = 0; I < Pkg.Slots.Num(); ++I)
	{
		FExportSlot& Slot = Pkg.Slots[I];
		if (Slot.Builder && Slot.Object)
		{
			FBuildContext Ctx{ *this, Pkg, I };
			Slot.Builder->PostFinish(Ctx);
		}
	}

	// Only assets get PostEditChange: subobjects (expressions, nodes, components)
	// would each trigger their owner's rebuild, which the owner does once anyway.
	for (FExportSlot& Slot : Pkg.Slots)
	{
		if (!Slot.Object || Slot.Object->HasAnyFlags(RF_ClassDefaultObject) || Slot.OuterIndex != INDEX_NONE) continue;
		if (Slot.Builder && Slot.Builder->HandlesPostEdit()) continue;
		Slot.Object->PostEditChange();
	}
	if (UObject* Main = Pkg.MainObject())
	{
		if (UClass* AsClass = Cast<UClass>(Main); AsClass && AsClass->ClassGeneratedBy) Main = AsClass->ClassGeneratedBy;
		FAssetRegistryModule::AssetCreated(Main);
	}
	Pkg.Package->MarkPackageDirty();
	TouchedPackages.AddUnique(Pkg.Package);
	return bOk;
}

void FImportSession::ApplyRootFields(UObject* Object, FRJ Export, FPackageImport* Pkg)
{
	// Properties CUE4Parse writes beside "Properties" rather than in it, because the
	// class reads them itself. Each is applied when the object's class has it.
	static const TCHAR* const Fields[] = { TEXT("ActorLabel") };
	extern void RefractionApplyValue(FImportSession& Session, FPackageImport* Pkg, FProperty* Prop, void* Value, FRJ Json, UObject* Owner);
	for (const TCHAR* Field : Fields)
	{
		const FRJ Value = Export.Get(Field);
		if (!Value) continue;
		if (FProperty* Prop = Object->GetClass()->FindPropertyByName(Field))
		{
			RefractionApplyValue(*this, Pkg, Prop, Prop->ContainerPtrToValuePtr<void>(Object), Value, Object);
		}
	}
}

void FImportSession::ApplyProperties(UObject* Object, FRJ Props, FPackageImport* Pkg, FRefractionBuilder* Builder)
{
	extern void RefractionApplyStruct(FImportSession& Session, FPackageImport* Pkg, const UStruct* Struct, void* Container, FRJ Obj, UObject* Owner, FRefractionBuilder* Builder, bool bTopLevel);
	RefractionApplyStruct(*this, Pkg, Object->GetClass(), Object, Props, Object, Builder, true);
}

void FImportSession::PostProgress(int32 Done, int32 Total, const FString& Current, bool bFinished, const FString& Error)
{
	if (JobId <= 0) return;
	const double Now = FPlatformTime::Seconds();
	if (!bFinished && Now - LastProgress < 0.25) return;
	LastProgress = Now;

	FString Failed = TEXT("[");
	if (bFinished)
	{
		for (int32 I = 0; I < Report.Failed.Num(); ++I)
		{
			if (I) Failed += TEXT(",");
			Failed += FString::Printf(TEXT("[\"%s\",\"%s\"]"), *RJEscape(Report.Failed[I].Key), *RJEscape(Report.Failed[I].Value));
		}
	}
	Failed += TEXT("]");
	// Warnings not sent yet, in order: [[asset, message], ...]. The final update sends the rest.
	FString Issues = TEXT("[");
	const int32 End = bFinished ? Report.Issues.Num() : FMath::Min(Report.Issues.Num(), SentIssues + 2000);
	for (int32 I = SentIssues; I < End; ++I)
	{
		if (I > SentIssues) Issues += TEXT(",");
		Issues += FString::Printf(TEXT("[\"%s\",\"%s\"]"), *RJEscape(Report.Issues[I].Key), *RJEscape(Report.Issues[I].Value));
	}
	Issues += TEXT("]");
	SentIssues = End;
	const FString Body = FString::Printf(TEXT("{\"id\":%lld,\"done\":%d,\"total\":%d,\"current\":\"%s\",\"finished\":%s,\"error\":\"%s\",\"unplaced\":%d,\"failed\":%s,\"issues\":%s}"),
		JobId, Done, Total, *RJEscape(Current), bFinished ? TEXT("true") : TEXT("false"), *RJEscape(Error), Report.Unplaced, *Failed, *Issues);
	if (bFinished)
	{
		FPrismClient::Get().PostJson(TEXT("/v1/jobs/progress"), Body, 10.f);
	}
	else
	{
		Async(EAsyncExecution::ThreadPool, [Body]() { FPrismClient::Get().PostJson(TEXT("/v1/jobs/progress"), Body, 5.f); });
	}
}

void FImportSession::SaveAll()
{
	if ((!bForceSave && (!Settings.bSaveOnImport || Settings.bKeepDirty)) || TouchedPackages.Num() == 0) return;
	// Written directly rather than through the editor's save: that one renders a thumbnail for
	// every asset, which is slow and crashes on some imported widgets and textures.
	for (UPackage* P : TouchedPackages)
	{
		if (!IsValid(P) || !P->IsDirty()) continue;
		UE_LOG(LogRefraction, Log, TEXT("Saving %s"), *P->GetName());
		UWorld* World = UWorld::FindWorldInPackage(P);
		UObject* Asset = World ? World : P->FindAssetInPackage();
		const FString File = FPackageName::LongPackageNameToFilename(P->GetName(), World ? FPackageName::GetMapPackageExtension() : FPackageName::GetAssetPackageExtension());
		ResetLoadersForSave(P, *File);
		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Standalone;
		Args.SaveFlags = SAVE_NoError;
		// A package that cannot be written is lost, so it counts as a failure, not a warning.
		if (!UPackage::SavePackage(P, Asset, *File, Args)) Report.Failed.Add({ P->GetName(), TEXT("Could not be saved; see the Output Log") });
	}
}

void FImportSession::AddReferencedObjects(FReferenceCollector& Collector)
{
	// The collector takes TObjectPtr; references are reported through one and written back.
	auto Keep = [&Collector](auto*& Raw)
	{
		if (!Raw) return;
		TObjectPtr<std::remove_pointer_t<std::remove_reference_t<decltype(Raw)>>> Ptr(Raw);
		Collector.AddReferencedObject(Ptr);
		Raw = Ptr.Get();
	};
	for (TUniquePtr<FPackageImport>& Pkg : Packages)
	{
		Keep(Pkg->Package);
		for (FExportSlot& Slot : Pkg->Slots)
		{
			Keep(Slot.Object);
			Keep(Slot.Class);
		}
	}
	for (UPackage*& Package : TouchedPackages) Keep(Package);
	for (UObject*& Mesh : PendingStaticMeshes) Keep(Mesh);
	for (TPair<FString, UClass*>& Pair : ClassCache) Keep(Pair.Value);
	for (TPair<FString, UScriptStruct*>& Pair : NativeStructs) Keep(Pair.Value);
	for (TPair<FString, UEnum*>& Pair : NativeEnums) Keep(Pair.Value);
}

UScriptStruct* FImportSession::NativeStruct(const FString& Name)
{
	extern UScriptStruct* RefractionNativeStruct(FImportSession&, const FString&, TMap<FString, UScriptStruct*>&, TMap<FString, UEnum*>&);
	return RefractionNativeStruct(*this, Name, NativeStructs, NativeEnums);
}

bool FImportSession::Run(const TArray<FString>& InRoots, int32 InDepth, int64 InJobId, FString& OutError)
{
	Start(InRoots, InDepth, InJobId);
	while (!Tick(1.0, true)) {}
	OutError = RunError;
	return RunError.IsEmpty();
}

void FImportSession::Start(const TArray<FString>& InRoots, int32 InDepth, int64 InJobId)
{
	check(Step == EStep::Idle);
	Roots = InRoots;
	RefDepth = InDepth;
	JobId = InJobId;
	FBuilderRegistry::Get().Freeze();

	// Settings and the dependency closure (one Prism call) load off the game thread.
	FString Request = TEXT("{\"op\":\"resolve\",\"depth\":") + FString::FromInt(RefDepth) + TEXT(",\"paths\":[");
	for (int32 I = 0; I < Roots.Num(); ++I)
	{
		if (I) Request += TEXT(",");
		Request += TEXT("\"") + RJEscape(Roots[I]) + TEXT("\"");
	}
	Request += TEXT("]");
	Step = EStep::Resolving;
	ResolveFuture = Async(EAsyncExecution::ThreadPool, [this, Request]() -> TSharedPtr<FPrismFrame>
	{
		FString Err;
		if (!Settings.Load(Err))
		{
			RunError = Err;
			return nullptr;
		}
		if (OverwriteExistingOverride.IsSet()) Settings.bOverwriteExisting = OverwriteExistingOverride.GetValue();
		Settings.BlacklistAssets.Append(ExtraBlacklist);
		// Engine content stays the project's own unless it is redirected.
		const FString Full = Request + TEXT(",\"skipPrefixes\":[") + (Settings.bRedirectEngineContent ? TEXT("") : TEXT("\"Engine/\"")) + TEXT("]}");
		TSharedPtr<FPrismFrame> Frame = MakeShared<FPrismFrame>();
		if (!FPrismClient::Get().Call(Full, *Frame, Err))
		{
			RunError = Err;
			return nullptr;
		}
		return Frame;
	});
}

bool FImportSession::Tick(double BudgetSeconds, bool bBlock)
{
	const double End = FPlatformTime::Seconds() + BudgetSeconds;
	while (true)
	{
		switch (Step)
		{
		case EStep::Idle:
		case EStep::Done:
			return true;

		case EStep::Resolving:
			if (!bBlock && !ResolveFuture.IsReady()) return false;
			if (TSharedPtr<FPrismFrame> Resolved = ResolveFuture.Get())
			{
				BeginImport(*Resolved);
				Step = EStep::Importing;
			}
			else
			{
				if (RunError.IsEmpty()) RunError = TEXT("Prism did not answer");
				PostProgress(0, 0, FString(), true, RunError);
				Step = EStep::Done;
				return true;
			}
			break;

		case EStep::Importing:
			if (bCancelled || NextEntry >= Entries.Num())
			{
				Step = EStep::Finishing;
				break;
			}
			// One package at a time; a slice ends when the budget is spent or the next fetch is not in.
			if (!ImportNext(bBlock)) return false;
			if (FPlatformTime::Seconds() >= End) return false;
			break;

		case EStep::Finishing:
			if (!FinishRun(bBlock)) return false;
			Step = EStep::Done;
			return true;
		}
	}
}

void FImportSession::BeginImport(const FPrismFrame& Resolved)
{
	const FRJ List = Resolved.Head().Get(TEXT("packages"));
	const FRJ Missing = Resolved.Head().Get(TEXT("missing"));
	for (int32 I = 0; I < Missing.Num(); ++I)
	{
		Report.Failed.Add({ Missing[I].AsString(), TEXT("Not found in the game") });
	}

	TSet<FString> RootKeys;
	for (const FString& R : Roots) RootKeys.Add(PathKey(R));

	// Decide what to import; existing assets are reused unless overwriting.
	for (int32 I = 0; I < List.Num(); ++I)
	{
		FEntry E;
		E.Source = List[I].GetString(TEXT("path"));
		E.bIsMap = List[I].GetBool(TEXT("isMap"));
		E.Target = Settings.TargetPackage(E.Source);
		const bool bRoot = RootKeys.Contains(PathKey(E.Source)) || RootKeys.Contains(PathKey(Settings.ContainerToPackage(E.Source)));
		E.bSkip = !bRoot && !Settings.bOverwriteExisting && PackageInProject(E.Target);
		if (!bRoot && !Settings.bOverwriteExisting && E.Target.StartsWith(TEXT("/Engine/"))) E.bSkip = true;
		if (Settings.IsBlacklisted(E.Target, FString(), nullptr)) E.bSkip = true;
		if (!E.bSkip) PendingTargets.Add(E.Target.ToLower());
		Entries.Add(MoveTemp(E));
	}

	// Existing packages resolve references by name inside the project.
	for (FEntry& E : Entries)
	{
		if (!E.bSkip) continue;
		TUniquePtr<FPackageImport> P = MakeUnique<FPackageImport>();
		P->SourcePath = E.Source;
		P->TargetPath = E.Target;
		P->bExisting = true;
		ByPath.Add(PathKey(E.Source), P.Get());
		Packages.Add(MoveTemp(P));
		++Report.Skipped;
	}
	Futures.SetNum(Entries.Num());
}

void FImportSession::LaunchFetches(int32 Limit)
{
	for (; Launched < Entries.Num() && Launched < Limit; ++Launched)
	{
		if (Entries[Launched].bSkip) continue;
		const FString Source = Entries[Launched].Source;
		const bool bIsMap = Entries[Launched].bIsMap;
		Futures[Launched] = Async(EAsyncExecution::ThreadPool, [this, Source, bIsMap]() { return FetchPackage(Source, bIsMap); });
	}
}

bool FImportSession::ImportNext(bool bBlock)
{
	// Fetch on worker threads, a window of packages ahead of the game thread.
	constexpr int32 Window = 12;
	LaunchFetches(NextEntry + Window);
	FEntry& E = Entries[NextEntry];
	if (E.bSkip)
	{
		++NextEntry;
		return true;
	}
	if (!bBlock && !Futures[NextEntry].IsReady()) return false;
	CurrentPath = E.Target;
	PostProgress(NextEntry, Entries.Num(), E.Target, false, FString());
	UE_LOG(LogRefraction, Log, TEXT("Importing %s"), *E.Target);

	TSharedPtr<FPackageImport> Fetched = Futures[NextEntry].Get();
	Futures[NextEntry] = TFuture<TSharedPtr<FPackageImport>>();
	++NextEntry;
	if (!Fetched || !Fetched->Frame)
	{
		Report.Failed.Add({ E.Target, Fetched ? Fetched->PayloadError : FString(TEXT("Fetch failed")) });
		return true;
	}
	TUniquePtr<FPackageImport> Pkg = MakeUnique<FPackageImport>(MoveTemp(*Fetched));
	Pkg->TargetPath = E.Target;
	FPackageImport& Ref = *Pkg;
	ByPath.Add(PathKey(E.Source), Pkg.Get());
	Packages.Add(MoveTemp(Pkg));
	if (!Ref.PayloadError.IsEmpty()) Warn(FString::Printf(TEXT("%s: %s"), *E.Target, *Ref.PayloadError));

	if (ImportPackage(Ref)) ++Report.Imported;
	else Report.Failed.Add({ E.Target, Ref.PayloadError.IsEmpty() ? TEXT("Import failed; see the Output Log") : Ref.PayloadError });

	// Drop decoded payloads once built; keep the JSON for later references.
	Ref.Payloads.Reset();
	return true;
}

bool FImportSession::FinishRun(bool bBlock)
{
	// In-flight fetches hold the session; wait for them before anything ends it.
	for (int32 I = 0; I < Launched; ++I)
	{
		if (!Futures[I].IsValid()) continue;
		if (!bBlock && !Futures[I].IsReady()) return false;
		Futures[I].Wait();
	}
	Futures.Reset();
	CurrentPath.Reset();
	UE_LOG(LogRefraction, Log, TEXT("Finishing import: references, meshes, save"));

	// Packages that referenced something imported after them get their properties again.
	bRetrying = true; // references still missing now are reported, not queued again
	for (FPackageImport* Pkg : RetryPackages.Array())
	{
		for (FExportSlot& Slot : Pkg->Slots)
		{
			if (!IsValid(Slot.Object) || Slot.bIsDefaultObject) continue;
			if (FRJ Props = Slot.Json.Get(TEXT("Properties"))) ApplyProperties(Slot.Object, Props, Pkg, Slot.Builder);
			FixupDeprecated(Slot.Object);
		}
		if (Pkg->Package) Pkg->Package->MarkPackageDirty();
	}
	RetryPackages.Reset();

	{
		extern void RefractionBuildPendingStaticMeshes(FImportSession& Session);
		RefractionBuildPendingStaticMeshes(*this);
		for (TFunction<void()>& Fn : AfterImport) Fn();
		AfterImport.Reset();
	}
	SaveAll();
	if (bCancelled) RunError = TEXT("Cancelled in the editor");
	PostProgress(Entries.Num(), Entries.Num(), FString(), true, RunError);
	return true;
}

#undef LOCTEXT_NAMESPACE
