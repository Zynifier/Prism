// Animation Blueprint graphs rebuilt from the compiled class.
//
// The anim graph compiler leaves every node behind as a struct member of the class
// ("AnimGraphNode_*"), in a fixed order. A node's pose inputs are indices into that order,
// state machines are baked into "BakedStateMachines" (whose node indices count from the
// other end), and node inputs that never change were moved out of the node into the class's
// sparse data or, when they change at run time, into "__AnimBlueprintMutables". The
// "AnimNodeData" of each node says where each of its inputs went. Inputs fed straight from a
// variable are recorded as property access copies.
//
// From that this file creates the editor nodes again, with their settings, wires the poses,
// rebuilds each state machine with its states, conduits and transitions, and connects
// variable reads to the node inputs and transition rules they drive. Inputs computed by
// blueprint logic are compiled to functions; those are reported, not rebuilt.

#include "Builders/AnimGraphs.h"

#include "Builders/BuilderUtils.h"
#include "Animation/AnimBlueprint.h"
#include "Animation/AnimNodeBase.h"
#include "AnimGraphNode_Base.h"
#include "AnimGraphNode_BlendListByEnum.h"
#include "AnimGraphNode_BlendListByInt.h"
#include "AnimGraphNode_Root.h"
#include "AnimGraphNode_SaveCachedPose.h"
#include "AnimGraphNode_StateMachine.h"
#include "AnimGraphNode_StateResult.h"
#include "AnimGraphNode_TransitionResult.h"
#include "AnimGraphNode_UseCachedPose.h"
#include "AnimStateConduitNode.h"
#include "AnimStateEntryNode.h"
#include "AnimStateNode.h"
#include "AnimStateTransitionNode.h"
#include "AnimationGraph.h"
#include "AnimationGraphSchema.h"
#include "AnimationStateGraph.h"
#include "AnimationStateMachineGraph.h"
#include "AnimationTransitionGraph.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_VariableGet.h"
#include "Kismet2/BlueprintEditorUtils.h"

DEFINE_LOG_CATEGORY_STATIC(LogRefractionAnim, Log, All);

namespace
{
	using namespace RefractionUtil;

	constexpr int64 InvalidEntry = 0xffffffffll;
	constexpr int64 InstanceFlag = 0x80000000ll;

	/** "Class'AnimNode_Root'" or "Class'/Script/Engine.AnimNode_Root'" -> "AnimNode_Root". */
	FString TypeName(const FString& Reference)
	{
		FString Name = Reference;
		int32 Quote;
		if (Name.FindChar('\'', Quote)) Name = Name.Mid(Quote + 1);
		Name.RemoveFromEnd(TEXT("'"));
		int32 Dot;
		if (Name.FindLastChar('.', Dot)) Name = Name.Mid(Dot + 1);
		int32 Colon;
		if (Name.FindLastChar(':', Colon)) Name = Name.Mid(Colon + 1);
		return Name;
	}

	/** "AnimGraphNode_SequencePlayer_12" -> "AnimGraphNode_SequencePlayer". */
	FString WithoutNumber(const FString& Name)
	{
		int32 Under;
		if (Name.FindLastChar('_', Under) && Name.Mid(Under + 1).IsNumeric()) return Name.Left(Under);
		return Name;
	}

	bool IsPoseStruct(const UStruct* Struct)
	{
		return Struct && Struct->IsChildOf(FPoseLinkBase::StaticStruct());
	}

	struct FNodeEntry
	{
		FString Property;      // member name in the class
		FString TypeName;      // runtime node struct
		FRJ Value;             // node value on the class default object
		FRJ Data;              // AnimNodeData entry
		UAnimGraphNode_Base* Editor = nullptr;
		int32 Through = INDEX_NONE; // a node with no editor node: the input pose it is passed through to
	};

	struct FBinding
	{
		int32 Node = INDEX_NONE;
		FString Field;
		int32 ArrayIndex = INDEX_NONE;
		FString Source;
	};

	/** A compiled anim node member: named after its editor node, of a runtime node struct (engine or game). */
	bool IsNodeMember(const FString& Name, const FString& Type)
	{
		return Type.StartsWith(TEXT("AnimNode_")) || (Name.Contains(TEXT("AnimGraphNode_")) && Type.Contains(TEXT("AnimNode_")));
	}

	class FAnimGraphReader
	{
	public:
		FAnimGraphReader(FBuildContext& InCtx, UAnimBlueprint* InBP) : Ctx(InCtx), BP(InBP) {}

		TMap<FString, UAnimGraphNode_Base*> EditorNodes() const
		{
			TMap<FString, UAnimGraphNode_Base*> Out;
			for (const FNodeEntry& N : Nodes) if (N.Editor) Out.Add(N.Property, N.Editor);
			return Out;
		}

		void Run()
		{
			if (!Load()) return;
			UEdGraph* AnimGraph = PrepareAnimGraph();
			if (!AnimGraph) { Ctx.Warn(TEXT("anim graph: the blueprint has no AnimGraph to rebuild into")); return; }

			// Cached poses first: any graph may read them.
			for (int32 I = 0; I < Nodes.Num(); ++I)
				if (Nodes[I].TypeName == TEXT("AnimNode_SaveCachedPose")) Place(I, AnimGraph, 0);
			// The roots of states are placed by their state machine; UE4 leaves their names empty too.
			TSet<int32> StateRoots;
			for (int32 M = 0; M < Machines_.Num(); ++M)
			{
				const FRJ StateList = Machines_[M].Get(TEXT("States"));
				for (int32 S = 0; S < StateList.Num(); ++S)
				{
					const int32 Root = FromMachine(StateList[S].GetInt(TEXT("StateRootNodeIndex"), INDEX_NONE));
					if (Root != INDEX_NONE) StateRoots.Add(Root);
				}
			}
			for (int32 I = 0; I < Nodes.Num(); ++I)
			{
				if (Nodes[I].TypeName != TEXT("AnimNode_Root") || StateRoots.Contains(I)) continue;
				const FString GraphName = FieldValue(I, TEXT("Name")).AsString();
				if (GraphName.IsEmpty() || GraphName == TEXT("None") || GraphName == TEXT("AnimGraph")) PlaceRoot(I, AnimGraph);
				else Layers.Add(GraphName);
			}
			// Cached pose readers point at their source once every node exists.
			for (int32 I = 0; I < Nodes.Num(); ++I)
			{
				UAnimGraphNode_UseCachedPose* Use = Cast<UAnimGraphNode_UseCachedPose>(Nodes[I].Editor);
				const int32 Source = LinkOf(Nodes[I].Value.Get(TEXT("LinkToCachingNode")));
				UAnimGraphNode_SaveCachedPose* Save = Nodes.IsValidIndex(Source) ? Cast<UAnimGraphNode_SaveCachedPose>(Nodes[Source].Editor) : nullptr;
				if (!Use) continue;
				if (!Save) { ++Refused; continue; }
				Use->SaveCachedPoseNode = Save;
				if (FStrProperty* Name = FindFProperty<FStrProperty>(Use->GetClass(), TEXT("NameOfCache"))) Name->SetPropertyValue_InContainer(Use, Save->CacheName);
			}
			ApplyBindings();

			int32 Placed = 0;
			for (const FNodeEntry& Node : Nodes) Placed += Node.Editor != nullptr;
			// Inputs computed by blueprint logic are wired by the logic rebuild; counted here only
			// when that is turned off.
			int32 Handlers = 0;
			const FRJ BPSettings = Ctx.Settings().Section(TEXT("blueprints"));
			if (!BPSettings.GetBool(TEXT("import_logic"), true) || !BPSettings.GetBool(TEXT("import_functions"), true))
				for (const FExportSlot& Slot : Ctx.Package.Slots)
					if (Slot.Type == TEXT("Function") && Slot.OuterIndex == Ctx.Index && Slot.SourceName.StartsWith(TEXT("EvaluateGraphExposedInputs_"))) ++Handlers;
			UE_LOG(LogRefractionAnim, Display, TEXT("%s: rebuilt %d/%d anim nodes, %d state machine(s), %d state(s), %d transition(s), %d binding(s)"),
				*BP->GetName(), Placed, Nodes.Num(), Machines, States, Transitions, Bound);
			if (Placed < Nodes.Num() || Refused || Unbound || Handlers || !Missing.IsEmpty() || !Layers.IsEmpty())
			{
				Ctx.Warn(FString::Printf(TEXT("anim graph: %d of %d node(s) not placed, %d link(s) refused, %d binding(s) not restored, %d input(s) computed by blueprint logic not rebuilt%s%s"),
					Nodes.Num() - Placed, Nodes.Num(), Refused, Unbound, Handlers,
					Missing.IsEmpty() ? TEXT("") : *(TEXT("; no editor node for ") + FString::Join(Missing.Array(), TEXT(", "))
						+ (PassedThrough.IsEmpty() ? FString() : TEXT(" (the graph passes through ") + FString::Join(PassedThrough.Array(), TEXT(", ")) + TEXT(" to its input pose)"))),
					Layers.IsEmpty() ? TEXT("") : *(TEXT("; layer graphs not rebuilt: ") + FString::Join(Layers, TEXT(", ")))));
			}
			if (!Added.IsEmpty())
				Ctx.Warn(FString::Printf(TEXT("anim graph: members of the original parent class %s that the graph reads were added as variables: %s"),
					*TypeName(Ctx.Json().Get(TEXT("SuperStruct")).GetString(TEXT("ObjectName"))), *FString::Join(Added, TEXT(", "))));
			if (!EnumAsInt.IsEmpty())
				Ctx.Warn(FString::Printf(TEXT("anim graph: %d blend(s) by enum switch on an enum that is not in the project and were rebuilt as blend by int"), EnumAsInt.Num()));
		}

	private:
		FBuildContext& Ctx;
		UAnimBlueprint* BP;
		TArray<FNodeEntry> Nodes;
		TMap<FString, int32> NodeByProperty;
		TMap<FString, TArray<FString>> FieldsByType;
		TArray<FString> ConstantNames, MutableNames;
		FRJ Constants, Mutables, Machines_;
		TArray<FBinding> Bindings;
		TMap<UEdGraph*, TMap<int32, int32>> Rows;
		TSet<FString> Missing;
		TSet<FString> PassedThrough;
		TSet<int32> EnumAsInt;
		TArray<FString> Added;
		TArray<FString> Layers;
		int32 Refused = 0, Unbound = 0, Bound = 0, Machines = 0, States = 0, Transitions = 0;

		// ------------------------------------------------------------------ cooked data

		bool Load()
		{
			const FRJ ClassProps = Ctx.Json().Get(TEXT("Properties"));
			const FRJ NodeData = ClassProps.Get(TEXT("AnimNodeData"));
			Machines_ = ClassProps.Get(TEXT("BakedStateMachines"));

			FRJ Defaults;
			const FString DefaultName = TEXT("Default__") + Ctx.Slot().SourceName;
			for (const FExportSlot& Slot : Ctx.Package.Slots)
			{
				if (Slot.SourceName == DefaultName) Defaults = Slot.Json;
				if (Slot.Type != TEXT("ScriptStruct") || Slot.OuterIndex != Ctx.Index) continue;
				const bool bMutable = Slot.SourceName == TEXT("AnimBlueprintGeneratedMutableData");
				if (!bMutable && Slot.SourceName != TEXT("AnimBlueprintGeneratedConstantData")) continue;
				TArray<FString>& Names = bMutable ? MutableNames : ConstantNames;
				for (const FRJ& P : PropertyList(Ctx, Slot.Json)) Names.Add(P.GetString(TEXT("Name")));
			}
			const FRJ Values = Defaults.Get(TEXT("Properties"));
			Constants = Defaults.Get(TEXT("SerializedSparseClassData"));
			Mutables = Values.Get(TEXT("__AnimBlueprintMutables"));

			for (const FRJ& P : PropertyList(Ctx, Ctx.Json()))
			{
				const FString Type = TypeName(P.Get(TEXT("Struct")).GetString(TEXT("ObjectName")));
				const FString Name = P.GetString(TEXT("Name"));
				// Game nodes (FortAnimNode_*) count too: pose links index every node member.
				if (P.GetString(TEXT("Type")) != TEXT("StructProperty") || !IsNodeMember(Name, Type)) continue;
				NodeByProperty.Add(Name, Nodes.Num());
				Nodes.Add({ Name, Type, Values.Get(*Name), NodeData[Nodes.Num()], nullptr });
			}
			if (Nodes.IsEmpty()) return false; // child anim blueprints keep their parent's graph
			// UE4 classes keep every input on the node itself and have no node data at all.
			if (NodeData.Num() > 0 && NodeData.Num() != Nodes.Num())
			{
				Ctx.Warn(FString::Printf(TEXT("anim graph: %d node members but %d node data entries; graph not rebuilt"), Nodes.Num(), NodeData.Num()));
				return false;
			}

			// Per node type: input index -> name, for reading folded inputs.
			const FRJ Types = ClassProps.Get(TEXT("NodeTypeMap"));
			for (int32 I = 0; I < Types.Num(); ++I)
			{
				const FRJ Map = Types[I].Get(TEXT("Value")).Get(TEXT("NameToIndexMap"));
				TArray<FString>& Fields = FieldsByType.Add(TypeName(Types[I].GetString(TEXT("Key"))));
				for (int32 F = 0; F < Map.Num(); ++F)
				{
					const int32 Index = Map[F].GetInt(TEXT("Value"), INDEX_NONE);
					if (Index < 0) continue;
					if (Fields.Num() <= Index) Fields.SetNum(Index + 1);
					Fields[Index] = Map[F].GetString(TEXT("Key"));
				}
			}
			LoadBindings();
			return true;
		}

		/** Where the folded input `Field` of node `I` lives: constant or mutable member name. */
		FRJ Folded(int32 I, const FString& Field) const
		{
			const TArray<FString>* Fields = FieldsByType.Find(Nodes[I].TypeName);
			const int32 Index = Fields ? Fields->IndexOfByKey(Field) : INDEX_NONE;
			const FRJ Entries = Nodes[I].Data.Get(TEXT("Entries"));
			if (Index == INDEX_NONE || Index >= Entries.Num()) return FRJ();
			const int64 Entry = Entries[Index].AsInt(InvalidEntry);
			if (Entry == InvalidEntry || Entry < 0) return FRJ();
			if (Entry & InstanceFlag)
			{
				const int32 M = int32(Entry & ~InstanceFlag);
				return MutableNames.IsValidIndex(M) ? Mutables.Get(*MutableNames[M]) : FRJ();
			}
			return ConstantNames.IsValidIndex(int32(Entry)) ? Constants.Get(*ConstantNames[int32(Entry)]) : FRJ();
		}

		FRJ FieldValue(int32 I, const FString& Field) const
		{
			const FRJ Value = Folded(I, Field);
			return Value.IsValid() ? Value : Nodes[I].Value.Get(*Field);
		}

		/** Node index a pose link points at. */
		int32 LinkOf(FRJ Link) const
		{
			const int32 Id = Link.GetInt(TEXT("LinkId"), INDEX_NONE);
			return Nodes.IsValidIndex(Id) ? Id : INDEX_NONE;
		}

		/** State machines count nodes from the other end of the list. */
		int32 FromMachine(int64 Index) const
		{
			const int32 I = Nodes.Num() - 1 - int32(Index);
			return Index >= 0 && Nodes.IsValidIndex(I) ? I : INDEX_NONE;
		}

		void LoadBindings()
		{
			const FRJ Library = Constants.Get(TEXT("AnimBlueprintExtension_PropertyAccess")).Get(TEXT("Library"));
			const FRJ Segments = Library.Get(TEXT("PathSegments"));
			const FRJ Sources = Library.Get(TEXT("SrcPaths"));
			const FRJ Targets = Library.Get(TEXT("DestPaths"));
			const FRJ Batches = Library.Get(TEXT("CopyBatchArray"));
			auto Path = [&](FRJ Desc)
			{
				TArray<FRJ> Out;
				const int32 Start = Desc.GetInt(TEXT("PathSegmentStartIndex"), INDEX_NONE);
				for (int32 S = 0; Start >= 0 && S < Desc.GetInt(TEXT("PathSegmentCount")); ++S) Out.Add(Segments[Start + S]);
				return Out;
			};

			// Mutable member -> the node input it holds.
			TMap<int32, TPair<int32, FString>> MutableOwner;
			for (int32 I = 0; I < Nodes.Num(); ++I)
			{
				const TArray<FString>* Fields = FieldsByType.Find(Nodes[I].TypeName);
				const FRJ Entries = Nodes[I].Data.Get(TEXT("Entries"));
				for (int32 F = 0; Fields && F < Fields->Num() && F < Entries.Num(); ++F)
				{
					const int64 Entry = Entries[F].AsInt(InvalidEntry);
					if (Entry != InvalidEntry && (Entry & InstanceFlag)) MutableOwner.Add(int32(Entry & ~InstanceFlag), { I, (*Fields)[F] });
				}
			}

			for (int32 B = 0; B < Batches.Num(); ++B)
			{
				const FRJ Copies = Batches[B].Get(TEXT("Copies"));
				for (int32 C = 0; C < Copies.Num(); ++C)
				{
					const TArray<FRJ> Source = Path(Sources[Copies[C].GetInt(TEXT("AccessIndex"), INDEX_NONE)]);
					for (int32 D = Copies[C].GetInt(TEXT("DestAccessStartIndex")); D < Copies[C].GetInt(TEXT("DestAccessEndIndex")); ++D)
					{
						const TArray<FRJ> Target = Path(Targets[D]);
						FBinding Binding;
						if (Target.Num() == 2 && Target[0].GetString(TEXT("Name")) == TEXT("__AnimBlueprintMutables"))
						{
							const int32 M = MutableNames.IndexOfByKey(Target[1].GetString(TEXT("Name")));
							if (const TPair<int32, FString>* Owner = MutableOwner.Find(M)) { Binding.Node = Owner->Key; Binding.Field = Owner->Value; }
						}
						else if (Target.Num() == 2)
						{
							Binding.Node = NodeByProperty.FindRef(Target[0].GetString(TEXT("Name")), INDEX_NONE);
							Binding.Field = Target[1].GetString(TEXT("Name"));
							Binding.ArrayIndex = Target[1].GetInt(TEXT("ArrayIndex"), INDEX_NONE);
						}
						// Plain variable reads only; paths through structs and functions stay unrestored.
						const bool bVariable = Source.Num() == 1 && !Source[0].Get(TEXT("Function")) && Source[0].GetInt(TEXT("ArrayIndex"), INDEX_NONE) == INDEX_NONE;
						if (Binding.Node == INDEX_NONE || !bVariable) { ++Unbound; continue; }
						Binding.Source = Source[0].GetString(TEXT("Name"));
						Bindings.Add(Binding);
					}
				}
			}

			// UE4 fast path: each node lists the class members copied into its inputs.
			for (int32 I = 0; I < Nodes.Num(); ++I)
			{
				const FRJ Records = Nodes[I].Value.Get(TEXT("EvaluateGraphExposedInputs")).Get(TEXT("CopyRecords"));
				for (int32 R = 0; R < Records.Num(); ++R)
				{
					const FRJ Record = Records[R];
					const FString Source = Record.GetString(TEXT("SourcePropertyName"));
					const FString Sub = Record.GetString(TEXT("SourceSubPropertyName"), TEXT("None"));
					const FString Dest = Record.Get(TEXT("DestProperty")).GetString(TEXT("ObjectName"));
					int32 Colon;
					// Members of struct members and of other objects stay unrestored.
					if (Source.IsEmpty() || Source == TEXT("None") || Sub != TEXT("None") || Record.GetBool(TEXT("bInstanceIsTarget")) || !Dest.FindLastChar(':', Colon)) { ++Unbound; continue; }
					FBinding Binding;
					Binding.Node = I;
					Binding.Field = Dest.Mid(Colon + 1).LeftChop(1);
					Binding.ArrayIndex = Dest.StartsWith(TEXT("ArrayProperty'")) ? int32(Record.GetInt(TEXT("DestArrayIndex"), 0)) : INDEX_NONE;
					Binding.Source = Source;
					Bindings.Add(Binding);
				}
			}
		}

		// ------------------------------------------------------------------ editor nodes

		UEdGraph* PrepareAnimGraph()
		{
			UEdGraph* Graph = nullptr;
			for (UEdGraph* G : BP->FunctionGraphs)
				if (G && G->Schema && G->Schema->IsChildOf(UAnimationGraphSchema::StaticClass()) && G->GetFName() == UEdGraphSchema_K2::GN_AnimGraph) Graph = G;
			if (!Graph)
			{
				Graph = FBlueprintEditorUtils::CreateNewGraph(BP, UEdGraphSchema_K2::GN_AnimGraph, UAnimationGraph::StaticClass(), UAnimationGraphSchema::StaticClass());
				Graph->GetSchema()->CreateDefaultNodesForGraph(*Graph);
				FBlueprintEditorUtils::AddDomainSpecificGraph(BP, Graph);
				Graph->bAllowDeletion = false;
			}
			// A reimport starts over: everything but the output pose goes.
			TArray<UEdGraphNode*> Old = Graph->Nodes;
			for (UEdGraphNode* Node : Old)
				if (Node && !Node->IsA<UAnimGraphNode_Root>()) FBlueprintEditorUtils::RemoveNode(BP, Node, true);
			return Graph;
		}

		UClass* EditorClass(int32 I) const
		{
			const UScriptStruct* Runtime = FindFirstObject<UScriptStruct>(*Nodes[I].TypeName, EFindFirstObjectOptions::NativeFirst);
			auto Matches = [&](UClass* C)
			{
				if (!C || !C->IsChildOf(UAnimGraphNode_Base::StaticClass()) || C->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated)) return false;
				return !Runtime || C->GetDefaultObject<UAnimGraphNode_Base>()->GetFNodeType() == Runtime;
			};
			// The member is named after the editor node it came from.
			UClass* Named = FindFirstObject<UClass>(*WithoutNumber(Nodes[I].Property), EFindFirstObjectOptions::NativeFirst);
			if (Matches(Named)) return Named;
			if (!Runtime) return nullptr;
			for (TObjectIterator<UClass> It; It; ++It)
				if (Matches(*It)) return *It;
			return nullptr;
		}

		FVector2D NextPosition(UEdGraph* Graph, int32 Depth)
		{
			int32& Row = Rows.FindOrAdd(Graph).FindOrAdd(Depth);
			return FVector2D(-420.0 * Depth, 260.0 * Row++);
		}

		template<typename T>
		T* Spawn(UEdGraph* Graph, UClass* Class, FVector2D Position)
		{
			T* Node = NewObject<T>(Graph, Class, NAME_None, RF_Transactional);
			Graph->AddNode(Node, false, false);
			Node->CreateNewGuid();
			Node->PostPlacedNewNode();
			if (Node->Pins.IsEmpty()) Node->AllocateDefaultPins();
			Node->NodePosX = int32(Position.X);
			Node->NodePosY = int32(Position.Y);
			return Node;
		}

		/** Copies the node's settings, including the inputs the compiler folded away, onto the editor node. */
		void ApplyValues(int32 I, UAnimGraphNode_Base* Editor)
		{
			FStructProperty* NodeProperty = Editor->GetFNodeProperty();
			if (!NodeProperty) return;
			void* Memory = NodeProperty->ContainerPtrToValuePtr<void>(Editor);
			const UScriptStruct* Struct = NodeProperty->Struct;
			auto Put = [&](const FString& Field, FRJ Value)
			{
				FProperty* Property = Value ? Struct->FindPropertyByName(FName(*Field)) : nullptr;
				if (Property) RefractionApplyValue(Ctx.Session, &Ctx.Package, Property, Property->ContainerPtrToValuePtr<void>(Memory), Value, BP);
			};
			const FRJ Value = Nodes[I].Value;
			for (int32 F = 0; F < Value.Num(); ++F) Put(Value.KeyAt(F), Value[F]);
			if (const TArray<FString>* Fields = FieldsByType.Find(Nodes[I].TypeName))
			{
				for (const FString& Field : *Fields)
				{
					const FRJ Data = Folded(I, Field);
					if (!Data.IsValid()) continue;
					// Node functions are bound on the editor node; the compiler writes the runtime reference.
					if (Field.EndsWith(TEXT("Function")))
					{
						const FString Function = Data.GetString(TEXT("FunctionName"));
						FStructProperty* Ref = FindFProperty<FStructProperty>(Editor->GetClass(), FName(*Field));
						if (Ref && Ref->Struct == FMemberReference::StaticStruct() && !Function.IsEmpty() && Function != TEXT("None"))
							Ref->ContainerPtrToValuePtr<FMemberReference>(Editor)->SetSelfMember(FName(*Function));
						continue;
					}
					Put(Field, Data);
				}
			}

			if (UAnimGraphNode_BlendListByEnum* ByEnum = Cast<UAnimGraphNode_BlendListByEnum>(Editor)) BindEnum(I, ByEnum);
			if (UAnimGraphNode_SaveCachedPose* Save = Cast<UAnimGraphNode_SaveCachedPose>(Editor))
			{
				const FString Name = FieldValue(I, TEXT("CachePoseName")).AsString();
				Save->CacheName = Name.IsEmpty() || Name == TEXT("None") ? Nodes[I].Property : Name;
			}
		}

		/** The enum a blend by enum switches on: the type of the variable that drives it. */
		UEnum* EnumOf(int32 I) const
		{
			const FBinding* Driver = Bindings.FindByPredicate([&](const FBinding& B) { return B.Node == I && B.Field == TEXT("ActiveEnumValue"); });
			const FProperty* Source = Driver ? SourceProperty(Driver->Source) : nullptr;
			if (const FEnumProperty* AsEnum = CastField<FEnumProperty>(Source)) return AsEnum->GetEnum();
			if (const FByteProperty* AsByte = CastField<FByteProperty>(Source)) return AsByte->Enum;
			return nullptr;
		}

		/** A blend by enum lists the enum's values it has poses for. */
		void BindEnum(int32 I, UAnimGraphNode_BlendListByEnum* Editor)
		{
			UEnum* Enum = EnumOf(I);
			if (!Enum) return;
			const FRJ PoseOf = FieldValue(I, TEXT("EnumToPoseIndex"));
			TArray<FName> Visible;
			for (int32 Pose = 1; Pose < Nodes[I].Value.Get(TEXT("BlendPose")).Num(); ++Pose)
			{
				for (int32 E = 0; E < PoseOf.Num(); ++E)
					if (PoseOf[E].AsInt() == Pose && E < Enum->NumEnums()) { Visible.Add(Enum->GetNameByIndex(E)); break; }
			}
			if (FObjectProperty* EnumField = FindFProperty<FObjectProperty>(Editor->GetClass(), TEXT("BoundEnum"))) EnumField->SetObjectPropertyValue_InContainer(Editor, Enum);
			if (FArrayProperty* Entries = FindFProperty<FArrayProperty>(Editor->GetClass(), TEXT("VisibleEnumEntries")))
				if (CastField<FNameProperty>(Entries->Inner)) *Entries->ContainerPtrToValuePtr<TArray<FName>>(Editor) = MoveTemp(Visible);
		}

		const FProperty* SourceProperty(const FString& Name) const
		{
			for (const UClass* Class : { (const UClass*)BP->SkeletonGeneratedClass, (const UClass*)BP->GeneratedClass, (const UClass*)BP->ParentClass })
				if (const FProperty* P = Class ? FindFProperty<FProperty>(Class, FName(*Name)) : nullptr) return P;
			return nullptr;
		}

		/** Gives cooked node `I` an editor node: a new one in `Graph`, or `Existing` (graph results). */
		UAnimGraphNode_Base* Adopt(int32 I, UEdGraph* Graph, int32 Depth, UAnimGraphNode_Base* Existing = nullptr)
		{
			if (Nodes[I].Editor) return Nodes[I].Editor;
			UAnimGraphNode_Base* Editor = Existing;
			if (!Editor)
			{
				UClass* Class = EditorClass(I);
				if (!Class) { Missing.Add(Nodes[I].TypeName); return nullptr; }
				// Without its enum (a type of a class that is not in the project) a blend by enum
				// does not compile; a blend by int keeps the poses and blend settings.
				if (Class->IsChildOf(UAnimGraphNode_BlendListByEnum::StaticClass()) && !EnumOf(I))
				{
					Class = UAnimGraphNode_BlendListByInt::StaticClass();
					EnumAsInt.Add(I);
				}
				Editor = Spawn<UAnimGraphNode_Base>(Graph, Class, NextPosition(Graph, Depth));
			}
			Nodes[I].Editor = Editor;
			ApplyValues(I, Editor);
			Editor->ReconstructNode();
			// A new node keeps pins its cooked arrays no longer have (blend times of poses it lacks)
			// as orphans, which fail the compile; nothing was authored on them.
			for (int32 P = Editor->Pins.Num() - 1; P >= 0; --P)
			{
				UEdGraphPin* Pin = Editor->Pins[P];
				if (!Pin || !Pin->bOrphanedPin) continue;
				Pin->BreakAllPinLinks();
				Editor->Pins.RemoveAt(P);
				Pin->MarkAsGarbage();
			}
			if (UAnimGraphNode_StateMachine* Machine = Cast<UAnimGraphNode_StateMachine>(Editor)) BuildMachine(I, Machine);
			return Editor;
		}

		void PlaceRoot(int32 I, UEdGraph* Graph)
		{
			UAnimGraphNode_Root* Root = nullptr;
			for (UEdGraphNode* N : Graph->Nodes) if (UAnimGraphNode_Root* R = Cast<UAnimGraphNode_Root>(N)) Root = R;
			if (!Root) return;
			Adopt(I, Graph, 0, Root);
			Wire(I, Graph, 0);
		}

		void Place(int32 I, UEdGraph* Graph, int32 Depth)
		{
			if (Nodes[I].Editor || Nodes[I].Through != INDEX_NONE) return;
			if (Adopt(I, Graph, Depth)) { Wire(I, Graph, Depth); return; }
			// No editor node (a game node this project lacks): the graph passes through it to its
			// first input pose, so everything it reads is still rebuilt.
			TArray<int32> Inputs;
			PoseLinks(Nodes[I].Value, Inputs);
			Inputs.Remove(I);
			if (Inputs.IsEmpty()) return;
			Nodes[I].Through = Inputs[0];
			PassedThrough.Add(Nodes[I].TypeName);
			Place(Inputs[0], Graph, Depth);
		}

		/** Pose links anywhere in a cooked node value (its struct is not known here). */
		void PoseLinks(FRJ Value, TArray<int32>& Out) const
		{
			if (Value.IsArray())
			{
				for (int32 E = 0; E < Value.Num(); ++E) PoseLinks(Value[E], Out);
				return;
			}
			if (!Value.IsObject()) return;
			for (int32 K = 0; K < Value.Num(); ++K)
			{
				const FString& Key = Value.KeyAt(K);
				if (Key.Equals(TEXT("LinkToCachingNode"), ESearchCase::IgnoreCase)) continue;
				if (Key.Equals(TEXT("LinkID"), ESearchCase::IgnoreCase))
				{
					const int32 Id = int32(Value.At(K).AsInt(INDEX_NONE));
					if (Nodes.IsValidIndex(Id)) Out.AddUnique(Id);
					continue;
				}
				PoseLinks(Value.At(K), Out);
			}
		}

		/** The editor node a pose link ends at, through nodes that are passed through. */
		UAnimGraphNode_Base* EditorOf(int32 I) const
		{
			for (int32 Hop = 0; Hop < 32 && Nodes.IsValidIndex(I); ++Hop)
			{
				if (Nodes[I].Editor) return Nodes[I].Editor;
				I = Nodes[I].Through;
			}
			return nullptr;
		}

		static UEdGraphPin* OutputPose(UEdGraphNode* Node)
		{
			for (UEdGraphPin* Pin : Node->Pins)
				if (Pin->Direction == EGPD_Output && UAnimationGraphSchema::IsPosePin(Pin->PinType)) return Pin;
			return nullptr;
		}

		/** Places what node `I` reads its poses from and connects them. */
		void Wire(int32 I, UEdGraph* Graph, int32 Depth)
		{
			UAnimGraphNode_Base* Editor = Nodes[I].Editor;
			const UScriptStruct* Struct = Editor && Editor->GetFNodeProperty() ? Editor->GetFNodeProperty()->Struct : nullptr;
			if (!Struct) return;
			for (TFieldIterator<FProperty> It(Struct); It; ++It)
			{
				const FStructProperty* Single = CastField<FStructProperty>(*It);
				const FArrayProperty* Array = CastField<FArrayProperty>(*It);
				const FStructProperty* Inner = Array ? CastField<FStructProperty>(Array->Inner) : nullptr;
				if (!(Single && IsPoseStruct(Single->Struct)) && !(Inner && IsPoseStruct(Inner->Struct))) continue;
				// A cached pose reader is not part of the graph that fills the cache.
				if (Nodes[I].TypeName == TEXT("AnimNode_UseCachedPose")) continue;
				const FString Field = It->GetName();
				const FRJ Value = Nodes[I].Value.Get(*Field);
				const int32 Count = Array ? Value.Num() : 1;
				for (int32 E = 0; E < Count; ++E)
				{
					const int32 Child = LinkOf(Array ? Value[E] : Value);
					if (Child == INDEX_NONE) continue;
					if (!Nodes[Child].Editor) Place(Child, Graph, Depth + 1);
					UAnimGraphNode_Base* From = EditorOf(Child);
					UEdGraphPin* In = Editor->FindPin(Array ? FName(*FString::Printf(TEXT("%s_%d"), *Field, E)) : FName(*Field), EGPD_Input);
					UEdGraphPin* Out = From && From->GetGraph() == Graph ? OutputPose(From) : nullptr;
					if (!In || !Out || !Graph->GetSchema()->TryCreateConnection(Out, In)) ++Refused;
				}
			}
		}

		// ------------------------------------------------------------------ state machines

		void ApplyField(UObject* Object, const TCHAR* Name, FRJ Value)
		{
			FProperty* P = Value ? FindFProperty<FProperty>(Object->GetClass(), Name) : nullptr;
			if (P) RefractionApplyValue(Ctx.Session, &Ctx.Package, P, P->ContainerPtrToValuePtr<void>(Object), Value, BP);
		}

		void BuildMachine(int32 I, UAnimGraphNode_StateMachine* Editor)
		{
			const FRJ Machine = Machines_[int32(FieldValue(I, TEXT("StateMachineIndexInClass")).AsInt(INDEX_NONE))];
			UAnimationStateMachineGraph* Graph = Editor->EditorStateMachineGraph;
			if (!Machine.IsObject() || !Graph) { ++Refused; return; }
			++Machines;
			const FString MachineName = Machine.GetString(TEXT("MachineName"));
			if (!MachineName.IsEmpty() && MachineName != TEXT("None")) Editor->OnRenameNode(MachineName);

			const FRJ StateList = Machine.Get(TEXT("States"));
			TArray<UAnimStateNodeBase*> Created;
			for (int32 S = 0; S < StateList.Num(); ++S)
			{
				const FRJ State = StateList[S];
				const FVector2D Position(300.0 + 420.0 * (S % 5), 260.0 * (S / 5));
				UAnimStateNodeBase* Node = nullptr;
				if (State.GetBool(TEXT("bIsAConduit")))
				{
					UAnimStateConduitNode* Conduit = Spawn<UAnimStateConduitNode>(Graph, UAnimStateConduitNode::StaticClass(), Position);
					UAnimationTransitionGraph* Rule = Cast<UAnimationTransitionGraph>(Conduit->BoundGraph);
					const int32 Result = FromMachine(State.GetInt(TEXT("EntryRuleNodeIndex"), INDEX_NONE));
					if (Rule && Result != INDEX_NONE) Adopt(Result, Rule, 0, Rule->GetResultNode());
					Node = Conduit;
				}
				else
				{
					UAnimStateNode* Normal = Spawn<UAnimStateNode>(Graph, UAnimStateNode::StaticClass(), Position);
					Normal->bAlwaysResetOnEntry = State.GetBool(TEXT("bAlwaysResetOnEntry"));
					UAnimationStateGraph* Pose = Cast<UAnimationStateGraph>(Normal->BoundGraph);
					const int32 Result = FromMachine(State.GetInt(TEXT("StateRootNodeIndex"), INDEX_NONE));
					if (Pose && Result != INDEX_NONE && Adopt(Result, Pose, 0, Pose->GetResultNode())) Wire(Result, Pose, 0);
					Node = Normal;
				}
				const FString StateName = State.GetString(TEXT("StateName"));
				if (!StateName.IsEmpty() && StateName != TEXT("None")) Node->OnRenameNode(StateName);
				Created.Add(Node);
				++States;
			}

			const int32 Initial = int32(Machine.GetInt(TEXT("InitialState"), INDEX_NONE));
			if (Graph->EntryNode && Created.IsValidIndex(Initial) && !Graph->EntryNode->Pins.IsEmpty() && Created[Initial]->GetInputPin())
				Graph->EntryNode->Pins[0]->MakeLinkTo(Created[Initial]->GetInputPin());

			const FRJ Baked = Machine.Get(TEXT("Transitions"));
			for (int32 S = 0; S < StateList.Num(); ++S)
			{
				const FRJ Exits = StateList[S].Get(TEXT("Transitions"));
				for (int32 T = 0; T < Exits.Num(); ++T)
				{
					const FRJ Exit = Exits[T];
					const FRJ Transition = Baked[int32(Exit.GetInt(TEXT("TransitionIndex"), INDEX_NONE))];
					const int32 From = int32(Transition.GetInt(TEXT("PreviousState"), INDEX_NONE));
					const int32 To = int32(Transition.GetInt(TEXT("NextState"), INDEX_NONE));
					if (!Transition.IsObject() || !Created.IsValidIndex(From) || !Created.IsValidIndex(To)) { ++Refused; continue; }
					BuildTransition(Graph, Created[From], Created[To], Transition, Exit, T);
				}
			}
		}

		void BuildTransition(UAnimationStateMachineGraph* Graph, UAnimStateNodeBase* From, UAnimStateNodeBase* To, FRJ Baked, FRJ Exit, int32 Priority)
		{
			const FVector2D Middle((From->NodePosX + To->NodePosX) * 0.5, (From->NodePosY + To->NodePosY) * 0.5);
			UAnimStateTransitionNode* Node = Spawn<UAnimStateTransitionNode>(Graph, UAnimStateTransitionNode::StaticClass(), Middle);
			Node->CreateConnections(From, To);
			Node->PriorityOrder = Priority + 1;
			Node->CrossfadeDuration = float(Baked.GetDouble(TEXT("CrossfadeDuration"), Node->CrossfadeDuration));
			ApplyField(Node, TEXT("BlendMode"), Baked.Get(TEXT("BlendMode")));
			ApplyField(Node, TEXT("CustomBlendCurve"), Baked.Get(TEXT("CustomCurve")));
			ApplyField(Node, TEXT("BlendProfile"), Baked.Get(TEXT("BlendProfile")));
			ApplyField(Node, TEXT("LogicType"), Baked.Get(TEXT("LogicType")));
			Node->bAutomaticRuleBasedOnSequencePlayerInState = Exit.GetBool(TEXT("bAutomaticRemainingTimeRule"));
			Node->AutomaticRuleTriggerTime = float(Exit.GetDouble(TEXT("AutomaticRuleTriggerTime"), -1.0));
			ApplyField(Node, TEXT("SyncGroupNameToRequireValidMarkersRule"), Exit.Get(TEXT("SyncGroupNameToRequireValidMarkersRule")));

			UAnimationTransitionGraph* Rule = Cast<UAnimationTransitionGraph>(Node->BoundGraph);
			const int32 Result = FromMachine(Exit.GetInt(TEXT("CanTakeDelegateIndex"), INDEX_NONE));
			if (Rule && Result != INDEX_NONE && Nodes[Result].TypeName == TEXT("AnimNode_TransitionResult")) Adopt(Result, Rule, 0, Rule->GetResultNode());
			if (Exit.GetInt(TEXT("CustomResultNodeIndex"), INDEX_NONE) != INDEX_NONE) ++Refused; // custom blend graphs are not rebuilt
			++Transitions;
		}

		// ------------------------------------------------------------------ bindings

		UEdGraphPin* InputPin(UAnimGraphNode_Base* Editor, const FBinding& Binding)
		{
			const FName Name = Binding.ArrayIndex != INDEX_NONE ? FName(*FString::Printf(TEXT("%s_%d"), *Binding.Field, Binding.ArrayIndex)) : FName(*Binding.Field);
			if (UEdGraphPin* Pin = Editor->FindPin(Name, EGPD_Input)) return Pin;
			bool bShown = false;
			for (FOptionalPinFromProperty& Optional : Editor->ShowPinForProperties)
				if (Optional.PropertyName == FName(*Binding.Field) && Optional.bCanToggleVisibility) { Optional.bShowPin = true; bShown = true; }
			if (!bShown) return nullptr;
			Editor->ReconstructNode();
			return Editor->FindPin(Name, EGPD_Input);
		}

		void ApplyBindings()
		{
			// Blends by enum that became blends by int read the same variable as an index.
			for (FBinding& Binding : Bindings)
				if (EnumAsInt.Contains(Binding.Node) && Binding.Field == TEXT("ActiveEnumValue")) Binding.Field = TEXT("ActiveChildIndex");

			// Members of a native parent that is not in the project become blueprint variables
			// of the type the node input expects, so the graph keeps its inputs and compiles.
			bool bAdded = false;
			for (const FBinding& Binding : Bindings)
			{
				UAnimGraphNode_Base* Editor = Nodes[Binding.Node].Editor;
				UEdGraphPin* Target = Editor && Editor->GetGraph() ? InputPin(Editor, Binding) : nullptr;
				if (!Target || SourceProperty(Binding.Source) || FBlueprintEditorUtils::FindNewVariableIndex(BP, FName(*Binding.Source)) != INDEX_NONE) continue;
				FEdGraphPinType Type = Target->PinType;
				Type.bIsReference = false;
				Type.bIsConst = false;
				if (FBlueprintEditorUtils::AddMemberVariable(BP, FName(*Binding.Source), Type)) { Added.Add(Binding.Source); bAdded = true; }
			}
			// Regenerating the skeleton class reconstructs every node, so pins are looked up again.
			if (bAdded) FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);

			for (const FBinding& Binding : Bindings)
			{
				UAnimGraphNode_Base* Editor = Nodes[Binding.Node].Editor;
				UEdGraph* Graph = Editor ? Editor->GetGraph() : nullptr;
				UEdGraphPin* Target = Graph ? InputPin(Editor, Binding) : nullptr;
				if (!Target || !SourceProperty(Binding.Source)) { ++Unbound; continue; }
				UK2Node_VariableGet* Get = NewObject<UK2Node_VariableGet>(Graph, NAME_None, RF_Transactional);
				Get->VariableReference.SetSelfMember(FName(*Binding.Source));
				Graph->AddNode(Get, false, false);
				Get->CreateNewGuid();
				Get->PostPlacedNewNode();
				Get->AllocateDefaultPins();
				Get->NodePosX = Editor->NodePosX - 280;
				Get->NodePosY = Editor->NodePosY + 40 * (Target->GetOwningNode()->Pins.IndexOfByKey(Target) % 6);
				UEdGraphPin* Value = Get->GetValuePin();
				if (Value && Graph->GetSchema()->TryCreateConnection(Value, Target)) { ++Bound; continue; }
				FBlueprintEditorUtils::RemoveNode(BP, Get, true);
				++Unbound;
			}
		}
	};
}

namespace RefractionAnim
{
	bool IsCompiledMember(const FString& Name, FRJ Property)
	{
		if (Name == TEXT("__AnimBlueprintMutables") || Name.StartsWith(TEXT("AnimBlueprintExtension_")) || Name.StartsWith(TEXT("AnimGraphNode_"))
			|| Name.Contains(TEXT("AnimGraphNode_"))) return true;
		if (!Property) return false;
		const FString Type = TypeName(Property.Get(TEXT("Struct")).GetString(TEXT("ObjectName")));
		return IsNodeMember(Name, Type) || Type == TEXT("AnimSubsystemInstance");
	}

	bool IsCompiledFunction(FBuildContext& Ctx, const FString& Name)
	{
		if (Name == TEXT("AnimGraph") || Name.StartsWith(TEXT("EvaluateGraphExposedInputs_"))) return true;
		// Anim layers: functions named after a graph output other than the main one.
		const FRJ Names = Ctx.Json().Get(TEXT("Properties")).Get(TEXT("AnimBlueprintFunctions"));
		for (int32 I = 0; I < Names.Num(); ++I)
			if (Names[I].GetString(TEXT("Name")) == Name) return true;
		return false;
	}

	TMap<FString, UAnimGraphNode_Base*> Rebuild(FBuildContext& Ctx, UAnimBlueprint* BP)
	{
		FAnimGraphReader Reader(Ctx, BP);
		Reader.Run();
		return Reader.EditorNodes();
	}
}
