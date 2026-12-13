// Blueprint graphs rebuilt from compiled Kismet bytecode.
//
// A cooked blueprint keeps its logic only as script: one function per blueprint
// function, and one "ubergraph" holding every event, each event a small stub
// that copies its parameters into the ubergraph's frame and jumps to an offset
// in it. Reading the script statement by statement from each entry point gives
// back the graph: a call becomes a call node, a conditional jump a branch, a
// pushed execution address a sequence, a latent call's resume address the
// node's completion pin. Compiler temporaries (CallFunc_X_ReturnValue and
// friends) are written once and read later, so a temporary stands for the pin
// that produced it. Temporaries written more than once (loop counters, macro
// state) become real variables so the graph keeps its meaning.
//
// What the compiler accepts is kept; a node it rejects is taken out with the
// execution flowing past it, so a partly understood graph still compiles.

#include "Builders/BytecodeGraphs.h"
#include "Builders/BuilderUtils.h"
#include "AnimGraphNode_Base.h"
#include "AnimationTransitionGraph.h"
#include "K2Node_TransitionRuleGetter.h"
#include "Animation/AnimInstance.h"
#include "AnimGraphNode_BlendListByInt.h"
#include "UObject/CoreRedirects.h"

DEFINE_LOG_CATEGORY_STATIC(LogRefractionGraphs, Log, All);
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Kismet/KismetMathLibrary.h"
#include "K2Node_AddDelegate.h"
#include "K2Node_BreakStruct.h"
#include "K2Node_CallArrayFunction.h"
#include "K2Node_CallDelegate.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CallParentFunction.h"
#include "K2Node_ClearDelegate.h"
#include "K2Node_ComponentBoundEvent.h"
#include "K2Node_CreateDelegate.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_DynamicCast.h"
#include "K2Node_Event.h"
#include "K2Node_ExecutionSequence.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_GetArrayItem.h"
#include "K2Node_IfThenElse.h"
#include "K2Node_MakeArray.h"
#include "K2Node_Message.h"
#include "K2Node_RemoveDelegate.h"
#include "K2Node_Select.h"
#include "K2Node_Self.h"
#include "K2Node_SetFieldsInStruct.h"
#include "K2Node_MakeStruct.h"
#include "Kismet2/CompilerResultsLog.h"
#include "EdGraphToken.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"

namespace
{
	using namespace RefractionUtil;

	/** What an expression evaluates to: a pin, the blueprint itself, or a literal. */
	struct FValue
	{
		UEdGraphPin* Pin = nullptr;
		bool bSelf = false;
		bool bLiteral = false;
		bool bText = false;
		FString Literal;
		UObject* Object = nullptr;

		bool IsSet() const { return Pin || bSelf || bLiteral; }
		static FValue Of(UEdGraphPin* P) { FValue V; V.Pin = P; return V; }
		static FValue Lit(const FString& S) { FValue V; V.bLiteral = true; V.Literal = S; return V; }
	};

	FString Token(FRJ E) { return E.GetString(TEXT("Token")); }

	bool IsCall(const FString& T)
	{
		return T == TEXT("EX_FinalFunction") || T == TEXT("EX_VirtualFunction") || T == TEXT("EX_LocalFinalFunction")
			|| T == TEXT("EX_LocalVirtualFunction") || T == TEXT("EX_CallMath");
	}

	bool IsLet(const FString& T)
	{
		return T == TEXT("EX_Let") || T == TEXT("EX_LetBool") || T == TEXT("EX_LetObj") || T == TEXT("EX_LetWeakObjPtr")
			|| T == TEXT("EX_LetDelegate") || T == TEXT("EX_LetMulticastDelegate");
	}

	bool IsLocal(const FString& T) { return T == TEXT("EX_LocalVariable") || T == TEXT("EX_LocalOutVariable"); }

	/** Compiler temporaries: written by the generated code, never declared by the author. */
	bool IsTemporary(const FString& Name)
	{
		return Name.StartsWith(TEXT("CallFunc_")) || Name.StartsWith(TEXT("K2Node_")) || Name.StartsWith(TEXT("Temp_"));
	}

	/** "Type'Outer:Name'" -> "Name". */
	FString LeafName(const FString& ObjectName)
	{
		FString Inner = ObjectName;
		int32 Quote;
		if (Inner.FindChar('\'', Quote)) Inner = Inner.Mid(Quote + 1).LeftChop(1);
		int32 Sep;
		if (Inner.FindLastChar(':', Sep) || Inner.FindLastChar('.', Sep)) Inner = Inner.Mid(Sep + 1);
		return Inner;
	}

	/**
	 * Name of a property pointer: {"Owner","Property":{"Name"}} or {"Path":[...]} (UE4.25+);
	 * the property itself {"Type","Name"} or a reference {"ObjectName":"Type'Outer:Name'"} (older).
	 */
	FString PropertyName(FRJ Pointer)
	{
		if (FRJ P = Pointer.Get(TEXT("Property"))) return P.GetString(TEXT("Name"));
		const FRJ Path = Pointer.Get(TEXT("Path"));
		if (Path.Num() > 0) return Path[Path.Num() - 1].AsString();
		if (Pointer.IsObject())
		{
			if (FRJ Name = Pointer.Get(TEXT("Name")); Name.IsString()) return Name.AsString();
			if (FRJ Object = Pointer.Get(TEXT("ObjectName")); Object.IsString()) return LeafName(Object.AsString());
		}
		return FString();
	}

	FString Number(double V) { return FString::SanitizeFloat(V); }

	UEdGraphPin* ExecIn(UEdGraphNode* N) { return N ? N->FindPin(UEdGraphSchema_K2::PN_Execute, EGPD_Input) : nullptr; }
	UEdGraphPin* ExecOut(UEdGraphNode* N) { return N ? N->FindPin(UEdGraphSchema_K2::PN_Then, EGPD_Output) : nullptr; }

	/** State shared by every graph of one blueprint. */
	struct FShared
	{
		FBuildContext& Ctx;
		UBlueprint* BP;
		UClass* Class;
		const UEdGraphSchema_K2* K2;
		TArray<UEdGraphNode*> Created;
		TMap<FString, int32> Unsupported; // what could not be rebuilt -> times
		int32 FailedLinks = 0;
		FRJ Defaults; // properties of the cooked class defaults object, read on first use
	};

	UAnimGraphNode_Base* AnimTarget(FRJ E, const TMap<FString, UAnimGraphNode_Base*>& AnimNodes);

	/** One graph being read back from one compiled function. */
	class FBytecodeGraph
	{
	public:
		FBytecodeGraph(FShared& InShared, UEdGraph* InGraph, FRJ InCode, bool bInUbergraph, const FString& InFunctionName)
			: S(InShared), Graph(InGraph), Code(InCode), bUbergraph(bInUbergraph), FunctionName(InFunctionName)
		{
			for (int32 I = 0; I < Code.Num(); ++I) At.Add((int32)Code[I].GetInt(TEXT("StatementIndex"), -1), I);
		}

		TMap<FString, FValue> Temps;
		TMap<FString, UEdGraphPin*> Params;
		TSet<FString> OutParams;
		TSet<FString> PromotedLocals;   // function locals (declared or promoted)
		TSet<FString> PromotedMembers;  // ubergraph temporaries promoted to members
		TSet<FString> Missed;           // temporaries read on a path that never wrote them
		UK2Node_FunctionEntry* Entry = nullptr;
		UK2Node_FunctionResult* Result = nullptr;
		/** Anim nodes by cooked member name: assignments to their members feed their input pins. */
		const TMap<FString, UAnimGraphNode_Base*>* AnimNodes = nullptr;
		/** Cooked anim node members in class order: UE4 compiled code names asset players by
		 * their position counted from the end of this list. */
		const TArray<FString>* AnimOrder = nullptr;
		int32 AnimInputs = 0;

		/** Rebuilds execution from Offset onwards; returns the first node's execution input. */
		UEdGraphPin* Walk(int32 Start, TMap<FString, FValue> Outs, int32 Column)
		{
			const int32 Lane = NextLane++;
			UEdGraphPin* First = nullptr;
			UEdGraphPin* Prev = nullptr;
			TArray<int32> Passed;
			auto Arrive = [&](UEdGraphPin* In)
			{
				for (int32 P : Passed) Memo.Add(P, In);
				Passed.Reset();
				if (!First) First = In;
				if (Prev) Link(Prev, In);
			};

			int32 Off = Start;
			for (int32 Guard = 0; Guard < 100000; ++Guard)
			{
				if (UEdGraphPin** Known = Memo.Find(Off))
				{
					if (*Known) Arrive(*Known);
					break;
				}
				const int32* Index = At.Find(Off);
				if (!Index) break;
				const FRJ Statement = Code[*Index];
				const int32 Next = *Index + 1 < Code.Num() ? (int32)Code[*Index + 1].GetInt(TEXT("StatementIndex"), -1) : INDEX_NONE;

				CurrentOuts = &Outs;
				FPlaced P = Place(Statement, *Index, Next);
				CurrentOuts = nullptr;
				for (UEdGraphNode* N : P.Chained)
				{
					N->NodePosX = Column++ * 360;
					N->NodePosY = Lane * 260;
				}
				if (P.In)
				{
					if (!P.bNoMemo) Memo.Add(Off, P.In);
					Arrive(P.In);
					Prev = P.Out;
				}
				else
				{
					Passed.Add(Off);
				}
				for (FLater& L : P.Later)
				{
					if (UEdGraphPin* Target = Walk(L.Offset, L.Outs, Column)) if (L.Pin) Link(L.Pin, Target);
				}
				if (P.bEnds || P.Next == INDEX_NONE) break;
				Off = P.Next;
			}
			return First;
		}

		int32 NextLane = 0;

	private:
		struct FLater { UEdGraphPin* Pin; int32 Offset; TMap<FString, FValue> Outs; };
		struct FPlaced
		{
			UEdGraphPin* In = nullptr;
			UEdGraphPin* Out = nullptr;
			UEdGraphNode* Node = nullptr;
			bool bEnds = false;
			bool bNoMemo = false;
			int32 Next = INDEX_NONE;
			TArray<FLater> Later;
			TArray<UEdGraphNode*> Chained;
		};

		FShared& S;
		UEdGraph* Graph;
		FRJ Code;
		bool bUbergraph;
		FString FunctionName;
		TMap<int32, int32> At;
		TMap<int32, UEdGraphPin*> Memo;
		TMap<FString, FValue>* CurrentOuts = nullptr;

		// Per statement: impure nodes in the order they must run, and where a latent call resumes.
		TArray<UEdGraphNode*> Impure;
		UEdGraphPin* LatentPin = nullptr;
		int32 LatentResume = INDEX_NONE;

		void Unsupported(const FString& What) { S.Unsupported.FindOrAdd(What)++; }

		template <class T>
		T* Make(TFunctionRef<void(T*)> Setup, UClass* NodeClass = T::StaticClass())
		{
			FGraphNodeCreator<T> Creator(*Graph);
			T* Node = Creator.CreateNode(false, NodeClass);
			Setup(Node);
			Creator.Finalize();
			S.Created.Add(Node);
			return Node;
		}

		void Discard(UEdGraphNode* N)
		{
			S.Created.Remove(N);
			N->BreakAllNodeLinks();
			Graph->RemoveNode(N);
		}

		/**
		 * A value the compiled code used as another type: an enum (byte) read as an int (a blend by
		 * enum rebuilt as a blend by int), or an object as one of its subclasses (a variable whose
		 * declared class this engine no longer has). Returns the converted output, or null.
		 */
		UEdGraphPin* Convert(UEdGraphPin* From, UEdGraphPin* To)
		{
			const FName FromCat = From->PinType.PinCategory, ToCat = To->PinType.PinCategory;
			if (From->Direction != EGPD_Output || To->Direction != EGPD_Input || From->PinType.IsContainer() || To->PinType.IsContainer()) return nullptr;
			if (FromCat == UEdGraphSchema_K2::PC_Byte && ToCat == UEdGraphSchema_K2::PC_Int)
			{
				UFunction* F = UKismetMathLibrary::StaticClass()->FindFunctionByName(GET_FUNCTION_NAME_CHECKED(UKismetMathLibrary, Conv_ByteToInt));
				if (!F) return nullptr;
				UK2Node_CallFunction* N = Make<UK2Node_CallFunction>([&](UK2Node_CallFunction* C) { C->SetFromFunction(F); });
				UEdGraphPin* In = nullptr;
				for (UEdGraphPin* Pin : N->Pins) if (Pin->Direction == EGPD_Input && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Byte) In = Pin;
				// An enum pin does not connect to a plain byte: the byte reads its value directly.
				if (In && S.K2->TryCreateConnection(From, In)) return N->GetReturnValuePin();
				Discard(N);
				return nullptr;
			}
			if (FromCat == UEdGraphSchema_K2::PC_Object && ToCat == UEdGraphSchema_K2::PC_Object)
			{
				UClass* FromClass = Cast<UClass>(From->PinType.PinSubCategoryObject.Get());
				UClass* ToClass = Cast<UClass>(To->PinType.PinSubCategoryObject.Get());
				if (!ToClass || (FromClass && !ToClass->IsChildOf(FromClass))) return nullptr;
				UK2Node_DynamicCast* N = Make<UK2Node_DynamicCast>([&](UK2Node_DynamicCast* C) { C->TargetType = ToClass; C->SetPurity(true); });
				if (S.K2->TryCreateConnection(From, N->GetCastSourcePin())) return N->GetCastResultPin();
				Discard(N);
				return nullptr;
			}
			return nullptr;
		}

		void Link(UEdGraphPin* From, UEdGraphPin* To)
		{
			if (!From || !To) return;
			// The schema allows it, but a wire between graphs never compiles.
			if (From->GetOwningNode()->GetGraph() != To->GetOwningNode()->GetGraph()) { ++S.FailedLinks; return; }
			if (S.K2->TryCreateConnection(From, To)) return;
			// Conversions the compiled code did without a node.
			if (UEdGraphPin* Converted = Convert(From, To)) if (S.K2->TryCreateConnection(Converted, To)) return;
			++S.FailedLinks;
			const FPinConnectionResponse Why = S.K2->CanCreateConnection(From, To);
			UE_LOG(LogRefractionGraphs, Verbose, TEXT("link refused %s.%s (%s %s) -> %s.%s (%s %s): %s"),
				*From->GetOwningNode()->GetName(), *From->PinName.ToString(), *From->PinType.PinCategory.ToString(), *GetNameSafe(From->PinType.PinSubCategoryObject.Get()),
				*To->GetOwningNode()->GetName(), *To->PinName.ToString(), *To->PinType.PinCategory.ToString(), *GetNameSafe(To->PinType.PinSubCategoryObject.Get()),
				*Why.Message.ToString());
		}

		/** Puts a value into an input pin: a wire, the default value, or nothing for self. */
		void Give(const FValue& V, UEdGraphPin* Pin)
		{
			if (!Pin || !V.IsSet()) return;
			if (V.Pin)
			{
				Link(V.Pin, Pin);
				return;
			}
			if (V.bSelf)
			{
				if (Pin->PinName == UEdGraphSchema_K2::PN_Self || Pin->bHidden) return;
				UK2Node_Self* Self = Make<UK2Node_Self>([](UK2Node_Self*) {});
				Link(Self->FindPin(UEdGraphSchema_K2::PN_Self), Pin);
				return;
			}
			if (Pin->bHidden || Pin->PinName == UEdGraphSchema_K2::PN_Self) return;
			const FName Category = Pin->PinType.PinCategory;
			if (V.Object && (Category == UEdGraphSchema_K2::PC_Object || Category == UEdGraphSchema_K2::PC_Class || Category == UEdGraphSchema_K2::PC_Interface))
			{
				if (!V.Object->HasAnyFlags(RF_ClassDefaultObject)) Pin->DefaultObject = V.Object;
				return;
			}
			if (V.Object && (Category == UEdGraphSchema_K2::PC_SoftObject || Category == UEdGraphSchema_K2::PC_SoftClass))
			{
				Pin->DefaultValue = V.Object->GetPathName();
				return;
			}
			if (V.bText || Category == UEdGraphSchema_K2::PC_Text)
			{
				Pin->DefaultTextValue = FText::AsCultureInvariant(V.Literal);
				return;
			}
			FString Literal = V.Literal;
			if (UEnum* Enum = Cast<UEnum>(Pin->PinType.PinSubCategoryObject.Get()); Enum && Literal.IsNumeric())
			{
				Literal = Enum->GetNameStringByValue(FCString::Atoi64(*Literal));
			}
			if (Literal.IsEmpty() && Pin->PinType.IsContainer()) return;
			S.K2->TrySetDefaultValue(*Pin, Literal, false);
		}

		/** The class an object value is known to have. */
		UClass* ClassOf(const FValue& V) const
		{
			if (V.bSelf) return S.Class;
			if (V.Pin)
			{
				if (V.Pin->PinType.PinSubCategory == UEdGraphSchema_K2::PSC_Self) return S.Class;
				return Cast<UClass>(V.Pin->PinType.PinSubCategoryObject.Get());
			}
			if (V.Object) return V.Object->HasAnyFlags(RF_ClassDefaultObject) ? V.Object->GetClass() : V.Object->GetClass();
			return nullptr;
		}

		UObject* Resolve(FRJ Ref) { return Ref.IsObject() ? S.Ctx.Session.ResolveReference(Ref, &S.Ctx.Package) : nullptr; }

		// ------------------------------------------------------------------ literals

		FString SpellStruct(UScriptStruct* Struct, FRJ Props)
		{
			TArray<FString> Parts;
			int32 I = 0;
			for (TFieldIterator<FProperty> It(Struct); It; ++It)
			{
				for (int32 A = 0; A < It->ArrayDim; ++A, ++I)
				{
					if (I >= Props.Num()) break;
					const FString V = Spell(*It, Props[I]);
					if (V.IsEmpty()) continue;
					Parts.Add(It->ArrayDim > 1 ? FString::Printf(TEXT("%s[%d]=%s"), *It->GetName(), A, *V) : FString::Printf(TEXT("%s=%s"), *It->GetName(), *V));
				}
			}
			return TEXT("(") + FString::Join(Parts, TEXT(",")) + TEXT(")");
		}

		/** A literal as the property's export text, or empty when it isn't a literal. */
		FString Spell(FProperty* Prop, FRJ E)
		{
			const FString T = Token(E);
			const FRJ V = E.Get(TEXT("Value"));
			if (T == TEXT("EX_True")) return TEXT("True");
			if (T == TEXT("EX_False")) return TEXT("False");
			if (T == TEXT("EX_FloatConst") || T == TEXT("EX_DoubleConst")) return Number(V.AsDouble());
			if (T == TEXT("EX_IntConst") || T == TEXT("EX_Int64Const") || T == TEXT("EX_UInt64Const") || T == TEXT("EX_IntConstByte") || T == TEXT("EX_SkipOffsetConst") || T == TEXT("EX_ByteConst"))
			{
				UEnum* Enum = nullptr;
				if (FByteProperty* B = CastField<FByteProperty>(Prop)) Enum = B->Enum;
				if (FEnumProperty* EP = CastField<FEnumProperty>(Prop)) Enum = EP->GetEnum();
				if (Enum) return Enum->GetNameStringByValue(V.AsInt());
				return FString::Printf(TEXT("%lld"), V.AsInt());
			}
			if (T == TEXT("EX_NameConst") || T == TEXT("EX_StringConst") || T == TEXT("EX_UnicodeStringConst")) return FString::Printf(TEXT("\"%s\""), *V.AsString().ReplaceCharWithEscapedChar());
			if (T == TEXT("EX_TextConst")) return FString::Printf(TEXT("INVTEXT(\"%s\")"), *V.GetString(TEXT("SourceString")).ReplaceCharWithEscapedChar());
			if (T == TEXT("EX_NoObject") || T == TEXT("EX_NoInterface")) return TEXT("None");
			if (T == TEXT("EX_ObjectConst"))
			{
				UObject* O = Resolve(V);
				return O ? FString::Printf(TEXT("\"%s\""), *O->GetPathName()) : FString();
			}
			if (T == TEXT("EX_VectorConst") || T == TEXT("EX_Vector3fConst")) return FString::Printf(TEXT("(X=%s,Y=%s,Z=%s)"), *Number(V.GetDouble(TEXT("X"))), *Number(V.GetDouble(TEXT("Y"))), *Number(V.GetDouble(TEXT("Z"))));
			if (T == TEXT("EX_RotationConst")) return FString::Printf(TEXT("(Pitch=%s,Yaw=%s,Roll=%s)"), *Number(V.GetDouble(TEXT("Pitch"))), *Number(V.GetDouble(TEXT("Yaw"))), *Number(V.GetDouble(TEXT("Roll"))));
			if (T == TEXT("EX_StructConst"))
			{
				FStructProperty* SP = CastField<FStructProperty>(Prop);
				UScriptStruct* Struct = SP ? SP->Struct.Get() : Cast<UScriptStruct>(Resolve(E.Get(TEXT("Struct"))));
				return Struct ? SpellStruct(Struct, E.Get(TEXT("Properties"))) : FString();
			}
			return FString();
		}

		FValue Constant(FRJ E, const FString& T)
		{
			const FRJ V = E.Get(TEXT("Value"));
			if (T == TEXT("EX_True")) return FValue::Lit(TEXT("true"));
			if (T == TEXT("EX_False")) return FValue::Lit(TEXT("false"));
			if (T == TEXT("EX_IntConst") || T == TEXT("EX_Int64Const") || T == TEXT("EX_UInt64Const") || T == TEXT("EX_ByteConst") || T == TEXT("EX_IntConstByte") || T == TEXT("EX_SkipOffsetConst"))
			{
				return FValue::Lit(FString::Printf(TEXT("%lld"), V.AsInt()));
			}
			if (T == TEXT("EX_IntZero")) return FValue::Lit(TEXT("0"));
			if (T == TEXT("EX_IntOne")) return FValue::Lit(TEXT("1"));
			if (T == TEXT("EX_FloatConst") || T == TEXT("EX_DoubleConst")) return FValue::Lit(Number(V.AsDouble()));
			if (T == TEXT("EX_StringConst") || T == TEXT("EX_UnicodeStringConst") || T == TEXT("EX_NameConst")) return FValue::Lit(V.AsString());
			if (T == TEXT("EX_TextConst"))
			{
				FValue Out = FValue::Lit(V.IsObject() ? V.GetString(TEXT("SourceString")) : V.AsString());
				Out.bText = true;
				return Out;
			}
			if (T == TEXT("EX_ObjectConst") || T == TEXT("EX_SoftObjectConst"))
			{
				FValue Out = FValue::Lit(FString());
				Out.Object = V.IsObject() ? Resolve(V) : nullptr;
				return Out;
			}
			if (T == TEXT("EX_NoObject") || T == TEXT("EX_NoInterface") || T == TEXT("EX_ArrayConst") || T == TEXT("EX_SetConst") || T == TEXT("EX_MapConst"))
			{
				return FValue::Lit(FString());
			}
			if (T == TEXT("EX_VectorConst") || T == TEXT("EX_Vector3fConst"))
			{
				return FValue::Lit(FString::Printf(TEXT("%s,%s,%s"), *Number(V.GetDouble(TEXT("X"))), *Number(V.GetDouble(TEXT("Y"))), *Number(V.GetDouble(TEXT("Z")))));
			}
			if (T == TEXT("EX_RotationConst"))
			{
				return FValue::Lit(FString::Printf(TEXT("%s,%s,%s"), *Number(V.GetDouble(TEXT("Pitch"))), *Number(V.GetDouble(TEXT("Yaw"))), *Number(V.GetDouble(TEXT("Roll")))));
			}
			if (T == TEXT("EX_TransformConst"))
			{
				const FRJ R = V.Get(TEXT("Rotation")), L = V.Get(TEXT("Translation")), Sc = V.Get(TEXT("Scale3D"));
				return FValue::Lit(FString::Printf(TEXT("(Rotation=(X=%s,Y=%s,Z=%s,W=%s),Translation=(X=%s,Y=%s,Z=%s),Scale3D=(X=%s,Y=%s,Z=%s))"),
					*Number(R.GetDouble(TEXT("X"))), *Number(R.GetDouble(TEXT("Y"))), *Number(R.GetDouble(TEXT("Z"))), *Number(R.GetDouble(TEXT("W"), 1.0)),
					*Number(L.GetDouble(TEXT("X"))), *Number(L.GetDouble(TEXT("Y"))), *Number(L.GetDouble(TEXT("Z"))),
					*Number(Sc.GetDouble(TEXT("X"), 1.0)), *Number(Sc.GetDouble(TEXT("Y"), 1.0)), *Number(Sc.GetDouble(TEXT("Z"), 1.0))));
			}
			if (T == TEXT("EX_StructConst"))
			{
				UScriptStruct* Struct = Cast<UScriptStruct>(Resolve(E.Get(TEXT("Struct"))));
				return Struct ? FValue::Lit(SpellStruct(Struct, E.Get(TEXT("Properties")))) : FValue();
			}
			return FValue();
		}

		// ------------------------------------------------------------------ variables

		UK2Node_VariableGet* GetLocal(const FString& Name)
		{
			FGuid Guid;
			if (Entry) for (const FBPVariableDescription& D : Entry->LocalVariables) if (D.VarName == FName(*Name)) Guid = D.VarGuid;
			return Make<UK2Node_VariableGet>([&](UK2Node_VariableGet* N) { N->VariableReference.SetLocalMember(FName(*Name), FunctionName, Guid); });
		}

		FValue ReadLocal(FRJ Pointer)
		{
			const FString Name = PropertyName(Pointer);
			if (const FValue* T = Temps.Find(Name)) return *T;
			if (UEdGraphPin** P = Params.Find(Name)) return FValue::Of(*P);
			if (CurrentOuts) if (const FValue* O = CurrentOuts->Find(Name)) return *O;
			if (PromotedLocals.Contains(Name)) return FValue::Of(GetLocal(Name)->GetValuePin());
			if (PromotedMembers.Contains(Name))
			{
				UK2Node_VariableGet* N = Make<UK2Node_VariableGet>([&](UK2Node_VariableGet* G) { G->VariableReference.SetSelfMember(FName(*Name)); });
				return FValue::Of(N->GetValuePin());
			}
			Missed.Add(Name); // written on another path (another event, before a latent resume)
			return FValue();
		}

		/** Owner class of a "Path" property pointer, or the class an object value has. */
		/** What declares a member: its resolved owner, or for an older "Type'Owner:Name'" reference to a native member, that owner. */
		UStruct* DeclaringStruct(FRJ Pointer)
		{
			if (UStruct* Owner = Cast<UStruct>(Resolve(Pointer.Get(TEXT("ResolvedOwner"))))) return Owner;
			const FString Object = Pointer.GetString(TEXT("ObjectName"));
			const FString Package = Pointer.GetString(TEXT("ObjectPath"));
			int32 Quote, Colon;
			if (!Package.StartsWith(TEXT("/Script/")) || !Object.FindChar('\'', Quote) || !Object.FindLastChar(':', Colon) || Colon < Quote) return nullptr;
			const FString Owner = Object.Mid(Quote + 1, Colon - Quote - 1);
			return FindObject<UStruct>(nullptr, *(Package + TEXT(".") + Owner));
		}

		UClass* OwnerOf(FRJ Pointer, const FValue* Target)
		{
			if (UClass* C = Cast<UClass>(DeclaringStruct(Pointer))) return C;
			if (Target) if (UClass* C = ClassOf(*Target)) return C;
			return S.Class;
		}

		FValue ReadMember(FRJ Pointer, const FValue* Target)
		{
			const FString Name = PropertyName(Pointer);
			if (Name.IsEmpty()) return FValue();
			const bool bOther = Target && !Target->bSelf;
			UClass* Owner = bOther ? OwnerOf(Pointer, Target) : nullptr;
			UK2Node_VariableGet* N = Make<UK2Node_VariableGet>([&](UK2Node_VariableGet* G)
			{
				if (bOther && Owner) G->VariableReference.SetExternalMember(FName(*Name), Owner);
				else G->VariableReference.SetSelfMember(FName(*Name));
			});
			if (bOther) Give(*Target, N->FindPin(UEdGraphSchema_K2::PN_Self));
			return FValue::Of(N->GetValuePin());
		}

		/** Writes a value where the compiled code wrote it. */
		/**
		 * UE5 refuses an asset player without an asset at compile time even when its asset input is
		 * wired; UE4 let blueprint logic fill it in every update. An empty asset fed from one of the
		 * blueprint's variables gets that variable's default: what the node played until the
		 * variable changed.
		 */
		void FillEmptyAsset(UAnimGraphNode_Base* Node, FName Member, const FValue& Value)
		{
			UK2Node_VariableGet* Get = Value.Pin ? Cast<UK2Node_VariableGet>(Value.Pin->GetOwningNode()) : nullptr;
			FStructProperty* NodeProperty = Node->GetFNodeProperty();
			FObjectPropertyBase* Asset = NodeProperty ? FindFProperty<FObjectPropertyBase>(NodeProperty->Struct, Member) : nullptr;
			if (!Get || !Get->VariableReference.IsSelfContext() || !Asset) return;
			void* Memory = Asset->ContainerPtrToValuePtr<void>(NodeProperty->ContainerPtrToValuePtr<void>(Node));
			if (Asset->GetObjectPropertyValue(Memory)) return;
			if (!S.Defaults.IsValid())
			{
				const FString Name = TEXT("Default__") + S.Ctx.Slot().SourceName;
				for (const FExportSlot& Slot : S.Ctx.Package.Slots) if (Slot.SourceName == Name) S.Defaults = Slot.Json.Get(TEXT("Properties"));
			}
			UObject* Default = Resolve(S.Defaults.Get(*Get->VariableReference.GetMemberName().ToString()));
			if (Default && Default->IsA(Asset->PropertyClass)) Asset->SetObjectPropertyValue(Memory, Default);
		}

		/** The input pin of an anim node member, shown as a pin if it was not. */
		static UEdGraphPin* ExposeInput(UAnimGraphNode_Base* Node, FName Member)
		{
			// A blend by enum whose enum is missing was rebuilt as a blend by int.
			if (Member == TEXT("ActiveEnumValue") && Node->IsA<UAnimGraphNode_BlendListByInt>()) Member = TEXT("ActiveChildIndex");
			if (UEdGraphPin* Pin = Node->FindPin(Member, EGPD_Input)) return Pin;
			for (FOptionalPinFromProperty& Optional : Node->ShowPinForProperties)
			{
				if (Optional.PropertyName != Member) continue;
				if (!Optional.bCanToggleVisibility && !Optional.bShowPin) return nullptr;
				Optional.bShowPin = true;
				Node->ReconstructNode();
				return Node->FindPin(Member, EGPD_Input);
			}
			return nullptr;
		}

		void Assign(FRJ Dest, const FValue& Value)
		{
			const FString T = Token(Dest);
			if (IsLocal(T))
			{
				const FString Name = PropertyName(Dest.Get(TEXT("Variable")));
				if (OutParams.Contains(Name) && CurrentOuts)
				{
					CurrentOuts->Add(Name, Value);
					return;
				}
				if (PromotedLocals.Contains(Name) || PromotedMembers.Contains(Name))
				{
					const bool bLocal = PromotedLocals.Contains(Name);
					FGuid Guid;
					if (bLocal && Entry) for (const FBPVariableDescription& D : Entry->LocalVariables) if (D.VarName == FName(*Name)) Guid = D.VarGuid;
					UK2Node_VariableSet* N = Make<UK2Node_VariableSet>([&](UK2Node_VariableSet* Set)
					{
						if (bLocal) Set->VariableReference.SetLocalMember(FName(*Name), FunctionName, Guid);
						else Set->VariableReference.SetSelfMember(FName(*Name));
					});
					Give(Value, N->FindPin(FName(*Name), EGPD_Input));
					Impure.Add(N);
					return;
				}
				Temps.Add(Name, Value);
				return;
			}
			FRJ Pointer;
			FValue Target;
			bool bOther = false;
			if (T == TEXT("EX_InstanceVariable") || T == TEXT("EX_DefaultVariable"))
			{
				Pointer = Dest.Get(TEXT("Variable"));
			}
			else if (T == TEXT("EX_Context") || T == TEXT("EX_Context_FailSilent"))
			{
				const FRJ Inner = Dest.Get(TEXT("ContextExpression"));
				if (Token(Inner) != TEXT("EX_InstanceVariable")) { Unsupported(TEXT("assignment through ") + Token(Inner)); return; }
				Target = Read(Dest.Get(TEXT("ObjectExpression")));
				bOther = !Target.bSelf;
				Pointer = Inner.Get(TEXT("Variable"));
			}
			else if (T == TEXT("EX_StructMemberContext"))
			{
				// An anim node's input computed by blueprint logic: wire the value to its pin.
				if (AnimNodes)
				{
					const FRJ NodeExpr = Dest.Get(TEXT("StructExpression"));
					UAnimGraphNode_Base* const* Node = Token(NodeExpr) == TEXT("EX_InstanceVariable") ? AnimNodes->Find(PropertyName(NodeExpr.Get(TEXT("Variable")))) : nullptr;
					if (Node && *Node)
					{
						const FName Member(*PropertyName(Dest.Get(TEXT("Property"))));
						if (UEdGraphPin* Pin = ExposeInput(*Node, Member))
						{
							Give(Value, Pin);
							++AnimInputs;
							FillEmptyAsset(*Node, Member, Value);
						}
						else Unsupported(TEXT("anim node input ") + Member.ToString());
						return;
					}
				}
				// One member of a struct variable: a "set members" node showing only that member.
				const FRJ Member = Dest.Get(TEXT("Property"));
				UScriptStruct* Struct = Cast<UScriptStruct>(DeclaringStruct(Member));
				const FName Name(*PropertyName(Member));
				if (!Struct) { Unsupported(TEXT("member of an unknown struct")); return; }
				// A temporary struct filled member by member is a "make" node.
				const FRJ StructExpr = Dest.Get(TEXT("StructExpression"));
				if (IsLocal(Token(StructExpr)))
				{
					const FString Local = PropertyName(StructExpr.Get(TEXT("Variable")));
					if (!Params.Contains(Local) && !PromotedLocals.Contains(Local) && !PromotedMembers.Contains(Local) && !(CurrentOuts && CurrentOuts->Contains(Local)))
					{
						const FValue* Known = Temps.Find(Local);
						UK2Node_MakeStruct* MakeNode = Known && Known->Pin ? Cast<UK2Node_MakeStruct>(Known->Pin->GetOwningNode()) : nullptr;
						if (!Known)
						{
							MakeNode = Make<UK2Node_MakeStruct>([&](UK2Node_MakeStruct* M) { M->StructType = Struct; });
							for (UEdGraphPin* Pin : MakeNode->Pins) if (Pin->Direction == EGPD_Output) { Temps.Add(Local, FValue::Of(Pin)); break; }
						}
						if (MakeNode)
						{
							Give(Value, MakeNode->FindPin(Name, EGPD_Input));
							return;
						}
					}
				}
				const FValue Whole = Read(StructExpr);
				UK2Node_SetFieldsInStruct* N = Make<UK2Node_SetFieldsInStruct>([&](UK2Node_SetFieldsInStruct* F) { F->StructType = Struct; });
				if (UEdGraphPin* Keep = N->FindPin(Name, EGPD_Input)) N->RemoveFieldPins(Keep, UK2Node_SetFieldsInStruct::AllOtherPins);
				for (UEdGraphPin* Pin : N->Pins)
				{
					if (Pin->Direction == EGPD_Input && Pin->PinType.PinSubCategoryObject == Struct && Pin->PinName != Name) Give(Whole, Pin);
				}
				Give(Value, N->FindPin(Name, EGPD_Input));
				Impure.Add(N);
				return;
			}
			else
			{
				Unsupported(TEXT("assignment to ") + T);
				return;
			}
			const FString Name = PropertyName(Pointer);
			UClass* Owner = bOther ? OwnerOf(Pointer, &Target) : nullptr;
			UK2Node_VariableSet* N = Make<UK2Node_VariableSet>([&](UK2Node_VariableSet* Set)
			{
				if (bOther && Owner) Set->VariableReference.SetExternalMember(FName(*Name), Owner);
				else Set->VariableReference.SetSelfMember(FName(*Name));
			});
			if (bOther) Give(Target, N->FindPin(UEdGraphSchema_K2::PN_Self));
			Give(Value, N->FindPin(FName(*Name), EGPD_Input));
			Impure.Add(N);
		}

		// ------------------------------------------------------------------ calls

		UFunction* ResolveFunction(FRJ E, const FValue* Target)
		{
			const FRJ F = E.Get(TEXT("Function"));
			if (F.IsString())
			{
				// Virtual calls name the function; the object it is called on says where to look.
				UClass* On = Target ? ClassOf(*Target) : S.Class;
				if (!On) On = S.Class;
				if (UFunction* Found = On ? On->FindFunctionByName(RefractionGraphs::FunctionNameOn(On, F.AsString())) : nullptr) return Found;
				// The object's class is not known here (a game class this project lacks): any engine
				// function of that name. A wrong guess fails to compile and is taken out again.
				return Target && !Target->bSelf ? FindFirstObject<UFunction>(*F.AsString(), EFindFirstObjectOptions::NativeFirst) : nullptr;
			}
			if (UFunction* Found = Cast<UFunction>(Resolve(F))) return Found;
			const FString Name = LeafName(F.GetString(TEXT("ObjectName")));
			FString Inner = F.GetString(TEXT("ObjectName"));
			int32 Quote;
			if (Inner.FindChar('\'', Quote)) Inner = Inner.Mid(Quote + 1).LeftChop(1);
			FString OwnerName, Ignored;
			if (!Inner.Split(TEXT(":"), &OwnerName, &Ignored)) OwnerName.Reset();
			FString Path = F.GetString(TEXT("ObjectPath"));
			int32 Dot, Slash = INDEX_NONE;
			Path.FindLastChar('/', Slash);
			if (Path.FindLastChar('.', Dot) && Dot > Slash) Path = Path.Left(Dot);
			UClass* Owner = nullptr;
			if (S.Ctx.Session.FindPackage(Path) == &S.Ctx.Package) Owner = S.Class;
			else if (!OwnerName.IsEmpty())
			{
				const FString ClassPath = Path.StartsWith(TEXT("/Script/")) ? Path + TEXT(".") + OwnerName : S.Ctx.Session.RemapSoftPath(Path + TEXT(".") + OwnerName);
				Owner = FindObject<UClass>(nullptr, *ClassPath);
				if (!Owner && !Path.StartsWith(TEXT("/Script/"))) Owner = LoadObject<UClass>(nullptr, *ClassPath, nullptr, LOAD_NoWarn | LOAD_Quiet);
			}
			if (!Owner) return nullptr;
			if (UFunction* Found = Owner->FindFunctionByName(RefractionGraphs::FunctionNameOn(Owner, Name))) return Found;
			// Renamed since (UE5 made float math double): the engine's redirects, then the plain rename.
			const FCoreRedirectObjectName Old(FName(*Name), FName(*Owner->GetName()), FName(*Owner->GetOutermost()->GetName()));
			const FCoreRedirectObjectName New = FCoreRedirects::GetRedirectedName(ECoreRedirectFlags::Type_Function, Old);
			if (New != Old) if (UFunction* Found = Owner->FindFunctionByName(New.ObjectName)) return Found;
			if (Name.Contains(TEXT("Float")))
				if (UFunction* Found = Owner->FindFunctionByName(FName(*Name.Replace(TEXT("Float"), TEXT("Double"))))) return Found;
			return nullptr;
		}

		/** Array_Set on an anim node's array input (blend weights...): the element's own pin. */
		bool PlaceAnimArraySet(FRJ E)
		{
			if (!AnimNodes) return false;
			const FRJ Named = E.Get(TEXT("Function"));
			if ((Named.IsString() ? Named.AsString() : LeafName(Named.GetString(TEXT("ObjectName")))) != TEXT("Array_Set")) return false;
			const FRJ Args = E.Get(TEXT("Parameters"));
			const FRJ Array = Args[0];
			if (Token(Array) != TEXT("EX_StructMemberContext")) return false;
			const FRJ NodeExpr = Array.Get(TEXT("StructExpression"));
			UAnimGraphNode_Base* const* Node = Token(NodeExpr) == TEXT("EX_InstanceVariable") ? AnimNodes->Find(PropertyName(NodeExpr.Get(TEXT("Variable")))) : nullptr;
			if (!Node || !*Node) return false;
			const FString Member = PropertyName(Array.Get(TEXT("Property")));
			const FRJ Index = Args[1];
			const FString IndexToken = Token(Index);
			int32 Element = INDEX_NONE;
			if (IndexToken == TEXT("EX_IntConst")) Element = int32(Index.GetInt(TEXT("Value"), INDEX_NONE));
			else if (IndexToken == TEXT("EX_IntZero")) Element = 0;
			else if (IndexToken == TEXT("EX_IntOne")) Element = 1;
			else if (IndexToken == TEXT("EX_IntConstByte")) Element = int32(Index.GetInt(TEXT("Value"), INDEX_NONE));
			const FName ElementPin(*FString::Printf(TEXT("%s_%d"), *Member, Element));
			UEdGraphPin* Pin = Element != INDEX_NONE ? (*Node)->FindPin(ElementPin, EGPD_Input) : nullptr;
			if (!Pin && Element != INDEX_NONE)
			{
				// Array inputs list one optional pin per element.
				bool bShown = false;
				for (FOptionalPinFromProperty& Optional : (*Node)->ShowPinForProperties)
					if (Optional.PropertyName == FName(*Member) && (Optional.bCanToggleVisibility || Optional.bShowPin)) { Optional.bShowPin = true; bShown = true; }
				if (bShown)
				{
					(*Node)->ReconstructNode();
					Pin = (*Node)->FindPin(ElementPin, EGPD_Input);
				}
			}
			if (!Pin) { Unsupported(TEXT("anim node input ") + Member); return true; }
			Give(Read(Args[2]), Pin);
			++AnimInputs;
			return true;
		}

		/** An integer constant expression's value, or INDEX_NONE for anything else. */
		static int32 IntConstant(FRJ E)
		{
			const FString T = Token(E);
			if (T == TEXT("EX_IntZero")) return 0;
			if (T == TEXT("EX_IntOne")) return 1;
			if (T == TEXT("EX_IntConst") || T == TEXT("EX_IntConstByte")) return int32(E.GetInt(TEXT("Value"), INDEX_NONE));
			return INDEX_NONE;
		}

		/**
		 * A transition rule's getter (time remaining, state elapsed time...): UE4 compiled each into
		 * a call on the anim instance that names its asset player by index. As a plain call in a
		 * UE5 transition graph it names a different node or none, and the rule does not compile;
		 * the getter node, tied to the player the index named, is what the editor had.
		 */
		UK2Node* PlaceTransitionGetter(FRJ E)
		{
			// "Function'AnimInstance:GetInstanceAssetPlayerTime'": UE4 functions UE5 may not have.
			const FRJ Named = E.Get(TEXT("Function"));
			FString Path = Named.IsString() ? Named.AsString() : Named.GetString(TEXT("ObjectName"));
			if (!Cast<UAnimationTransitionGraph>(Graph)) return nullptr;
			Path.RemoveFromEnd(TEXT("'"));
			FString Owner, Function;
			if (!Path.Split(TEXT(":"), &Owner, &Function, ESearchCase::CaseSensitive, ESearchDir::FromEnd) || !Owner.EndsWith(TEXT("AnimInstance"))) return nullptr;
			const FName Name(*Function);
			static const TMap<FName, ETransitionGetter::Type> AssetGetters = {
				{ TEXT("GetInstanceAssetPlayerTime"), ETransitionGetter::AnimationAsset_GetCurrentTime },
				{ TEXT("GetInstanceAssetPlayerLength"), ETransitionGetter::AnimationAsset_GetLength },
				{ TEXT("GetInstanceAssetPlayerTimeFraction"), ETransitionGetter::AnimationAsset_GetCurrentTimeFraction },
				{ TEXT("GetInstanceAssetPlayerTimeFromEnd"), ETransitionGetter::AnimationAsset_GetTimeFromEnd },
				{ TEXT("GetInstanceAssetPlayerTimeFromEndFraction"), ETransitionGetter::AnimationAsset_GetTimeFromEndFraction },
			};
			// Older still: the asset and the player's time, read from the player node.
			static const TMap<FName, ETransitionGetter::Type> TimeGetters = {
				{ TEXT("GetAnimAssetPlayerLength"), ETransitionGetter::AnimationAsset_GetLength },
				{ TEXT("GetAnimAssetPlayerTimeFraction"), ETransitionGetter::AnimationAsset_GetCurrentTimeFraction },
				{ TEXT("GetAnimAssetPlayerTimeFromEnd"), ETransitionGetter::AnimationAsset_GetTimeFromEnd },
				{ TEXT("GetAnimAssetPlayerTimeFromEndFraction"), ETransitionGetter::AnimationAsset_GetTimeFromEndFraction },
			};
			static const TMap<FName, ETransitionGetter::Type> StateGetters = {
				{ TEXT("GetInstanceCurrentStateElapsedTime"), ETransitionGetter::CurrentState_ElapsedTime },
				{ TEXT("GetInstanceTransitionCrossfadeDuration"), ETransitionGetter::CurrentTransitionDuration },
			};
			UAnimGraphNode_Base* Player = nullptr;
			const ETransitionGetter::Type* Type = AssetGetters.Find(Name);
			if (!Type && (Type = TimeGetters.Find(Name)) != nullptr)
			{
				Player = AnimNodes ? AnimTarget(E.Get(TEXT("Parameters")), *AnimNodes) : nullptr;
				if (!Player) return nullptr;
			}
			else if (Type)
			{
				const int32 Index = IntConstant(E.Get(TEXT("Parameters"))[0]);
				const int32 Member = AnimOrder && Index >= 0 ? AnimOrder->Num() - 1 - Index : INDEX_NONE;
				UAnimGraphNode_Base* const* Found = AnimNodes && AnimOrder->IsValidIndex(Member) ? AnimNodes->Find((*AnimOrder)[Member]) : nullptr;
				if (!Found || !*Found) return nullptr;
				Player = *Found;
			}
			else if (!(Type = StateGetters.Find(Name))) return nullptr;
			const ETransitionGetter::Type Getter = *Type;
			return Make<UK2Node_TransitionRuleGetter>([&](UK2Node_TransitionRuleGetter* N) { N->GetterType = Getter; N->AssociatedAnimAssetPlayerNode = Player; });
		}

		UK2Node* PlaceCall(FRJ E, const FValue* Target)
		{
			if (PlaceAnimArraySet(E)) return nullptr;
			if (UK2Node* Getter = PlaceTransitionGetter(E)) return Getter;
			const FString T = Token(E);
			UFunction* F = ResolveFunction(E, Target);
			if (!F)
			{
				const FRJ Named = E.Get(TEXT("Function"));
				Unsupported(TEXT("call to missing function ") + (Named.IsString() ? Named.AsString() : LeafName(Named.GetString(TEXT("ObjectName")))));
				return nullptr;
			}
			UClass* NodeClass = UK2Node_CallFunction::StaticClass();
			UClass* Owner = F->GetOwnerClass();
			const bool bOnSelf = !Target || Target->bSelf;
			if (Owner && Owner->HasAnyClassFlags(CLASS_Interface) && !bOnSelf) NodeClass = UK2Node_Message::StaticClass();
			else if (F->HasMetaData(FBlueprintMetadata::MD_ArrayParam)) NodeClass = UK2Node_CallArrayFunction::StaticClass();
			else if (T == TEXT("EX_FinalFunction") && bOnSelf && S.Class && Owner != S.Class && F->GetFName() == FName(*FunctionName)
				&& S.Class->FindFunctionByName(F->GetFName()) != F)
			{
				NodeClass = UK2Node_CallParentFunction::StaticClass(); // Super call from an override
			}
			UK2Node_CallFunction* N = Make<UK2Node_CallFunction>([&](UK2Node_CallFunction* C) { C->SetFromFunction(F); }, NodeClass);

			if (Target && !F->HasAnyFunctionFlags(FUNC_Static)) Give(*Target, N->FindPin(UEdGraphSchema_K2::PN_Self));
			const FRJ Args = E.Get(TEXT("Parameters"));
			int32 I = 0;
			for (TFieldIterator<FProperty> It(F); It && (It->PropertyFlags & CPF_Parm); ++It)
			{
				if (It->HasAnyPropertyFlags(CPF_ReturnParm)) continue;
				const FRJ Arg = Args[I++];
				if (!Arg.IsValid()) break;
				UEdGraphPin* Pin = N->FindPin(It->GetFName());
				FStructProperty* Struct = CastField<FStructProperty>(*It);
				if (Struct && Struct->Struct && Struct->Struct->GetFName() == TEXT("LatentActionInfo"))
				{
					// Where the ubergraph carries on when the latent action completes.
					const FRJ Linkage = Arg.Get(TEXT("Properties"))[0];
					LatentResume = (int32)Linkage.GetInt(TEXT("Value"), INDEX_NONE);
					LatentPin = ExecOut(N);
					continue;
				}
				if (It->HasAnyPropertyFlags(CPF_OutParm) && !It->HasAnyPropertyFlags(CPF_ReferenceParm))
				{
					if (Pin) PostAssign.Add(TPair<FRJ, UEdGraphPin*>(Arg, Pin));
					continue;
				}
				Give(Read(Arg), Pin);
			}
			if (ExecIn(N)) Impure.Add(N);
			return N;
		}

		TArray<TPair<FRJ, UEdGraphPin*>> PostAssign; // out parameters written by the calls of this statement

		FValue CallValue(UK2Node* N)
		{
			if (!N) return FValue();
			if (const UK2Node_TransitionRuleGetter* Getter = Cast<UK2Node_TransitionRuleGetter>(N)) return FValue::Of(Getter->GetOutputPin());
			if (UEdGraphPin* R = N->FindPin(UEdGraphSchema_K2::PN_ReturnValue, EGPD_Output)) return FValue::Of(R);
			return FValue();
		}

		FValue ReadInContext(FRJ Inner, const FValue& Target)
		{
			const FString T = Token(Inner);
			if (IsCall(T)) return CallValue(PlaceCall(Inner, &Target));
			if (T == TEXT("EX_InstanceVariable") || T == TEXT("EX_DefaultVariable")) return ReadMember(Inner.Get(TEXT("Variable")), &Target);
			return Read(Inner);
		}

		/** The delegate property a multicast expression names, and the object it is on. */
		FMulticastDelegateProperty* DelegateProperty(FRJ E, FValue& OutTarget, UClass*& OutOwner)
		{
			OutTarget = FValue();
			OutTarget.bSelf = true;
			FRJ Var = E;
			const FString T = Token(E);
			if (T == TEXT("EX_Context") || T == TEXT("EX_Context_FailSilent"))
			{
				OutTarget = Read(E.Get(TEXT("ObjectExpression")));
				Var = E.Get(TEXT("ContextExpression"));
			}
			const FRJ Pointer = Var.Get(TEXT("Variable"));
			OutOwner = OutTarget.bSelf ? S.Class : OwnerOf(Pointer, &OutTarget);
			return OutOwner ? FindFProperty<FMulticastDelegateProperty>(OutOwner, FName(*PropertyName(Pointer))) : nullptr;
		}

		// ------------------------------------------------------------------ expressions

	public:
		FValue Read(FRJ E)
		{
			const FString T = Token(E);
			if (IsLocal(T)) return ReadLocal(E.Get(TEXT("Variable")));
			if (T == TEXT("EX_InstanceVariable") || T == TEXT("EX_DefaultVariable")) return ReadMember(E.Get(TEXT("Variable")), nullptr);
			if (T == TEXT("EX_Self")) { FValue V; V.bSelf = true; return V; }
			if (IsCall(T)) return CallValue(PlaceCall(E, nullptr));
			if (T == TEXT("EX_Context") || T == TEXT("EX_Context_FailSilent") || T == TEXT("EX_ClassContext"))
			{
				const FValue Target = Read(E.Get(TEXT("ObjectExpression")));
				return ReadInContext(E.Get(TEXT("ContextExpression")), Target);
			}
			if (T == TEXT("EX_InterfaceContext")) return Read(E.Get(TEXT("InterfaceValue")));
			if (T == TEXT("EX_Cast") || T == TEXT("EX_PrimitiveCast"))
			{
				const FValue Inner = Read(E.Get(TEXT("Target")));
				const FString Conversion = E.GetString(TEXT("ConversionType"));
				if (Conversion.Contains(TEXT("ObjectToBool")) || Conversion.Contains(TEXT("InterfaceToBool")))
				{
					if (Inner.Pin)
					{
						if (UK2Node_DynamicCast* Cast = ::Cast<UK2Node_DynamicCast>(Inner.Pin->GetOwningNode())) if (UEdGraphPin* Ok = Cast->GetBoolSuccessPin()) return FValue::Of(Ok);
					}
					UFunction* IsValid = UKismetSystemLibrary::StaticClass()->FindFunctionByName(TEXT("IsValid"));
					UK2Node_CallFunction* N = Make<UK2Node_CallFunction>([&](UK2Node_CallFunction* C) { C->SetFromFunction(IsValid); });
					Give(Inner, N->FindPin(TEXT("Object")));
					return FValue::Of(N->GetReturnValuePin());
				}
				return Inner; // numeric and object conversions: the connection converts
			}
			if (T == TEXT("EX_DynamicCast") || T == TEXT("EX_MetaCast"))
			{
				UClass* To = Cast<UClass>(Resolve(E.Get(TEXT("InterfaceClass"))));
				const FValue Source = Read(E.Get(TEXT("Target")));
				if (!To || T == TEXT("EX_MetaCast")) return Source;
				UK2Node_DynamicCast* N = Make<UK2Node_DynamicCast>([&](UK2Node_DynamicCast* C) { C->TargetType = To; C->SetPurity(true); });
				Give(Source, N->GetCastSourcePin());
				return FValue::Of(N->GetCastResultPin());
			}
			if (T == TEXT("EX_ObjToInterfaceCast") || T == TEXT("EX_CrossInterfaceCast") || T == TEXT("EX_InterfaceToObjCast")) return Read(E.Get(TEXT("Target")));
			if (T == TEXT("EX_StructMemberContext"))
			{
				const FRJ Member = E.Get(TEXT("Property"));
				UScriptStruct* Struct = Cast<UScriptStruct>(DeclaringStruct(Member));
				const FString Name = PropertyName(Member);
				if (!Struct) { Unsupported(TEXT("member of an unknown struct")); return FValue(); }
				const FValue Whole = Read(E.Get(TEXT("StructExpression")));
				UK2Node_BreakStruct* N = Make<UK2Node_BreakStruct>([&](UK2Node_BreakStruct* B) { B->StructType = Struct; });
				for (UEdGraphPin* P : N->Pins) if (P->Direction == EGPD_Input) Give(Whole, P);
				return FValue::Of(N->FindPin(FName(*Name), EGPD_Output));
			}
			if (T == TEXT("EX_SwitchValue"))
			{
				// A select: the index picks one of the cases, in the order the cases are listed.
				const FRJ Cases = E.Get(TEXT("Cases"));
				const FValue Index = Read(E.Get(TEXT("IndexTerm")));
				UK2Node_Select* N = Make<UK2Node_Select>([](UK2Node_Select*) {});
				Give(Index, N->GetIndexPin());
				TArray<UEdGraphPin*> Options;
				N->GetOptionPins(Options);
				for (int32 Guard = 0; Options.Num() < Cases.Num() && Guard < 256; ++Guard)
				{
					N->AddInputPin();
					Options.Reset();
					N->GetOptionPins(Options);
				}
				for (int32 C = 0; C < Cases.Num() && C < Options.Num(); ++C) Give(Read(Cases[C].Get(TEXT("CaseTerm"))), Options[C]);
				return FValue::Of(N->GetReturnValuePin());
			}
			if (T == TEXT("EX_ArrayGetByRef"))
			{
				const FValue Array = Read(E.Get(TEXT("ArrayVariable")));
				const FValue Index = Read(E.Get(TEXT("ArrayIndex")));
				UK2Node_GetArrayItem* N = Make<UK2Node_GetArrayItem>([](UK2Node_GetArrayItem*) {});
				Give(Array, N->GetTargetArrayPin());
				Give(Index, N->GetIndexPin());
				return FValue::Of(N->GetResultPin());
			}
			const FValue C = Constant(E, T);
			if (C.IsSet()) return C;
			if (!T.IsEmpty() && T != TEXT("EX_Nothing")) Unsupported(T);
			return FValue();
		}

	private:
		// ------------------------------------------------------------------ statements

		/** Places one statement's nodes. In/Out are the execution pins the walk links through. */
		FPlaced Place(FRJ St, int32 Index, int32 Next)
		{
			FPlaced P;
			P.Next = Next;
			Impure.Reset();
			PostAssign.Reset();
			LatentPin = nullptr;
			LatentResume = INDEX_NONE;
			const FString T = Token(St);

			if (T == TEXT("EX_Jump")) { P.Next = (int32)St.GetInt(TEXT("CodeOffset"), INDEX_NONE); return P; }
			if (T == TEXT("EX_ComputedJump") || T == TEXT("EX_EndOfScript") || T == TEXT("EX_PopExecutionFlow")) { P.bEnds = true; return P; }
			if (T == TEXT("EX_Nothing") || T == TEXT("EX_Tracepoint") || T == TEXT("EX_WireTracepoint") || T == TEXT("EX_Breakpoint")
				|| T == TEXT("EX_InstrumentationEvent") || T == TEXT("EX_NothingInt32") || T == TEXT("EX_LetValueOnPersistentFrame")) return P;

			if (T == TEXT("EX_Return"))
			{
				P.bEnds = true;
				if (bUbergraph || OutParams.Num() == 0 || !Result) return P;
				// Every return gets its own result node holding what this path wrote to the outputs.
				UK2Node_FunctionResult* R = Result;
				if (ResultUsed)
				{
					R = Make<UK2Node_FunctionResult>([&](UK2Node_FunctionResult* N) { N->FunctionReference = Result->FunctionReference; });
					if (R->UserDefinedPins.Num() != Result->UserDefinedPins.Num())
					{
						R->UserDefinedPins = Result->UserDefinedPins;
						R->ReconstructNode();
					}
				}
				ResultUsed = true;
				for (const TPair<FString, FValue>& Out : *CurrentOuts) Give(Out.Value, R->FindPin(FName(*Out.Key), EGPD_Input));
				P.Node = R;
				P.Chained.Add(R);
				P.In = ExecIn(R);
				P.bNoMemo = true;
				return P;
			}

			if (T == TEXT("EX_JumpIfNot") || T == TEXT("EX_PopExecutionFlowIfNot"))
			{
				const FValue Condition = Read(St.Get(TEXT("BooleanExpression")));
				UK2Node_IfThenElse* N = Make<UK2Node_IfThenElse>([](UK2Node_IfThenElse*) {});
				Give(Condition, N->GetConditionPin());
				for (UEdGraphNode* Before : TArray<UEdGraphNode*>(Impure)) Chain(P, Before);
				Chain(P, N);
				P.Out = N->GetThenPin();
				if (T == TEXT("EX_JumpIfNot")) P.Later.Add({ N->GetElsePin(), (int32)St.GetInt(TEXT("CodeOffset"), INDEX_NONE), *CurrentOuts });
				return P;
			}

			if (T == TEXT("EX_PushExecutionFlow"))
			{
				// A sequence: its later outputs are pushed last-first, then the first runs inline.
				TArray<int32> Pushed;
				int32 I = Index;
				for (; I < Code.Num() && Token(Code[I]) == TEXT("EX_PushExecutionFlow"); ++I) Pushed.Add((int32)Code[I].GetInt(TEXT("PushingAddress"), INDEX_NONE));
				UK2Node_ExecutionSequence* N = Make<UK2Node_ExecutionSequence>([](UK2Node_ExecutionSequence*) {});
				while (N->Pins.Num() < Pushed.Num() + 2) N->AddInputPin();
				P.Node = N;
				P.Chained.Add(N);
				P.In = ExecIn(N);
				P.Out = N->GetThenPinGivenIndex(0);
				for (int32 K = 1; K <= Pushed.Num(); ++K) P.Later.Add({ N->GetThenPinGivenIndex(K), Pushed[Pushed.Num() - K], *CurrentOuts });
				P.Next = I < Code.Num() ? (int32)Code[I].GetInt(TEXT("StatementIndex"), -1) : INDEX_NONE;
				return P;
			}

			if (IsLet(T))
			{
				const FValue Value = Read(St.Get(TEXT("Expression")));
				Assign(St.Get(TEXT("Variable")), Value);
			}
			else if (T == TEXT("EX_SetArray"))
			{
				const FRJ Dest = St.Get(TEXT("AssigningProperty"));
				const FRJ Elements = St.Get(TEXT("Elements"));
				const FRJ Prop = Dest.Get(TEXT("Variable")).Get(TEXT("Property"));
				UK2Node_MakeArray* N = Make<UK2Node_MakeArray>([](UK2Node_MakeArray*) {});
				for (int32 E = 1; E < Elements.Num(); ++E) N->AddInputPin();
				FEdGraphPinType Inner;
				if (Prop && PinTypeFromJson(S.Ctx, Prop.Get(TEXT("Inner")), Inner))
				{
					for (UEdGraphPin* Pin : N->Pins)
					{
						Pin->PinType = Inner;
						Pin->PinType.ContainerType = Pin->Direction == EGPD_Output ? EPinContainerType::Array : EPinContainerType::None;
					}
				}
				TArray<UEdGraphPin*> Inputs;
				for (UEdGraphPin* Pin : N->Pins) if (Pin->Direction == EGPD_Input) Inputs.Add(Pin);
				for (int32 E = 0; E < Elements.Num() && E < Inputs.Num(); ++E) Give(Read(Elements[E]), Inputs[E]);
				if (IsLocal(Token(Dest))) Assign(Dest, FValue::Of(N->GetOutputPin()));
				else Unsupported(TEXT("array written to ") + Token(Dest));
			}
			else if (T == TEXT("EX_BindDelegate"))
			{
				const FValue Object = Read(St.Get(TEXT("ObjectTerm")));
				const FName Function(*St.GetString(TEXT("FunctionName")));
				UK2Node_CreateDelegate* N = Make<UK2Node_CreateDelegate>([](UK2Node_CreateDelegate*) {});
				Give(Object, N->GetObjectInPin());
				N->SetFunction(Function);
				Assign(St.Get(TEXT("Delegate")), FValue::Of(N->GetDelegateOutPin()));
			}
			else if (T == TEXT("EX_AddMulticastDelegate") || T == TEXT("EX_RemoveMulticastDelegate") || T == TEXT("EX_ClearMulticastDelegate"))
			{
				FValue Target;
				UClass* Owner = nullptr;
				FMulticastDelegateProperty* Prop = DelegateProperty(St.Get(TEXT("MulticastDelegate")), Target, Owner);
				if (!Prop) Unsupported(TEXT("dispatcher not found"));
				else
				{
					UClass* NodeClass = T == TEXT("EX_AddMulticastDelegate") ? UK2Node_AddDelegate::StaticClass()
						: T == TEXT("EX_RemoveMulticastDelegate") ? UK2Node_RemoveDelegate::StaticClass() : UK2Node_ClearDelegate::StaticClass();
					UK2Node_BaseMCDelegate* N = Make<UK2Node_BaseMCDelegate>([&](UK2Node_BaseMCDelegate* D) { D->SetFromProperty(Prop, Target.bSelf, Owner); }, NodeClass);
					if (!Target.bSelf) Give(Target, N->FindPin(UEdGraphSchema_K2::PN_Self));
					if (T != TEXT("EX_ClearMulticastDelegate")) Give(Read(St.Get(TEXT("Delegate"))), N->GetDelegatePin());
					Impure.Add(N);
				}
			}
			else if (T == TEXT("EX_CallMulticastDelegate"))
			{
				FValue Target;
				UClass* Owner = nullptr;
				FMulticastDelegateProperty* Prop = DelegateProperty(St.Get(TEXT("Delegate")), Target, Owner);
				if (!Prop || !Prop->SignatureFunction) Unsupported(TEXT("dispatcher not found"));
				else
				{
					UK2Node_CallDelegate* N = Make<UK2Node_CallDelegate>([&](UK2Node_CallDelegate* D) { D->SetFromProperty(Prop, Target.bSelf, Owner); });
					if (!Target.bSelf) Give(Target, N->FindPin(UEdGraphSchema_K2::PN_Self));
					const FRJ Args = St.Get(TEXT("Parameters"));
					int32 I = 0;
					for (TFieldIterator<FProperty> It(Prop->SignatureFunction); It && (It->PropertyFlags & CPF_Parm); ++It) Give(Read(Args[I++]), N->FindPin(It->GetFName(), EGPD_Input));
					Impure.Add(N);
				}
			}
			else if (IsCall(T) || T == TEXT("EX_Context") || T == TEXT("EX_Context_FailSilent") || T == TEXT("EX_InterfaceContext"))
			{
				Read(St);
			}
			else
			{
				Unsupported(T);
			}

			// Out parameters land where the code put them, once the call has run.
			const TArray<TPair<FRJ, UEdGraphPin*>> Outs = PostAssign;
			PostAssign.Reset();
			for (const TPair<FRJ, UEdGraphPin*>& Out : Outs) Assign(Out.Key, FValue::Of(Out.Value));

			for (UEdGraphNode* N : Impure) Chain(P, N);
			if (P.Node && LatentPin && LatentPin->GetOwningNode() == P.Node)
			{
				// The latent node's output fires on completion, at the resume address.
				P.Out = nullptr;
				if (LatentResume != INDEX_NONE) P.Later.Add({ LatentPin, LatentResume, *CurrentOuts });
			}
			return P;
		}

		/** Appends a node to the statement's execution chain. */
		void Chain(FPlaced& P, UEdGraphNode* N)
		{
			UEdGraphPin* In = ExecIn(N);
			if (!In) return;
			if (!P.In) P.In = In;
			if (P.Out) Link(P.Out, In);
			P.Out = ExecOut(N);
			P.Node = N;
			P.Chained.Add(N);
		}

		bool ResultUsed = false;
	};

	// ------------------------------------------------------------------ blueprint level

	bool IsUbergraphName(const FString& Name) { return Name.StartsWith(TEXT("ExecuteUbergraph")); }

	/** The ubergraph offset an event stub enters at, or INDEX_NONE. */
	int32 StubEntry(FRJ Code)
	{
		for (int32 I = 0; I < Code.Num(); ++I)
		{
			const FRJ St = Code[I];
			// Final calls name the function by reference; virtual ones (gameplay cue handlers) by name.
			if (!IsCall(Token(St))) continue;
			const FRJ Function = St.Get(TEXT("Function"));
			if (!IsUbergraphName(Function.IsString() ? Function.AsString() : LeafName(Function.GetString(TEXT("ObjectName"))))) continue;
			return (int32)St.Get(TEXT("Parameters"))[0].GetInt(TEXT("Value"), INDEX_NONE);
		}
		return INDEX_NONE;
	}

	/** Names written by Let statements, counted (top level only). */
	void CountWrites(FRJ Code, TMap<FString, int32>& Out, TMap<FString, FRJ>& Props)
	{
		for (int32 I = 0; I < Code.Num(); ++I)
		{
			const FRJ St = Code[I];
			const FString T = Token(St);
			FRJ Dest;
			if (IsLet(T)) Dest = St.Get(TEXT("Variable"));
			else if (T == TEXT("EX_SetArray")) Dest = St.Get(TEXT("AssigningProperty"));
			if (!Dest || !IsLocal(Token(Dest))) continue;
			const FRJ Pointer = Dest.Get(TEXT("Variable"));
			const FString Name = PropertyName(Pointer);
			Out.FindOrAdd(Name)++;
			if (FRJ P = Pointer.Get(TEXT("Property"))) Props.Add(Name, P);
		}
	}

	bool NeedsVariable(const FString& Name, int32 Writes) { return Writes > 1 || Name.StartsWith(TEXT("Temp_")); }

	UK2Node_Event* FindEvent(UEdGraph* Graph, const FName Name)
	{
		for (UEdGraphNode* N : Graph->Nodes)
		{
			if (UK2Node_Event* E = Cast<UK2Node_Event>(N); E && E->GetFunctionName() == Name) return E;
		}
		return nullptr;
	}

	/** "BndEvt__<Component>_K2Node_ComponentBoundEvent_<N>_<Signature>__DelegateSignature" -> a bound event node. */
	UK2Node_Event* MakeBoundEvent(FShared& S, UEdGraph* Graph, const FString& Name)
	{
		static const FString Marker = TEXT("_K2Node_ComponentBoundEvent_");
		const int32 At = Name.Find(Marker);
		if (At == INDEX_NONE) return nullptr;
		const FString Component = Name.Mid(8, At - 8);
		FString Rest = Name.Mid(At + Marker.Len());
		int32 Underscore;
		if (!Rest.FindChar('_', Underscore)) return nullptr;
		const FString Signature = Rest.Mid(Underscore + 1);
		// Newer engines name the function after the blueprint too: "<Blueprint>_<Component>".
		FObjectProperty* Prop = FindFProperty<FObjectProperty>(S.Class, FName(*Component));
		const FString Prefix = S.BP->GetName() + TEXT("_");
		if (!Prop && Component.StartsWith(Prefix)) Prop = FindFProperty<FObjectProperty>(S.Class, FName(*Component.Mid(Prefix.Len())));
		if (!Prop || !Prop->PropertyClass) return nullptr;
		for (TFieldIterator<FMulticastDelegateProperty> It(Prop->PropertyClass); It; ++It)
		{
			if (!It->SignatureFunction || It->SignatureFunction->GetName() != Signature) continue;
			FGraphNodeCreator<UK2Node_ComponentBoundEvent> Creator(*Graph);
			UK2Node_ComponentBoundEvent* N = Creator.CreateNode(false);
			N->InitializeComponentBoundEventParams(Prop, *It);
			Creator.Finalize();
			S.Created.Add(N);
			return N;
		}
		return nullptr;
	}

	UK2Node_FunctionEntry* EntryOf(UEdGraph* Graph)
	{
		TArray<UK2Node_FunctionEntry*> Entries;
		Graph->GetNodesOfClass(Entries);
		return Entries.Num() > 0 ? Entries[0] : nullptr;
	}

	void AddLocal(FShared& S, UEdGraph* Graph, const FString& Name, FRJ Prop)
	{
		FEdGraphPinType Pin;
		if (!Prop || !PinTypeFromJson(S.Ctx, Prop, Pin)) return;
		FBlueprintEditorUtils::AddLocalVariable(S.BP, Graph, FName(*Name), Pin);
	}

	void AddMember(FShared& S, const FString& Name, FRJ Prop)
	{
		FEdGraphPinType Pin;
		if (!Prop || !PinTypeFromJson(S.Ctx, Prop, Pin)) return;
		if (FBlueprintEditorUtils::FindNewVariableIndex(S.BP, FName(*Name)) != INDEX_NONE) return;
		if (!FBlueprintEditorUtils::AddMemberVariable(S.BP, FName(*Name), Pin)) return;
		const int32 Index = FBlueprintEditorUtils::FindNewVariableIndex(S.BP, FName(*Name));
		if (Index == INDEX_NONE) return;
		FBPVariableDescription& Var = S.BP->NewVariables[Index];
		Var.Category = FText::FromString(TEXT("Rebuilt state"));
		Var.PropertyFlags |= CPF_Transient;
		FBlueprintEditorUtils::SetBlueprintOnlyEditableFlag(S.BP, Var.VarName, true);
	}

	/** Lays pure nodes out to the left of the nodes reading them. */
	/** Lays the nodes feeding `Seeds` out to their left, breadth first. */
	void ArrangeFrom(TArray<UEdGraphNode*> Queue)
	{
		TSet<UEdGraphNode*> Placed(Queue);
		for (int32 Q = 0; Q < Queue.Num(); ++Q)
		{
			UEdGraphNode* Consumer = Queue[Q];
			int32 Row = 0;
			for (UEdGraphPin* Pin : Consumer->Pins)
			{
				if (Pin->Direction != EGPD_Input) continue;
				for (UEdGraphPin* From : Pin->LinkedTo)
				{
					UEdGraphNode* Source = From->GetOwningNode();
					if (Placed.Contains(Source)) continue;
					Placed.Add(Source);
					Source->NodePosX = Consumer->NodePosX - 320;
					Source->NodePosY = Consumer->NodePosY + 40 + Row++ * 110;
					Queue.Add(Source);
				}
			}
		}
	}

	void Arrange(const TArray<UEdGraphNode*>& Nodes)
	{
		TArray<UEdGraphNode*> Seeds;
		for (UEdGraphNode* N : Nodes)
		{
			if (ExecIn(N) || ExecOut(N) || Cast<UK2Node_Event>(N) || Cast<UK2Node_FunctionTerminator>(N)) Seeds.Add(N);
		}
		ArrangeFrom(MoveTemp(Seeds));
	}

	/** Where a function computing anim node inputs enters the ubergraph (UE4 compiles them as stubs). */
	int32 HandlerEntry(FRJ Code)
	{
		for (int32 I = 0; I < Code.Num(); ++I)
		{
			const FRJ St = Code[I];
			if (!IsCall(Token(St))) continue;
			const FRJ Function = St.Get(TEXT("Function"));
			const FString Name = Function.IsString() ? Function.AsString() : LeafName(Function.GetString(TEXT("ObjectName")));
			if (!IsUbergraphName(Name)) continue;
			return (int32)St.Get(TEXT("Parameters"))[0].GetInt(TEXT("Value"), INDEX_NONE);
		}
		return INDEX_NONE;
	}

	/** The anim node a function computing node inputs writes to. */
	UAnimGraphNode_Base* AnimTarget(FRJ E, const TMap<FString, UAnimGraphNode_Base*>& AnimNodes)
	{
		if (E.IsArray())
		{
			for (int32 I = 0; I < E.Num(); ++I) if (UAnimGraphNode_Base* N = AnimTarget(E[I], AnimNodes)) return N;
			return nullptr;
		}
		if (!E.IsObject()) return nullptr;
		if (Token(E) == TEXT("EX_StructMemberContext"))
		{
			const FRJ NodeExpr = E.Get(TEXT("StructExpression"));
			if (Token(NodeExpr) == TEXT("EX_InstanceVariable"))
				if (UAnimGraphNode_Base* const* N = AnimNodes.Find(PropertyName(NodeExpr.Get(TEXT("Variable"))))) return *N;
		}
		for (int32 I = 0; I < E.Num(); ++I) if (UAnimGraphNode_Base* N = AnimTarget(E.At(I), AnimNodes)) return N;
		return nullptr;
	}
}

namespace RefractionGraphs
{
	bool IsTimelineCallback(const FString& Name)
	{
		return Name.EndsWith(TEXT("__UpdateFunc")) || Name.EndsWith(TEXT("__FinishedFunc")) || Name.Contains(TEXT("__EventFunc"));
	}

	FString GraphName(const UBlueprint* BP, const FString& Name)
	{
		const UFunction* P = BP && BP->ParentClass ? BP->ParentClass->FindFunctionByName(FName(*Name)) : nullptr;
		if (!P || (P->HasAnyFunctionFlags(FUNC_BlueprintEvent) && !P->HasAnyFunctionFlags(FUNC_Static | FUNC_EditorOnly))) return Name;
		return Name + TEXT("_BP");
	}

	FName FunctionNameOn(const UClass* Class, const FString& Name)
	{
		// The class or a blueprint parent of it may have the function renamed.
		for (const UClass* C = Class; C; C = C->GetSuperClass())
		{
			const UBlueprint* BP = Cast<UBlueprint>(C->ClassGeneratedBy);
			if (!BP) break;
			const FString Renamed = GraphName(BP, Name);
			if (Renamed != Name && C->FindFunctionByName(FName(*Renamed))) return FName(*Renamed);
		}
		return FName(*Name);
	}

	bool IsEventStub(FRJ FunctionJson)
	{
		return StubEntry(FunctionJson.Get(TEXT("ScriptBytecode"))) != INDEX_NONE;
	}

	TArray<UEdGraphNode*> Rebuild(FBuildContext& Ctx, UBlueprint* BP, const TMap<FString, UAnimGraphNode_Base*>& AnimNodes)
	{
		FShared S{ Ctx, BP, BP->GeneratedClass, GetDefault<UEdGraphSchema_K2>() };
		if (!S.Class) return {};

		// Compiled functions of the class, by name.
		TArray<int32> Functions;
		int32 Ubergraph = INDEX_NONE;
		for (int32 I = 0; I < Ctx.Package.Slots.Num(); ++I)
		{
			const FExportSlot& Slot = Ctx.Package.Slots[I];
			if (Slot.Type != TEXT("Function") || Slot.OuterIndex != Ctx.Index || !Slot.Json.Get(TEXT("ScriptBytecode")).IsArray()) continue;
			if (IsUbergraphName(Slot.Name)) Ubergraph = I;
			else Functions.Add(I);
		}

		// Temporaries written more than once become variables: members for the event graph,
		// locals for functions. Declared locals of functions too. All added before any node
		// reads them, so the skeleton class has them.
		TMap<FString, TSet<FString>> FunctionLocals;
		for (int32 I : Functions)
		{
			const FExportSlot& Slot = Ctx.Package.Slots[I];
			UEdGraph* Graph = Cast<UEdGraph>(StaticFindObjectFast(UEdGraph::StaticClass(), BP, FName(*GraphName(BP, Slot.Name))));
			if (!Graph || !EntryOf(Graph) || StubEntry(Slot.Json.Get(TEXT("ScriptBytecode"))) != INDEX_NONE) continue;
			TMap<FString, int32> Writes;
			TMap<FString, FRJ> Props;
			CountWrites(Slot.Json.Get(TEXT("ScriptBytecode")), Writes, Props);
			TSet<FString>& Locals = FunctionLocals.Add(Slot.Name);
			for (const FRJ& P : PropertyList(Ctx, Slot.Json))
			{
				const FString Name = P.GetString(TEXT("Name"));
				if (P.GetString(TEXT("PropertyFlags")).Contains(TEXT("Parm"))) continue;
				if (!IsTemporary(Name) || NeedsVariable(Name, Writes.FindRef(Name))) { AddLocal(S, Graph, Name, P); Locals.Add(Name); }
			}
		}
		TSet<FString> Members;
		if (Ubergraph != INDEX_NONE)
		{
			TMap<FString, int32> Writes;
			TMap<FString, FRJ> Props;
			CountWrites(Ctx.Package.Slots[Ubergraph].Json.Get(TEXT("ScriptBytecode")), Writes, Props);
			for (const TPair<FString, int32>& W : Writes)
			{
				if (NeedsVariable(W.Key, W.Value) && Props.Contains(W.Key)) { AddMember(S, W.Key, Props[W.Key]); Members.Add(W.Key); }
			}
		}

		// Functions.
		for (int32 I : Functions)
		{
			const FExportSlot& Slot = Ctx.Package.Slots[I];
			const TSet<FString>* Locals = FunctionLocals.Find(Slot.Name);
			UEdGraph* Graph = Locals ? Cast<UEdGraph>(StaticFindObjectFast(UEdGraph::StaticClass(), BP, FName(*GraphName(BP, Slot.Name)))) : nullptr;
			if (!Graph) continue;
			FBytecodeGraph G(S, Graph, Slot.Json.Get(TEXT("ScriptBytecode")), false, Graph->GetName());
			G.Entry = EntryOf(Graph);
			G.PromotedLocals = *Locals;
			for (UEdGraphPin* Pin : G.Entry->Pins) if (Pin->Direction == EGPD_Output && Pin->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec) G.Params.Add(Pin->PinName.ToString(), Pin);
			for (const FRJ& P : PropertyList(Ctx, Slot.Json))
			{
				const FString Flags = P.GetString(TEXT("PropertyFlags"));
				if (Flags.Contains(TEXT("ReturnParm")) || (Flags.Contains(TEXT("OutParm")) && !Flags.Contains(TEXT("ReferenceParm")))) G.OutParams.Add(P.GetString(TEXT("Name")));
			}
			if (G.OutParams.Num() > 0) G.Result = FBlueprintEditorUtils::FindOrCreateFunctionResultNode(G.Entry);
			if (UEdGraphPin* First = G.Walk(0, {}, 1)) S.K2->TryCreateConnection(ExecOut(G.Entry), First);
			if (G.Result)
			{
				G.Result->NodePosX = FMath::Max(G.Result->NodePosX, 360 * 8);
			}
		}

		// Anim node inputs computed by blueprint logic: one compiled function per node, read back
		// into the graph holding that node and wired to its input pins.
		// Anim node members in class order (as the anim graph rebuild counts them).
		TArray<FString> AnimOrder;
		for (const FRJ& P : PropertyList(Ctx, Ctx.Json()))
		{
			const FString Name = P.GetString(TEXT("Name"));
			FString Struct = P.Get(TEXT("Struct")).GetString(TEXT("ObjectName"));
			Struct.RemoveFromEnd(TEXT("'"));
			int32 Cut;
			if (Struct.FindLastChar('.', Cut) || Struct.FindLastChar('\'', Cut)) Struct.RightChopInline(Cut + 1);
			const bool bNode = Struct.StartsWith(TEXT("AnimNode_")) || (Name.Contains(TEXT("AnimGraphNode_")) && Struct.Contains(TEXT("AnimNode_")));
			if (P.GetString(TEXT("Type")) == TEXT("StructProperty") && bNode) AnimOrder.Add(Name);
		}
		if (AnimNodes.Num() > 0)
		{
			int32 Total = 0, Wired = 0;
			TMap<FString, int32> Unwired; // node type -> count
			auto NodeType = [](const FString& Handler)
			{
				// ..._<Prefix>AnimGraphNode_<Type>_<hash>[_<n>]
				const int32 At = Handler.Find(TEXT("AnimGraphNode_"));
				int32 Start = INDEX_NONE;
				if (At != INDEX_NONE) Handler.Left(At).FindLastChar('_', Start);
				FString Type = At == INDEX_NONE ? FString(TEXT("unknown node")) : Handler.Mid(Start + 1);
				int32 Number;
				if (Type.FindLastChar('_', Number) && Type.Mid(Number + 1).IsNumeric() && Type.Len() - Number <= 4) Type.LeftInline(Number);
				int32 Hash;
				if (Type.FindLastChar('_', Hash) && Type.Len() - Hash == 33) Type = Type.Left(Hash);
				return Type;
			};
			for (int32 I : Functions)
			{
				const FExportSlot& Slot = Ctx.Package.Slots[I];
				if (!Slot.Name.StartsWith(TEXT("EvaluateGraphExposedInputs_"))) continue;
				++Total;
				// UE5 compiles the code into the function; UE4 into the ubergraph, entered by a stub.
				FRJ Code = Slot.Json.Get(TEXT("ScriptBytecode"));
				int32 Start = 0;
				bool bInUbergraph = false;
				const int32 Entry = HandlerEntry(Code);
				if (Entry != INDEX_NONE && Ubergraph != INDEX_NONE)
				{
					Code = Ctx.Package.Slots[Ubergraph].Json.Get(TEXT("ScriptBytecode"));
					Start = Entry;
					bInUbergraph = true;
				}
				// The function is named after the node it feeds: ..._<node member>.
				UAnimGraphNode_Base* Target = nullptr;
				int32 Longest = 0;
				// A node with several such functions numbers them: ..._<node member>_<n>.
				FString Handler = Slot.Name;
				int32 Last;
				if (Handler.FindLastChar('_', Last) && Last + 1 < Handler.Len() && Handler.Mid(Last + 1).IsNumeric() && Handler.Len() - Last <= 4)
					Handler.LeftInline(Last);
				// The node the code writes into names it best. UE4 numbers handlers of nodes that share
				// a name (every transition result of a copied rule) apart from the nodes themselves,
				// so a handler's name can end like another node's member.
				if (bInUbergraph)
				{
					// Follow the handler's own flow: entries are often a jump to where its code is.
					TMap<int32, int32> ByOffset;
					for (int32 St = 0; St < Code.Num(); ++St) ByOffset.Add(int32(Code[St].GetInt(TEXT("StatementIndex"), -1)), St);
					const int32* At = ByOffset.Find(Start);
					for (int32 St = At ? *At : Code.Num(), Steps = 0; St < Code.Num() && !Target && Steps < 256; ++Steps)
					{
						const FRJ Statement = Code[St];
						const FString Tok = Token(Statement);
						if (Tok == TEXT("EX_Return") || Tok == TEXT("EX_PopExecutionFlow") || Tok == TEXT("EX_EndOfScript") || Tok == TEXT("EX_ComputedJump")) break;
						if (Tok == TEXT("EX_Jump"))
						{
							const int32* To = ByOffset.Find(int32(Statement.GetInt(TEXT("CodeOffset"), -1)));
							if (!To) break;
							St = *To;
							continue;
						}
						// Written, not read: the code reads other nodes (a player's time) on the way.
						if (Tok.StartsWith(TEXT("EX_Let"))) Target = AnimTarget(Statement.Get(TEXT("Variable")), AnimNodes);
						++St;
					}
				}
				else
				{
					for (int32 St = 0; St < Code.Num() && !Target; ++St)
						if (Token(Code[St]).StartsWith(TEXT("EX_Let"))) Target = AnimTarget(Code[St].Get(TEXT("Variable")), AnimNodes);
				}
				for (const TPair<FString, UAnimGraphNode_Base*>& N : AnimNodes)
					if (!Target && N.Key.Len() > Longest && (Slot.Name.EndsWith(TEXT("_") + N.Key) || Handler.EndsWith(TEXT("_") + N.Key))) { Target = N.Value; Longest = N.Key.Len(); }
				if (!Target || !Target->GetGraph()) { Unwired.FindOrAdd(NodeType(Slot.Name) + TEXT(" (not placed)"))++; continue; }
				FBytecodeGraph G(S, Target->GetGraph(), Code, bInUbergraph, Slot.Name);
				G.AnimNodes = &AnimNodes;
				G.AnimOrder = &AnimOrder;
				G.Walk(Start, {}, 0);
				if (G.AnimInputs > 0) ++Wired;
				else Unwired.FindOrAdd(NodeType(Slot.Name))++;
				ArrangeFrom(TArray<UEdGraphNode*>{ Target });
			}
			// Showing pins reconstructs nodes; pins that went away stay as orphans, which fail the compile.
			for (const TPair<FString, UAnimGraphNode_Base*>& N : AnimNodes)
			{
				for (int32 P = N.Value->Pins.Num() - 1; P >= 0; --P)
				{
					UEdGraphPin* Pin = N.Value->Pins[P];
					if (!Pin || !Pin->bOrphanedPin) continue;
					Pin->BreakAllPinLinks();
					N.Value->Pins.RemoveAt(P);
					Pin->MarkAsGarbage();
				}
			}
			if (Wired < Total)
			{
				TArray<FString> Parts;
				for (const TPair<FString, int32>& U : Unwired) Parts.Add(FString::Printf(TEXT("%s x%d"), *U.Key, U.Value));
				Ctx.Warn(FString::Printf(TEXT("anim graph: inputs computed by blueprint logic were wired for %d of %d node(s); not wired: %s"), Wired, Total, *FString::Join(Parts, TEXT(", "))));
			}
		}

		// The event graph: each event enters the ubergraph where its stub says.
		UEdGraph* EventGraph = FBlueprintEditorUtils::FindEventGraph(BP);
		// A temporary written by one event and read by another (or after a latent resume) lives
		// in the ubergraph frame across calls; such reads miss on the first walk. Those become
		// members too and the event graph is walked again.
		TMap<FString, FRJ> UberProps;
		if (Ubergraph != INDEX_NONE)
		{
			TMap<FString, int32> Unused;
			CountWrites(Ctx.Package.Slots[Ubergraph].Json.Get(TEXT("ScriptBytecode")), Unused, UberProps);
		}
		for (int32 Attempt = 0; Attempt < 2 && Ubergraph != INDEX_NONE && EventGraph; ++Attempt)
		{
			const int32 Mark = S.Created.Num();
			const TMap<FString, int32> UnsupportedBefore = S.Unsupported;
			const int32 FailedBefore = S.FailedLinks;
			FBytecodeGraph G(S, EventGraph, Ctx.Package.Slots[Ubergraph].Json.Get(TEXT("ScriptBytecode")), true, Ctx.Package.Slots[Ubergraph].Name);
			G.PromotedMembers = Members;
			struct FEntry { UK2Node_Event* Event; int32 Offset; };
			TArray<FEntry> Entries;
			for (int32 I : Functions)
			{
				const FExportSlot& Slot = Ctx.Package.Slots[I];
				const FRJ Code = Slot.Json.Get(TEXT("ScriptBytecode"));
				const int32 Offset = StubEntry(Code);
				if (Offset == INDEX_NONE) continue;
				// Anim node input handlers; the anim graph rebuild reports these.
				if (Slot.Name.StartsWith(TEXT("EvaluateGraphExposedInputs_"))) continue;
				if (RefractionGraphs::IsTimelineCallback(Slot.Name)) { S.Unsupported.FindOrAdd(TEXT("timeline"))++; continue; }
				UK2Node_Event* Event = FindEvent(EventGraph, FName(*GraphName(BP, Slot.Name)));
				if (!Event && Slot.Name.StartsWith(TEXT("BndEvt__"))) Event = MakeBoundEvent(S, EventGraph, Slot.Name);
				if (!Event)
				{
					S.Unsupported.FindOrAdd(TEXT("event without a node: ") + Slot.Name)++;
					continue;
				}
				// The stub copies its parameters into the ubergraph frame; those copies are the event's pins.
				for (int32 K = 0; K < Code.Num(); ++K)
				{
					const FRJ St = Code[K];
					if (Token(St) != TEXT("EX_LetValueOnPersistentFrame")) continue;
					const FString Dest = PropertyName(St.Get(TEXT("DestinationProperty")));
					const FRJ From = St.Get(TEXT("AssignmentExpression"));
					if (UEdGraphPin* Pin = IsLocal(Token(From)) ? Event->FindPin(FName(*PropertyName(From.Get(TEXT("Variable")))), EGPD_Output) : nullptr) G.Temps.Add(Dest, FValue::Of(Pin));
				}
				Entries.Add({ Event, Offset });
			}
			for (const FEntry& E : Entries)
			{
				E.Event->NodePosX = 0;
				E.Event->NodePosY = G.NextLane * 260;
				UEdGraphPin* First = G.Walk(E.Offset, {}, 1);
				if (!First) continue;
				S.K2->TryCreateConnection(ExecOut(E.Event), First);
				// Events placed as automatic ghosts are disabled until something is wired to them.
				E.Event->SetEnabledState(ENodeEnabledState::Enabled, false);
				E.Event->NodeComment.Reset();
				E.Event->bCommentBubbleVisible = false;
			}

			TArray<FString> Promote;
			for (const FString& Name : G.Missed) if (!Members.Contains(Name) && UberProps.Contains(Name)) Promote.Add(Name);
			if (Promote.Num() == 0 || Attempt > 0) break;
			// Undo this walk (events stay) and try again with the new members.
			for (int32 I = S.Created.Num() - 1; I >= Mark; --I)
			{
				UEdGraphNode* N = S.Created[I];
				if (Cast<UK2Node_Event>(N)) continue;
				FBlueprintEditorUtils::RemoveNode(BP, N, true);
				S.Created.RemoveAt(I);
			}
			for (UEdGraphNode* N : ObjectPtrDecay(EventGraph->Nodes)) if (UK2Node_Event* Ev = Cast<UK2Node_Event>(N)) if (UEdGraphPin* Then = ExecOut(Ev)) Then->BreakAllPinLinks();
			S.Unsupported = UnsupportedBefore;
			S.FailedLinks = FailedBefore;
			for (const FString& Name : Promote) { AddMember(S, Name, UberProps[Name]); Members.Add(Name); }
		}

		for (UEdGraph* Graph : BP->FunctionGraphs) Arrange(ObjectPtrDecay(Graph->Nodes));
		if (EventGraph) Arrange(ObjectPtrDecay(EventGraph->Nodes));

		if (S.Unsupported.Num() > 0 || S.FailedLinks > 0)
		{
			TArray<FString> Parts;
			for (const TPair<FString, int32>& U : S.Unsupported) Parts.Add(FString::Printf(TEXT("%s (x%d)"), *U.Key, U.Value));
			Parts.Sort();
			if (Parts.Num() > 12) { const int32 More = Parts.Num() - 12; Parts.SetNum(12); Parts.Add(FString::Printf(TEXT("%d more"), More)); }
			Ctx.Warn(FString::Printf(TEXT("%s: graphs rebuilt from compiled code with gaps: %d connection(s) refused; not rebuilt: %s"),
				*BP->GetName(), S.FailedLinks, Parts.Num() ? *FString::Join(Parts, TEXT(", ")) : TEXT("nothing")));
		}
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
		return S.Created;
	}

	static bool InGraph(UEdGraphNode* N) { return N && N->GetGraph() && N->GetGraph()->Nodes.Contains(N) && FBlueprintEditorUtils::FindBlueprintForNode(N); }

	/** An input the compiler cannot do without and nothing feeds: an untyped wildcard or a by-reference parameter. */
	static bool MissingRequiredInput(UEdGraphNode* N)
	{
		for (UEdGraphPin* Pin : N->Pins)
		{
			if (Pin->Direction != EGPD_Input || Pin->bHidden || Pin->LinkedTo.Num() > 0 || Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec) continue;
			if (Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Wildcard) return true;
			if (Pin->PinType.bIsReference && !Pin->PinType.IsContainer() && Pin->PinName != UEdGraphSchema_K2::PN_Self && Pin->DefaultValue.IsEmpty() && Pin->DefaultObject == nullptr) return true;
			if (Pin->PinType.IsContainer()) return true;
			if (Pin->PinName == UEdGraphSchema_K2::PN_Self)
			{
				// A target of another class needs something wired in; only this class's own may stay empty.
				UClass* Needed = Cast<UClass>(Pin->PinType.PinSubCategoryObject.Get());
				UBlueprint* BP = FBlueprintEditorUtils::FindBlueprintForNode(N);
				UClass* Own = BP ? (BP->SkeletonGeneratedClass ? BP->SkeletonGeneratedClass : BP->GeneratedClass) : nullptr;
				if (Needed && Own && !Own->IsChildOf(Needed) && !(Own->ImplementsInterface(Needed))) return true;
			}
		}
		return false;
	}

	void CompileAndPrune(FBuildContext& Ctx, UBlueprint* BP, TArray<UEdGraphNode*>& Created)
	{
		const UEdGraphSchema_K2* K2 = GetDefault<UEdGraphSchema_K2>();
		// Errors named by the compiler log, traced back from intermediate nodes to the graph's own.
		TSet<UEdGraphNode*> Blamed;
		TArray<FString> Errors; // distinct error texts of the last compile
		auto Compile = [&]()
		{
			Errors.Reset();
			FCompilerResultsLog Log;
			Log.SetSilentMode(true);
			FKismetEditorUtilities::CompileBlueprint(BP, EBlueprintCompileOptions::SkipGarbageCollection, &Log);
			Blamed.Reset();
			for (const TSharedRef<FTokenizedMessage>& Message : Log.Messages)
			{
				if (Message->GetSeverity() > EMessageSeverity::Error) continue;
				Errors.AddUnique(Message->ToText().ToString().Left(160));
				for (const TSharedRef<IMessageToken>& Token : Message->GetMessageTokens())
				{
					if (Token->GetType() != EMessageToken::EdGraph) continue;
					const FEdGraphToken& Graph = static_cast<const FEdGraphToken&>(*Token);
					const UObject* Object = Graph.GetPin() ? Graph.GetPin()->GetOwningNodeUnchecked() : Graph.GetGraphObject();
					if (!Object) continue;
					const UObject* Source = Log.FindSourceObject(Object);
					for (const UObject* O : { Object, Source })
					{
						if (UEdGraphNode* N = const_cast<UEdGraphNode*>(Cast<UEdGraphNode>(O))) Blamed.Add(N);
					}
				}
			}
		};
		Compile();
		int32 Removed = 0;
		bool bOurs = BP->Status == BS_Error; // errors still trace back to rebuilt nodes
		for (int32 Pass = 0; Pass < 25 && (BP->Status == BS_Error || Removed > 0); ++Pass)
		{
			// Nodes that were wired to a removed one keep the pin types the wire gave them until
			// they are rebuilt, which loading the Blueprint does: a cast left without an input
			// compiles now and fails once reloaded. Rebuilt here, the compile sees what a load will.
			if (BP->Status != BS_Error)
			{
				FBlueprintEditorUtils::RefreshAllNodes(BP);
				Compile();
				if (BP->Status != BS_Error) break;
			}
			TArray<UEdGraphNode*> Bad;
			for (UEdGraphNode* N : Created) if (InGraph(N) && ((N->bHasCompilerMessage && N->ErrorType <= EMessageSeverity::Error) || Blamed.Contains(N) || MissingRequiredInput(N))) Bad.Add(N);
			bOurs = Bad.Num() > 0;
			if (!bOurs) break;
			for (UEdGraphNode* N : Bad)
			{
				// Keep the flow: whatever ran into the node now runs what came after it.
				UEdGraphPin* In = ExecIn(N);
				UEdGraphPin* Out = ExecOut(N);
				if (In && Out && Out->LinkedTo.Num() == 1)
				{
					UEdGraphPin* After = Out->LinkedTo[0];
					const TArray<UEdGraphPin*> Before = In->LinkedTo;
					N->BreakAllNodeLinks();
					for (UEdGraphPin* B : Before) if (InGraph(B->GetOwningNode()) && InGraph(After->GetOwningNode())) K2->TryCreateConnection(B, After);
				}
				FBlueprintEditorUtils::RemoveNode(BP, N, true);
				Created.Remove(N);
				++Removed;
			}
			Compile();
		}
		if (BP->Status == BS_Error && !bOurs)
		{
			// What is left comes from elsewhere (the widget tree, a missing parent): the graphs stay.
			TArray<FString> First(Errors.GetData(), FMath::Min(Errors.Num(), 3));
			Ctx.Warn(FString::Printf(TEXT("%s: compile errors remain outside the rebuilt graphs%s; %d error(s), first: %s"), *BP->GetName(),
				Removed > 0 ? *FString::Printf(TEXT("; %d rebuilt node(s) did not compile and were taken out"), Removed) : TEXT(""),
				Errors.Num(), *FString::Join(First, TEXT(" | "))));
		}
		else if (BP->Status == BS_Error)
		{
			for (UEdGraphNode* N : Created) if (InGraph(N)) FBlueprintEditorUtils::RemoveNode(BP, N, true);
			Created.Reset();
			Compile();
			Ctx.Warn(FString::Printf(TEXT("%s: the rebuilt graphs did not compile and were taken out; signatures are kept"), *BP->GetName()));
		}
		else if (Removed > 0)
		{
			Ctx.Warn(FString::Printf(TEXT("%s: %d rebuilt node(s) did not compile and were taken out"), *BP->GetName(), Removed));
		}
	}
}
