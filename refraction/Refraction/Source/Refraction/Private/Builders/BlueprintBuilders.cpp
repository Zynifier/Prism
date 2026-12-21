// Blueprints (actor/object, widget and animation blueprints).
//
// A cooked blueprint is its generated class: properties, functions, the
// construction script, inherited component overrides, a widget tree and the
// class default object. The builder creates a real blueprint asset and
// rebuilds everything the editor needs from that: parent class, interfaces,
// member variables (types, flags, replication), event dispatchers, function and
// event signatures, components with their templates, widget trees and
// animations, then compiles, rebuilds the graphs from the compiled script
// (BytecodeGraphs.cpp) and applies the class defaults.

#include "Builders/BuilderUtils.h"
#include "Builders/AnimGraphs.h"
#include "Builders/BytecodeGraphs.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/SCS_Node.h"
#include "Engine/InheritableComponentHandler.h"
#include "Components/ActorComponent.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_CustomEvent.h"
#include "Components/ListViewBase.h"
#include "Blueprint/IUserListEntry.h"
#include "Blueprint/IUserObjectListEntry.h"
#include "K2Node_Event.h"
#include "MovieSceneTrack.h"
#include "MovieScene.h"
#include "WidgetBlueprint.h"
#include "Blueprint/WidgetBlueprintGeneratedClass.h"
#include "Blueprint/WidgetTree.h"
#include "Animation/WidgetAnimation.h"
#include "Blueprint/UserWidget.h"
#include "Animation/AnimBlueprint.h"
#include "Animation/AnimBlueprintGeneratedClass.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "Components/Widget.h"

namespace
{
	using namespace RefractionUtil;

	struct FFlagName { const TCHAR* Name; uint64 Flag; };
	const FFlagName GPropertyFlags[] = {
		{ TEXT("Edit"), CPF_Edit }, { TEXT("BlueprintVisible"), CPF_BlueprintVisible }, { TEXT("BlueprintReadOnly"), CPF_BlueprintReadOnly },
		{ TEXT("DisableEditOnInstance"), CPF_DisableEditOnInstance }, { TEXT("DisableEditOnTemplate"), CPF_DisableEditOnTemplate },
		{ TEXT("EditConst"), CPF_EditConst }, { TEXT("Net"), CPF_Net }, { TEXT("RepNotify"), CPF_RepNotify },
		{ TEXT("SaveGame"), CPF_SaveGame }, { TEXT("Transient"), CPF_Transient }, { TEXT("Config"), CPF_Config },
		{ TEXT("Interp"), CPF_Interp }, { TEXT("ExposeOnSpawn"), CPF_ExposeOnSpawn }, { TEXT("AdvancedDisplay"), CPF_AdvancedDisplay },
		{ TEXT("BlueprintAssignable"), CPF_BlueprintAssignable }, { TEXT("BlueprintCallable"), CPF_BlueprintCallable },
		{ TEXT("InstancedReference"), CPF_InstancedReference }, { TEXT("DuplicateTransient"), CPF_DuplicateTransient },
	};
	const FFlagName GFunctionFlags[] = {
		{ TEXT("FUNC_BlueprintPure"), FUNC_BlueprintPure }, { TEXT("FUNC_Const"), FUNC_Const }, { TEXT("FUNC_Static"), FUNC_Static },
		{ TEXT("FUNC_Public"), FUNC_Public }, { TEXT("FUNC_Protected"), FUNC_Protected }, { TEXT("FUNC_Private"), FUNC_Private },
		{ TEXT("FUNC_Net"), FUNC_Net }, { TEXT("FUNC_NetReliable"), FUNC_NetReliable }, { TEXT("FUNC_NetMulticast"), FUNC_NetMulticast },
		{ TEXT("FUNC_NetServer"), FUNC_NetServer }, { TEXT("FUNC_NetClient"), FUNC_NetClient }, { TEXT("FUNC_BlueprintCallable"), FUNC_BlueprintCallable },
		{ TEXT("FUNC_BlueprintEvent"), FUNC_BlueprintEvent }, { TEXT("FUNC_Exec"), FUNC_Exec },
	};

	uint64 ParseFlags(const FString& Text, const FFlagName* Table, int32 Count)
	{
		TArray<FString> Parts;
		Text.ParseIntoArray(Parts, TEXT("|"), true);
		uint64 Out = 0;
		for (FString& P : Parts)
		{
			P.TrimStartAndEndInline();
			for (int32 I = 0; I < Count; ++I) if (P == Table[I].Name) Out |= Table[I].Flag;
		}
		return Out;
	}

	// "__WorldContext" is added by the editor itself for functions that take a world context.
	bool IsParam(const FRJ& P) { return P.GetString(TEXT("PropertyFlags")).Contains(TEXT("Parm")) && P.GetString(TEXT("Name")) != TEXT("__WorldContext"); }
	bool IsOutput(const FRJ& P)
	{
		const FString F = P.GetString(TEXT("PropertyFlags"));
		return F.Contains(TEXT("ReturnParm")) || (F.Contains(TEXT("OutParm")) && !F.Contains(TEXT("ReferenceParm")));
	}

	/** Creates the export at `Index` (and its subtree) under `Outer`, registering each object with the session slot. */
	void SkipSubtree(FBuildContext& Ctx, int32 Index)
	{
		Ctx.Package.Slots[Index].bSkip = true;
		for (int32 Child : ChildrenOf(Ctx.Package, Index)) SkipSubtree(Ctx, Child);
	}

	void MapSubtree(FBuildContext& Ctx, int32 Index, UObject* Outer, UObject* Existing = nullptr)
	{
		FExportSlot& Slot = Ctx.Package.Slots[Index];
		UObject* Obj = Existing;
		if (!Obj)
		{
			UClass* Class = Ctx.Session.ResolveClass(Slot.Json.GetString(TEXT("Class")), &Ctx.Package, Slot.Json);
			if (!Class || Class->HasAnyClassFlags(CLASS_Abstract)) return;
			Obj = StaticFindObjectFast(nullptr, Outer, FName(*Slot.Name));
			if (Obj && !Obj->IsA(Class)) Obj = nullptr;
			if (!Obj) Obj = NewObject<UObject>(Outer, Class, FName(*Slot.Name), RF_Transactional | (Slot.Json.GetString(TEXT("Flags")).Contains(TEXT("RF_Public")) ? RF_Public : RF_NoFlags));
		}
		Slot.Object = Obj;
		Slot.Class = Obj->GetClass();
		Slot.bSkip = false;
		Slot.bCreated = true;
		for (int32 Child : ChildrenOf(Ctx.Package, Index))
		{
			// A widget placed in a tree carries copies of its class's animations. UE5 makes those
			// when the widget initializes; saved copies come back with null tracks and crash loading.
			if (Obj->IsA<UUserWidget>())
			{
				UClass* ChildClass = Ctx.Session.ResolveClass(Ctx.Package.Slots[Child].Json.GetString(TEXT("Class")), &Ctx.Package, Ctx.Package.Slots[Child].Json);
				if (ChildClass && ChildClass->IsChildOf(UWidgetAnimation::StaticClass()))
				{
					SkipSubtree(Ctx, Child);
					continue;
				}
			}
			MapSubtree(Ctx, Child, Obj);
		}
	}

	/**
	 * A parent property of a widget's name is filled with the widget when it is made, BindWidget
	 * or not. Cooking strips the BindWidget mark, and without it the compiler would declare the
	 * variable a second time ("Tried to create a property ... but another object already exists").
	 */
	void UnbindParentWidgetVariables(UWidgetBlueprint* WBP)
	{
		if (!WBP || !WBP->WidgetTree || !WBP->ParentClass) return;
		WBP->WidgetTree->ForEachWidget([WBP](UWidget* Widget)
		{
			if (Widget->bIsVariable && WBP->ParentClass->FindPropertyByName(Widget->GetFName())) Widget->bIsVariable = false;
		});
	}

	/**
	 * UE5 list views require their entry widget class to implement the list entry interface; UE4's
	 * CommonUI lists did not. The entry Blueprint gets the object entry interface (it adds nothing
	 * the entry must implement) and is saved with this import.
	 */
	void ImplementListEntries(FBuildContext& Ctx, UWidgetBlueprint* WBP)
	{
		if (!WBP || !WBP->WidgetTree) return;
		WBP->WidgetTree->ForEachWidget([&Ctx](UWidget* Widget)
		{
			UListViewBase* List = Cast<UListViewBase>(Widget);
			if (!List) return;
			// A game list view that kept UE4's own entry class property (ListItemClass) leaves the
			// engine's empty, which UE5 lists require.
			if (!List->GetEntryWidgetClass())
			{
				const FClassProperty* Own = FindFProperty<FClassProperty>(List->GetClass(), TEXT("ListItemClass"));
				FClassProperty* Engine = FindFProperty<FClassProperty>(UListViewBase::StaticClass(), TEXT("EntryWidgetClass"));
				UClass* Item = Own ? Cast<UClass>(Own->GetPropertyValue_InContainer(List)) : nullptr;
				if (Engine && Item && Item->IsChildOf(UUserWidget::StaticClass())) Engine->SetPropertyValue_InContainer(List, Item);
			}
			UClass* Entry = List->GetEntryWidgetClass().Get();
			if (!Entry || Entry->ImplementsInterface(UUserListEntry::StaticClass())) return;
			UBlueprint* EntryBP = Cast<UBlueprint>(Entry->ClassGeneratedBy);
			if (!EntryBP || !FBlueprintEditorUtils::ImplementNewInterface(EntryBP, UUserObjectListEntry::StaticClass()->GetClassPathName())) return;
			FKismetEditorUtilities::CompileBlueprint(EntryBP, EBlueprintCompileOptions::SkipGarbageCollection);
			EntryBP->MarkPackageDirty();
			Ctx.Session.TouchedPackages.AddUnique(EntryBP->GetOutermost());
			Ctx.Warn(FString::Printf(TEXT("%s is the entry widget of list %s, and now implements the list entry interface UE5 lists require"), *EntryBP->GetName(), *Widget->GetName()));
		});
	}

	/**
	 * Gameplay ability defaults UE4 accepted and the UE5 compiler refuses:
	 * - instanced per execution and replicated ("Instancing Policy ... is not supported for
	 *   Replication"): the ability object stops replicating; activation still goes through the
	 *   ability system's own RPCs.
	 * - replicated variables on an ability that does not replicate: in UE4 they never replicated
	 *   either, so they lose the flag.
	 * Read by reflection, so the ability classes stay optional. The cooked defaults' own policy
	 * values go in first: the compile checks them, before the rest of the defaults are applied.
	 */
	FString FixAbilityReplication(FBuildContext& Ctx, UBlueprint* BP, UObject* CDO, bool bFromCooked)
	{
		if (!BP || !CDO) return FString();
		FByteProperty* Inst = FindFProperty<FByteProperty>(CDO->GetClass(), TEXT("InstancingPolicy"));
		FByteProperty* Rep = FindFProperty<FByteProperty>(CDO->GetClass(), TEXT("ReplicationPolicy"));
		if (!Inst || !Rep || !Inst->Enum || !Rep->Enum) return FString();
		uint8* InstValue = Inst->ContainerPtrToValuePtr<uint8>(CDO);
		uint8* RepValue = Rep->ContainerPtrToValuePtr<uint8>(CDO);
		if (bFromCooked)
		{
			for (const FExportSlot& S : Ctx.Package.Slots)
			{
				if (!S.bIsDefaultObject) continue;
				const FRJ Props = S.Json.Get(TEXT("Properties"));
				if (!Props) continue;
				for (TPair<FByteProperty*, uint8*> P : { TPair<FByteProperty*, uint8*>(Inst, InstValue), TPair<FByteProperty*, uint8*>(Rep, RepValue) })
				{
					const FString Text = Props.GetString(*P.Key->GetName());
					const int64 V = Text.IsEmpty() ? INDEX_NONE : P.Key->Enum->GetValueByNameString(Text);
					if (V != INDEX_NONE) *P.Value = (uint8)V;
				}
			}
		}
		TArray<FString> Notes;
		const int64 Off = Rep->Enum->GetValueByNameString(TEXT("ReplicateNo"));
		if (Off == INDEX_NONE) return FString();
		if (*RepValue != Off && Inst->Enum->GetNameStringByValue(*InstValue) == TEXT("InstancedPerExecution"))
		{
			*RepValue = (uint8)Off;
			Notes.Add(TEXT("an ability instanced per execution cannot replicate in UE5; its Replication Policy is now Do Not Replicate"));
		}
		if (*RepValue == Off)
		{
			TArray<FString> Vars;
			for (FBPVariableDescription& V : BP->NewVariables)
			{
				if (!(V.PropertyFlags & CPF_Net)) continue;
				V.PropertyFlags &= ~(CPF_Net | CPF_RepNotify);
				V.RepNotifyFunc = NAME_None;
				V.ReplicationCondition = COND_None;
				Vars.Add(V.VarName.ToString());
			}
			if (Vars.Num() > 0) Notes.Add(FString::Printf(TEXT("variable(s) %s no longer replicate: the ability does not replicate, so they did not in UE4 either"), *FString::Join(Vars, TEXT(", "))));
		}
		// Multicast events: an ability has no simulated proxies to reach, which UE5 refuses to compile.
		TArray<FString> Events;
		TArray<UK2Node_CustomEvent*> Custom;
		FBlueprintEditorUtils::GetAllNodesOfClass(BP, Custom);
		for (UK2Node_CustomEvent* E : Custom)
		{
			if (!(E->FunctionFlags & FUNC_NetMulticast)) continue;
			E->FunctionFlags &= ~(FUNC_Net | FUNC_NetMulticast | FUNC_NetReliable);
			Events.Add(E->CustomFunctionName.ToString());
		}
		if (Events.Num() > 0) Notes.Add(FString::Printf(TEXT("multicast event(s) %s now run where they are called: abilities do not reach simulated proxies"), *FString::Join(Events, TEXT(", "))));
		return FString::Join(Notes, TEXT("; "));
	}

	/**
	 * A reimport reuses the blueprint already in the project. The logic graphs are rebuilt from
	 * the compiled code, so what an earlier import placed goes: event graph nodes, and function
	 * bodies (entry and result nodes stay, keeping the signature). A function graph standing
	 * where the compiled code has an event goes entirely, or the two would clash. Graphs with
	 * their own schema (anim graphs) are rebuilt by their own builders.
	 */
	void ClearRebuiltGraphs(UBlueprint* BP, const TSet<FName>& Events)
	{
		auto IsLogic = [](UEdGraph* Graph) { return Graph && Graph->GetSchema() && Graph->GetSchema()->GetClass() == UEdGraphSchema_K2::StaticClass(); };
		auto ClearNodes = [BP](UEdGraph* Graph, bool bKeepTerminators)
		{
			for (UEdGraphNode* N : TArray<UEdGraphNode*>(ObjectPtrDecay(Graph->Nodes)))
			{
				// Removing a node can take others with it.
				if (!N || !Graph->Nodes.Contains(N)) continue;
				if (bKeepTerminators && Cast<UK2Node_FunctionTerminator>(N)) { N->BreakAllNodeLinks(); continue; }
				FBlueprintEditorUtils::RemoveNode(BP, N, true);
			}
		};
		for (UEdGraph* Graph : BP->UbergraphPages) if (IsLogic(Graph)) ClearNodes(Graph, false);
		for (UEdGraph* Graph : TArray<UEdGraph*>(ObjectPtrDecay(BP->FunctionGraphs)))
		{
			if (!IsLogic(Graph)) continue;
			// Overrides the editor will not place as events stay graphs whatever the cooked flags say.
			const UFunction* Parent = BP->ParentClass ? BP->ParentClass->FindFunctionByName(Graph->GetFName()) : nullptr;
			// An earlier import's graph under a name that clashes with a parent function goes too.
			const bool bClashes = RefractionGraphs::GraphName(BP, Graph->GetName()) != Graph->GetName();
			const bool bStaysGraph = Parent && !UEdGraphSchema_K2::FunctionCanBePlacedAsEvent(Parent);
			if (!bClashes && (bStaysGraph || !Events.Contains(Graph->GetFName()))) { ClearNodes(Graph, true); continue; }
			FBlueprintEditorUtils::RemoveGraph(BP, Graph, EGraphRemoveFlags::None);
			// Out of the way, so the graph made again can take its name.
			if (Graph->GetOuter() == BP) Graph->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional | REN_DoNotDirty);
		}
	}

	/**
	 * The timelines among a class's properties, as "<Timeline>_" member prefixes. A timeline node
	 * makes members "<Timeline>_<Track>_<GUID>" and "<Timeline>__Direction_<GUID>"; timelines are
	 * not rebuilt, so those are not variables. The direction member names each timeline, whether
	 * or not its component is a member of this class.
	 */
	TArray<FString> TimelineNames(FBuildContext& Ctx, const TArray<FRJ>& Properties)
	{
		TArray<FString> Prefixes;
		for (const FRJ& P : Properties)
		{
			const FString Name = P.GetString(TEXT("Name"));
			const int32 At = Name.Find(TEXT("__Direction_"), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
			if (At > 0 && Name.Len() - At == 12 + 32) Prefixes.AddUnique(Name.Left(At + 1));
		}
		return Prefixes;
	}

	bool IsTimelineMember(const TArray<FString>& Timelines, const FString& Name)
	{
		if (Name.Len() < 34 || Name[Name.Len() - 33] != '_') return false;
		for (int32 I = Name.Len() - 32; I < Name.Len(); ++I) if (!FChar::IsHexDigit(Name[I])) return false;
		for (const FString& T : Timelines) if (Name.StartsWith(T)) return true;
		return false;
	}

	/** Function libraries derive from a class the editor will not offer as a blueprint parent. */
	bool CanParentBlueprint(UClass* Parent)
	{
		return Parent && (FKismetEditorUtilities::CanCreateBlueprintOfClass(Parent) || Parent->IsChildOf(UBlueprintFunctionLibrary::StaticClass()));
	}

	/** Removes null elements from an object's object arrays, and from object arrays one struct-array deep. */
	/** An object the save writes into Package: not another package's, not transient, nor inside something transient. */
	bool IsSavedWith(const UObject* O, const UPackage* Package)
	{
		if (!IsValid(O) || O->GetOutermost() != Package) return false;
		for (const UObject* Outer = O; Outer && Outer != Package; Outer = Outer->GetOuter())
		{
			if (Outer->HasAnyFlags(RF_Transient) || !IsValid(Outer)) return false;
		}
		return true;
	}

	/**
	 * Tracks and sections of a sequence are its own subobjects. An entry that is empty, or that
	 * points at an object the save leaves out (a nested widget's copy of an animation can point
	 * into the cooked archetype), loads back as null, and the engine's movie scene loading
	 * crashes on a null track before it gets to clearing them.
	 */
	int32 RemoveNullObjects(UObject* Object)
	{
		int32 Removed = 0;
		const UPackage* Package = Object->GetOutermost();
		auto Prune = [&Removed, Package](FArrayProperty* Array, void* Container)
		{
			if (!CastField<FObjectPropertyBase>(Array->Inner)) return;
			FScriptArrayHelper Helper(Array, Array->ContainerPtrToValuePtr<void>(Container));
			FObjectPropertyBase* Inner = CastFieldChecked<FObjectPropertyBase>(Array->Inner);
			for (int32 I = Helper.Num() - 1; I >= 0; --I)
			{
				if (!IsSavedWith(Inner->GetObjectPropertyValue(Helper.GetRawPtr(I)), Package)) { Helper.RemoveValues(I); ++Removed; }
			}
		};
		for (TFieldIterator<FArrayProperty> It(Object->GetClass()); It; ++It)
		{
			Prune(*It, Object);
			if (FStructProperty* Struct = CastField<FStructProperty>(It->Inner))
			{
				FScriptArrayHelper Helper(*It, It->ContainerPtrToValuePtr<void>(Object));
				for (int32 I = 0; I < Helper.Num(); ++I)
				{
					for (TFieldIterator<FArrayProperty> Field(Struct->Struct); Field; ++Field) Prune(*Field, Helper.GetRawPtr(I));
				}
			}
		}
		return Removed;
	}

	/**
	 * Widget animations whose cooked tracks or sections have no UE5 class import with empty
	 * slots, and the Blueprint compiler crashes duplicating such a movie scene.
	 */
	int32 RemoveNullSequenceEntries(UBlueprint* BP)
	{
		TArray<UObject*> Inner;
		GetObjectsWithOuter(BP, Inner, true);
		int32 Removed = 0;
		for (UObject* O : Inner)
		{
			if (O->IsA<UMovieScene>() || O->IsA<UMovieSceneTrack>()) Removed += RemoveNullObjects(O);
		}
		return Removed;
	}

	class FBlueprintBuilder : public FRefractionBuilder
	{
	public:
		/** Contents are rebuilt by Build before the session applies their properties. */
		virtual bool ApplyPropertiesFirst() const override { return false; }
		virtual bool AcceptSubobject(FBuildContext& Ctx, int32 ChildIndex) override { return false; }
		virtual bool HandlesPostEdit() const override { return true; }
		virtual bool SkipProperty(const FString& Name) const override { return true; }

		virtual UObject* Create(FBuildContext& Ctx, UObject* Outer, UClass* Class, FName Name, EObjectFlags Flags) override
		{
			// Level blueprints belong to their map and are not rebuilt.
			if (Ctx.Package.bIsMap || Outer != Ctx.Package.Package) return nullptr;

			// UE5 writes "Super", UE4 "SuperStruct".
			FRJ SuperRef = Ctx.Json().Get(TEXT("Super"));
			if (!SuperRef) SuperRef = Ctx.Json().Get(TEXT("SuperStruct"));
			UClass* Parent = Cast<UClass>(Ctx.Session.ResolveReference(SuperRef, &Ctx.Package));
			if (!Parent && SuperRef.IsObject() && SuperRef.GetString(TEXT("ObjectPath")).StartsWith(TEXT("/Script/")))
			{
				// Native game parent: the game's mappings give its chain to the nearest engine class.
				Parent = Ctx.Session.ResolveClass(SuperRef.GetString(TEXT("ObjectName")), &Ctx.Package, FRJ());
				if (!CanParentBlueprint(Parent)) Parent = nullptr;
			}
			if (!Parent)
			{
				// Native parent the project lacks: infer it from the class defaults' properties.
				const FString DefaultName = TEXT("Default__") + Ctx.Slot().SourceName;
				for (int32 I = 0; I < Ctx.Package.Slots.Num() && !Parent; ++I)
				{
					if (Ctx.Package.Slots[I].SourceName == DefaultName) Parent = Ctx.Session.InferNativeClass(Ctx.Package, I, true);
				}
				if (Parent) Ctx.Warn(FString::Printf(TEXT("native parent class is not in this project; using %s (inferred from its defaults)"), *Parent->GetName()));
			}
			if (!CanParentBlueprint(Parent))
			{
				Ctx.Warn(TEXT("blueprint parent class is missing or not blueprintable"));
				return nullptr;
			}

			const FString AssetName = FPackageName::GetShortName(Ctx.Package.TargetPath);
			TSubclassOf<UBlueprint> BlueprintClass = UBlueprint::StaticClass();
			TSubclassOf<UBlueprintGeneratedClass> GeneratedClass = UBlueprintGeneratedClass::StaticClass();
			if (Class->IsChildOf(UWidgetBlueprintGeneratedClass::StaticClass()))
			{
				BlueprintClass = UWidgetBlueprint::StaticClass();
				GeneratedClass = UWidgetBlueprintGeneratedClass::StaticClass();
			}
			else if (Class->IsChildOf(UAnimBlueprintGeneratedClass::StaticClass()))
			{
				BlueprintClass = UAnimBlueprint::StaticClass();
				GeneratedClass = UAnimBlueprintGeneratedClass::StaticClass();
			}
			EBlueprintType Type = BPTYPE_Normal;
			const FString Tag = Ctx.Json().Get(TEXT("EditorTags")).GetString(TEXT("BlueprintType"));
			if (Tag == TEXT("BPTYPE_FunctionLibrary")) Type = BPTYPE_FunctionLibrary;
			else if (Tag == TEXT("BPTYPE_MacroLibrary")) Type = BPTYPE_MacroLibrary;
			else if (Tag == TEXT("BPTYPE_Interface")) Type = BPTYPE_Interface;
			else if (Parent->IsChildOf(UBlueprintFunctionLibrary::StaticClass())) Type = BPTYPE_FunctionLibrary;

			UBlueprint* BP = FindObject<UBlueprint>(Ctx.Package.Package, *AssetName);
			if (BP && BP->GetClass() != BlueprintClass) BP = nullptr;
			if (!BP) BP = FKismetEditorUtilities::CreateBlueprint(Parent, Ctx.Package.Package, FName(*AssetName), Type, BlueprintClass, GeneratedClass, TEXT("Refraction"));
			else
			{
				if (BP->ParentClass != Parent) BP->ParentClass = Parent;
			}
			if (!BP) return nullptr;
			// References to the cooked class resolve to the generated class.
			return BP->GeneratedClass;
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			UClass* Class = Cast<UClass>(Ctx.Object());
			UBlueprint* BP = Class ? Cast<UBlueprint>(Class->ClassGeneratedBy) : nullptr;
			if (!BP) return false;
			{
				TSet<FName> Events;
				for (int32 Child : ChildrenOf(Ctx.Package, Ctx.Index))
				{
					const FExportSlot& S = Ctx.Package.Slots[Child];
					if (S.Type != TEXT("Function") || S.Name == TEXT("UserConstructionScript")) continue;
					if (S.Json.GetString(TEXT("FunctionFlags")).Contains(TEXT("FUNC_Event")) || RefractionGraphs::IsEventStub(S.Json)) Events.Add(FName(*RefractionGraphs::GraphName(BP, S.Name)));
				}
				ClearRebuiltGraphs(BP, Events);
				// Variables an earlier import added that this one does not: anim compiler members and
				// rebuilt graph state that older imports kept, or names the class no longer has.
				// The graphs that used them were just cleared; this import adds back what it needs.
				TSet<FString> Cooked;
				const TArray<FRJ> Properties = PropertyList(Ctx, Ctx.Json());
				const TArray<FString> Timelines = TimelineNames(Ctx, Properties);
				for (const FRJ& P : Properties)
				{
					const FString Name = P.GetString(TEXT("Name"));
					if (!(Cast<UAnimBlueprint>(BP) && RefractionAnim::IsCompiledMember(Name, P)) && !IsTimelineMember(Timelines, Name)) Cooked.Add(Name);
				}
				BP->NewVariables.RemoveAll([&Cooked](const FBPVariableDescription& V)
				{
					return !Cooked.Contains(V.VarName.ToString()) || V.Category.ToString() == TEXT("Rebuilt state");
				});
			}
			const FRJ J = Ctx.Json();
			const FRJ Settings = Ctx.Settings().Section(TEXT("blueprints"));
			const bool bWidgets = Settings.GetBool(TEXT("import_widget_trees"), true);

			if (UAnimBlueprint* Anim = Cast<UAnimBlueprint>(BP))
			{
				Anim->TargetSkeleton = Cast<USkeleton>(Ctx.Session.ResolveReference(J.Get(TEXT("Properties")).Get(TEXT("TargetSkeleton")), &Ctx.Package));
			}

			// Interfaces.
			const FRJ Interfaces = J.Get(TEXT("Interfaces"));
			for (int32 I = 0; I < Interfaces.Num(); ++I)
			{
				if (UClass* Interface = Cast<UClass>(Ctx.Session.ResolveReference(Interfaces[I].Get(TEXT("Class")), &Ctx.Package)))
				{
					// A reference that resolves to something other than an interface (a stand-in for a
					// missing class) would assert in the Blueprint compiler.
					if (!Interface->HasAnyClassFlags(CLASS_Interface))
					{
						Ctx.Warn(FString::Printf(TEXT("%s is not an interface here; it is not implemented"), *Interface->GetName()));
						continue;
					}
					if (!BP->ParentClass->ImplementsInterface(Interface)) FBlueprintEditorUtils::ImplementNewInterface(BP, Interface->GetClassPathName());
				}
			}

			TSet<FString> Reserved = { TEXT("UberGraphFrame") };
			const TArray<int32> Children = ChildrenOf(Ctx.Package, Ctx.Index);

			// Components from the construction script and inherited overrides.
			for (int32 Child : Children)
			{
				const FExportSlot& S = Ctx.Package.Slots[Child];
				if (S.Type == TEXT("SimpleConstructionScript")) BuildConstructionScript(Ctx, BP, S.Json, Reserved);
				else if (S.Type == TEXT("InheritableComponentHandler")) BuildInheritedOverrides(Ctx, BP, S.Json);
			}

			// Widget tree and animations.
			if (UWidgetBlueprint* WBP = Cast<UWidgetBlueprint>(BP))
			{
				for (int32 Child : Children)
				{
					const FExportSlot& S = Ctx.Package.Slots[Child];
					if (S.Type == TEXT("WidgetTree") && bWidgets)
					{
						MapSubtree(Ctx, Child, WBP, WBP->WidgetTree);
						// bIsVariable is editor-only; a cooked class still has a property for every
						// widget that was a variable.
						TSet<FString> ClassProperties;
						for (const FRJ& P : PropertyList(Ctx, Ctx.Json())) ClassProperties.Add(P.GetString(TEXT("Name")));
						for (int32 W = 0; W < Ctx.Package.Slots.Num(); ++W)
						{
							if (UWidget* Widget = Cast<UWidget>(Ctx.Package.Slots[W].Object); Widget && Widget->IsIn(WBP->WidgetTree))
							{
								Reserved.Add(Widget->GetName());
								if (Ctx.Package.Slots[W].Json.Get(TEXT("Properties")).GetBool(TEXT("bIsVariable")) || ClassProperties.Contains(Widget->GetName())) Widget->bIsVariable = true;
							}
						}
						// The widget compiler throws away every widget it cannot reach from the root,
						// and the variables below already compile: the tree's own references (root,
						// panel slots, contents) go in now rather than with the other properties.
						for (int32 W = 0; W < Ctx.Package.Slots.Num(); ++W)
						{
							FExportSlot& TreeSlot = Ctx.Package.Slots[W];
							if (!TreeSlot.Object || (TreeSlot.Object != WBP->WidgetTree && !TreeSlot.Object->IsIn(WBP->WidgetTree))) continue;
							if (FRJ Props = TreeSlot.Json.Get(TEXT("Properties"))) Ctx.Session.ApplyProperties(TreeSlot.Object, Props, &Ctx.Package, TreeSlot.Builder);
						}
						UnbindParentWidgetVariables(WBP);
					}
					else if (S.Type == TEXT("WidgetAnimation"))
					{
						MapSubtree(Ctx, Child, WBP);
						if (UWidgetAnimation* A = Cast<UWidgetAnimation>(Ctx.Package.Slots[Child].Object))
						{
							WBP->Animations.AddUnique(A);
							Reserved.Add(A->GetName());
						}
					}
				}
			}

			// Event dispatchers, then member variables.
			const TArray<FRJ> ClassProperties = PropertyList(Ctx, J);
			const TArray<FString> Timelines = TimelineNames(Ctx, ClassProperties);
			for (const FRJ& P : ClassProperties)
			{
				const FString Name = P.GetString(TEXT("Name"));
				if (Reserved.Contains(Name) || FindFProperty<FProperty>(BP->ParentClass, *Name) || IsTimelineMember(Timelines, Name)) continue;
				// Anim graph nodes and their folded data are members the anim compiler adds.
				if (Cast<UAnimBlueprint>(BP) && RefractionAnim::IsCompiledMember(Name, P)) continue;
				if (P.GetString(TEXT("Type")) == TEXT("MulticastDelegateProperty") || P.GetString(TEXT("Type")) == TEXT("MulticastInlineDelegateProperty"))
				{
					AddDispatcher(Ctx, BP, P);
					continue;
				}
				AddVariable(Ctx, BP, P);
			}

			// Functions and events (signatures; graph logic stays compiled).
			if (Settings.GetBool(TEXT("import_functions"), true))
			{
				for (int32 Child : Children)
				{
					const FExportSlot& S = Ctx.Package.Slots[Child];
					if (S.Type != TEXT("Function")) continue;
					if (Cast<UAnimBlueprint>(BP) && RefractionAnim::IsCompiledFunction(Ctx, S.Json.GetString(TEXT("Name")))) continue;
					AddFunction(Ctx, BP, S.Json);
				}
			}

			FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
			return true;
		}

		virtual void Finish(FBuildContext& Ctx) override
		{
			UClass* Class = Cast<UClass>(Ctx.Object());
			UBlueprint* BP = Class ? Cast<UBlueprint>(Class->ClassGeneratedBy) : nullptr;
			if (!BP) return;
			if (const int32 Removed = RemoveNullSequenceEntries(BP))
			{
				Ctx.Warn(FString::Printf(TEXT("%d animation track(s) or section(s) of classes UE5 does not have were left out"), Removed));
			}
			UnbindParentWidgetVariables(Cast<UWidgetBlueprint>(BP));
			ImplementListEntries(Ctx, Cast<UWidgetBlueprint>(BP));
			// An earlier import's defaults are checked by this compile too.
			if (BP->GeneratedClass)
			{
				const FString Note = FixAbilityReplication(Ctx, BP, BP->GeneratedClass->GetDefaultObject(false), true);
				if (!Note.IsEmpty()) Ctx.Warn(Note);
			}
			FKismetEditorUtilities::CompileBlueprint(BP, EBlueprintCompileOptions::SkipGarbageCollection);

			// Anim graph: nodes bind to the variables the first compile created.
			const FRJ Settings = Ctx.Settings().Section(TEXT("blueprints"));
			TMap<FString, UAnimGraphNode_Base*> AnimNodes;
			if (UAnimBlueprint* Anim = Cast<UAnimBlueprint>(BP); Anim && Settings.GetBool(TEXT("import_anim_graphs"), true))
			{
				AnimNodes = RefractionAnim::Rebuild(Ctx, Anim);
				FKismetEditorUtilities::CompileBlueprint(BP, EBlueprintCompileOptions::SkipGarbageCollection);
			}

			// Logic: the compiled script turned back into graph nodes, now that the class has
			// its own functions and components to call.
			if (Settings.GetBool(TEXT("import_logic"), true) && Settings.GetBool(TEXT("import_functions"), true))
			{
				TArray<UEdGraphNode*> Created = RefractionGraphs::Rebuild(Ctx, BP, AnimNodes);
				if (Created.Num() > 0) RefractionGraphs::CompileAndPrune(Ctx, BP, Created);
				else if (AnimNodes.Num() > 0 && BP->Status == BS_Error) Ctx.Warn(TEXT("anim graph: the rebuilt blueprint does not compile; open it to see which nodes"));
			}
			else if (AnimNodes.Num() > 0 && BP->Status == BS_Error) Ctx.Warn(TEXT("anim graph: the rebuilt blueprint does not compile; open it to see which nodes"));

			// Class defaults: default subobjects first, then the defaults object itself.
			UObject* CDO = BP->GeneratedClass ? BP->GeneratedClass->GetDefaultObject() : nullptr;
			if (CDO && Ctx.Settings().Section(TEXT("blueprints")).GetBool(TEXT("import_defaults"), true))
			{
				for (int32 I = 0; I < Ctx.Package.Slots.Num(); ++I)
				{
					FExportSlot& S = Ctx.Package.Slots[I];
					if (!S.bIsDefaultObject) continue;
					for (int32 Sub : ChildrenOf(Ctx.Package, I))
					{
						if (UObject* Existing = StaticFindObjectFast(nullptr, CDO, FName(*Ctx.Package.Slots[Sub].Name)))
						{
							Ctx.Package.Slots[Sub].Object = Existing;
						}
					}
					S.Object = CDO;
					for (int32 Sub : ChildrenOf(Ctx.Package, I)) ApplyObject(Ctx, Ctx.Package.Slots[Sub].Object, Ctx.Package.Slots[Sub].Json);
					if (FRJ Props = S.Json.Get(TEXT("Properties")))
					{
						// The event graph frame is created by compilation, not stored data.
						struct FDefaultsFilter : FRefractionBuilder
						{
							virtual bool SkipProperty(const FString& Name) const override { return Name == TEXT("UberGraphFrame") || RefractionAnim::IsCompiledMember(Name); }
						} Filter;
						RefractionApplyStruct(Ctx.Session, &Ctx.Package, CDO->GetClass(), CDO, Props, CDO, &Filter, true);
					}
				}
				FixAbilityReplication(Ctx, BP, CDO, false); // the defaults just applied bring UE4's policies back
				CDO->MarkPackageDirty();
			}
			// The registry reads the class's defaults object; a class whose compile left none
			// (a failed widget compile) is registered when the package is saved instead.
			if (BP->GeneratedClass && BP->GeneratedClass->GetDefaultObject(false)) FAssetRegistryModule::AssetCreated(BP);
			else Ctx.Warn(TEXT("the Blueprint did not compile to a usable class; open it to see the errors"));
			BP->MarkPackageDirty();
		}

	private:
		void AddVariable(FBuildContext& Ctx, UBlueprint* BP, const FRJ& P)
		{
			FEdGraphPinType Pin;
			const FString Name = P.GetString(TEXT("Name"));
			if (!PinTypeFromJson(Ctx, P, Pin))
			{
				Ctx.Warn(FString::Printf(TEXT("variable %s has unsupported type %s"), *Name, *P.GetString(TEXT("Type"))));
				return;
			}
			if (FBlueprintEditorUtils::FindNewVariableIndex(BP, FName(*Name)) == INDEX_NONE && !FBlueprintEditorUtils::AddMemberVariable(BP, FName(*Name), Pin)) return;
			const int32 Index = FBlueprintEditorUtils::FindNewVariableIndex(BP, FName(*Name));
			if (Index == INDEX_NONE) return;
			FBPVariableDescription& Var = BP->NewVariables[Index];
			// Other Blueprints' nodes find the variable by this GUID: keep it the same on every import,
			// so re-importing this Blueprint does not orphan the pins that already use it.
			Var.VarGuid = FGuid::NewDeterministicGuid(BP->GetPathName() + TEXT(":") + Name);
			Var.VarType = Pin;
			Var.PropertyFlags = (Var.PropertyFlags & ~(CPF_Edit | CPF_DisableEditOnInstance | CPF_BlueprintReadOnly))
				| ParseFlags(P.GetString(TEXT("PropertyFlags")), GPropertyFlags, UE_ARRAY_COUNT(GPropertyFlags));
			const FString RepNotify = P.GetString(TEXT("RepNotifyFunc"));
			if (!RepNotify.IsEmpty() && RepNotify != TEXT("None")) Var.RepNotifyFunc = FName(*RepNotify);
			const FString Condition = P.GetString(TEXT("BlueprintReplicationCondition"));
			if (!Condition.IsEmpty())
			{
				const int64 Value = StaticEnum<ELifetimeCondition>()->GetValueByNameString(Condition.Contains(TEXT("::")) ? Condition.Mid(Condition.Find(TEXT("::")) + 2) : Condition);
				if (Value != INDEX_NONE) Var.ReplicationCondition = (ELifetimeCondition)Value;
			}
		}

		void AddDispatcher(FBuildContext& Ctx, UBlueprint* BP, const FRJ& P)
		{
			const FName Name(*P.GetString(TEXT("Name")));
			FEdGraphPinType Pin;
			Pin.PinCategory = UEdGraphSchema_K2::PC_MCDelegate;
			if (FBlueprintEditorUtils::FindNewVariableIndex(BP, Name) != INDEX_NONE) return;
			if (!FBlueprintEditorUtils::AddMemberVariable(BP, Name, Pin)) return;
			BP->NewVariables.Last().VarGuid = FGuid::NewDeterministicGuid(BP->GetPathName() + TEXT(":") + Name.ToString());
			UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(BP, Name, UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			const UEdGraphSchema_K2* K2 = GetDefault<UEdGraphSchema_K2>();
			K2->CreateDefaultNodesForGraph(*Graph);
			K2->CreateFunctionGraphTerminators(*Graph, (UClass*)nullptr);
			K2->AddExtraFunctionFlags(Graph, FUNC_BlueprintCallable | FUNC_BlueprintEvent | FUNC_Public);
			K2->MarkFunctionEntryAsEditable(Graph, true);
			BP->DelegateSignatureGraphs.Add(Graph);

			// Parameters come from the "<Name>__DelegateSignature" function.
			const FRJ Signature = Deref(Ctx, P.Get(TEXT("SignatureFunction")));
			TArray<UK2Node_FunctionEntry*> Entries;
			Graph->GetNodesOfClass(Entries);
			if (Entries.Num() == 1 && Signature.IsObject())
			{
				for (const FRJ& Param : PropertyList(Ctx, Signature))
				{
					FEdGraphPinType ParamPin;
					if (IsParam(Param) && PinTypeFromJson(Ctx, Param, ParamPin)) Entries[0]->CreateUserDefinedPin(FName(*Param.GetString(TEXT("Name"))), ParamPin, EGPD_Output, false);
				}
			}
		}

		void AddFunction(FBuildContext& Ctx, UBlueprint* BP, const FRJ& F)
		{
			const FString Name = RefractionGraphs::GraphName(BP, F.GetString(TEXT("Name")));
			const FString FlagsText = F.GetString(TEXT("FunctionFlags"));
			if (Name.StartsWith(TEXT("ExecuteUbergraph")) || Name.EndsWith(TEXT("__DelegateSignature")) || FlagsText.Contains(TEXT("FUNC_UbergraphFunction"))) return;
			if (Name.StartsWith(TEXT("OnRep_")) == false && Name.StartsWith(TEXT("BndEvt__"))) return; // component bound events live with their components
			if (RefractionGraphs::IsTimelineCallback(Name)) return;
			// Custom events are cooked as plain blueprint events; their script gives them away.
			bool bEvent = FlagsText.Contains(TEXT("FUNC_Event")) || RefractionGraphs::IsEventStub(F);
			UFunction* Parent = BP->ParentClass ? BP->ParentClass->FindFunctionByName(FName(*Name)) : nullptr;
			// Some overridable events are functions in the editor: the construction script, and
			// events with outputs. The compiled code of those is a function body, not a stub.
			if (bEvent && Parent && !RefractionGraphs::IsEventStub(F) && (Parent->GetFName() == UEdGraphSchema_K2::FN_UserConstructionScript || !UEdGraphSchema_K2::FunctionCanBePlacedAsEvent(Parent))) bEvent = false;
			if (!Parent)
			{
				// Implemented interfaces: their functions already have graphs, their events get event nodes.
				for (const FBPInterfaceDescription& I : BP->ImplementedInterfaces)
				{
					if (UFunction* Found = I.Interface ? I.Interface->FindFunctionByName(FName(*Name)) : nullptr) { Parent = Found; break; }
				}
				if (Parent && Cast<UEdGraph>(StaticFindObjectFast(UEdGraph::StaticClass(), BP, FName(*Name)))) return;
			}

			if (bEvent)
			{
				UEdGraph* EventGraph = FBlueprintEditorUtils::FindEventGraph(BP);
				if (!EventGraph) return;
				if (Parent)
				{
					// Placed directly: the editor's AddDefaultEventNode also wires in a parent call, and
					// crashes when the parent's implementation cannot be resolved (a parent Blueprint
					// that is not in the project).
					UClass* Owner = Parent->GetOwnerClass();
					if (FBlueprintEditorUtils::FindOverrideForFunction(BP, Owner, FName(*Name))) return;
					UK2Node_Event* Node = NewObject<UK2Node_Event>(EventGraph);
					Node->EventReference.SetExternalMember(FName(*Name), Owner);
					Node->bOverrideFunction = true;
					Node->CreateNewGuid();
					Node->PostPlacedNewNode();
					Node->AllocateDefaultPins();
					Node->NodePosY = EventGraph->Nodes.Num() * 160;
					EventGraph->AddNode(Node, false, false);
					return;
				}
				// Built once per pass over the blueprint; the event may be there already.
				for (UEdGraphNode* Existing : EventGraph->Nodes)
					if (UK2Node_CustomEvent* E = Cast<UK2Node_CustomEvent>(Existing); E && E->CustomFunctionName == FName(*Name)) return;
				UK2Node_CustomEvent* Node = NewObject<UK2Node_CustomEvent>(EventGraph);
				Node->CustomFunctionName = FName(*Name);
				Node->CreateNewGuid();
				Node->PostPlacedNewNode();
				Node->AllocateDefaultPins();
				Node->NodePosY = EventGraph->Nodes.Num() * 160;
				EventGraph->AddNode(Node, false, false);
				Node->FunctionFlags |= (uint32)ParseFlags(FlagsText, GFunctionFlags, UE_ARRAY_COUNT(GFunctionFlags)) & (FUNC_Net | FUNC_NetReliable | FUNC_NetMulticast | FUNC_NetServer | FUNC_NetClient);
				for (const FRJ& Param : PropertyList(Ctx, F))
				{
					FEdGraphPinType Pin;
					if (!IsParam(Param) || !PinTypeFromJson(Ctx, Param, Pin)) continue;
					// Parameters of delegates passed by const reference (hit results and the like).
					const FString ParamFlags = Param.GetString(TEXT("PropertyFlags"));
					Pin.bIsReference = ParamFlags.Contains(TEXT("ReferenceParm"));
					Pin.bIsConst = ParamFlags.Contains(TEXT("ConstParm"));
					Node->CreateUserDefinedPin(FName(*Param.GetString(TEXT("Name"))), Pin, EGPD_Output, false);
				}
				return;
			}

			if (Cast<UEdGraph>(StaticFindObjectFast(UEdGraph::StaticClass(), BP, FName(*Name)))) return;
			UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(BP, FName(*Name), UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			if (Parent)
			{
				// Override of a parent function: the signature comes from the parent.
				FBlueprintEditorUtils::AddFunctionGraph<UClass>(BP, Graph, false, Parent->GetOwnerClass());
				return;
			}
			FBlueprintEditorUtils::AddFunctionGraph<UClass>(BP, Graph, true, nullptr);
			TArray<UK2Node_FunctionEntry*> Entries;
			Graph->GetNodesOfClass(Entries);
			if (Entries.Num() != 1) return;
			UK2Node_FunctionEntry* Entry = Entries[0];
			uint64 Flags = ParseFlags(FlagsText, GFunctionFlags, UE_ARRAY_COUNT(GFunctionFlags));
			// Older compilers let child Blueprints call (and call the parent version of) a private
			// function; current ones refuse. Protected keeps it hidden from other classes and lets the
			// children that were cooked calling it still compile.
			if (Flags & FUNC_Private) Flags = (Flags & ~FUNC_Private) | FUNC_Protected;
			Entry->SetExtraFlags((int32)(Flags & (FUNC_BlueprintPure | FUNC_Const | FUNC_Static | FUNC_Public | FUNC_Protected | FUNC_Private | FUNC_BlueprintCallable | FUNC_BlueprintEvent | FUNC_Exec)));
			UK2Node_FunctionResult* Result = nullptr;
			for (const FRJ& Param : PropertyList(Ctx, F))
			{
				FEdGraphPinType Pin;
				if (!IsParam(Param) || !PinTypeFromJson(Ctx, Param, Pin)) continue;
				const FName PinName(*Param.GetString(TEXT("Name")));
				if (IsOutput(Param))
				{
					if (!Result) Result = FBlueprintEditorUtils::FindOrCreateFunctionResultNode(Entry);
					if (Result) Result->CreateUserDefinedPin(PinName, Pin, EGPD_Input, false);
				}
				else
				{
					Pin.bIsReference = Param.GetString(TEXT("PropertyFlags")).Contains(TEXT("ReferenceParm"));
					Entry->CreateUserDefinedPin(PinName, Pin, EGPD_Output, false);
				}
			}
		}

		void BuildConstructionScript(FBuildContext& Ctx, UBlueprint* BP, const FRJ& ScsJson, TSet<FString>& Reserved)
		{
			if (!Ctx.Settings().Section(TEXT("blueprints")).GetBool(TEXT("import_components"), true)) return;
			USimpleConstructionScript* SCS = BP->SimpleConstructionScript;
			if (!SCS) return;
			const FRJ Props = ScsJson.Get(TEXT("Properties"));
			const FRJ Roots = Props.Get(TEXT("RootNodes"));
			for (int32 I = 0; I < Roots.Num(); ++I) AddNode(Ctx, BP, SCS, nullptr, ExportIndexOf(Roots[I]), Reserved);
		}

		void AddNode(FBuildContext& Ctx, UBlueprint* BP, USimpleConstructionScript* SCS, USCS_Node* Parent, int32 Index, TSet<FString>& Reserved)
		{
			if (!Ctx.Package.Slots.IsValidIndex(Index)) return;
			const FRJ Props = Ctx.Package.Slots[Index].Json.Get(TEXT("Properties"));
			UClass* ComponentClass = Cast<UClass>(Ctx.Session.ResolveReference(Props.Get(TEXT("ComponentClass")), &Ctx.Package));
			if (!ComponentClass) return;
			const FName VarName(*Props.GetString(TEXT("InternalVariableName")));
			USCS_Node* Node = SCS->FindSCSNode(VarName);
			if (!Node)
			{
				Node = SCS->CreateNode(ComponentClass, VarName);
				if (Parent) Parent->AddChildNode(Node);
				else SCS->AddNode(Node);
			}
			Reserved.Add(VarName.ToString());
			const FString ParentName = Props.GetString(TEXT("ParentComponentOrVariableName"));
			if (!Parent && !ParentName.IsEmpty() && ParentName != TEXT("None"))
			{
				Node->ParentComponentOrVariableName = FName(*ParentName);
				Node->ParentComponentOwnerClassName = FName(*Props.GetString(TEXT("ParentComponentOwnerClassName")));
				Node->bIsParentComponentNative = Props.GetBool(TEXT("bIsParentComponentNative"));
			}
			Node->AttachToName = FName(*Props.GetString(TEXT("AttachToName"), TEXT("None")));
			FGuid::Parse(Props.GetString(TEXT("VariableGuid")).Replace(TEXT("-"), TEXT("")), Node->VariableGuid);

			// The cooked template's properties land on the node's template.
			const int32 Template = ExportIndexOf(Props.Get(TEXT("ComponentTemplate")));
			if (Ctx.Package.Slots.IsValidIndex(Template) && Node->ComponentTemplate) MapSubtree(Ctx, Template, Node->ComponentTemplate->GetOuter(), Node->ComponentTemplate);

			const FRJ Children = Props.Get(TEXT("ChildNodes"));
			for (int32 I = 0; I < Children.Num(); ++I) AddNode(Ctx, BP, SCS, Node, ExportIndexOf(Children[I]), Reserved);
		}

		void BuildInheritedOverrides(FBuildContext& Ctx, UBlueprint* BP, const FRJ& IchJson)
		{
			const FRJ Records = IchJson.Get(TEXT("Properties")).Get(TEXT("Records"));
			if (Records.Num() == 0) return;
			UInheritableComponentHandler* Handler = BP->GetInheritableComponentHandler(true);
			for (int32 I = 0; I < Records.Num(); ++I)
			{
				const FRJ Key = Records[I].Get(TEXT("ComponentKey"));
				UClass* Owner = Cast<UClass>(Ctx.Session.ResolveReference(Key.Get(TEXT("OwnerClass")), &Ctx.Package));
				UBlueprintGeneratedClass* OwnerBP = Cast<UBlueprintGeneratedClass>(Owner);
				USCS_Node* Node = OwnerBP && OwnerBP->SimpleConstructionScript ? OwnerBP->SimpleConstructionScript->FindSCSNode(FName(*Key.GetString(TEXT("SCSVariableName")))) : nullptr;
				if (!Node) continue;
				UActorComponent* Template = Handler->CreateOverridenComponentTemplate(FComponentKey(Node));
				const int32 Index = ExportIndexOf(Records[I].Get(TEXT("ComponentTemplate")));
				if (Template && Ctx.Package.Slots.IsValidIndex(Index)) MapSubtree(Ctx, Index, Template->GetOuter(), Template);
			}
		}
	};
}

REFRACTION_BUILDER("BlueprintGeneratedClass", FBlueprintBuilder);

