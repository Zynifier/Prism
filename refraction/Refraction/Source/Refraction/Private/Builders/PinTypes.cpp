// Cooked property descriptions -> blueprint pin types, shared by user-defined
// structs, blueprint variables and function signatures.

#include "Builders/BuilderUtils.h"
#include "EdGraphSchema_K2.h"
#include "EdGraph/EdGraphPin.h"

namespace RefractionUtil
{
	FRJ Deref(FBuildContext& Ctx, FRJ Value)
	{
		if (!Value.IsObject() || !Value.Has(TEXT("ObjectPath"))) return Value;
		const FString Path = Value.GetString(TEXT("ObjectPath"));
		int32 Dot;
		if (!Path.FindLastChar('.', Dot)) return Value;
		const FString Tail = Path.Mid(Dot + 1);
		if (!Tail.IsNumeric()) return Value;
		if (Ctx.Session.FindPackage(Path.Left(Dot)) != &Ctx.Package) return Value;
		const int32 Index = FCString::Atoi(*Tail);
		return Ctx.Package.Exports.Num() > Index ? Ctx.Package.Exports[Index] : Value;
	}

	TArray<FRJ> PropertyList(FBuildContext& Ctx, FRJ Owner)
	{
		TArray<FRJ> Out;
		if (FRJ Inline = Owner.Get(TEXT("ChildProperties")))
		{
			for (int32 I = 0; I < Inline.Num(); ++I) Out.Add(Inline[I]);
			return Out;
		}
		// UE4: "Children" holds the head of a "Next"-linked list of property exports
		// (functions are mixed in for classes and are skipped here).
		const FRJ Children = Owner.Get(TEXT("Children"));
		for (int32 I = 0; I < Children.Num(); ++I)
		{
			TSet<int32> Seen;
			FRJ Cur = Deref(Ctx, Children[I]);
			while (Cur.IsObject() && Cur.Has(TEXT("Type")))
			{
				const int32 Index = Cur.Index;
				if (Seen.Contains(Index)) break;
				Seen.Add(Index);
				if (Cur.GetString(TEXT("Type")).EndsWith(TEXT("Property"))) Out.Add(Cur);
				const FRJ Next = Cur.Get(TEXT("Next"));
				if (!Next) break;
				Cur = Deref(Ctx, Next);
			}
			if (Out.Num() > 0) break; // the first child heads the whole chain
		}
		return Out;
	}

	FString StripGuidSuffix(const FString& Name, FGuid* OutGuid)
	{
		// Blueprint member names end in "_<id>_<32 hex digits>".
		int32 Last;
		if (!Name.FindLastChar('_', Last) || Name.Len() - Last - 1 != 32) return Name;
		const FString Hex = Name.Mid(Last + 1);
		FGuid Guid;
		if (!FGuid::ParseExact(Hex, EGuidFormats::Digits, Guid)) return Name;
		const FString Rest = Name.Left(Last);
		int32 Prev;
		if (!Rest.FindLastChar('_', Prev) || !Rest.Mid(Prev + 1).IsNumeric()) return Name;
		if (OutGuid) *OutGuid = Guid;
		return Rest.Left(Prev);
	}

	static UObject* RefObject(FBuildContext& Ctx, FRJ Ref)
	{
		return Ref ? Ctx.Session.ResolveReference(Ref, &Ctx.Package) : nullptr;
	}

	/** Pin category for a single (non-container) property. */
	static bool Terminal(FBuildContext& Ctx, FRJ P, FName& Category, FName& SubCategory, TWeakObjectPtr<UObject>& SubObject, bool& bWeak)
	{
		const FString T = P.GetString(TEXT("Type"));
		SubCategory = NAME_None;
		SubObject = nullptr;
		bWeak = false;
		if (T == TEXT("BoolProperty")) { Category = UEdGraphSchema_K2::PC_Boolean; return true; }
		if (T == TEXT("IntProperty") || T == TEXT("Int32Property") || T == TEXT("UInt32Property") || T == TEXT("Int16Property") || T == TEXT("UInt16Property") || T == TEXT("Int8Property")) { Category = UEdGraphSchema_K2::PC_Int; return true; }
		if (T == TEXT("Int64Property") || T == TEXT("UInt64Property")) { Category = UEdGraphSchema_K2::PC_Int64; return true; }
		if (T == TEXT("FloatProperty")) { Category = UEdGraphSchema_K2::PC_Real; SubCategory = UEdGraphSchema_K2::PC_Float; return true; }
		if (T == TEXT("DoubleProperty")) { Category = UEdGraphSchema_K2::PC_Real; SubCategory = UEdGraphSchema_K2::PC_Double; return true; }
		if (T == TEXT("NameProperty")) { Category = UEdGraphSchema_K2::PC_Name; return true; }
		if (T == TEXT("StrProperty")) { Category = UEdGraphSchema_K2::PC_String; return true; }
		if (T == TEXT("TextProperty")) { Category = UEdGraphSchema_K2::PC_Text; return true; }
		if (T == TEXT("ByteProperty") || T == TEXT("EnumProperty"))
		{
			Category = UEdGraphSchema_K2::PC_Byte;
			SubObject = Cast<UEnum>(RefObject(Ctx, P.Get(TEXT("Enum"))));
			return true;
		}
		if (T == TEXT("StructProperty"))
		{
			UScriptStruct* S = Cast<UScriptStruct>(RefObject(Ctx, P.Get(TEXT("Struct"))));
			if (!S) return false;
			Category = UEdGraphSchema_K2::PC_Struct;
			SubObject = S;
			return true;
		}
		if (T == TEXT("ObjectProperty") || T == TEXT("WeakObjectProperty") || T == TEXT("LazyObjectProperty") || T == TEXT("ObjectPtrProperty"))
		{
			Category = UEdGraphSchema_K2::PC_Object;
			SubObject = Cast<UClass>(RefObject(Ctx, P.Get(TEXT("PropertyClass"))));
			if (!SubObject.IsValid()) SubObject = UObject::StaticClass();
			bWeak = T == TEXT("WeakObjectProperty");
			return true;
		}
		if (T == TEXT("ClassProperty") || T == TEXT("ClassPtrProperty"))
		{
			Category = UEdGraphSchema_K2::PC_Class;
			SubObject = Cast<UClass>(RefObject(Ctx, P.Get(TEXT("MetaClass"))));
			if (!SubObject.IsValid()) SubObject = UObject::StaticClass();
			return true;
		}
		if (T == TEXT("SoftObjectProperty"))
		{
			Category = UEdGraphSchema_K2::PC_SoftObject;
			SubObject = Cast<UClass>(RefObject(Ctx, P.Get(TEXT("PropertyClass"))));
			if (!SubObject.IsValid()) SubObject = UObject::StaticClass();
			return true;
		}
		if (T == TEXT("SoftClassProperty"))
		{
			Category = UEdGraphSchema_K2::PC_SoftClass;
			SubObject = Cast<UClass>(RefObject(Ctx, P.Get(TEXT("MetaClass"))));
			if (!SubObject.IsValid()) SubObject = UObject::StaticClass();
			return true;
		}
		if (T == TEXT("InterfaceProperty"))
		{
			Category = UEdGraphSchema_K2::PC_Interface;
			SubObject = Cast<UClass>(RefObject(Ctx, P.Get(TEXT("InterfaceClass"))));
			return SubObject.IsValid();
		}
		if (T == TEXT("FieldPathProperty")) { Category = UEdGraphSchema_K2::PC_FieldPath; return true; }
		return false;
	}

	bool PinTypeFromJson(FBuildContext& Ctx, FRJ Prop, FEdGraphPinType& Out)
	{
		Out = FEdGraphPinType();
		FRJ P = Deref(Ctx, Prop);
		const FString T = P.GetString(TEXT("Type"));
		FRJ Elem = P;
		if (T == TEXT("ArrayProperty"))
		{
			Out.ContainerType = EPinContainerType::Array;
			Elem = Deref(Ctx, P.Get(TEXT("Inner")));
		}
		else if (T == TEXT("SetProperty"))
		{
			Out.ContainerType = EPinContainerType::Set;
			Elem = Deref(Ctx, P.Get(TEXT("ElementProp")));
		}
		else if (T == TEXT("MapProperty"))
		{
			Out.ContainerType = EPinContainerType::Map;
			Elem = Deref(Ctx, P.Get(TEXT("KeyProp")));
			FName VCat, VSub;
			TWeakObjectPtr<UObject> VObj;
			bool bVWeak;
			if (!Terminal(Ctx, Deref(Ctx, P.Get(TEXT("ValueProp"))), VCat, VSub, VObj, bVWeak)) return false;
			Out.PinValueType.TerminalCategory = VCat;
			Out.PinValueType.TerminalSubCategory = VSub;
			Out.PinValueType.TerminalSubCategoryObject = VObj;
		}
		bool bWeak = false;
		if (!Terminal(Ctx, Elem, Out.PinCategory, Out.PinSubCategory, Out.PinSubCategoryObject, bWeak)) return false;
		Out.bIsWeakPointer = bWeak;
		return true;
	}
}
