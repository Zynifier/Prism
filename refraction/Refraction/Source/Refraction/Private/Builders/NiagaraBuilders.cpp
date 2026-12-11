// Niagara: systems, emitters and scripts come through the property applier,
// with their cooked VM data and parameters. Script graphs are editor-only:
// UEFN builds ship them in the editor companion, which Prism merges in, and
// then the real sources, graphs, nodes and pins are rebuilt (pins in
// GraphPins.cpp). Elsewhere the editor still assumes every script has a graph
// source, so each system and emitter without one gets an empty one and the
// asset opens with its settings, renderers and parameters editable. Emitters
// also get their exposed version pointed at version data that exists.

#include "Builders/BuilderUtils.h"
#include "NiagaraEmitter.h"
#include "NiagaraSystem.h"
#include "NiagaraScript.h"
#include "NiagaraScriptSourceBase.h"
#include "NiagaraDataInterface.h"
#include "NiagaraGraph.h"
#include "NiagaraScriptSource.h"
#include "NiagaraNodeFunctionCall.h"
#include "NiagaraNodeOutput.h"

namespace
{
	using namespace RefractionUtil;

	/** Points ExposedVersion at version data that exists; Niagara dereferences the lookup unchecked. */
	void RepairEmitterVersions(UNiagaraEmitter* Emitter)
	{
		if (!Emitter || Emitter->GetLatestEmitterData()) return;
		Emitter->CheckVersionDataAvailable();
		if (Emitter->GetLatestEmitterData()) return;

		FStructProperty* Exposed = CastField<FStructProperty>(UNiagaraEmitter::StaticClass()->FindPropertyByName(TEXT("ExposedVersion")));
		const TArray<FNiagaraAssetVersion> Versions = Emitter->GetAllAvailableVersions();
		if (Exposed && Versions.Num() > 0)
		{
			*Exposed->ContainerPtrToValuePtr<FGuid>(Emitter) = Versions.Last().VersionGuid;
		}
	}

	/** An empty graph source of the editor's own classes (NiagaraEditor), outered to Owner. */
	UNiagaraScriptSourceBase* MakeEmptySource(UObject* Owner)
	{
		UClass* SourceClass = FindObject<UClass>(nullptr, TEXT("/Script/NiagaraEditor.NiagaraScriptSource"));
		UClass* GraphClass = FindObject<UClass>(nullptr, TEXT("/Script/NiagaraEditor.NiagaraGraph"));
		if (!SourceClass || !GraphClass) return nullptr;
		UNiagaraScriptSourceBase* Source = NewObject<UNiagaraScriptSourceBase>(Owner, SourceClass, NAME_None, RF_Transactional);
		UObject* Graph = NewObject<UObject>(Source, GraphClass, NAME_None, RF_Transactional);
		if (FObjectProperty* NodeGraph = CastField<FObjectProperty>(SourceClass->FindPropertyByName(TEXT("NodeGraph"))))
		{
			NodeGraph->SetObjectPropertyValue_InContainer(Source, Graph);
		}
		return Source;
	}

	void EnsureScriptSource(UNiagaraScript* Script, UNiagaraScriptSourceBase*& Shared, UObject* Owner)
	{
		if (!Script || Script->GetLatestSource()) return;
		if (!Shared) Shared = MakeEmptySource(Owner);
		if (Shared) Script->SetLatestSource(Shared);
	}

	/** Cooks drop renderers and stages a platform excludes and leave null entries; the engine iterates them unchecked. */
	void RemoveNullEntries(FVersionedNiagaraEmitterData& Data)
	{
		for (TFieldIterator<FArrayProperty> It(FVersionedNiagaraEmitterData::StaticStruct()); It; ++It)
		{
			if (!CastField<FObjectPropertyBase>(It->Inner)) continue;
			FScriptArrayHelper Array(*It, It->ContainerPtrToValuePtr<void>(&Data));
			for (int32 I = Array.Num() - 1; I >= 0; --I)
			{
				if (!CastField<FObjectPropertyBase>(It->Inner)->GetObjectPropertyValue(Array.GetRawPtr(I))) Array.RemoveValues(I, 1);
			}
		}
	}

	void EnsureEmitterSources(UNiagaraEmitter* Emitter)
	{
		if (!Emitter) return;
		Emitter->ForEachVersionData([Emitter](FVersionedNiagaraEmitterData& Data)
		{
			RemoveNullEntries(Data);
			UNiagaraScriptSourceBase* Source = Data.GraphSource;
			TArray<UNiagaraScript*> Scripts;
			Data.GetScripts(Scripts, false, false);
			for (UNiagaraScript* Script : Scripts) EnsureScriptSource(Script, Source, Emitter);
			if (!Data.GraphSource) Data.GraphSource = Source ? Source : MakeEmptySource(Emitter);
		});
	}

	/**
	 * Cooked scripts keep their data interfaces as ResolvedDataInterfaces; the editor builds its
	 * parameter store from CachedDefaultDataInterfaces (editor-only), one per compiled VM entry.
	 */
	void RestoreCachedDataInterfaces(UNiagaraScript* Script)
	{
		if (!Script) return;
		const TArray<FNiagaraScriptDataInterfaceCompileInfo>& Compiled = Script->GetVMExecutableData().DataInterfaceInfo;
		TArray<FNiagaraScriptDataInterfaceInfo>& Cached = Script->GetCachedDefaultDataInterfaces();
		const TConstArrayView<FNiagaraScriptResolvedDataInterfaceInfo> Resolved = Script->GetResolvedDataInterfaces();
		if (Cached.Num() == Compiled.Num())
		{
			// Editor data supplied them; an entry whose class this engine lacks still needs an object.
			for (int32 I = 0; I < Cached.Num(); ++I)
			{
				if (Cached[I].DataInterface) continue;
				if (Resolved.IsValidIndex(I) && Resolved[I].ResolvedDataInterface) { Cached[I].DataInterface = Resolved[I].ResolvedDataInterface; continue; }
				if (UClass* Class = Compiled[I].Type.GetClass(); Class && Class->IsChildOf<UNiagaraDataInterface>() && !Class->HasAnyClassFlags(CLASS_Abstract))
				{
					Cached[I].DataInterface = NewObject<UNiagaraDataInterface>(Script, Class, NAME_None, RF_Transactional | RF_Public);
				}
			}
			return;
		}

		Cached.Reset(Compiled.Num());
		for (int32 I = 0; I < Compiled.Num(); ++I)
		{
			const FNiagaraScriptDataInterfaceCompileInfo& C = Compiled[I];
			const FNiagaraScriptResolvedDataInterfaceInfo* R = nullptr;
			for (const FNiagaraScriptResolvedDataInterfaceInfo& Candidate : Resolved)
			{
				if (Candidate.Name == C.Name || Candidate.CompileName == C.Name) { R = &Candidate; break; }
			}
			if (!R && Resolved.IsValidIndex(I)) R = &Resolved[I];

			FNiagaraScriptDataInterfaceInfo& Info = Cached.AddDefaulted_GetRef();
			Info.Name = C.Name;
			Info.CompileName = R ? R->CompileName : C.Name;
			Info.Type = C.Type;
			Info.UserPtrIdx = C.UserPtrIdx;
			Info.RegisteredParameterMapRead = C.RegisteredParameterMapRead;
			Info.RegisteredParameterMapWrite = C.RegisteredParameterMapWrite;
			Info.SourceEmitterName = C.SourceEmitterName;
			Info.DataInterface = R ? R->ResolvedDataInterface.Get() : nullptr;
			// Parameter stores dereference the default object; make one of the compiled type.
			if (!Info.DataInterface)
			{
				if (UClass* Class = C.Type.GetClass(); Class && Class->IsChildOf<UNiagaraDataInterface>() && !Class->HasAnyClassFlags(CLASS_Abstract))
				{
					Info.DataInterface = NewObject<UNiagaraDataInterface>(Script, Class, NAME_None, RF_Transactional | RF_Public);
				}
			}
		}
	}

	/**
	 * Points a script's usage ID at an output its graph has. The compile hash is looked up by
	 * usage and ID, so an ID naming no output compiles as a script with no graph behind it.
	 */
	void RestoreOutputUsage(FBuildContext& Ctx, UNiagaraScript* Script)
	{
		const UNiagaraScriptSource* Source = Script ? Cast<UNiagaraScriptSource>(Script->GetLatestSource()) : nullptr;
		if (!Source || !Source->NodeGraph) return;

		const FGuid UsageId = Script->GetUsageId();
		const UNiagaraNodeOutput* Candidate = nullptr;
		int32 Equivalent = 0;
		bool bIdOnAnyOutput = false;
		for (const UEdGraphNode* Node : Source->NodeGraph->Nodes)
		{
			const UNiagaraNodeOutput* Output = Cast<UNiagaraNodeOutput>(Node);
			if (!Output) continue;
			bIdOnAnyOutput |= Output->GetUsageId() == UsageId;
			if (!Script->IsEquivalentUsage(Output->GetUsage())) continue;
			if (Output->GetUsageId() == UsageId) return;
			++Equivalent;
			Candidate = Output;
		}
		if (Equivalent == 1)
		{
			Script->SetUsageId(Candidate->GetUsageId());
		}
		else if (Equivalent == 0 && UsageId.IsValid() && !bIdOnAnyOutput)
		{
			// A GPU compute script has no output of its own; the engine builds it under the empty ID.
			Script->SetUsageId(FGuid());
		}
		else if (Equivalent > 1)
		{
			Ctx.Warn(FString::Printf(TEXT("%s names none of the %d outputs of its kind in its graph"), *Script->GetName(), Equivalent));
		}
	}

	/** A call taken out of its graph, its parameter map passed straight on so what comes after it still runs. */
	void TakeOutCall(UNiagaraNodeFunctionCall& Call)
	{
		UEdGraphPin* MapIn = nullptr;
		UEdGraphPin* MapOut = nullptr;
		for (UEdGraphPin* Pin : Call.Pins)
		{
			if (Pin && Call.IsParameterMapPin(Pin)) (Pin->Direction == EGPD_Input ? MapIn : MapOut) = Pin;
		}
		if (MapIn && MapOut && MapIn->LinkedTo.Num() == 1)
		{
			UEdGraphPin* From = MapIn->LinkedTo[0];
			for (UEdGraphPin* To : TArray<UEdGraphPin*>(MapOut->LinkedTo))
			{
				MapOut->BreakLinkTo(To);
				From->MakeLinkTo(To);
			}
		}
		Call.BreakAllNodeLinks();
		if (UEdGraph* Graph = Call.GetGraph()) Graph->RemoveNode(&Call);
	}

	class FNiagaraGraphBuilder : public FRefractionBuilder
	{
	public:
		virtual void PostFinish(FBuildContext& Ctx) override
		{
			UNiagaraGraph* Graph = Cast<UNiagaraGraph>(Ctx.Object());
			if (!Graph) return;
			TidyGraphNodes(Ctx);

			// A source whose reference to its graph did not come across still has the graph beneath it.
			if (UNiagaraScriptSource* Source = Cast<UNiagaraScriptSource>(Graph->GetOuter()); Source && !Source->NodeGraph)
			{
				Source->NodeGraph = Graph;
			}

			TArray<FString> Remapped, Removed;
			for (UEdGraphNode* Node : TArray<UEdGraphNode*>(Graph->Nodes))
			{
				UNiagaraNodeFunctionCall* Call = Cast<UNiagaraNodeFunctionCall>(Node);
				if (!Call) continue;
				// A revision the engine's copy of the module doesn't have: call the one it exposes.
				if (UNiagaraScript* Script = Call->FunctionScript; Script && Call->SelectedScriptVersion.IsValid() && !Script->GetScriptData(Call->SelectedScriptVersion))
				{
					Call->SelectedScriptVersion = Script->GetExposedVersion().VersionGuid;
					Remapped.AddUnique(Script->GetName());
				}
				// A call naming neither a script nor a data interface function fails the whole script.
				if (Call->GetClass() == UNiagaraNodeFunctionCall::StaticClass() && !Call->FunctionScript && !Call->Signature.IsValid())
				{
					Removed.Add(Call->GetName());
					TakeOutCall(*Call);
				}
			}
			if (Remapped.Num() > 0)
			{
				Ctx.Warn(FString::Printf(TEXT("calls in %s asked for script revisions this engine doesn't have and use the exposed one: %s"), *Graph->GetName(), *FString::Join(Remapped, TEXT(", "))));
			}
			if (Removed.Num() > 0)
			{
				Ctx.Warn(FString::Printf(TEXT("calls in %s name no script that could be imported and were taken out so the rest compiles: %s"), *Graph->GetName(), *FString::Join(Removed, TEXT(", "))));
			}
		}
	};

	class FNiagaraScriptBuilder : public FRefractionBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			UNiagaraScript* Script = Cast<UNiagaraScript>(Ctx.Object());
			RestoreCachedDataInterfaces(Script);
			// Standalone module and function scripts need a source of their own to open.
			if (Script && Ctx.Slot().OuterIndex == INDEX_NONE)
			{
				UNiagaraScriptSourceBase* Source = nullptr;
				EnsureScriptSource(Script, Source, Script);
			}
		}
		virtual void PostFinish(FBuildContext& Ctx) override
		{
			UNiagaraScript* Script = Cast<UNiagaraScript>(Ctx.Object());
			RestoreOutputUsage(Ctx, Script);
		}
		virtual bool HandlesPostEdit() const override { return true; }
	};

	class FNiagaraEmitterBuilder : public FRefractionBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			RepairEmitterVersions(Cast<UNiagaraEmitter>(Ctx.Object()));
			EnsureEmitterSources(Cast<UNiagaraEmitter>(Ctx.Object()));
		}
		/** A change event would recompile from the empty graph and drop the cooked VM data. */
		virtual bool HandlesPostEdit() const override { return true; }
	};

	class FNiagaraSystemBuilder : public FRefractionBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			UNiagaraSystem* System = Cast<UNiagaraSystem>(Ctx.Object());
			if (!System) return;
			// Emitter subobjects may finish after their system; repair every one first.
			for (FExportSlot& Slot : Ctx.Package.Slots)
			{
				RepairEmitterVersions(Cast<UNiagaraEmitter>(Slot.Object));
				EnsureEmitterSources(Cast<UNiagaraEmitter>(Slot.Object));
			}
			UNiagaraScriptSourceBase* SystemSource = nullptr;
			EnsureScriptSource(System->GetSystemSpawnScript(), SystemSource, System);
			EnsureScriptSource(System->GetSystemUpdateScript(), SystemSource, System);
			// Handles whose emitter could not be created would crash every editor view of the system.
			TArray<FNiagaraEmitterHandle>& Handles = System->GetEmitterHandles();
			for (int32 I = Handles.Num() - 1; I >= 0; --I)
			{
				if (!Handles[I].GetInstance().Emitter || !Handles[I].GetEmitterData())
				{
					Ctx.Warn(FString::Printf(TEXT("emitter %s has no data and was removed"), *Handles[I].GetName().ToString()));
					Handles.RemoveAt(I);
				}
			}
		}
		virtual bool HandlesPostEdit() const override { return true; }
	};
}

REFRACTION_BUILDER("NiagaraScript", FNiagaraScriptBuilder);
REFRACTION_BUILDER("NiagaraEmitter", FNiagaraEmitterBuilder);
REFRACTION_BUILDER("NiagaraSystem", FNiagaraSystemBuilder);
REFRACTION_BUILDER("NiagaraGraph", FNiagaraGraphBuilder);
