// Picks an engine class for game classes the project does not have and the
// game's mappings cannot describe (older games ship no mappings).
//
// Two signals, both read from the cooked data itself:
//  * the property that references the object (an AnimNotify* field means the
//    object is at least a UAnimNotify), and
//  * the object's own property names: the least-derived engine class that
//    declares the most of them.

#include "ImportSession.h"
#include "UObject/UObjectIterator.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Engine/Level.h"
#include "GameFramework/Actor.h"

namespace
{
	FString StripIndex(const FString& Key)
	{
		int32 Bracket;
		return Key.FindChar('[', Bracket) ? Key.Left(Bracket) : Key;
	}

	FString WithoutExtension(const FString& Path)
	{
		int32 Dot, Slash;
		Path.FindLastChar('/', Slash);
		if (Path.FindLastChar('.', Dot) && Dot > Slash) return Path.Left(Dot);
		return Path;
	}

	struct FReferrerSearch
	{
		FString Package; // source path without extension
		int32 Index = INDEX_NONE;

		bool RefersTo(FRJ Value) const
		{
			if (!Value.IsObject()) return false;
			const FString Path = Value.GetString(TEXT("ObjectPath"));
			int32 Dot;
			if (!Path.FindLastChar('.', Dot)) return false;
			const FString Tail = Path.Mid(Dot + 1);
			if (!Tail.IsNumeric() || FCString::Atoi(*Tail) != Index) return false;
			return WithoutExtension(Path.Left(Dot)).Equals(Package, ESearchCase::IgnoreCase);
		}

		UClass* InValue(FProperty* Prop, FRJ Value) const
		{
			if (!Prop || !Value.IsValid() || Value.IsNull()) return nullptr;
			if (FObjectPropertyBase* Obj = CastField<FObjectPropertyBase>(Prop))
			{
				return RefersTo(Value) ? Obj->PropertyClass.Get() : nullptr;
			}
			if (FArrayProperty* Arr = CastField<FArrayProperty>(Prop))
			{
				for (int32 I = 0; I < Value.Num(); ++I) if (UClass* C = InValue(Arr->Inner, Value.At(I))) return C;
				return nullptr;
			}
			if (FSetProperty* Set = CastField<FSetProperty>(Prop))
			{
				for (int32 I = 0; I < Value.Num(); ++I) if (UClass* C = InValue(Set->ElementProp, Value.At(I))) return C;
				return nullptr;
			}
			if (FMapProperty* Map = CastField<FMapProperty>(Prop))
			{
				for (int32 I = 0; I < Value.Num(); ++I)
				{
					FRJ Pair = Value.At(I);
					if (Pair.IsObject() && Pair.Has(TEXT("Key")))
					{
						if (UClass* C = InValue(Map->KeyProp, Pair.Get(TEXT("Key")))) return C;
						if (UClass* C = InValue(Map->ValueProp, Pair.Get(TEXT("Value")))) return C;
					}
					else if (Value.IsObject())
					{
						if (UClass* C = InValue(Map->ValueProp, Pair)) return C;
					}
				}
				return nullptr;
			}
			if (FStructProperty* Struct = CastField<FStructProperty>(Prop))
			{
				return InStruct(Struct->Struct, Value);
			}
			return nullptr;
		}

		UClass* InStruct(const UStruct* Struct, FRJ Object) const
		{
			if (!Struct || !Object.IsObject()) return nullptr;
			for (int32 I = 0; I < Object.Num(); ++I)
			{
				FProperty* Prop = FindFProperty<FProperty>(Struct, *StripIndex(Object.KeyAt(I)));
				if (UClass* C = InValue(Prop, Object.At(I))) return C;
			}
			return nullptr;
		}
	};

	int32 Depth(const UClass* Class)
	{
		int32 D = 0;
		for (const UClass* C = Class; C; C = C->GetSuperClass()) ++D;
		return D;
	}
}

UClass* FImportSession::InferNativeClass(FPackageImport& Pkg, int32 Index, bool bBlueprintParent)
{
	if (!Pkg.Slots.IsValidIndex(Index)) return nullptr;
	const FExportSlot& Target = Pkg.Slots[Index];

	// The game class's own name, for preferring engine classes it is named after
	// (FortStaticMeshActor -> StaticMeshActor). Blueprint classes drop their _C.
	FString GameName = Target.Json.GetString(TEXT("Class"));
	{
		FString Kind;
		TArray<FString> Path;
		ParseObjectName(GameName, Kind, Path);
		if (Path.Num() > 0) GameName = Path.Last();
		GameName.RemoveFromEnd(TEXT("_C"));
		if (bBlueprintParent) GameName = Target.SourceName.Replace(TEXT("Default__"), TEXT(""));
	}

	// 1. The type of the property that points at this object.
	UClass* Base = UObject::StaticClass();
	FReferrerSearch Search{ WithoutExtension(Pkg.SourcePath), Index };
	bool bListedActor = false;
	for (int32 I = 0; I < Pkg.Slots.Num() && Base == UObject::StaticClass(); ++I)
	{
		const FExportSlot& Slot = Pkg.Slots[I];
		if (I == Index || !Slot.Class) continue;
		if (UClass* Found = Search.InStruct(Slot.Class, Slot.Json.Get(TEXT("Properties"))))
		{
			if (Found != UObject::StaticClass()) Base = Found;
		}
		// Levels list their actors outside the property block.
		if (!bListedActor && Slot.Class->IsChildOf(ULevel::StaticClass()))
		{
			const FRJ Actors = Slot.Json.Get(TEXT("Actors"));
			for (int32 A = 0; A < Actors.Num() && !bListedActor; ++A) bListedActor = Search.RefersTo(Actors.At(A));
		}
	}
	if (Base == UObject::StaticClass() && bListedActor) Base = AActor::StaticClass();

	// 2. Among classes below Base: the most of its properties declared, then the
	//    longest engine class name the game class is named after, then the least derived.
	TArray<FString> Names;
	const FRJ Props = Target.Json.Get(TEXT("Properties"));
	for (int32 I = 0; I < Props.Num(); ++I) Names.AddUnique(StripIndex(Props.KeyAt(I)));

	UClass* Best = nullptr;
	int32 BestScore = -1;
	int32 BestAffinity = -1;
	int32 BestDepth = MAX_int32;
	for (TObjectIterator<UClass> It; It; ++It)
	{
		UClass* Class = *It;
		if (!Class->HasAnyClassFlags(CLASS_Native) || Class->HasAnyClassFlags(CLASS_Deprecated | CLASS_NewerVersionExists)) continue;
		if (!Class->IsChildOf(Base)) continue;
		if (bBlueprintParent ? !FKismetEditorUtilities::CanCreateBlueprintOfClass(Class) : Class->HasAnyClassFlags(CLASS_Abstract)) continue;
		int32 Score = 0;
		for (const FString& Name : Names) if (FindFProperty<FProperty>(Class, *Name)) ++Score;
		const FString ClassName = Class->GetName();
		const int32 Affinity = GameName.EndsWith(ClassName, ESearchCase::IgnoreCase) ? ClassName.Len() : 0;
		const int32 D = Depth(Class);
		const bool bBetter = Score != BestScore ? Score > BestScore
			: Affinity != BestAffinity ? Affinity > BestAffinity
			: D < BestDepth;
		if (bBetter)
		{
			Best = Class;
			BestScore = Score;
			BestAffinity = Affinity;
			BestDepth = D;
		}
	}
	// Without a typed reference, only trust a class that declares most of the properties
	// or that the game class is named after; a chance match would only lose the data.
	if (Base == UObject::StaticClass() && BestAffinity <= 0 && (BestScore <= 0 || BestScore * 2 <= Names.Num())) return nullptr;
	// With a typed reference, stay on that type unless a subclass accounts for every
	// property or is the class the game class is named after.
	if (Base != UObject::StaticClass() && !Base->HasAnyClassFlags(CLASS_Abstract) && BestScore < Names.Num() && BestAffinity <= 0) return Base;
	return Best;
}
