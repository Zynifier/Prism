// Materials.
//
// Both supported game builds ship their material graphs: every expression is
// an export with its editor position and input links. The applier recreates
// the expressions; this builder files them into the material's (or function's)
// editor-only data and moves UE4-era top-level inputs there, so the editor
// opens the original graph. Instances translate UE4 parameter names and
// rebuild their static permutation.

#include "Builders/BuilderUtils.h"
#include "Materials/Material.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionComment.h"
#include "MaterialTypes.h"
#include "StaticParameterSet.h"

namespace
{
	using namespace RefractionUtil;

	/** Applies UE4-style top-level graph data onto the editor-only object. */
	void MoveToEditorOnly(FBuildContext& Ctx, UObject* Owner, UObject* EditorOnly, FMaterialExpressionCollection& Collection)
	{
		const FRJ Props = Ctx.Json().Get(TEXT("Properties"));
		for (int32 I = 0; I < Props.Num(); ++I)
		{
			FString Key = Props.KeyAt(I);
			const FRJ Value = Props[I];
			if (Key == TEXT("Expressions") || Key == TEXT("FunctionExpressions") || Key == TEXT("EditorComments"))
			{
				const bool bComments = Key == TEXT("EditorComments");
				for (int32 E = 0; E < Value.Num(); ++E)
				{
					UObject* Obj = Value[E] ? Ctx.Session.ResolveReference(Value[E], &Ctx.Package) : nullptr;
					if (bComments)
					{
						if (UMaterialExpressionComment* C = Cast<UMaterialExpressionComment>(Obj)) Collection.EditorComments.AddUnique(C);
					}
					else if (UMaterialExpression* X = Cast<UMaterialExpression>(Obj))
					{
						Collection.Expressions.AddUnique(X);
					}
				}
				continue;
			}
			int32 ArrayIndex = 0;
			int32 Bracket;
			if (Key.FindChar('[', Bracket))
			{
				ArrayIndex = FCString::Atoi(*Key.Mid(Bracket + 1));
				Key = Key.Left(Bracket);
			}
			if (Owner->GetClass()->FindPropertyByName(*Key)) continue;
			FProperty* Prop = EditorOnly->GetClass()->FindPropertyByName(*Key);
			if (Prop && ArrayIndex < Prop->ArrayDim)
			{
				RefractionApplyValue(Ctx.Session, &Ctx.Package, Prop, Prop->ContainerPtrToValuePtr<void>(EditorOnly, ArrayIndex), Value, EditorOnly);
			}
		}

		// Expressions are subobjects; keep any the lists did not mention (UE5 lists them all already).
		for (int32 Child : ChildrenOf(Ctx.Package, Ctx.Index))
		{
			UObject* Obj = Ctx.Package.Slots[Child].Object;
			if (UMaterialExpressionComment* C = Cast<UMaterialExpressionComment>(Obj)) Collection.EditorComments.AddUnique(C);
			else if (UMaterialExpression* X = Cast<UMaterialExpression>(Obj)) Collection.Expressions.AddUnique(X);
		}
		Collection.Expressions.RemoveAll([](const TObjectPtr<UMaterialExpression>& X) { return X == nullptr; });
	}

	class FMaterialBuilder : public FRefractionBuilder
	{
	public:
		virtual bool SkipProperty(const FString& Name) const override
		{
			// Graph data lives in the editor-only object; the builder places it.
			if (Name == TEXT("Expressions") || Name == TEXT("EditorComments")) return true;
			FString Key = Name;
			int32 Bracket;
			if (Key.FindChar('[', Bracket)) Key = Key.Left(Bracket);
			return !UMaterial::StaticClass()->FindPropertyByName(*Key) && UMaterialEditorOnlyData::StaticClass()->FindPropertyByName(*Key);
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			UMaterial* Material = Cast<UMaterial>(Ctx.Object());
			if (!Material || !Material->GetEditorOnlyData()) return false;
			FMaterialExpressionCollection& Collection = Material->GetExpressionCollection();
			MoveToEditorOnly(Ctx, Material, Material->GetEditorOnlyData(), Collection);
			for (UMaterialExpression* X : Collection.Expressions)
			{
				X->Material = Material;
				X->Function = nullptr;
			}
			for (UMaterialExpressionComment* C : Collection.EditorComments) if (C) C->Material = Material;
			return true;
		}
	};

	class FMaterialFunctionBuilder : public FRefractionBuilder
	{
	public:
		virtual bool SkipProperty(const FString& Name) const override
		{
			if (Name == TEXT("FunctionExpressions") || Name == TEXT("FunctionEditorComments")) return true;
			return !UMaterialFunction::StaticClass()->FindPropertyByName(*Name) && UMaterialFunctionEditorOnlyData::StaticClass()->FindPropertyByName(*Name);
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			UMaterialFunction* Function = Cast<UMaterialFunction>(Ctx.Object());
			if (!Function || !Function->GetEditorOnlyData()) return false;
			FMaterialExpressionCollection& Collection = Function->GetExpressionCollection();
			MoveToEditorOnly(Ctx, Function, Function->GetEditorOnlyData(), Collection);
			for (UMaterialExpression* X : Collection.Expressions)
			{
				X->Function = Function;
				X->Material = nullptr;
			}
			return true;
		}
	};

	// ------------------------------------------------------------------ instances

	FName ParamName(FRJ P)
	{
		if (FRJ Info = P.Get(TEXT("ParameterInfo"))) return FName(*Info.GetString(TEXT("Name")));
		return FName(*P.GetString(TEXT("ParameterName")));
	}

	class FMaterialInstanceBuilder : public FRefractionBuilder
	{
	public:
		virtual bool Build(FBuildContext& Ctx) override
		{
			UMaterialInstanceConstant* Instance = Cast<UMaterialInstanceConstant>(Ctx.Object());
			if (!Instance) return false;
			const FRJ Props = Ctx.Json().Get(TEXT("Properties"));

			// UE4 parameter values are keyed by "ParameterName"; UE5 by "ParameterInfo".
			static const TCHAR* Arrays[] = {
				TEXT("ScalarParameterValues"), TEXT("VectorParameterValues"), TEXT("DoubleVectorParameterValues"),
				TEXT("TextureParameterValues"), TEXT("RuntimeVirtualTextureParameterValues"),
				TEXT("SparseVolumeTextureParameterValues"), TEXT("FontParameterValues") };
			for (const TCHAR* Name : Arrays)
			{
				FArrayProperty* Array = FindFProperty<FArrayProperty>(Instance->GetClass(), Name);
				FStructProperty* Inner = Array ? CastField<FStructProperty>(Array->Inner) : nullptr;
				FStructProperty* InfoProp = Inner ? CastField<FStructProperty>(Inner->Struct->FindPropertyByName(TEXT("ParameterInfo"))) : nullptr;
				const FRJ Values = Props.Get(Name);
				if (!InfoProp || !Values.IsArray()) continue;
				FScriptArrayHelper Helper(Array, Array->ContainerPtrToValuePtr<void>(Instance));
				for (int32 I = 0; I < Values.Num() && I < Helper.Num(); ++I)
				{
					if (!Values[I].Has(TEXT("ParameterName"))) continue;
					FMaterialParameterInfo* Info = InfoProp->ContainerPtrToValuePtr<FMaterialParameterInfo>(Helper.GetRawPtr(I));
					Info->Name = ParamName(Values[I]);
					Info->Association = GlobalParameter;
					Info->Index = INDEX_NONE;
				}
			}

			// Static switches (UE5 applied them to StaticParametersRuntime) and UE4 switches/masks.
			FStaticParameterSet Set;
			if (FStructProperty* Runtime = FindFProperty<FStructProperty>(UMaterialInstance::StaticClass(), TEXT("StaticParametersRuntime")))
			{
				Set.StaticSwitchParameters = Runtime->ContainerPtrToValuePtr<FStaticParameterSetRuntimeData>(Instance)->StaticSwitchParameters;
			}
			FRJ Legacy = Ctx.Json().Get(TEXT("StaticParameters"));
			if (!Legacy) Legacy = Props.Get(TEXT("StaticParameters"));
			if (Legacy)
			{
				const FRJ Switches = Legacy.Get(TEXT("StaticSwitchParameters"));
				for (int32 I = 0; I < Switches.Num(); ++I)
				{
					FStaticSwitchParameter P;
					P.ParameterInfo = FMaterialParameterInfo(ParamName(Switches[I]));
					P.Value = Switches[I].GetBool(TEXT("Value"));
					P.bOverride = Switches[I].GetBool(TEXT("bOverride"), true);
					FGuid::Parse(Switches[I].GetString(TEXT("ExpressionGUID")).Replace(TEXT("-"), TEXT("")), P.ExpressionGUID);
					Set.StaticSwitchParameters.Add(P);
				}
				const FRJ Masks = Legacy.Get(TEXT("StaticComponentMaskParameters"));
				for (int32 I = 0; I < Masks.Num(); ++I)
				{
					FStaticComponentMaskParameter P;
					P.ParameterInfo = FMaterialParameterInfo(ParamName(Masks[I]));
					P.R = Masks[I].GetBool(TEXT("R"));
					P.G = Masks[I].GetBool(TEXT("G"));
					P.B = Masks[I].GetBool(TEXT("B"));
					P.A = Masks[I].GetBool(TEXT("A"));
					P.bOverride = Masks[I].GetBool(TEXT("bOverride"), true);
					FGuid::Parse(Masks[I].GetString(TEXT("ExpressionGUID")).Replace(TEXT("-"), TEXT("")), P.ExpressionGUID);
					Set.EditorOnly.StaticComponentMaskParameters.Add(P);
				}
			}
			Instance->UpdateStaticPermutation(Set);
			return true;
		}
	};
}

REFRACTION_BUILDER("Material", FMaterialBuilder);
REFRACTION_BUILDER("MaterialFunction", FMaterialFunctionBuilder);
REFRACTION_BUILDER("MaterialInstanceConstant", FMaterialInstanceBuilder);
