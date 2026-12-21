// Data-driven assets whose content is not stored as properties: table rows,
// string tables, user-defined struct members and enum entries.

#include "Builders/BuilderUtils.h"
#include "Engine/DataTable.h"
#include "Engine/CompositeDataTable.h"
#include "Engine/CurveTable.h"
#include "Engine/CompositeCurveTable.h"
#include "Engine/UserDefinedStruct.h"
#include "Engine/UserDefinedEnum.h"
#include "Internationalization/StringTable.h"
#include "Internationalization/StringTableCore.h"
#include "Kismet2/StructureEditorUtils.h"
#include "Kismet2/EnumEditorUtils.h"
#include "UserDefinedStructure/UserDefinedStructEditorData.h"
#include "EdGraph/EdGraphPin.h"

namespace
{
	using namespace RefractionUtil;

	// ------------------------------------------------------------------ data table

	class FDataTableBuilder : public FRefractionBuilder
	{
	public:
		virtual bool Build(FBuildContext& Ctx) override
		{
			UDataTable* Table = Cast<UDataTable>(Ctx.Object());
			if (!Table) return false;
			if (Table->IsA<UCompositeDataTable>()) return true; // rows come from the parent tables
			const UScriptStruct* RowStruct = Table->GetRowStruct();
			if (!RowStruct)
			{
				// A game-native row struct: rebuild it from the mappings so every column survives.
				FString Name = Ctx.Json().Get(TEXT("Properties")).Get(TEXT("RowStruct")).GetString(TEXT("ObjectName"));
				Name.Split(TEXT("'"), nullptr, &Name);
				Name.RemoveFromEnd(TEXT("'"));
				if (!Name.IsEmpty())
				{
					Table->RowStruct = Ctx.Session.NativeStruct(Name);
					RowStruct = Table->GetRowStruct();
					if (RowStruct) Ctx.Warn(FString::Printf(TEXT("row struct %s is not in this project; rebuilt as %s"), *Name, *RowStruct->GetPathName()));
				}
			}
			if (!RowStruct)
			{
				// A table class that only carries properties has no rows to read.
				if (Ctx.Json().Get(TEXT("Rows")).Num() == 0) return true;
				Ctx.Warn(TEXT("data table has rows but no row struct"));
				return false;
			}
			const FRJ Rows = Ctx.Json().Get(TEXT("Rows"));
			Table->EmptyTable();
			uint8* Row = (uint8*)FMemory::Malloc(FMath::Max(1, RowStruct->GetStructureSize()), RowStruct->GetMinAlignment());
			for (int32 I = 0; I < Rows.Num(); ++I)
			{
				RowStruct->InitializeStruct(Row);
				ApplyStruct(Ctx, RowStruct, Row, Rows[I]);
				Table->AddRow(FName(*Rows.KeyAt(I)), *reinterpret_cast<const FTableRowBase*>(Row));
				RowStruct->DestroyStruct(Row);
			}
			FMemory::Free(Row);
			return true;
		}
	};

	// ------------------------------------------------------------------ curve table

	class FCurveTableBuilder : public FRefractionBuilder
	{
	public:
		virtual bool Build(FBuildContext& Ctx) override
		{
			UCurveTable* Table = Cast<UCurveTable>(Ctx.Object());
			if (!Table) return false;
			if (Table->IsA<UCompositeCurveTable>()) return true;
			const FRJ Rows = Ctx.Json().Get(TEXT("Rows"));
			const bool bSimple = Ctx.Json().GetString(TEXT("CurveTableMode")).Contains(TEXT("Simple"));
			Table->EmptyTable();
			for (int32 I = 0; I < Rows.Num(); ++I)
			{
				const FName Name(*Rows.KeyAt(I));
				if (bSimple)
				{
					FSimpleCurve& Curve = Table->AddSimpleCurve(Name);
					ApplyStruct(Ctx, FSimpleCurve::StaticStruct(), &Curve, Rows[I]);
				}
				else
				{
					FRichCurve& Curve = Table->AddRichCurve(Name);
					ApplyStruct(Ctx, FRichCurve::StaticStruct(), &Curve, Rows[I]);
				}
			}
			Table->OnCurveTableChanged().Broadcast();
			return true;
		}
	};

	// ------------------------------------------------------------------ string table

	class FStringTableBuilder : public FRefractionBuilder
	{
	public:
		virtual bool Build(FBuildContext& Ctx) override
		{
			UStringTable* Asset = Cast<UStringTable>(Ctx.Object());
			if (!Asset) return false;
			const FRJ Data = Ctx.Json().Get(TEXT("StringTable"));
			FStringTableRef Table = Asset->GetMutableStringTable();
			Table->ClearSourceStrings();
			Table->SetNamespace(Data.GetString(TEXT("TableNamespace")));
			const FRJ Entries = Data.Get(TEXT("KeysToEntries"));
			for (int32 I = 0; I < Entries.Num(); ++I) Table->SetSourceString(Entries.KeyAt(I), Entries[I].AsString());
			const FRJ Meta = Data.Get(TEXT("KeysToMetaData"));
			for (int32 I = 0; I < Meta.Num(); ++I)
			{
				const FRJ Pairs = Meta[I];
				for (int32 K = 0; K < Pairs.Num(); ++K) Table->SetMetaData(Meta.KeyAt(I), FName(*Pairs.KeyAt(K)), Pairs[K].AsString());
			}
			return true;
		}
	};

	// ------------------------------------------------------------------ user-defined struct

	class FUserDefinedStructBuilder : public FRefractionBuilder
	{
	public:
		virtual UObject* Create(FBuildContext& Ctx, UObject* Outer, UClass* Class, FName Name, EObjectFlags Flags) override
		{
			return FStructureEditorUtils::CreateUserDefinedStruct(Outer, Name, Flags);
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			UUserDefinedStruct* Struct = Cast<UUserDefinedStruct>(Ctx.Object());
			if (!Struct) return false;
			TArray<FStructVariableDescription>& Vars = FStructureEditorUtils::GetVarDesc(Struct);
			const TArray<FRJ> Props = PropertyList(Ctx, Ctx.Json());

			// Tooltips from cooked metadata, keyed by member name.
			TMap<FString, FString> Tooltips;
			for (int32 Child : ChildrenOf(Ctx.Package, Ctx.Index))
			{
				const FRJ Fields = Ctx.Package.Slots[Child].Json.Get(TEXT("Properties")).Get(TEXT("FieldMetaData"));
				for (int32 F = 0; F < Fields.Num(); ++F)
				{
					const FString Field = Fields[F].Get(TEXT("Key")).GetString(TEXT("FieldPath"), Fields[F].GetString(TEXT("Key")));
					const FRJ Data = Fields[F].Get(TEXT("Value")).Get(TEXT("ObjectMetaData"));
					for (int32 M = 0; M < Data.Num(); ++M)
					{
						if (Data[M].GetString(TEXT("Key")) == TEXT("Tooltip")) Tooltips.Add(Field.RightChop(Field.Find(TEXT(":")) + 1), Data[M].GetString(TEXT("Value")));
					}
				}
			}

			TArray<FStructVariableDescription> New;
			for (const FRJ& P : Props)
			{
				FEdGraphPinType Pin;
				const FString Name = P.GetString(TEXT("Name"));
				if (!PinTypeFromJson(Ctx, P, Pin))
				{
					Ctx.Warn(FString::Printf(TEXT("member %s has an unsupported type %s"), *Name, *P.GetString(TEXT("Type"))));
					continue;
				}
				FStructVariableDescription D;
				FGuid Guid;
				D.FriendlyName = StripGuidSuffix(Name, &Guid);
				D.VarName = FName(*Name);
				D.VarGuid = Guid.IsValid() ? Guid : FGuid::NewGuid();
				D.SetPinType(Pin);
				const FString Flags = P.GetString(TEXT("PropertyFlags"));
				D.bDontEditOnInstance = Flags.Contains(TEXT("DisableEditOnInstance"));
				D.bEnableSaveGame = Flags.Contains(TEXT("SaveGame"));
				if (const FString* Tip = Tooltips.Find(Name)) D.ToolTip = *Tip;
				New.Add(MoveTemp(D));
			}
			if (New.Num() == 0)
			{
				Ctx.Warn(TEXT("struct has no members"));
				return false;
			}
			Vars = MoveTemp(New);
			FStructureEditorUtils::OnStructureChanged(Struct, FStructureEditorUtils::Unknown);

			// Defaults: apply the cooked default instance, then store each member as text.
			if (const FRJ Defaults = Ctx.Json().Get(TEXT("DefaultProperties")))
			{
				uint8* Mem = (uint8*)FMemory::Malloc(FMath::Max(1, Struct->GetStructureSize()), Struct->GetMinAlignment());
				Struct->InitializeStruct(Mem);
				ApplyStruct(Ctx, Struct, Mem, Defaults);
				for (TFieldIterator<FProperty> It(Struct); It; ++It)
				{
					if (FStructVariableDescription* D = FStructureEditorUtils::GetVarDescByGuid(Struct, FStructureEditorUtils::GetGuidForProperty(*It)))
					{
						FString Text;
						It->ExportTextItem_Direct(Text, It->ContainerPtrToValuePtr<void>(Mem), nullptr, nullptr, PPF_None);
						D->DefaultValue = Text;
						D->CurrentDefaultValue = Text;
					}
				}
				Struct->DestroyStruct(Mem);
				FMemory::Free(Mem);
				FStructureEditorUtils::OnStructureChanged(Struct, FStructureEditorUtils::DefaultValueChanged);
			}
			return true;
		}
	};

	// ------------------------------------------------------------------ user-defined enum

	class FUserDefinedEnumBuilder : public FRefractionBuilder
	{
	public:
		virtual UObject* Create(FBuildContext& Ctx, UObject* Outer, UClass* Class, FName Name, EObjectFlags Flags) override
		{
			return FEnumEditorUtils::CreateUserDefinedEnum(Outer, Name, Flags);
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			UUserDefinedEnum* Enum = Cast<UUserDefinedEnum>(Ctx.Object());
			if (!Enum) return false;
			const FRJ Names = Ctx.Json().Get(TEXT("Names"));
			TArray<TPair<FName, int64>> Pairs;
			int32 MaxIndex = -1;
			const FString Prefix = Enum->GetName() + TEXT("::");
			for (int32 I = 0; I < Names.Num(); ++I)
			{
				FString Short = Names.KeyAt(I);
				int32 Sep = Short.Find(TEXT("::"));
				if (Sep != INDEX_NONE) Short = Short.Mid(Sep + 2);
				if (Short.EndsWith(TEXT("_MAX")) && I == Names.Num() - 1) continue;
				Pairs.Emplace(FName(*(Prefix + Short)), Names[I].AsInt());
				if (Short.StartsWith(TEXT("NewEnumerator")) && Short.Mid(13).IsNumeric()) MaxIndex = FMath::Max(MaxIndex, FCString::Atoi(*Short.Mid(13)));
			}
			if (Pairs.Num() == 0) return true;
			Enum->SetEnums(Pairs, UEnum::ECppForm::Namespaced, EEnumFlags::None, true);
			Enum->UniqueNameIndex = FMath::Max<int32>((int32)Enum->UniqueNameIndex, MaxIndex + 1);
			return true;
		}

		virtual void Finish(FBuildContext& Ctx) override
		{
			if (UUserDefinedEnum* Enum = Cast<UUserDefinedEnum>(Ctx.Object())) FEnumEditorUtils::EnsureAllDisplayNamesExist(Enum);
		}
	};
}

REFRACTION_BUILDER("DataTable", FDataTableBuilder);
REFRACTION_BUILDER("CurveTable", FCurveTableBuilder);
REFRACTION_BUILDER("StringTable", FStringTableBuilder);
REFRACTION_BUILDER("UserDefinedStruct", FUserDefinedStructBuilder);
REFRACTION_BUILDER("UserDefinedEnum", FUserDefinedEnumBuilder);
