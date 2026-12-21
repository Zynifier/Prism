// Cooking bakes Cascade distributions into lookup tables and strips the
// distribution objects. The editor needs the objects back, so they are rebuilt
// from the tables: one entry is a constant or uniform value, several entries are
// a curve sampled at even times.

#include "Builders/BuilderUtils.h"
#include "Distributions/DistributionFloatConstant.h"
#include "Distributions/DistributionFloatConstantCurve.h"
#include "Distributions/DistributionFloatUniform.h"
#include "Distributions/DistributionFloatUniformCurve.h"
#include "Distributions/DistributionVectorConstant.h"
#include "Distributions/DistributionVectorConstantCurve.h"
#include "Distributions/DistributionVectorUniform.h"
#include "Distributions/DistributionVectorUniformCurve.h"

namespace
{
	// ERawDistributionOperation: 1 = single value, 2 = random range, 3 = random extreme.
	constexpr int32 OpNone = 1;

	struct FTable
	{
		TArray<float> Values;
		int32 Op = 0;
		int32 Entries = 0;
		int32 Stride = 0;
		float TimeScale = 0.f;
		float TimeBias = 0.f;

		explicit FTable(FRJ Json)
		{
			const FRJ V = Json.Get(TEXT("Values"));
			for (int32 I = 0; I < V.Num(); ++I) Values.Add((float)V.At(I).AsDouble());
			Op = (int32)Json.GetInt(TEXT("Op"));
			Entries = (int32)Json.GetInt(TEXT("EntryCount"));
			Stride = (int32)Json.GetInt(TEXT("EntryStride"));
			TimeScale = (float)Json.GetDouble(TEXT("TimeScale"));
			TimeBias = (float)Json.GetDouble(TEXT("TimeBias"));
		}

		bool IsValid(int32 Width) const { return Entries > 0 && Stride >= Width && Values.Num() >= Entries * Stride; }
		bool IsRange() const { return Op != OpNone; }
		float Time(int32 Entry) const { return TimeScale > 0.f ? TimeBias + Entry / TimeScale : TimeBias; }
		float At(int32 Entry, int32 Offset) const { return Values[Entry * Stride + Offset]; }
		FVector Vec(int32 Entry, int32 Offset) const { return FVector(At(Entry, Offset), At(Entry, Offset + 1), At(Entry, Offset + 2)); }
	};

	UObject* MakeFloat(UObject* Outer, const FTable& T)
	{
		const bool bRange = T.IsRange() && T.Stride >= 2;
		if (!T.IsValid(bRange ? 2 : 1)) return nullptr;
		if (T.Entries == 1)
		{
			if (bRange)
			{
				UDistributionFloatUniform* D = NewObject<UDistributionFloatUniform>(Outer, NAME_None, RF_Transactional);
				D->Min = T.At(0, 0);
				D->Max = T.At(0, 1);
				return D;
			}
			UDistributionFloatConstant* D = NewObject<UDistributionFloatConstant>(Outer, NAME_None, RF_Transactional);
			D->Constant = T.At(0, 0);
			return D;
		}
		if (bRange)
		{
			UDistributionFloatUniformCurve* D = NewObject<UDistributionFloatUniformCurve>(Outer, NAME_None, RF_Transactional);
			for (int32 E = 0; E < T.Entries; ++E)
			{
				const int32 P = D->ConstantCurve.AddPoint(T.Time(E), FVector2D(T.At(E, 0), T.At(E, 1)));
				D->ConstantCurve.Points[P].InterpMode = CIM_Linear;
			}
			return D;
		}
		UDistributionFloatConstantCurve* D = NewObject<UDistributionFloatConstantCurve>(Outer, NAME_None, RF_Transactional);
		for (int32 E = 0; E < T.Entries; ++E)
		{
			const int32 P = D->ConstantCurve.AddPoint(T.Time(E), T.At(E, 0));
			D->ConstantCurve.Points[P].InterpMode = CIM_Linear;
		}
		return D;
	}

	UObject* MakeVector(UObject* Outer, const FTable& T)
	{
		const bool bRange = T.IsRange() && T.Stride >= 6;
		if (!T.IsValid(bRange ? 6 : 3)) return nullptr;
		if (T.Entries == 1)
		{
			if (bRange)
			{
				UDistributionVectorUniform* D = NewObject<UDistributionVectorUniform>(Outer, NAME_None, RF_Transactional);
				D->Min = T.Vec(0, 0);
				D->Max = T.Vec(0, 3);
				return D;
			}
			UDistributionVectorConstant* D = NewObject<UDistributionVectorConstant>(Outer, NAME_None, RF_Transactional);
			D->Constant = T.Vec(0, 0);
			return D;
		}
		if (bRange)
		{
			UDistributionVectorUniformCurve* D = NewObject<UDistributionVectorUniformCurve>(Outer, NAME_None, RF_Transactional);
			for (int32 E = 0; E < T.Entries; ++E)
			{
				// v1 holds the maximum, v2 the minimum.
				const int32 P = D->ConstantCurve.AddPoint(T.Time(E), FTwoVectors(T.Vec(E, 3), T.Vec(E, 0)));
				D->ConstantCurve.Points[P].InterpMode = CIM_Linear;
			}
			return D;
		}
		UDistributionVectorConstantCurve* D = NewObject<UDistributionVectorConstantCurve>(Outer, NAME_None, RF_Transactional);
		for (int32 E = 0; E < T.Entries; ++E)
		{
			const int32 P = D->ConstantCurve.AddPoint(T.Time(E), T.Vec(E, 0));
			D->ConstantCurve.Points[P].InterpMode = CIM_Linear;
		}
		return D;
	}

	int32 RestoreIn(UObject* Owner, const UStruct* Struct, void* Container, FRJ Obj);

	int32 RestoreValue(UObject* Owner, FProperty* Prop, void* Value, FRJ Json)
	{
		if (FStructProperty* SP = CastField<FStructProperty>(Prop))
		{
			const FName Name = SP->Struct->GetFName();
			const bool bFloat = Name == TEXT("RawDistributionFloat");
			const bool bVector = Name == TEXT("RawDistributionVector");
			if (bFloat || bVector)
			{
				FObjectPropertyBase* Dist = FindFProperty<FObjectPropertyBase>(SP->Struct, TEXT("Distribution"));
				if (!Dist || Dist->GetObjectPropertyValue_InContainer(Value) || !Json.Has(TEXT("Table"))) return 0;
				const FTable Table(Json.Get(TEXT("Table")));
				UObject* Made = bFloat ? MakeFloat(Owner, Table) : MakeVector(Owner, Table);
				if (!Made) return 0;
				Dist->SetObjectPropertyValue_InContainer(Value, Made);
				return 1;
			}
			return RestoreIn(Owner, SP->Struct, Value, Json);
		}
		if (FArrayProperty* AP = CastField<FArrayProperty>(Prop))
		{
			if (!CastField<FStructProperty>(AP->Inner) || !Json.IsArray()) return 0;
			FScriptArrayHelper Array(AP, Value);
			int32 Count = 0;
			for (int32 I = 0; I < Array.Num() && I < Json.Num(); ++I) Count += RestoreValue(Owner, AP->Inner, Array.GetRawPtr(I), Json.At(I));
			return Count;
		}
		return 0;
	}

	int32 RestoreIn(UObject* Owner, const UStruct* Struct, void* Container, FRJ Obj)
	{
		if (!Obj.IsObject()) return 0;
		int32 Count = 0;
		for (int32 I = 0; I < Obj.Num(); ++I)
		{
			if (FProperty* Prop = FindFProperty<FProperty>(Struct, *Obj.KeyAt(I)))
			{
				Count += RestoreValue(Owner, Prop, Prop->ContainerPtrToValuePtr<void>(Container), Obj.At(I));
			}
		}
		return Count;
	}
}

namespace
{
	// A distribution still empty after restoring (no baked table, or one that could not be read) gets
	// a copy of the class default's: modules dereference it when they compile, so null crashes on load.
	void FillMissing(UObject* Owner, const UStruct* Struct, void* Container, const void* Default)
	{
		for (TFieldIterator<FProperty> It(Struct); It; ++It)
		{
			FStructProperty* SP = CastField<FStructProperty>(*It);
			if (!SP || It->ArrayDim != 1) continue;
			void* Value = SP->ContainerPtrToValuePtr<void>(Container);
			const void* DefValue = SP->ContainerPtrToValuePtr<void>(Default);
			const FName Name = SP->Struct->GetFName();
			if (Name != TEXT("RawDistributionFloat") && Name != TEXT("RawDistributionVector"))
			{
				FillMissing(Owner, SP->Struct, Value, DefValue);
				continue;
			}
			FObjectPropertyBase* Dist = FindFProperty<FObjectPropertyBase>(SP->Struct, TEXT("Distribution"));
			if (!Dist || Dist->GetObjectPropertyValue_InContainer(Value)) continue;
			if (UObject* Def = Dist->GetObjectPropertyValue_InContainer(DefValue))
			{
				Dist->SetObjectPropertyValue_InContainer(Value, DuplicateObject(Def, Owner));
			}
		}
	}
}

int32 RefractionRestoreDistributions(UObject* Object, FRJ Properties)
{
	if (!Object) return 0;
	const int32 Count = RestoreIn(Object, Object->GetClass(), Object, Properties);
	FillMissing(Object, Object->GetClass(), Object, Object->GetClass()->GetDefaultObject());
	return Count;
}
