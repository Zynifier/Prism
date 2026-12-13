// The universal property applier.
//
// Every JSON member of an export's "Properties" is matched to an FProperty of
// the object's class by name and written through engine reflection, so any
// UPROPERTY the engine has is importable without per-type code. Members that
// match nothing are counted in the import report instead of being dropped.

#include "ImportSession.h"

#include "GameplayTagContainer.h"
#include "Internationalization/StringTableRegistry.h"
#include "UObject/EnumProperty.h"
#include "UObject/FieldPathProperty.h"
#include "UObject/SoftObjectPtr.h"
#include "UObject/TextProperty.h"
#include "UObject/PropertyOptional.h"

namespace Refraction
{
	struct FApplyContext
	{
		FImportSession& Session;
		FPackageImport* Pkg;
		UObject* Owner;
		FRefractionBuilder* Builder;
	};

	static void ApplyValue(FApplyContext& Ctx, FProperty* Prop, void* Value, FRJ Json);
	/**
	 * A struct field a later header renamed by prefixing it (Transform -> ActorTransform): the one
	 * property whose name ends with the cooked key, when the cooked data does not name it as well.
	 */
	static FProperty* SuffixField(const UStruct* Struct, const FString& Key, FRJ Obj)
	{
		if (Key.Len() < 4) return nullptr;
		FProperty* Found = nullptr;
		for (TFieldIterator<FProperty> It(Struct); It; ++It)
		{
			const FString Name = It->GetName();
			if (Name.Len() <= Key.Len() || !Name.EndsWith(Key, ESearchCase::CaseSensitive) || Obj.Has(*Name)) continue;
			if (Found) return nullptr;
			Found = *It;
		}
		return Found;
	}

	static void ApplyStruct(FApplyContext& Ctx, const UStruct* Struct, void* Container, FRJ Obj, bool bTopLevel);

	/** Per-struct name lookup, case-insensitive, built once. */
	static FProperty* FindProperty(const UStruct* Struct, const FString& Name)
	{
		struct FCache
		{
			TMap<FString, FProperty*> Map;
		};
		// Only native types are cached: a Blueprint class or user-defined struct is rebuilt when
		// it compiles, freeing its properties, and its address can be reused by a new type.
		static TMap<const UStruct*, TSharedPtr<FCache>> Caches;
		const bool bNative = Struct->GetOutermost()->HasAnyPackageFlags(PKG_CompiledIn);
		TSharedPtr<FCache> Local;
		TSharedPtr<FCache>& Cache = bNative ? Caches.FindOrAdd(Struct) : Local;
		if (!Cache)
		{
			Cache = MakeShared<FCache>();
			for (TFieldIterator<FProperty> It(Struct); It; ++It)
			{
				FProperty* P = *It;
				Cache->Map.Add(P->GetName().ToLower(), P);
				// User-defined struct members are stored as "Name_12_GUID"; match the display name too.
				const FString Authored = P->GetAuthoredName();
				if (Authored != P->GetName()) Cache->Map.Add(Authored.ToLower(), P);
			}
		}
		FProperty** Found = Cache->Map.Find(Name.ToLower());
		if (Found) return *Found;
		// Cooked user-defined struct names keep the GUID suffix; strip it for matching.
		int32 Underscore;
		if (Name.FindChar('_', Underscore))
		{
			TArray<FString> Parts;
			Name.ParseIntoArray(Parts, TEXT("_"));
			if (Parts.Num() >= 3 && Parts.Last().Len() == 32)
			{
				FString Base = FString::Join(TArrayView<const FString>(Parts.GetData(), Parts.Num() - 2), TEXT("_"));
				if (FProperty** ByBase = Cache->Map.Find(Base.ToLower())) return *ByBase;
			}
		}
		return nullptr;
	}

	static bool ParseGuid(const FString& S, FGuid& Out)
	{
		const FString Digits = S.Replace(TEXT("-"), TEXT("")).Replace(TEXT("{"), TEXT("")).Replace(TEXT("}"), TEXT(""));
		return Digits.Len() == 32 ? FGuid::Parse(Digits, Out) : FGuid::Parse(S, Out);
	}

	static int64 EnumValue(const UEnum* Enum, FRJ Json, bool& bOk)
	{
		bOk = true;
		if (!Enum || !Json.IsString()) return Json.AsInt();
		const FString& S = Json.Str();
		int64 V = Enum->GetValueByNameString(S);
		if (V != INDEX_NONE) return V;
		// "E::Value" vs "Value" spellings, and cooked "Value" for namespaced enums.
		FString Short = S;
		int32 Colon;
		if (S.FindLastChar(':', Colon)) Short = S.Mid(Colon + 1);
		for (int32 I = 0; I < Enum->NumEnums(); ++I)
		{
			FString Name = Enum->GetNameStringByIndex(I);
			if (Name.Equals(Short, ESearchCase::IgnoreCase) || Enum->GetNameByIndex(I).ToString().Equals(S, ESearchCase::IgnoreCase))
				return Enum->GetValueByIndex(I);
		}
		if (S.IsNumeric()) return FCString::Atoi64(*S);
		bOk = false;
		return 0;
	}

	static FText MakeText(FRJ Json)
	{
		if (Json.IsString()) return FText::FromString(Json.Str());
		if (!Json.IsObject()) return FText::GetEmpty();
		if (FRJ History = Json.Get(TEXT("TextHistory"))) return MakeText(History);
		const FString TableId = Json.GetString(TEXT("TableId"));
		if (!TableId.IsEmpty()) return FText::FromStringTable(FName(*TableId), Json.GetString(TEXT("Key")));
		if (FRJ Invariant = Json.Get(TEXT("CultureInvariantString"))) return FText::AsCultureInvariant(Invariant.AsString());
		const FString Source = Json.Has(TEXT("SourceString")) ? Json.GetString(TEXT("SourceString")) : Json.GetString(TEXT("LocalizedString"), Json.GetString(TEXT("Text")));
		const FString Key = Json.GetString(TEXT("Key"));
		if (Key.IsEmpty()) return FText::FromString(Source);
		return FText::ChangeKey(Json.GetString(TEXT("Namespace")), Key, FText::FromString(Source));
	}

	static void SetSoftPath(FApplyContext& Ctx, FSoftObjectPath& Out, FRJ Json)
	{
		FString Path;
		if (Json.IsString()) Path = Json.Str();
		else if (Json.IsObject())
		{
			Path = Json.GetString(TEXT("AssetPathName"));
			if (Path.IsEmpty())
			{
				// UE5 split form: { AssetPath: { PackageName, AssetName } }
				const FRJ Asset = Json.Get(TEXT("AssetPath"));
				if (Asset.IsObject()) Path = Asset.GetString(TEXT("PackageName")) + TEXT(".") + Asset.GetString(TEXT("AssetName"));
			}
			const FString Sub = Json.GetString(TEXT("SubPathString"));
			if (!Sub.IsEmpty() && !Path.IsEmpty()) Path += TEXT(":") + Sub;
		}
		if (Path.IsEmpty() || Path == TEXT("None")) { Out.Reset(); return; }
		Out.SetPath(Ctx.Session.RemapSoftPath(Path));
	}

	static bool ApplyNativeStruct(FApplyContext& Ctx, UScriptStruct* Struct, void* Value, FRJ Json)
	{
		static UScriptStruct* GuidStruct = TBaseStructure<FGuid>::Get();
		static UScriptStruct* SoftPathStruct = TBaseStructure<FSoftObjectPath>::Get();
		static UScriptStruct* SoftClassStruct = TBaseStructure<FSoftClassPath>::Get();
		static UScriptStruct* DateTimeStruct = TBaseStructure<FDateTime>::Get();

		if (Struct == GuidStruct)
		{
			FGuid G;
			if (Json.IsString() && ParseGuid(Json.Str(), G)) *(FGuid*)Value = G;
			else if (Json.IsObject()) return false; // {A,B,C,D}
			return true;
		}
		if (Struct == SoftPathStruct || Struct == SoftClassStruct)
		{
			SetSoftPath(Ctx, *(FSoftObjectPath*)Value, Json);
			return true;
		}
		static UScriptStruct* TimespanStruct = FindObject<UScriptStruct>(nullptr, TEXT("/Script/CoreUObject.Timespan"));
		if (Struct == DateTimeStruct || Struct == TimespanStruct)
		{
			// Both are one int64 of ticks the engine keeps private; cooked as the number or {"Ticks": n}.
			if (Json.IsNumber()) { *(int64*)Value = Json.AsInt(); return true; }
			if (Json.IsObject() && Json.Has(TEXT("Ticks"))) { *(int64*)Value = Json.GetInt(TEXT("Ticks")); return true; }
		}
		if (Struct == FGameplayTag::StaticStruct() && Json.IsString())
		{
			FGameplayTag& Tag = *(FGameplayTag*)Value;
			Tag = FGameplayTag::RequestGameplayTag(FName(*Json.Str()), false);
			if (!Tag.IsValid())
			{
				// Keep the cooked name even when the project does not register the tag.
				FNameProperty* NameProp = CastField<FNameProperty>(Struct->FindPropertyByName(TEXT("TagName")));
				if (NameProp) NameProp->SetPropertyValue_InContainer(Value, FName(*Json.Str()));
			}
			return true;
		}
		if (Struct == FGameplayTagContainer::StaticStruct())
		{
			FGameplayTagContainer& Container = *(FGameplayTagContainer*)Value;
			Container.Reset();
			FRJ Tags = Json.IsArray() ? Json : Json.Get(TEXT("GameplayTags"));
			FArrayProperty* TagsProp = CastField<FArrayProperty>(Struct->FindPropertyByName(TEXT("GameplayTags")));
			if (TagsProp)
			{
				FScriptArrayHelper Helper(TagsProp, TagsProp->ContainerPtrToValuePtr<void>(Value));
				Helper.Resize(Tags.Num());
				for (int32 I = 0; I < Tags.Num(); ++I)
				{
					FRJ T = Tags[I];
					const FString Name = T.IsString() ? T.Str() : T.GetString(TEXT("TagName"));
					FGameplayTag* Tag = (FGameplayTag*)Helper.GetRawPtr(I);
					*Tag = FGameplayTag::RequestGameplayTag(FName(*Name), false);
					if (!Tag->IsValid())
					{
						if (FNameProperty* NameProp = CastField<FNameProperty>(FGameplayTag::StaticStruct()->FindPropertyByName(TEXT("TagName"))))
							NameProp->SetPropertyValue_InContainer(Tag, FName(*Name));
					}
				}
			}
			Container.FillParentTags();
			return true;
		}
		return false;
	}

	static UObject* ResolveObject(FApplyContext& Ctx, FRJ Json, UClass* Expected)
	{
		if (Json.IsObject()) return Ctx.Session.ResolveReference(Json, Ctx.Pkg, Expected);
		if (Json.IsString())
		{
			const FString& S = Json.Str();
			if (S.IsEmpty() || S == TEXT("None")) return nullptr;
			// Plain object path.
			const FString Path = Ctx.Session.RemapSoftPath(S);
			UObject* Obj = StaticFindObject(Expected ? Expected : UObject::StaticClass(), nullptr, *Path);
			return Obj ? Obj : StaticLoadObject(Expected ? Expected : UObject::StaticClass(), nullptr, *Path, nullptr, LOAD_NoWarn | LOAD_Quiet);
		}
		return nullptr;
	}

	static void ApplyValue(FApplyContext& Ctx, FProperty* Prop, void* Value, FRJ Json)
	{
		if (!Json.IsValid()) return;

		if (FBoolProperty* B = CastField<FBoolProperty>(Prop))
		{
			B->SetPropertyValue(Value, Json.AsBool());
		}
		else if (FEnumProperty* E = CastField<FEnumProperty>(Prop))
		{
			bool bOk;
			const int64 V = EnumValue(E->GetEnum(), Json, bOk);
			if (bOk) E->GetUnderlyingProperty()->SetIntPropertyValue(Value, V);
			else Ctx.Session.Warn(FString::Printf(TEXT("%s: no value %s in %s"), *GetNameSafe(Ctx.Owner), *Json.AsString(), *E->GetEnum()->GetName()));
		}
		else if (FNumericProperty* N = CastField<FNumericProperty>(Prop))
		{
			if (UEnum* Enum = N->GetIntPropertyEnum())
			{
				bool bOk;
				const int64 V = EnumValue(Enum, Json, bOk);
				if (bOk) N->SetIntPropertyValue(Value, V);
			}
			else if (N->IsFloatingPoint()) N->SetFloatingPointPropertyValue(Value, Json.AsDouble());
			else if (Json.IsNumber() && !Json.Doc->Nodes[Json.Index].bInt) N->SetIntPropertyValue(Value, (int64)Json.Number());
			else if (CastField<FUInt64Property>(Prop)) N->SetIntPropertyValue(Value, (uint64)Json.AsInt());
			else N->SetIntPropertyValue(Value, Json.AsInt());
		}
		else if (FStrProperty* S = CastField<FStrProperty>(Prop))
		{
			S->SetPropertyValue(Value, Json.AsString());
		}
		else if (FNameProperty* Nm = CastField<FNameProperty>(Prop))
		{
			Nm->SetPropertyValue(Value, FName(*Json.AsString()));
		}
		else if (FTextProperty* T = CastField<FTextProperty>(Prop))
		{
			T->SetPropertyValue(Value, MakeText(Json));
		}
		else if (FStructProperty* St = CastField<FStructProperty>(Prop))
		{
			if (ApplyNativeStruct(Ctx, St->Struct, Value, Json)) return;
			if (Json.IsObject())
			{
				ApplyStruct(Ctx, St->Struct, Value, Json, false);
			}
			else if (Json.IsString())
			{
				St->ImportText_Direct(*Json.Str(), Value, Ctx.Owner, PPF_None);
			}
			else
			{
				// A wrapper struct cooked as its single value (FPerPlatformFloat, FFrameNumber, ...).
				TFieldIterator<FProperty> First(St->Struct);
				if (First) ApplyValue(Ctx, *First, First->ContainerPtrToValuePtr<void>(Value), Json);
			}
		}
		else if (FArrayProperty* A = CastField<FArrayProperty>(Prop))
		{
			FScriptArrayHelper Helper(A, Value);
			if (!Json.IsArray())
			{
				Helper.Resize(1);
				ApplyValue(Ctx, A->Inner, Helper.GetRawPtr(0), Json);
				return;
			}
			Helper.Resize(Json.Num());
			for (int32 I = 0; I < Json.Num(); ++I) ApplyValue(Ctx, A->Inner, Helper.GetRawPtr(I), Json[I]);
		}
		else if (FSetProperty* SetP = CastField<FSetProperty>(Prop))
		{
			FScriptSetHelper Helper(SetP, Value);
			Helper.EmptyElements();
			for (int32 I = 0; I < Json.Num(); ++I)
			{
				const int32 Idx = Helper.AddDefaultValue_Invalid_NeedsRehash();
				ApplyValue(Ctx, SetP->ElementProp, Helper.GetElementPtr(Idx), Json[I]);
			}
			Helper.Rehash();
		}
		else if (FMapProperty* M = CastField<FMapProperty>(Prop))
		{
			FScriptMapHelper Helper(M, Value);
			Helper.EmptyValues();
			if (Json.IsArray())
			{
				// [{ "Key": k, "Value": v }]
				for (int32 I = 0; I < Json.Num(); ++I)
				{
					const int32 Idx = Helper.AddDefaultValue_Invalid_NeedsRehash();
					ApplyValue(Ctx, M->KeyProp, Helper.GetKeyPtr(Idx), Json[I].Get(TEXT("Key")));
					ApplyValue(Ctx, M->ValueProp, Helper.GetValuePtr(Idx), Json[I].Get(TEXT("Value")));
				}
			}
			else if (Json.IsObject())
			{
				// { "key": value } with string-convertible keys.
				for (int32 I = 0; I < Json.Num(); ++I)
				{
					const int32 Idx = Helper.AddDefaultValue_Invalid_NeedsRehash();
					M->KeyProp->ImportText_Direct(*Json.KeyAt(I), Helper.GetKeyPtr(Idx), Ctx.Owner, PPF_None);
					ApplyValue(Ctx, M->ValueProp, Helper.GetValuePtr(Idx), Json[I]);
				}
			}
			Helper.Rehash();
		}
		else if (FSoftObjectProperty* Soft = CastField<FSoftObjectProperty>(Prop))
		{
			FSoftObjectPath Path;
			SetSoftPath(Ctx, Path, Json);
			*(FSoftObjectPtr*)Value = FSoftObjectPtr(Path);
		}
		else if (FObjectPropertyBase* O = CastField<FObjectPropertyBase>(Prop))
		{
			UClass* Expected = O->PropertyClass;
			if (FClassProperty* C = CastField<FClassProperty>(Prop)) Expected = UClass::StaticClass();
			UObject* Obj = ResolveObject(Ctx, Json, Expected);
			// A reference that could not be resolved keeps the current value (often a constructor default).
			if (!Obj && !Json.IsNull() && !(Json.IsString() && (Json.Str().IsEmpty() || Json.Str() == TEXT("None")))) return;
			if (FClassProperty* C = CastField<FClassProperty>(Prop))
			{
				UClass* Cls = Cast<UClass>(Obj);
				if (Cls && C->MetaClass && !Cls->IsChildOf(C->MetaClass)) Cls = nullptr;
				O->SetObjectPropertyValue(Value, Cls);
			}
			else
			{
				O->SetObjectPropertyValue(Value, Obj);
			}
		}
		else if (FInterfaceProperty* I = CastField<FInterfaceProperty>(Prop))
		{
			UObject* Obj = ResolveObject(Ctx, Json, nullptr);
			FScriptInterface* Iface = (FScriptInterface*)Value;
			Iface->SetObject(Obj);
			Iface->SetInterface(Obj && I->InterfaceClass ? Obj->GetInterfaceAddress(I->InterfaceClass) : nullptr);
		}
		else if (FOptionalProperty* Opt = CastField<FOptionalProperty>(Prop))
		{
			if (Json.IsNull()) Opt->MarkUnset(Value);
			else ApplyValue(Ctx, Opt->GetValueProperty(), Opt->MarkSetAndGetInitializedValuePointerToReplace(Value), Json);
		}
		else if (CastField<FDelegateProperty>(Prop) || CastField<FMulticastDelegateProperty>(Prop))
		{
			// Bindings are rebuilt by Blueprint compilation, not stored values.
		}
		else
		{
			// Field paths and anything newer: the engine's own text import.
			const FString Text = Json.IsString() ? Json.Str() : Json.ToString();
			Prop->ImportText_Direct(*Text, Value, Ctx.Owner, PPF_None);
		}
	}

	/** Values CUE4Parse adds to its JSON that are computed, not stored. */
	static bool IsDerivedField(const UStruct* Struct, const FString& Key)
	{
		if (Struct == TBaseStructure<FQuat>::Get())
		{
			return Key == TEXT("Size") || Key == TEXT("SizeSquared") || Key == TEXT("IsNormalized");
		}
		// A material input names the expression it reads; the material builder wires it by that name.
		if (Key == TEXT("ExpressionName"))
		{
			const FString Name = Struct->GetName();
			return Name == TEXT("ExpressionInput") || Name.EndsWith(TEXT("MaterialInput"));
		}
		return false;
	}

	/** Engine struct fields renamed between engine versions without a core redirect. */
	static FString RenamedField(const UStruct* Struct, const FString& Key)
	{
		static const TMap<FString, FString> Renames = {
			{ TEXT("FontData.LocalFontFaceAsset"), TEXT("FontFaceAsset") },
			// UE4's CommonUI list views named the entry widget class themselves.
			{ TEXT("ListView.ListItemClass"), TEXT("EntryWidgetClass") },
		};
		for (const UStruct* S = Struct; S; S = S->GetSuperStruct())
		{
			if (const FString* Found = Renames.Find(S->GetName() + TEXT(".") + Key)) return *Found;
		}
		return Key;
	}

	static void ApplyStruct(FApplyContext& Ctx, const UStruct* Struct, void* Container, FRJ Obj, bool bTopLevel)
	{
		const UClass* OwnerClass = Ctx.Owner ? Ctx.Owner->GetClass() : nullptr;
		const bool bColor = Struct == TBaseStructure<FColor>::Get() || Struct == TBaseStructure<FLinearColor>::Get();
		for (int32 I = 0; I < Obj.Num(); ++I)
		{
			FString Key = Obj.KeyAt(I);
			if (bColor && Key == TEXT("Hex")) continue;
			if (IsDerivedField(Struct, Key)) continue;
			if (bTopLevel && Ctx.Builder && Ctx.Builder->SkipProperty(Key)) continue;

			// Static arrays are cooked as "Name[2]".
			int32 ArrayIndex = 0;
			int32 Bracket;
			if (Key.EndsWith(TEXT("]")) && Key.FindChar('[', Bracket))
			{
				ArrayIndex = FCString::Atoi(*Key.Mid(Bracket + 1));
				Key.LeftInline(Bracket);
			}
			if (bTopLevel) Key = Ctx.Session.Settings.MapProperty(OwnerClass, Key);

			// FVector2MaterialInput's constant became two floats.
			if (Key == TEXT("Constant") && Struct->GetName() == TEXT("Vector2MaterialInput") && Obj[I].IsObject())
			{
				const FRJ V = Obj[I];
				for (const TCHAR* Axis : {TEXT("X"), TEXT("Y")})
					if (FFloatProperty* F = CastField<FFloatProperty>(FindProperty(Struct, FString(TEXT("Constant")) + Axis)))
						F->SetPropertyValue_InContainer(Container, (float)V.GetDouble(Axis));
				continue;
			}

			FProperty* Prop = FindProperty(Struct, Key);
			if (!Prop) Prop = FindProperty(Struct, RenamedField(Struct, Key));
			if (!Prop && !bTopLevel) Prop = SuffixField(Struct, Key, Obj);
			if (!Prop || ArrayIndex >= Prop->ArrayDim)
			{
				Ctx.Session.NoteUnplaced(Struct, Key);
				continue;
			}
			ApplyValue(Ctx, Prop, Prop->ContainerPtrToValuePtr<void>(Container, ArrayIndex), Obj[I]);
		}
	}
}

void RefractionApplyStruct(FImportSession& Session, FPackageImport* Pkg, const UStruct* Struct, void* Container, FRJ Obj, UObject* Owner, FRefractionBuilder* Builder, bool bTopLevel)
{
	Refraction::FApplyContext Ctx{ Session, Pkg, Owner, Builder };
	Refraction::ApplyStruct(Ctx, Struct, Container, Obj, bTopLevel);
}

/** Applies one JSON value to a single property (used by builders). */
void RefractionApplyValue(FImportSession& Session, FPackageImport* Pkg, FProperty* Prop, void* Value, FRJ Json, UObject* Owner)
{
	Refraction::FApplyContext Ctx{ Session, Pkg, Owner, nullptr };
	Refraction::ApplyValue(Ctx, Prop, Value, Json);
}

/** An FText from CUE4Parse's JSON form of one (used by builders). */
FText RefractionMakeText(FRJ Json)
{
	return Refraction::MakeText(Json);
}
