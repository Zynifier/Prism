// Shared helpers for builders.

#pragma once

#include "ImportSession.h"
#include "UObject/Class.h"

struct FEdGraphPinType;

FText RefractionMakeText(FRJ Json);
void RefractionApplyValue(FImportSession& Session, FPackageImport* Pkg, FProperty* Prop, void* Value, FRJ Json, UObject* Owner);
void RefractionApplyStruct(FImportSession& Session, FPackageImport* Pkg, const UStruct* Struct, void* Container, FRJ Obj, UObject* Owner, FRefractionBuilder* Builder, bool bTopLevel);

namespace RefractionUtil
{
	/** Applies a JSON object onto a struct value of the given type. */
	inline void ApplyStruct(FBuildContext& Ctx, const UStruct* Struct, void* Value, FRJ Json)
	{
		RefractionApplyStruct(Ctx.Session, &Ctx.Package, Struct, Value, Json, Ctx.Object(), nullptr, false);
	}

	/** Applies a JSON object's "Properties" onto any object. */
	inline void ApplyObject(FBuildContext& Ctx, UObject* Target, FRJ ExportJson)
	{
		if (Target && ExportJson.Get(TEXT("Properties")))
		{
			RefractionApplyStruct(Ctx.Session, &Ctx.Package, Target->GetClass(), Target, ExportJson.Get(TEXT("Properties")), Target, nullptr, true);
		}
	}

	/** Index of the export a same-package reference points at, or INDEX_NONE. */
	inline int32 ExportIndexOf(FRJ Ref)
	{
		const FString Path = Ref.GetString(TEXT("ObjectPath"));
		int32 Dot;
		if (!Path.FindLastChar('.', Dot)) return INDEX_NONE;
		const FString Tail = Path.Mid(Dot + 1);
		return Tail.IsNumeric() ? FCString::Atoi(*Tail) : INDEX_NONE;
	}

	/** Children of export `Parent` in package order. */
	inline TArray<int32> ChildrenOf(const FPackageImport& Pkg, int32 Parent)
	{
		TArray<int32> Out;
		for (int32 I = 0; I < Pkg.Slots.Num(); ++I)
		{
			if (Pkg.Slots[I].OuterIndex == Parent) Out.Add(I);
		}
		return Out;
	}

	/** The export a same-package reference points at; any other value is returned unchanged. */
	FRJ Deref(FBuildContext& Ctx, FRJ Value);

	/**
	 * Member properties of a struct, class or function export in declaration
	 * order: UE5 inline "ChildProperties", or UE4 property exports chained
	 * through "Children" / "Next".
	 */
	TArray<FRJ> PropertyList(FBuildContext& Ctx, FRJ Owner);

	/** Blueprint pin type for a cooked property description. False when unsupported. */
	bool PinTypeFromJson(FBuildContext& Ctx, FRJ Prop, FEdGraphPinType& Out);

	/**
	 * Keeps a graph export's node list to the nodes it owns: cooked lists can hold nulls,
	 * and a node the list lost is still beneath the graph.
	 */
	void TidyGraphNodes(FBuildContext& Ctx);

	/** "Name_12_0123ABCD..." -> "Name" (and the variable GUID); other names unchanged. */
	FString StripGuidSuffix(const FString& Name, FGuid* OutGuid = nullptr);

	inline FVector JsonVector(FRJ V, double Default = 0.0)
	{
		return FVector(V.GetDouble(TEXT("X"), Default), V.GetDouble(TEXT("Y"), Default), V.GetDouble(TEXT("Z"), Default));
	}

	/** An FTransform as CUE4Parse writes it: Rotation, Translation, Scale3D. */
	inline FTransform JsonTransform(FRJ T)
	{
		const FRJ R = T.Get(TEXT("Rotation"));
		FQuat Rotation(R.GetDouble(TEXT("X")), R.GetDouble(TEXT("Y")), R.GetDouble(TEXT("Z")), R.GetDouble(TEXT("W"), 1.0));
		Rotation.Normalize();
		return FTransform(Rotation, JsonVector(T.Get(TEXT("Translation"))), JsonVector(T.Get(TEXT("Scale3D")), 1.0));
	}

	/** The instance transforms of an instanced mesh component export ("PerInstanceSMData"). */
	inline TArray<FTransform> InstanceTransforms(FRJ ComponentJson)
	{
		TArray<FTransform> Out;
		const FRJ Instances = ComponentJson.Get(TEXT("PerInstanceSMData"));
		Out.Reserve(Instances.Num());
		for (int32 I = 0; I < Instances.Num(); ++I) Out.Add(JsonTransform(Instances[I].Get(TEXT("TransformData"))));
		return Out;
	}

	inline FVector3f Vec3(TArrayView<const float> F, int32 I) { return FVector3f(F[I * 3], F[I * 3 + 1], F[I * 3 + 2]); }
	inline FVector4f Vec4(TArrayView<const float> F, int32 I) { return FVector4f(F[I * 4], F[I * 4 + 1], F[I * 4 + 2], F[I * 4 + 3]); }
}
