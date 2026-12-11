#include "RefractionSchemaDumpCommandlet.h"

#include "Dom/JsonObject.h"
#include "Misc/FileHelper.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "UObject/EnumProperty.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

namespace
{
	/** A property in the terms mappings describe them: its class name, plus what a container holds and which struct or enum it is. */
	TSharedRef<FJsonObject> Describe(const FProperty* Property)
	{
		TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
		if (!Property) return Out;
		Out->SetStringField(TEXT("Type"), Property->GetClass()->GetName());
		if (const FStructProperty* S = CastField<FStructProperty>(Property))
		{
			if (S->Struct) Out->SetStringField(TEXT("StructType"), S->Struct->GetName());
		}
		else if (const FByteProperty* B = CastField<FByteProperty>(Property))
		{
			// A byte standing for an enum reads as the enum; one standing for a number does not.
			if (B->Enum)
			{
				Out->SetStringField(TEXT("EnumName"), B->Enum->GetName());
				Out->SetBoolField(TEXT("IsEnumAsByte"), true);
			}
		}
		else if (const FEnumProperty* E = CastField<FEnumProperty>(Property))
		{
			if (E->GetEnum()) Out->SetStringField(TEXT("EnumName"), E->GetEnum()->GetName());
			Out->SetObjectField(TEXT("InnerType"), Describe(E->GetUnderlyingProperty()));
		}
		else if (const FArrayProperty* A = CastField<FArrayProperty>(Property))
		{
			Out->SetObjectField(TEXT("InnerType"), Describe(A->Inner));
		}
		else if (const FSetProperty* Set = CastField<FSetProperty>(Property))
		{
			Out->SetObjectField(TEXT("InnerType"), Describe(Set->ElementProp));
		}
		else if (const FMapProperty* M = CastField<FMapProperty>(Property))
		{
			Out->SetObjectField(TEXT("InnerType"), Describe(M->KeyProp));
			Out->SetObjectField(TEXT("ValueType"), Describe(M->ValueProp));
		}
		return Out;
	}

	/**
	 * A struct's own properties in the order serialization counts them: the property link runs
	 * a struct's own properties before inherited ones, so its own part is the front of the link.
	 */
	TArray<TSharedPtr<FJsonValue>> OwnProperties(const UStruct* Struct, int32& OutSlots)
	{
		TArray<TSharedPtr<FJsonValue>> Listed;
		OutSlots = 0;
		for (const FProperty* P = Struct->PropertyLink; P; P = P->PropertyLinkNext)
		{
			if (P->GetOwnerStruct() != Struct) break;
			TSharedRef<FJsonObject> Entry = Describe(P);
			Entry->SetStringField(TEXT("Name"), P->GetName());
			if (P->ArrayDim > 1) Entry->SetNumberField(TEXT("ArraySize"), P->ArrayDim);
			OutSlots += P->ArrayDim;
			Listed.Add(MakeShared<FJsonValueObject>(Entry));
		}
		return Listed;
	}
}

URefractionSchemaDumpCommandlet::URefractionSchemaDumpCommandlet()
{
	IsClient = false;
	IsEditor = true;
	IsServer = false;
	LogToConsole = true;
}

int32 URefractionSchemaDumpCommandlet::Main(const FString& Params)
{
	FString Out;
	if (!FParse::Value(*Params, TEXT("out="), Out) || Out.IsEmpty())
	{
		UE_LOG(LogTemp, Error, TEXT("RefractionSchemaDump: give the output file with -out=<file>"));
		return 1;
	}

	TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
	// A dump read against another engine counts the same properties in another order, so Prism refuses a mismatch.
	TSharedRef<FJsonObject> Engine = MakeShared<FJsonObject>();
	Engine->SetNumberField(TEXT("Major"), ENGINE_MAJOR_VERSION);
	Engine->SetNumberField(TEXT("Minor"), ENGINE_MINOR_VERSION);
	Engine->SetNumberField(TEXT("Patch"), ENGINE_PATCH_VERSION);
	Root->SetObjectField(TEXT("$Engine"), Engine);

	int32 Classes = 0, Structs = 0;
	for (TObjectIterator<UStruct> It; It; ++It)
	{
		UStruct* Struct = *It;
		if (!Struct || (!Struct->IsA<UClass>() && !Struct->IsA<UScriptStruct>())) continue;
		// Written even with no properties of its own: a reader walks every super to count a class's slots.
		int32 Slots = 0;
		TArray<TSharedPtr<FJsonValue>> Listed = OwnProperties(Struct, Slots);
		TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
		if (const UStruct* Super = Struct->GetSuperStruct()) Entry->SetStringField(TEXT("Super"), Super->GetName());
		Entry->SetNumberField(TEXT("Slots"), Slots);
		Entry->SetArrayField(TEXT("Properties"), Listed);
		Root->SetObjectField(Struct->GetName(), Entry);
		Struct->IsA<UClass>() ? ++Classes : ++Structs;
	}

	FString Written;
	TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Written);
	if (!FJsonSerializer::Serialize(Root, Writer) || !FFileHelper::SaveStringToFile(Written, *Out, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		UE_LOG(LogTemp, Error, TEXT("RefractionSchemaDump: could not write %s"), *Out);
		return 1;
	}
	UE_LOG(LogTemp, Display, TEXT("RefractionSchemaDump: wrote %d classes and %d structs to %s"), Classes, Structs, *Out);
	return 0;
}
