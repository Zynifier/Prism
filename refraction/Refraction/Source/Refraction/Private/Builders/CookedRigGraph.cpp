#include "Builders/CookedRigGraph.h"

#include "Builders/BuilderUtils.h"
#include "ControlRigBlueprint.h"
#include "RigVMCore/RigVMByteCode.h"
#include "RigVMCore/RigVMRegistry.h"
#include "RigVMModel/Nodes/RigVMTemplateNode.h"
#include "RigVMModel/Nodes/RigVMUnitNode.h"
#include "RigVMModel/Nodes/RigVMVariableNode.h"
#include "RigVMModel/RigVMController.h"
#include "RigVMModel/RigVMGraph.h"

DEFINE_LOG_CATEGORY_STATIC(LogRefractionRigGraph, Log, All);

namespace
{
	// Cooked operands identify a register and, optionally, a path inside it.
	struct FAddress
	{
		int32 Bank = INDEX_NONE;
		int32 Register = INDEX_NONE;
		FString Path;

		bool operator==(const FAddress& Other) const = default;
		friend uint32 GetTypeHash(const FAddress& A)
		{
			return HashCombine(HashCombine(GetTypeHash(A.Bank), GetTypeHash(A.Register)), GetTypeHash(A.Path));
		}
	};

	struct FBank
	{
		TArray<FRJ> Registers;
		FRJ Paths;
		FRJ Values;
		FRJ LegacyValues;

		FRJ Read(int32 Index) const
		{
			if (!Registers.IsValidIndex(Index)) return {};
			const FRJ Descriptor = Registers[Index];
			const FString Name = Descriptor.GetString(TEXT("Name"));
			if (FRJ Value = Values.Get(*Name)) return Value;
			if (FRJ Value = LegacyValues.Get(*Name)) return Value;
			return Descriptor.Get(TEXT("Tag"));
		}
	};

	FBank ReadBank(FBuildContext& Ctx, FRJ VM, int32 Index)
	{
		const FRJ Storage = VM.Get(Index == 0 ? TEXT("DefaultWorkMemoryStorage") : TEXT("LiteralMemoryStorage"));
		FBank Bank;
		FRJ Descriptors = Storage.Get(TEXT("PropertyDescs"));
		if (!Descriptors.IsArray()) Descriptors = Storage.Get(TEXT("Properties"));
		for (int32 I = 0; I < Descriptors.Num(); ++I) Bank.Registers.Add(Descriptors[I]);
		Bank.Values = Storage.Get(TEXT("Values"));
		Bank.Paths = Storage.Get(TEXT("PropertyPathDescriptions"));
		for (const FExportSlot& Slot : Ctx.Package.Slots)
		{
			if (Slot.Type != TEXT("RigVMMemoryStorageGeneratorClass") || Slot.Json.GetInt(TEXT("MemoryType"), -1) != Index) continue;
			if (Bank.Registers.IsEmpty()) Bank.Registers = RefractionUtil::PropertyList(Ctx, Slot.Json);
			if (!Bank.Paths.Num()) Bank.Paths = Slot.Json.Get(TEXT("PropertyPathDescriptions"));
			FRJ Defaults = RefractionUtil::Deref(Ctx, Slot.Json.Get(TEXT("ClassDefaultObject")));
			if (!Defaults.Has(TEXT("Properties")))
				for (const FExportSlot& Candidate : Ctx.Package.Slots)
					if (Candidate.SourceName == TEXT("Default__") + Slot.SourceName) { Defaults = Candidate.Json; break; }
			Bank.LegacyValues = Defaults.Get(TEXT("Properties"));
			break;
		}
		return Bank;
	}

	FRJ ReadPath(FRJ Value, const FString& Path)
	{
		TArray<FString> Parts;
		Path.ParseIntoArray(Parts, TEXT("."));
		for (const FString& Part : Parts)
			Value = Value.IsArray() && Part.IsNumeric() ? Value[FCString::Atoi(*Part)] : Value.Get(*Part);
		return Value;
	}

	// Serialize the pin's actual editor property type, rather than guessing text syntax
	// for arrays, enums, transforms and user structs from the cooked JSON shape.
	FProperty* PinProperty(UScriptStruct* Unit, URigVMPin* Pin)
	{
		if (!Unit || !Pin) return nullptr;
		TArray<FString> Parts;
		Pin->GetSegmentPath(true).ParseIntoArray(Parts, TEXT("."));
		FProperty* Property = nullptr;
		for (const FString& Part : Parts)
		{
			if (Unit) Property = Unit->FindPropertyByName(*Part);
			else if (FArrayProperty* Array = CastField<FArrayProperty>(Property); Array && Part.IsNumeric()) Property = Array->Inner;
			else return nullptr;
			const FStructProperty* Struct = CastField<FStructProperty>(Property);
			Unit = Struct ? Struct->Struct.Get() : nullptr;
		}
		return Property;
	}

	struct FRigValue
	{
		FString Pin;
		FRJ Json;
		FString Path;
		FString Text;
		explicit operator bool() const { return !Pin.IsEmpty() || Json || !Text.IsEmpty(); }
	};

	struct FUnit
	{
		URigVMNode* Node = nullptr;
		const FRigVMFunction* Function = nullptr;
	};

	class FGraphReader
	{
	public:
		FGraphReader(FBuildContext& InCtx, UControlRigBlueprint& InBlueprint, FRJ VM)
			: Ctx(InCtx), Blueprint(InBlueprint), Model(InBlueprint.GetDefaultModel()), Controller(InBlueprint.GetController(Model)),
			  Code(VM.Get(TEXT("ByteCodeStorage"))), Instructions(Code.Get(TEXT("Instructions"))),
			  Names(VM.Get(TEXT("FunctionNamesStorage"))), Work(ReadBank(Ctx, VM, 0)), Literal(ReadBank(Ctx, VM, 1)),
			  ExternalPaths(VM.Get(TEXT("ExternalPropertyPathDescriptions")))
		{
			if (!Names.IsArray()) Names = VM.Get(TEXT("FunctionNames"));
			if (Blueprint.GeneratedClass)
				for (const FRJ& Field : RefractionUtil::PropertyList(Ctx, Ctx.Json()))
				{
					const FName Name(*Field.GetString(TEXT("Name")));
					const FProperty* Property = Blueprint.GeneratedClass->FindPropertyByName(Name);
					External.Add(Property ? FRigVMExternalVariable::Make(Property, nullptr) : FRigVMExternalVariable());
				}
		}

		void Build()
		{
			if (!Model || !Controller || !Instructions.IsArray() || !Instructions.Num() || !Names.Num())
			{
				Ctx.Warn(TEXT("Control Rig bytecode did not yield a graph"));
				return;
			}
			Units.SetNum(Instructions.Num());
			const bool bReporting = Controller->IsReportingEnabled();
			Controller->EnableReporting(false);
			Controller->RemoveNodes(Model->GetNodes(), false);
			for (int32 I = 0; I < Instructions.Num(); ++I) CreateUnit(I);
			FRegisterState Memory;
			Walk(0, Instructions.Num(), {}, Memory, 0);
			Controller->EnableReporting(bReporting);
			UE_LOG(LogRefractionRigGraph, Display, TEXT("%s: rebuilt %d nodes, %d links and %d defaults from %d RigVM instructions"),
				*Blueprint.GetName(), Model->GetNodes().Num(), Model->GetLinks().Num(), Defaults, Instructions.Num());
			if (!Missing.IsEmpty() || LostPins || FailedLinks || Unsupported)
				Ctx.Warn(FString::Printf(TEXT("Control Rig graph: %d unresolved pin(s), %d refused link(s), %d unsupported instruction(s); missing units: %s"),
					LostPins, FailedLinks, Unsupported, *FString::Join(Missing.Array(), TEXT(", "))));
		}

	private:
		using FRegisterState = TMap<FAddress, FRigValue>;
		FBuildContext& Ctx;
		UControlRigBlueprint& Blueprint;
		URigVMGraph* Model;
		URigVMController* Controller;
		FRJ Code, Instructions, Names;
		FBank Work, Literal;
		FRJ ExternalPaths;
		TArray<FRigVMExternalVariable> External;
		TMap<int32, URigVMVariableNode*> Getters;
		TArray<FUnit> Units;
		TSet<FString> Missing;
		int32 Defaults = 0, LostPins = 0, FailedLinks = 0, Unsupported = 0;

		static int32 Opcode(FRJ Instruction) { return Instruction.GetInt(TEXT("OpCode"), INDEX_NONE); }
		static bool IsExecute(int32 Op) { return (Op >= 0 && Op <= 64) || Op == int32(ERigVMOpCode::Execute); }

		void CreateUnit(int32 Index)
		{
			const FRJ Instruction = Instructions[Index];
			if (!IsExecute(Opcode(Instruction))) return;
			const FString Name = Names[Instruction.GetInt(TEXT("FunctionIndex"), INDEX_NONE)].AsString();
			const FRigVMFunction* Function = FRigVMRegistry::Get().FindFunction(*Name);
			URigVMNode* Node = nullptr;
			const FVector2D Position(440.0 * (Index % 10), 450.0 * (Index / 10));
			if (Function && Function->Struct)
				Node = Controller->AddUnitNode(Function->Struct, Function->GetMethodName(), Position, {}, false);
			else if (const FRigVMTemplate* Template = Function ? Function->GetTemplate() : nullptr)
			{
				for (int32 P = 0; P < Template->NumPermutations(); ++P)
				{
					if (Template->GetPermutation(P) != Function) continue;
					URigVMTemplateNode* Candidate = Controller->AddTemplateNode(Template->GetNotation(), Position, {}, false);
					if (Candidate && Controller->FullyResolveTemplateNode(Candidate, P, false)) Node = Candidate;
					else if (Candidate) Controller->RemoveNodes({ Candidate }, false);
					break;
				}
			}
			if (Node) Units[Index] = { Node, Function };
			else Missing.Add(Name.IsEmpty() ? TEXT("<unknown>") : Name);
		}

		FAddress Address(FRJ Operand) const
		{
			FAddress A{ int32(Operand.GetInt(TEXT("MemoryType"), INDEX_NONE)), int32(Operand.GetInt(TEXT("RegisterIndex"), INDEX_NONE)), {} };
			const int32 Offset = Operand.GetInt(TEXT("RegisterOffset"), INDEX_NONE);
			const FRJ Paths = A.Bank == 0 ? Work.Paths : A.Bank == 1 ? Literal.Paths : A.Bank == 2 ? ExternalPaths : FRJ();
			if (Offset >= 0 && Offset != MAX_uint16)
			{
				if (!(Offset < Paths.Num())) return {};
				A.Path = Paths[Offset].GetString(TEXT("SegmentPath"));
				if (A.Path.IsEmpty()) return {};
			}
			return A;
		}

		static bool Under(const FString& Path, const FString& Parent)
		{
			return Parent.IsEmpty() || Path == Parent || Path.StartsWith(Parent + TEXT("."));
		}

		void Write(FRegisterState& Memory, const FAddress& A, FRigValue Value)
		{
			if (A.Bank != 0 || A.Register < 0) return;
			for (auto It = Memory.CreateIterator(); It; ++It)
				if (It.Key().Bank == A.Bank && It.Key().Register == A.Register && Under(It.Key().Path, A.Path)) It.RemoveCurrent();
			// Keep an empty write too: a missing producer must not fall back to a stale value.
			Memory.Add(A, MoveTemp(Value));
		}

		FRigValue Read(const FRegisterState& Memory, FAddress A)
		{
			const FString Path = A.Path;
			for (;;)
			{
				if (const FRigValue* Value = Memory.Find(A))
				{
					FRigValue Slice = *Value;
					const FString Suffix = A.Path == Path ? FString() : Path.Mid(A.Path.IsEmpty() ? 0 : A.Path.Len() + 1);
					if (!Suffix.IsEmpty()) Slice.Path += Slice.Path.IsEmpty() ? Suffix : TEXT(".") + Suffix;
					return Slice;
				}
				if (A.Path.IsEmpty()) break;
				int32 Dot;
				A.Path = A.Path.FindLastChar('.', Dot) ? A.Path.Left(Dot) : FString();
			}
			if (A.Bank == 1) return { {}, Literal.Read(A.Register), Path, {} };
			if (A.Bank == 0) return { {}, Work.Read(A.Register), Path, {} };
			if (A.Bank == 2 && External.IsValidIndex(A.Register) && External[A.Register].IsValid())
			{
				const FRigVMExternalVariable& Var = External[A.Register];
				URigVMVariableNode*& Getter = Getters.FindOrAdd(A.Register);
				if (!Getter) Getter = Controller->AddVariableNode(Var.Name, Var.GetExtendedCPPType().ToString(), Var.TypeObject,
					true, {}, FVector2D(-400, 220.0 * A.Register), {}, false);
				if (Getter)
					if (URigVMPin* Pin = Getter->FindPin(TEXT("Value"))) return { Pin->GetPinPath(), {}, Path, {} };
			}
			return {};
		}

		bool Link(const FString& Source, const FString& Target)
		{
			if (Source.IsEmpty() || Target.IsEmpty()) return false;
			if (!Model->FindPin(Source) || !Model->FindPin(Target) || !Controller->AddLink(Source, Target, false, false, ERigVMPinDirection::Output, true))
			{
				++FailedLinks;
				return false;
			}
			return true;
		}

		bool Apply(URigVMNode& Node, const FString& PinName, const FRigValue& Value)
		{
			URigVMPin* Pin = Node.FindPin(PinName);
			if (!Pin || !Value) return false;
			if (!Value.Pin.IsEmpty()) return Link(Value.Path.IsEmpty() ? Value.Pin : Value.Pin + TEXT(".") + Value.Path, Pin->GetPinPath());
			FString Text = Value.Text;
			if (const FRJ Json = ReadPath(Value.Json, Value.Path))
			{
				const URigVMUnitNode* Unit = Cast<URigVMUnitNode>(&Node);
				if (FProperty* Property = PinProperty(Unit ? Unit->GetScriptStruct() : nullptr, Pin))
				{
					void* Data = FMemory::Malloc(Property->GetSize(), Property->GetMinAlignment());
					Property->InitializeValue(Data);
					RefractionApplyValue(Ctx.Session, &Ctx.Package, Property, Data, Json, &Blueprint);
					Property->ExportTextItem_Direct(Text, Data, nullptr, &Blueprint, PPF_Delimited);
					Property->DestroyValue(Data);
					FMemory::Free(Data);
				}
				else if (Json.IsString()) Text = Json.Str();
				else if (Json.IsNumber()) Text = Json.AsString();
				else if (Json.IsBool()) Text = Json.Bool() ? TEXT("True") : TEXT("False");
			}
			if (Text.IsEmpty()) return false;
			if (Pin->GetDefaultValue() != Text && !Controller->SetPinDefaultValue(Pin->GetPinPath(), Text, true, false, false, false, false)) return false;
			++Defaults;
			return true;
		}

		static FString ExecutionPin(URigVMNode& Node, bool bOutput)
		{
			const ERigVMPinDirection Direction = bOutput ? ERigVMPinDirection::Output : ERigVMPinDirection::Input;
			for (const URigVMPin* Pin : Node.GetPins())
				if (Pin->IsExecuteContext() && (Pin->GetDirection() == Direction || Pin->GetDirection() == ERigVMPinDirection::IO)) return Pin->GetPinPath();
			return {};
		}

		void Execute(const FUnit& Unit, FRJ Args, FRegisterState& Memory, FString& Exec)
		{
			URigVMNode& Node = *Unit.Node;
			const FString In = ExecutionPin(Node, false);
			if (Node.GetEventName().IsNone() && !In.IsEmpty()) Link(Exec, In);
			const FString Out = ExecutionPin(Node, true);
			if (!Out.IsEmpty()) Exec = Out;
			const TArray<FRigVMFunctionArgument>& Declared = Unit.Function->GetArguments();
			if (Args.Num() != Declared.Num()) ++Unsupported;
			TArray<TPair<FAddress, FRigValue>> Outputs;
			for (int32 I = 0; I < FMath::Min(Args.Num(), Declared.Num()); ++I)
			{
				const FString Name = Declared[I].Name;
				URigVMPin* Pin = Node.FindPin(Name);
				if (!Pin) { ++LostPins; continue; }
				if (Pin->IsExecuteContext() || Pin->GetDirection() == ERigVMPinDirection::Hidden) continue;
				const FAddress A = Address(Args[I]);
				if (Pin->GetDirection() != ERigVMPinDirection::Output)
				{
					const FRigValue Value = Read(Memory, A);
					if (Value && !Apply(Node, Name, Value)) ++LostPins;
					for (const auto& Pair : Memory)
					{
						const FAddress& Child = Pair.Key;
						if (Child.Bank != A.Bank || Child.Register != A.Register || Child.Path == A.Path || !Under(Child.Path, A.Path)) continue;
						const FString Subpin = Name + TEXT(".") + Child.Path.Mid(A.Path.IsEmpty() ? 0 : A.Path.Len() + 1);
						if (Pair.Value && !Apply(Node, Subpin, Pair.Value)) ++LostPins;
					}
				}
				if (Pin->GetDirection() == ERigVMPinDirection::Output || Pin->GetDirection() == ERigVMPinDirection::IO)
					Outputs.Emplace(A, FRigValue{ Pin->GetPinPath(), {}, {}, {} });
			}
			for (auto& Pair : Outputs) Write(Memory, Pair.Key, MoveTemp(Pair.Value));
		}

		void Walk(int32 Start, int32 End, FString Exec, FRegisterState& Memory, int32 Depth)
		{
			if (Depth > 32) { ++Unsupported; return; }
			URigVMNode* BlockOwner = nullptr;
			for (int32 I = Start; I < End; ++I)
			{
				const FRJ Instruction = Instructions[I];
				const int32 Op = Opcode(Instruction);
				if (IsExecute(Op))
				{
					const FUnit& Unit = Units[I];
					BlockOwner = Unit.Node && !Unit.Node->GetControlFlowBlocks().IsEmpty() ? Unit.Node : nullptr;
					if (Unit.Node) Execute(Unit, Instruction.Get(TEXT("Arguments")), Memory, Exec);
				}
				else if (Op == int32(ERigVMOpCode::Copy))
				{
					const FAddress Target = Address(Instruction.Get(TEXT("Target")));
					const FRigValue Value = Read(Memory, Address(Instruction.Get(TEXT("Source"))));
					if (Target.Bank == 0) Write(Memory, Target, Value);
					else ++Unsupported;
				}
				else if (Op == int32(ERigVMOpCode::BoolFalse) || Op == int32(ERigVMOpCode::BoolTrue))
					Write(Memory, Address(Instruction.Get(TEXT("Arg"))), { {}, {}, {}, Op == int32(ERigVMOpCode::BoolTrue) ? TEXT("True") : TEXT("False") });
				else if (Op == int32(ERigVMOpCode::JumpToBranch) && BlockOwner)
				{
					const FRJ Branches = Code.Get(TEXT("BranchInfos"));
					int32 Last = I;
					const int32 FirstBranch = Instruction.GetInt(TEXT("FirstBranchInfoIndex"), INDEX_NONE);
					for (int32 B = FirstBranch; B >= 0 && B < Branches.Num(); ++B)
					{
						const FRJ Branch = Branches[B];
						if (Branch.GetInt(TEXT("InstructionIndex"), INDEX_NONE) != I) break;
						const int32 First = Branch.GetInt(TEXT("FirstInstruction"), INDEX_NONE);
						const int32 Stop = Branch.GetInt(TEXT("LastInstruction"), INDEX_NONE);
						if (First <= I || First > End || Stop >= End || Stop < First - 1) { ++Unsupported; continue; }
						Last = FMath::Max(Last, Stop);
						const FString Label = Branch.GetString(TEXT("Label"));
						URigVMPin* Pin = BlockOwner->FindPin(Label);
						if (!Pin || !Pin->IsExecuteContext()) { ++Unsupported; continue; }
						if (Label == TEXT("Completed"))
						{
							Exec = Pin->GetPinPath();
							Walk(First, Stop + 1, Exec, Memory, Depth + 1);
						}
						else
						{
							FRegisterState BranchMemory = Memory;
							Walk(First, Stop + 1, Pin->GetPinPath(), BranchMemory, Depth + 1);
						}
					}
					if (Last == I) ++Unsupported;
					I = Last;
					BlockOwner = nullptr;
				}
				else if (Op == int32(ERigVMOpCode::Exit)) Exec.Reset();
				else if (Op != int32(ERigVMOpCode::Zero) && Op != int32(ERigVMOpCode::JumpBackward)) ++Unsupported;
			}
		}
	};
}

void RefractionRig::RestoreGraph(FBuildContext& Ctx, UControlRigBlueprint& Blueprint, FRJ VM)
{
	FGraphReader(Ctx, Blueprint, VM).Build();
}
