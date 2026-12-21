#include "RefractionCheckBlueprintsCommandlet.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Engine/Blueprint.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/FileHelper.h"
#include "HAL/FileManager.h"
#include "RefractionJson.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
DEFINE_LOG_CATEGORY_STATIC(LogRefractionCheck, Log, All);

URefractionCheckBlueprintsCommandlet::URefractionCheckBlueprintsCommandlet()
{
	IsClient = false;
	IsEditor = true;
	IsServer = false;
	LogToConsole = true;
}

namespace
{
	void AppendLine(const FString& File, const FString& Line)
	{
		FFileHelper::SaveStringToFile(Line + TEXT("\n"), *File, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM, &IFileManager::Get(), FILEWRITE_Append);
	}
}

int32 URefractionCheckBlueprintsCommandlet::Main(const FString& Params)
{
	FString Report, Root = TEXT("/Game");
	if (!FParse::Value(*Params, TEXT("report="), Report, false))
	{
		UE_LOG(LogRefractionCheck, Error, TEXT("pass -report=<file>"));
		return 1;
	}
	Report = Report.TrimQuotes();
	FParse::Value(*Params, TEXT("root="), Root, false);
	// A run stops after this many and says so; the next run carries on (memory stays bounded).
	int32 Max = 300;
	const bool bGraphs = FParse::Param(*Params, TEXT("graphs"));
	const bool bVars = FParse::Param(*Params, TEXT("vars"));
	FParse::Value(*Params, TEXT("max="), Max);

	// What an earlier run checked; a Blueprint it started but never finished crashed it.
	TSet<FString> Done;
	TArray<FString> Earlier;
	FFileHelper::LoadFileToStringArray(Earlier, *Report);
	FString Started;
	for (const FString& Line : Earlier)
	{
		FString Path;
		if (!Line.Split(TEXT("\"path\":\""), nullptr, &Path) || !Path.Split(TEXT("\""), &Path, nullptr)) continue;
		if (Line.Contains(TEXT("\"status\":\"loading\""))) { Started = Path; continue; }
		Done.Add(Path);
		if (Path == Started) Started.Reset();
	}
	if (!Started.IsEmpty())
	{
		AppendLine(Report, FString::Printf(TEXT("{\"path\":\"%s\",\"status\":\"crash\"}"), *RJEscape(Started)));
		Done.Add(Started);
	}

	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	Registry.SearchAllAssets(true);
	FARFilter Filter;
	Filter.ClassPaths.Add(UBlueprint::StaticClass()->GetClassPathName());
	Filter.bRecursiveClasses = true;
	TArray<FString> Roots;
	Root.ParseIntoArray(Roots, TEXT(";"), true);
	for (const FString& R : Roots) Filter.PackagePaths.Add(FName(*R));
	Filter.bRecursivePaths = true;
	TArray<FAssetData> Assets;
	Registry.GetAssets(Filter, Assets);
	Assets.Sort([](const FAssetData& A, const FAssetData& B) { return A.PackageName.LexicalLess(B.PackageName); });

	// -list=<file>: exactly these packages, in this order (to narrow down what one depends on).
	TArray<FString> Paths;
	FString ListFile;
	if (FParse::Value(*Params, TEXT("list="), ListFile, false))
	{
		FFileHelper::LoadFileToStringArray(Paths, *ListFile.TrimQuotes());
		for (FString& P : Paths) P.TrimStartAndEndInline();
		Paths.RemoveAll([](const FString& P) { return P.IsEmpty(); });
	}
	else for (const FAssetData& Asset : Assets) Paths.Add(Asset.PackageName.ToString());

	int32 Checked = 0, Failed = 0;
	for (const FString& Path : Paths)
	{
		if (Done.Contains(Path)) continue;
		AppendLine(Report, FString::Printf(TEXT("{\"path\":\"%s\",\"status\":\"loading\"}"), *RJEscape(Path)));
		UE_LOG(LogRefractionCheck, Display, TEXT("Checking %s"), *Path);
		// Its packages one at a time, dependencies first, so a crash in loading names the package.
		{
			TArray<FName> Order;
			TSet<FName> Seen;
			TFunction<void(FName)> Visit = [&](FName Package)
			{
				if (Seen.Contains(Package)) return;
				Seen.Add(Package);
				TArray<FName> Deps;
				Registry.GetDependencies(Package, Deps, UE::AssetRegistry::EDependencyCategory::Package, UE::AssetRegistry::EDependencyQuery::Hard);
				for (FName D : Deps) if (D.ToString().StartsWith(TEXT("/Game/"))) Visit(D);
				Order.Add(Package);
			};
			Visit(FName(*Path));
			for (FName Package : Order)
			{
				if (FindPackage(nullptr, *Package.ToString())) continue;
				UE_LOG(LogRefractionCheck, Display, TEXT("Loading package %s"), *Package.ToString());
				GLog->Flush();
				LoadPackage(nullptr, *Package.ToString(), LOAD_NoWarn | LOAD_Quiet);
			}
		}
		TArray<FAssetData> InPackage;
		Registry.GetAssetsByPackageName(FName(*Path), InPackage);
		UBlueprint* BP = nullptr;
		for (const FAssetData& Asset : InPackage) if (!BP) BP = Cast<UBlueprint>(Asset.GetAsset());
		FString Status = TEXT("ok");
		TArray<FString> Errors;
		if (!BP) Status = TEXT("load failed");
		else
		{
			FCompilerResultsLog Log;
			Log.SetSilentMode(true);
			FKismetEditorUtilities::CompileBlueprint(BP, EBlueprintCompileOptions::SkipGarbageCollection | EBlueprintCompileOptions::SkipSave, &Log);
			for (const TSharedRef<FTokenizedMessage>& Message : Log.Messages)
			{
				if (Message->GetSeverity() <= EMessageSeverity::Error) Errors.AddUnique(Message->ToText().ToString().Left(300));
			}
			if (BP->Status == BS_Error || Errors.Num() > 0) Status = TEXT("error");
			// What the failing nodes are wired to, to tell where they came from.
			if (Status != TEXT("ok"))
			{
				TArray<UEdGraph*> Graphs;
				BP->GetAllGraphs(Graphs);
				for (UEdGraph* Graph : Graphs)
				{
					for (UEdGraphNode* N : Graph->Nodes)
					{
						if (!N || !N->bHasCompilerMessage || N->ErrorType > EMessageSeverity::Error) continue;
						FString Desc = FString::Printf(TEXT("node %s in %s:"), *N->GetNodeTitle(ENodeTitleType::ListView).ToString(), *Graph->GetName());
						for (const UEdGraphPin* Pin : N->Pins)
						{
							if (Pin->bHidden) continue;
							Desc += FString::Printf(TEXT(" %s(%s%s)"), *Pin->PinName.ToString(), Pin->Direction == EGPD_Input ? TEXT("in ") : TEXT("out "), *Pin->PinType.PinCategory.ToString());
							for (const UEdGraphPin* L : Pin->LinkedTo) if (L && L->GetOwningNodeUnchecked()) Desc += FString::Printf(TEXT("<-%s.%s[%s]"), *L->GetOwningNode()->GetNodeTitle(ENodeTitleType::ListView).ToString(), *L->PinName.ToString(), *L->PinType.PinCategory.ToString());
						}
						Errors.Add(Desc.Left(600));
						if (!bGraphs) continue;
						// -graphs: the whole graph, to follow what the flagged node is tied to.
						for (UEdGraphNode* O : Graph->Nodes)
						{
							if (!O) continue;
							FString Line = FString::Printf(TEXT("  %s [%s]:"), *O->GetName(), *O->GetClass()->GetName());
							for (const UEdGraphPin* Pin : O->Pins)
							{
								if (Pin->LinkedTo.IsEmpty()) continue;
								Line += FString::Printf(TEXT(" %s%s"), Pin->Direction == EGPD_Input ? TEXT("<") : TEXT(">"), *Pin->PinName.ToString());
								for (const UEdGraphPin* L : Pin->LinkedTo)
									if (L && L->GetOwningNodeUnchecked()) Line += FString::Printf(TEXT("=%s.%s%s"), *L->GetOwningNode()->GetName(), *L->PinName.ToString(), L->GetOwningNode()->GetGraph() != Graph ? TEXT("(other graph)") : TEXT(""));
							}
							Errors.Add(Line.Left(1000));
						}
					}
				}
			}
		}
		FString List;
		for (const FString& E : Errors) List += (List.IsEmpty() ? TEXT("\"") : TEXT(",\"")) + RJEscape(E) + TEXT("\"");
		// -vars: the Blueprint's own member variables, to audit what an import added.
		FString Vars;
		if (bVars && BP)
		{
			for (const FBPVariableDescription& V : BP->NewVariables) Vars += (Vars.IsEmpty() ? TEXT("\"") : TEXT(",\"")) + RJEscape(V.VarName.ToString()) + TEXT("\"");
			Vars = TEXT(",\"vars\":[") + Vars + TEXT("]");
		}
		AppendLine(Report, FString::Printf(TEXT("{\"path\":\"%s\",\"status\":\"%s\",\"errors\":[%s]%s}"), *RJEscape(Path), *Status, *List, *Vars));
		if (Status != TEXT("ok")) ++Failed;
		if (++Checked >= Max)
		{
			UE_LOG(LogRefractionCheck, Display, TEXT("Refraction: checked %d Blueprint(s), %d failed; more to check"), Checked, Failed);
			return 0;
		}
	}
	UE_LOG(LogRefractionCheck, Display, TEXT("Refraction: checked %d Blueprint(s), %d failed; all checked"), Checked, Failed);
	return 0;
}
