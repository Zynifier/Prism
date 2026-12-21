#include "RefractionImportCommandlet.h"
#include "ImportSession.h"
#include "Misc/FileHelper.h"
#include "RefractionJson.h"
#include "Materials/Material.h"
#include "MaterialShared.h"
#include "ShaderCompiler.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "UObject/UObjectIterator.h"
DEFINE_LOG_CATEGORY_STATIC(LogRefractionImport, Log, All);

URefractionImportCommandlet::URefractionImportCommandlet()
{
	IsClient = false;
	IsEditor = true;
	IsServer = false;
	LogToConsole = true;
}

int32 URefractionImportCommandlet::Main(const FString& Params)
{
	return RefractionRunImport(Params);
}

int32 RefractionRunImport(const FString& Params)
{
	FString PathList;
	FParse::Value(*Params, TEXT("paths="), PathList, false);
	int32 Depth = -1;
	FParse::Value(*Params, TEXT("depth="), Depth);

	TArray<FString> Paths;
	PathList.TrimQuotes().ParseIntoArray(Paths, TEXT(";"), true);
	// Long lists come from a file, one path per line (the command line has a length limit).
	FString PathsFile;
	if (FParse::Value(*Params, TEXT("pathsfile="), PathsFile, false))
	{
		TArray<FString> Lines;
		if (!FFileHelper::LoadFileToStringArray(Lines, *PathsFile.TrimQuotes()))
		{
			UE_LOG(LogRefractionImport, Error, TEXT("Refraction: cannot read %s"), *PathsFile);
			return 1;
		}
		for (FString& Line : Lines)
		{
			Line.TrimStartAndEndInline();
			if (!Line.IsEmpty()) Paths.Add(Line);
		}
	}
	if (Paths.Num() == 0)
	{
		UE_LOG(LogRefractionImport, Error, TEXT("Refraction: pass -paths=/Game/A;/Game/B or -pathsfile=<file with one path per line>"));
		return 1;
	}

	FImportSession Session;
	if (FParse::Param(*Params, TEXT("skipexisting"))) Session.OverwriteExistingOverride = false;
	else if (FParse::Param(*Params, TEXT("overwrite"))) Session.OverwriteExistingOverride = true;
	Session.bForceSave = true;
	// -exclude=A;B: packages to leave out, e.g. one that crashes the editor, so the rest still imports with its references.
	FString Exclude;
	if (FParse::Value(*Params, TEXT("exclude="), Exclude, false)) Exclude.TrimQuotes().ParseIntoArray(Session.ExtraBlacklist, TEXT(";"), true);
	FString Error;
	if (Depth < 0)
	{
		FRefractionSettings S;
		Depth = S.Load(Error) ? S.ReferenceDepth() : 0;
	}
	const bool bOk = Session.Run(Paths, Depth, 0, Error);
	// -verifymaterials: compile every material the import made and report its errors.
	if (FParse::Param(*Params, TEXT("verifymaterials")))
	{
		const bool bListAttributes = FParse::Param(*Params, TEXT("attributes"));
		TArray<UMaterial*> Materials;
		for (TObjectIterator<UMaterial> It; It; ++It)
		{
			// The batch's own materials (all loaded ones when it imported nothing), not parents it only loaded.
			if (It->GetOutermost()->GetName().StartsWith(TEXT("/Game/")) && !It->HasAnyFlags(RF_ClassDefaultObject)
				&& (Session.TouchedPackages.IsEmpty() || Session.TouchedPackages.Contains(It->GetOutermost()))) Materials.Add(*It);
		}
		// A commandlet has no RHI to compile for, so compile the shaders a cook of the running
		// platform would, and collect the material compiler's errors from the log.
		struct FMaterialErrors : public FOutputDevice
		{
			// Package name -> the compiler's messages, from "Failed to compile Material ..." log lines.
			TMap<FString, TArray<FString>> ByPackage;
			virtual void Serialize(const TCHAR* V, ELogVerbosity::Type, const FName&) override
			{
				const FString Text(V);
				if (!Text.Contains(TEXT("Failed to compile Material"))) return;
				FString Package;
				if (int32 At = Text.Find(TEXT("/Content/")); At != INDEX_NONE && Text.Find(TEXT(".uasset")) > At)
					Package = TEXT("/Game/") + Text.Mid(At + 9, Text.Find(TEXT(".uasset")) - At - 9);
				else if (int32 M = Text.Find(TEXT("Material /")); M != INDEX_NONE)
					Text.Mid(M + 9).Split(TEXT("."), &Package, nullptr);
				if (Package.IsEmpty()) return;
				TArray<FString> Lines;
				Text.ParseIntoArrayLines(Lines);
				TArray<FString>& Errors = ByPackage.FindOrAdd(Package);
				for (int32 L = 1; L < Lines.Num(); ++L)
					if (Lines[L].Contains(TEXT("error")) || Lines[L].Contains(TEXT("(Node"))) Errors.AddUnique(Lines[L].TrimStartAndEnd().Left(300));
			}
		} Collector;
		GLog->AddOutputDevice(&Collector);
		const ITargetPlatform* Platform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
		for (UMaterial* M : Materials) M->BeginCacheForCookedPlatformData(Platform);
		for (bool bPending = true; bPending;)
		{
			bPending = false;
			for (UMaterial* M : Materials) bPending |= !M->IsCachedCookedPlatformDataLoaded(Platform);
			if (GShaderCompilingManager) GShaderCompilingManager->ProcessAsyncResults(false, true);
			if (bPending) FPlatformProcess::Sleep(0.05f);
		}
		GLog->Flush();
		GLog->RemoveOutputDevice(&Collector);
		int32 Clean = 0;
		for (UMaterial* M : Materials)
		{
			M->ClearCachedCookedPlatformData(Platform);
			const TArray<FString>* Errors = Collector.ByPackage.Find(M->GetOutermost()->GetName());
			// Compiles, but renders black: the one input a material with attributes reads is empty.
			// -attributes: which inputs feed a material's attributes, to compare with its decompiled pins.
			if (bListAttributes && M->bUseMaterialAttributes)
			{
				FString Fed;
				if (UMaterialExpression* X = M->GetEditorOnlyData()->MaterialAttributes.Expression)
				{
					for (int32 I = 0; FExpressionInput* In = X->GetInput(I); ++I)
						if (In->IsConnected()) Fed += (Fed.IsEmpty() ? TEXT("") : TEXT(",")) + X->GetInputName(I).ToString();
					Fed = X->GetClass()->GetName() + TEXT(": ") + Fed;
				}
				Session.Report.Warnings.Add(FString::Printf(TEXT("%s: attributes from %s"), *M->GetPathName(), Fed.IsEmpty() ? TEXT("nothing") : *Fed));
			}
			if (M->bUseMaterialAttributes && !M->GetEditorOnlyData()->MaterialAttributes.Expression)
			{
				Session.Report.Warnings.Add(FString::Printf(TEXT("%s: uses material attributes but none are connected"), *M->GetPathName()));
				if (!Errors) continue;
			}
			if (!Errors) { ++Clean; continue; }
			if (Errors->IsEmpty()) Session.Report.Warnings.Add(FString::Printf(TEXT("%s: compile error: (no message)"), *M->GetPathName()));
			for (const FString& E : *Errors) Session.Report.Warnings.Add(FString::Printf(TEXT("%s: compile error: %s"), *M->GetPathName(), *E));
		}
		UE_LOG(LogRefractionImport, Display, TEXT("Refraction: %d of %d material(s) compile"), Clean, Materials.Num());
		Session.Report.Warnings.Add(FString::Printf(TEXT("verify: %d of %d material(s) compile"), Clean, Materials.Num()));
	}
	const FImportReport& R = Session.Report;
	UE_LOG(LogRefractionImport, Display, TEXT("Refraction: imported=%d skipped=%d failed=%d unplaced=%d warnings=%d"),
		R.Imported, R.Skipped, R.Failed.Num(), R.Unplaced, R.Warnings.Num());
	for (const TPair<FString, FString>& F : R.Failed) UE_LOG(LogRefractionImport, Warning, TEXT("Refraction failed: %s: %s"), *F.Key, *F.Value);
	TArray<FString> Unplaced = R.UnplacedNames.Array();
	Unplaced.Sort();
	for (const FString& U : Unplaced) UE_LOG(LogRefractionImport, Display, TEXT("Refraction unplaced: %s"), *U);
	if (!bOk) UE_LOG(LogRefractionImport, Error, TEXT("Refraction: %s"), *Error);
	// A machine-readable summary for batch testing: -report=<file>.
	FString ReportFile;
	if (FParse::Value(*Params, TEXT("report="), ReportFile, false))
	{
		auto List = [](const TArray<FString>& Items)
		{
			FString Out = TEXT("[");
			for (int32 I = 0; I < Items.Num(); ++I) Out += (I ? TEXT(",\"") : TEXT("\"")) + RJEscape(Items[I]) + TEXT("\"");
			return Out + TEXT("]");
		};
		TArray<FString> FailedItems;
		for (const TPair<FString, FString>& F : R.Failed) FailedItems.Add(F.Key + TEXT("\t") + F.Value);
		const FString Json = FString::Printf(TEXT("{\"ok\":%s,\"error\":\"%s\",\"imported\":%d,\"skipped\":%d,\"unplacedCount\":%d,\"failed\":%s,\"warnings\":%s,\"unplaced\":%s}"),
			bOk ? TEXT("true") : TEXT("false"), *RJEscape(Error), R.Imported, R.Skipped, R.Unplaced,
			*List(FailedItems), *List(R.Warnings), *List(Unplaced));
		FFileHelper::SaveStringToFile(Json, *ReportFile.TrimQuotes(), FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
	}
	return bOk && R.Failed.Num() == 0 ? 0 : 1;
}
