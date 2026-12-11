// Materials.
//
// Both supported game builds ship their material graphs: every expression is
// an export with its editor position and input links. The applier recreates
// the expressions; this builder files them into the material's (or function's)
// editor-only data and moves UE4-era top-level inputs there, so the editor
// opens the original graph. Afterwards it does what loading the asset in its
// own editor would have done: function calls are refreshed from the functions
// they call, nodes this engine has no class for are stood in for by a marked
// reroute, and pins naming material attributes this engine lacks come off.
// A cooked material that kept no graph gets one built from its cached
// parameters, so its instances still have every parameter to override.
// Instances translate UE4 parameter names and rebuild their static permutation.

#include "Builders/BuilderUtils.h"
#include "Materials/Material.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionClamp.h"
#include "Materials/MaterialExpressionComment.h"
#include "Materials/MaterialExpressionGetMaterialAttributes.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionReroute.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialExpressionStaticSwitchParameter.h"
#include "Materials/MaterialExpressionTextureBase.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionTextureSampleParameterCube.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "Materials/MaterialOverrideNanite.h"
#include "MaterialDomain.h"
#include "MaterialTypes.h"
#include "StaticParameterSet.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureCube.h"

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

	// ------------------------------------------------------------------ connections

	/** One wire into an input: an expression and which of its outputs. Reached through properties,
	 *  since node inputs, a material's own inputs and function-call inputs are different structs. */
	struct FConnection
	{
		FObjectProperty* ExpressionProp = nullptr;
		FIntProperty* OutputProp = nullptr;
		void* Value = nullptr;

		UObject* Expression() const { return ExpressionProp->GetObjectPropertyValue_InContainer(Value); }
		int32& OutputIndex() const { return *OutputProp->ContainerPtrToValuePtr<int32>(Value); }
		void Disconnect() const
		{
			ExpressionProp->SetObjectPropertyValue_InContainer(Value, nullptr);
			OutputIndex() = 0;
		}
	};

	void VisitConnections(const UStruct* Struct, void* Container, TFunctionRef<void(const FConnection&)> Visit);

	void VisitStructValue(const UScriptStruct* Struct, void* Value, TFunctionRef<void(const FConnection&)> Visit)
	{
		FObjectProperty* Expr = FindFProperty<FObjectProperty>(Struct, TEXT("Expression"));
		FIntProperty* Out = FindFProperty<FIntProperty>(Struct, TEXT("OutputIndex"));
		if (Expr && Out)
		{
			Visit(FConnection{ Expr, Out, Value });
			return;
		}
		VisitConnections(Struct, Value, Visit);
	}

	/** Every input of an object or struct: single, fixed-size (CustomizedUVs) or in an array (function call inputs). */
	void VisitConnections(const UStruct* Struct, void* Container, TFunctionRef<void(const FConnection&)> Visit)
	{
		for (TFieldIterator<FProperty> It(Struct); It; ++It)
		{
			if (FStructProperty* StructProp = CastField<FStructProperty>(*It))
			{
				for (int32 I = 0; I < StructProp->ArrayDim; ++I) VisitStructValue(StructProp->Struct, StructProp->ContainerPtrToValuePtr<void>(Container, I), Visit);
			}
			else if (FArrayProperty* Array = CastField<FArrayProperty>(*It))
			{
				FStructProperty* Inner = CastField<FStructProperty>(Array->Inner);
				if (!Inner) continue;
				FScriptArrayHelper Helper(Array, Array->ContainerPtrToValuePtr<void>(Container));
				for (int32 I = 0; I < Helper.Num(); ++I) VisitStructValue(Inner->Struct, Helper.GetRawPtr(I), Visit);
			}
		}
	}

	/** The material or function, its editor-only data and every expression: everything that has inputs. */
	TArray<UObject*> GraphObjects(UObject* Owner, UObject* EditorOnly, const FMaterialExpressionCollection& Collection)
	{
		TArray<UObject*> Objects{ Owner, EditorOnly };
		for (UMaterialExpression* X : Collection.Expressions) if (X) Objects.AddUnique(X);
		Objects.Remove(nullptr);
		return Objects;
	}

	/** Points every wire into one of Remaps' expressions at its new output (INDEX_NONE disconnects). */
	void RemapOutputs(const TArray<UObject*>& Objects, const TMap<UObject*, TArray<int32>>& Remaps)
	{
		if (Remaps.Num() == 0) return;
		for (UObject* Object : Objects)
		{
			VisitConnections(Object->GetClass(), Object, [&](const FConnection& C)
			{
				const TArray<int32>* Remap = Remaps.Find(C.Expression());
				if (!Remap || !Remap->IsValidIndex(C.OutputIndex())) return;
				if ((*Remap)[C.OutputIndex()] == INDEX_NONE) C.Disconnect();
				else C.OutputIndex() = (*Remap)[C.OutputIndex()];
			});
		}
	}

	// ------------------------------------------------------------------ graph fix-ups

	/** Marks a reroute standing in for a node this engine has no class for, and carries a switch's first branch through it. */
	void StandIn(FBuildContext& Ctx, UObject* Owner, FMaterialExpressionCollection& Collection, int32 Child)
	{
		FExportSlot& Slot = Ctx.Package.Slots[Child];
		UMaterialExpressionReroute* Reroute = Cast<UMaterialExpressionReroute>(Slot.Object);
		if (!Reroute) return;
		Reroute->Desc = Slot.Type;

		UMaterialExpressionComment* Comment = NewObject<UMaterialExpressionComment>(Owner, NAME_None, RF_Transactional);
		Comment->Text = FString::Printf(TEXT("Missing node: %s"), *Slot.Type);
		Comment->Desc = TEXT("This engine has no class for the node, so a reroute stands in for it.");
		Comment->CommentColor = FLinearColor(1.f, 0.f, 0.f);
		Comment->MaterialExpressionEditorX = Reroute->MaterialExpressionEditorX - 32;
		Comment->MaterialExpressionEditorY = Reroute->MaterialExpressionEditorY - 64;
		Comment->SizeX = 420;
		Comment->SizeY = 112;
		Collection.EditorComments.Add(Comment);

		// A switch picks one branch; without its class the first is the one the graph still resolves with.
		if (Slot.Type.Contains(TEXT("Switch")))
		{
			const FRJ Props = Slot.Json.Get(TEXT("Properties"));
			for (int32 I = 0; I < Props.Num(); ++I)
			{
				const FRJ Input = Props[I];
				if (!Input.IsObject() || !Input.Has(TEXT("Expression"))) continue;
				UMaterialExpression* From = Cast<UMaterialExpression>(Ctx.Session.ResolveReference(Input.Get(TEXT("Expression")), &Ctx.Package));
				if (!From) continue;
				Reroute->Input.Expression = From;
				Reroute->Input.OutputIndex = (int32)Input.GetInt(TEXT("OutputIndex"));
				break;
			}
		}
		Ctx.Warn(FString::Printf(TEXT("%s: this engine has no %s; a marked reroute stands in for %s"), *Owner->GetName(), *Slot.Type, *Slot.Name));
	}

	bool IsMissingAttribute(const FGuid& Id)
	{
		return !Id.IsValid() || FMaterialAttributeDefinitionMap::GetProperty(Id) == MP_MAX;
	}

	/** Get/set material attribute pins for attributes this engine doesn't have come off (they read "Missing" and stop compiles). */
	void PruneMissingAttributes(FBuildContext& Ctx, const TArray<UObject*>& Objects, const FMaterialExpressionCollection& Collection)
	{
		TMap<UObject*, TArray<int32>> Remaps;
		for (UMaterialExpression* X : Collection.Expressions)
		{
			if (UMaterialExpressionSetMaterialAttributes* Set = Cast<UMaterialExpressionSetMaterialAttributes>(X))
			{
				// Inputs[0] is the attributes passed in; Inputs[I + 1] sets AttributeSetTypes[I].
				for (int32 I = Set->AttributeSetTypes.Num() - 1; I >= 0; --I)
				{
					if (!IsMissingAttribute(Set->AttributeSetTypes[I])) continue;
					if (Set->Inputs.IsValidIndex(I + 1)) Set->Inputs.RemoveAt(I + 1);
					Set->AttributeSetTypes.RemoveAt(I);
					Ctx.Warn(FString::Printf(TEXT("%s: a material attribute this engine lacks was taken off"), *Set->GetName()));
				}
			}
			else if (UMaterialExpressionGetMaterialAttributes* Get = Cast<UMaterialExpressionGetMaterialAttributes>(X))
			{
				// Outputs[0] passes the attributes through; Outputs[I + 1] reads AttributeGetTypes[I].
				TArray<int32> Remap;
				Remap.Init(INDEX_NONE, Get->AttributeGetTypes.Num() + 1);
				int32 Next = 0;
				bool bAny = false;
				for (int32 Out = 0; Out < Remap.Num(); ++Out)
				{
					if (Out > 0 && IsMissingAttribute(Get->AttributeGetTypes[Out - 1])) { bAny = true; continue; }
					Remap[Out] = Next++;
				}
				if (!bAny) continue;
				for (int32 I = Get->AttributeGetTypes.Num() - 1; I >= 0; --I)
				{
					if (!IsMissingAttribute(Get->AttributeGetTypes[I])) continue;
					if (Get->Outputs.IsValidIndex(I + 1)) Get->Outputs.RemoveAt(I + 1);
					Get->AttributeGetTypes.RemoveAt(I);
				}
				Remaps.Add(Get, MoveTemp(Remap));
				Ctx.Warn(FString::Printf(TEXT("%s: a material attribute this engine lacks was taken off"), *Get->GetName()));
			}
		}
		RemapOutputs(Objects, Remaps);
	}

	/** Refreshes each function call's pins from the function it calls, keeping its wires (by input/output id). */
	void RefreshFunctionCalls(const TArray<UObject*>& Objects, const FMaterialExpressionCollection& Collection)
	{
		TMap<UObject*, TArray<int32>> Remaps;
		for (UMaterialExpression* X : Collection.Expressions)
		{
			UMaterialExpressionMaterialFunctionCall* Call = Cast<UMaterialExpressionMaterialFunctionCall>(X);
			if (!Call || !Call->MaterialFunction) continue;
			TMap<FGuid, FExpressionInput> Wires;
			for (const FFunctionExpressionInput& In : Call->FunctionInputs)
			{
				if (In.ExpressionInputId.IsValid() && In.Input.Expression) Wires.Add(In.ExpressionInputId, In.Input);
			}
			TArray<FGuid> OutputIds;
			for (const FFunctionExpressionOutput& Out : Call->FunctionOutputs) OutputIds.Add(Out.ExpressionOutputId);

			Call->UpdateFromFunctionResource();

			for (FFunctionExpressionInput& In : Call->FunctionInputs)
			{
				if (const FExpressionInput* Wire = Wires.Find(In.ExpressionInputId))
				{
					const FName Name = In.Input.InputName;
					In.Input = *Wire;
					In.Input.InputName = Name;
				}
			}
			TArray<int32> Remap;
			Remap.Init(INDEX_NONE, OutputIds.Num());
			bool bMoved = false;
			for (int32 Old = 0; Old < OutputIds.Num(); ++Old)
			{
				Remap[Old] = Call->FunctionOutputs.IndexOfByPredicate([&](const FFunctionExpressionOutput& O) { return O.ExpressionOutputId == OutputIds[Old]; });
				bMoved |= Remap[Old] != Old;
			}
			if (bMoved) Remaps.Add(Call, MoveTemp(Remap));
		}
		RemapOutputs(Objects, Remaps);
	}

	// ------------------------------------------------------------------ cooked materials without a graph

	/** Entry K of the cached parameters (UE5 names the first "RuntimeEntries", the rest "RuntimeEntries[K]"). */
	FRJ CachedEntries(FRJ Cached, int32 K)
	{
		return Cached.Get(K == 0 ? TEXT("RuntimeEntries") : *FString::Printf(TEXT("RuntimeEntries[%d]"), K)).Get(TEXT("ParameterInfoSet"));
	}

	bool IsGlobal(FRJ Info)
	{
		const FString Association = Info.GetString(TEXT("Association"));
		return Association.IsEmpty() || Association.EndsWith(TEXT("GlobalParameter"));
	}

	/**
	 * A graph of every parameter the cooked material kept, summed into its output, so it compiles
	 * and its instances have every parameter to override. The authored graph is not recoverable.
	 */
	bool BuildParameterGraph(FBuildContext& Ctx, UMaterial* Material, FMaterialExpressionCollection& Collection)
	{
		const FRJ Cached = Ctx.Json().Get(TEXT("CachedExpressionData"));
		if (!Cached) return false;
		UMaterialEditorOnlyData* Data = Material->GetEditorOnlyData();

		int32 Column = -900;
		int32 Row = 0;
		auto Place = [&](UMaterialExpression* X, int32 X0, int32 Y0)
		{
			X->Material = Material;
			X->MaterialExpressionEditorX = X0;
			X->MaterialExpressionEditorY = Y0;
			Collection.AddExpression(X);
		};
		UMaterialExpressionAdd* Last = nullptr;
		UMaterialExpressionClamp* Clamp = nullptr;
		auto Sum = [&](UMaterialExpression* Value)
		{
			UMaterialExpressionAdd* Add = NewObject<UMaterialExpressionAdd>(Material, NAME_None, RF_Transactional);
			Place(Add, Value->MaterialExpressionEditorX + 300, Value->MaterialExpressionEditorY);
			Add->A.Connect(0, Value);
			if (Last) Last->B.Connect(0, Add);
			else Clamp->Input.Connect(0, Add);
			Last = Add;
		};
		auto Param = [&](auto* P, const FString& Name)
		{
			P->ParameterName = FName(*Name);
			P->UpdateParameterGuid(true, true);
			Place(P, Column, Row);
			Row += 160;
		};
		Clamp = NewObject<UMaterialExpressionClamp>(Material, NAME_None, RF_Transactional);
		Place(Clamp, -250, 0);
		int32 Made = 0;

		// Scalars and vectors, with the custom primitive data slot each reads when it has one.
		const FRJ Scalars = CachedEntries(Cached, 0), ScalarValues = Cached.Get(TEXT("ScalarValues")), ScalarSlots = Cached.Get(TEXT("ScalarPrimitiveDataIndexValues"));
		for (int32 I = 0; I < Scalars.Num() && I < ScalarValues.Num(); ++I)
		{
			if (!IsGlobal(Scalars[I])) continue;
			UMaterialExpressionScalarParameter* P = NewObject<UMaterialExpressionScalarParameter>(Material, NAME_None, RF_Transactional);
			P->DefaultValue = (float)ScalarValues[I].AsDouble();
			if (ScalarSlots[I].AsInt(-1) >= 0) { P->bUseCustomPrimitiveData = true; P->PrimitiveDataIndex = (uint8)ScalarSlots[I].AsInt(); }
			Param(P, Scalars[I].GetString(TEXT("Name")));
			Sum(P);
			++Made;
		}
		Column -= 700;
		Row = 0;
		const FRJ Vectors = CachedEntries(Cached, 1), VectorValues = Cached.Get(TEXT("VectorValues")), VectorSlots = Cached.Get(TEXT("VectorPrimitiveDataIndexValues"));
		for (int32 I = 0; I < Vectors.Num() && I < VectorValues.Num(); ++I)
		{
			if (!IsGlobal(Vectors[I])) continue;
			UMaterialExpressionVectorParameter* P = NewObject<UMaterialExpressionVectorParameter>(Material, NAME_None, RF_Transactional);
			const FRJ V = VectorValues[I];
			P->DefaultValue = FLinearColor((float)V.GetDouble(TEXT("R")), (float)V.GetDouble(TEXT("G")), (float)V.GetDouble(TEXT("B")), (float)V.GetDouble(TEXT("A")));
			if (VectorSlots[I].AsInt(-1) >= 0) { P->bUseCustomPrimitiveData = true; P->PrimitiveDataIndex = (uint8)VectorSlots[I].AsInt(); }
			Param(P, Vectors[I].GetString(TEXT("Name")));
			Sum(P);
			++Made;
		}

		// Textures, sampled with the sampler type their texture needs.
		Column -= 700;
		Row = 0;
		const FRJ Textures = CachedEntries(Cached, 3), TextureValues = Cached.Get(TEXT("TextureValues"));
		for (int32 I = 0; I < Textures.Num() && I < TextureValues.Num(); ++I)
		{
			if (!IsGlobal(Textures[I])) continue;
			const FString Path = Ctx.Session.RemapSoftPath(TextureValues[I].GetString(TEXT("AssetPathName")));
			UTexture* Texture = Path.IsEmpty() || Path == TEXT("None") ? nullptr : FindObject<UTexture>(nullptr, *Path);
			if (!Texture && !Path.IsEmpty() && Path != TEXT("None")) Texture = LoadObject<UTexture>(nullptr, *Path, nullptr, LOAD_NoWarn | LOAD_Quiet);
			UMaterialExpressionTextureSampleParameter* P = nullptr;
			if (Cast<UTextureCube>(Texture)) P = NewObject<UMaterialExpressionTextureSampleParameterCube>(Material, NAME_None, RF_Transactional);
			else if (!Texture || Cast<UTexture2D>(Texture)) P = NewObject<UMaterialExpressionTextureSampleParameter2D>(Material, NAME_None, RF_Transactional);
			if (!P)
			{
				Ctx.Warn(FString::Printf(TEXT("%s: texture parameter %s (%s) has no stand-in"), *Material->GetName(), *Textures[I].GetString(TEXT("Name")), *Texture->GetClass()->GetName()));
				continue;
			}
			P->Texture = Texture ? Texture : LoadObject<UTexture>(nullptr, TEXT("/Engine/EngineResources/DefaultTexture.DefaultTexture"));
			P->AutoSetSampleType();
			Param(P, Textures[I].GetString(TEXT("Name")));
			Row += 80;
			Sum(P);
			++Made;
		}

		// Static switches: the entry whose count matches the switch values, after the runtime types.
		const FRJ SwitchValues = Cached.Get(TEXT("StaticSwitchValues"));
		for (int32 K = 12; K >= 4 && SwitchValues.Num() > 0; --K)
		{
			const FRJ Switches = CachedEntries(Cached, K);
			if (Switches.Num() != SwitchValues.Num()) continue;
			Column -= 700;
			Row = 0;
			for (int32 I = 0; I < Switches.Num(); ++I)
			{
				if (!IsGlobal(Switches[I])) continue;
				UMaterialExpressionStaticSwitchParameter* P = NewObject<UMaterialExpressionStaticSwitchParameter>(Material, NAME_None, RF_Transactional);
				P->DefaultValue = SwitchValues[I].AsBool();
				Param(P, Switches[I].GetString(TEXT("Name")));
				++Made;
			}
			break;
		}

		if (Made == 0)
		{
			Collection.Empty();
			return false;
		}

		// Into the input the material's domain draws with.
		const bool bEmissive = Material->MaterialDomain == MD_PostProcess || Material->MaterialDomain == MD_LightFunction || Material->MaterialDomain == MD_UI
			|| (Material->MaterialDomain == MD_Surface && Material->GetShadingModels().HasOnlyShadingModel(MSM_Unlit));
		if (Material->bUseMaterialAttributes)
		{
			UMaterialExpressionSetMaterialAttributes* Set = NewObject<UMaterialExpressionSetMaterialAttributes>(Material, NAME_None, RF_Transactional);
			Place(Set, -100, 0);
			Set->AttributeSetTypes.Add(FMaterialAttributeDefinitionMap::GetID(bEmissive ? MP_EmissiveColor : MP_BaseColor));
			Set->Inputs.AddDefaulted();
			Set->Inputs.Last().InputName = FName(*FMaterialAttributeDefinitionMap::GetDisplayNameForMaterial(Set->AttributeSetTypes.Last(), Material).ToString());
			Set->Inputs.Last().Connect(0, Clamp);
			Data->MaterialAttributes.Connect(0, Set);
		}
		else if (bEmissive)
		{
			Data->EmissiveColor.Connect(0, Clamp);
		}
		else
		{
			Data->BaseColor.Connect(0, Clamp);
		}
		Ctx.Warn(FString::Printf(TEXT("%s: cooked without its graph; built one from its %d parameter(s)"), *Material->GetName(), Made));
		return true;
	}

	/** A cooked material's texture expressions can come back empty; with one texture and one sampler, it is that sampler's. */
	void FillLoneTexture(FBuildContext& Ctx, const FMaterialExpressionCollection& Collection)
	{
		const FRJ Referenced = Ctx.Json().Get(TEXT("CachedExpressionData")).Get(TEXT("ReferencedTextures"));
		if (Referenced.Num() != 1) return;
		UMaterialExpressionTextureBase* Only = nullptr;
		for (UMaterialExpression* X : Collection.Expressions)
		{
			if (UMaterialExpressionTextureBase* T = Cast<UMaterialExpressionTextureBase>(X))
			{
				if (Only) return;
				Only = T;
			}
		}
		if (!Only || Only->Texture) return;
		if (UTexture* Texture = Cast<UTexture>(Ctx.Session.ResolveReference(Referenced[0], &Ctx.Package)))
		{
			Only->Texture = Texture;
			Only->AutoSetSampleType();
		}
	}

	/** The material's own node, right of what feeds it, unless the editor data placed it. */
	void PlaceResultNode(UMaterial* Material, const FMaterialExpressionCollection& Collection)
	{
		if (Material->EditorX != 0 || Material->EditorY != 0) return;
		int32 Right = MIN_int32, Top = MAX_int32;
		for (UMaterialExpression* X : Collection.Expressions) if (X) Right = FMath::Max(Right, X->MaterialExpressionEditorX + 200);
		for (int32 P = 0; P < MP_MAX; ++P)
		{
			const FExpressionInput* In = Material->GetExpressionInputForProperty((EMaterialProperty)P);
			if (In && In->Expression) Top = FMath::Min(Top, In->Expression->MaterialExpressionEditorY);
		}
		if (Right == MIN_int32) return;
		Material->EditorX = Right + 100;
		Material->EditorY = Top == MAX_int32 ? 0 : Top;
	}

	/** Sets the override material where the editor reads it (the cook wrote the runtime half only). */
	void ApplyNaniteOverride(FBuildContext& Ctx, UObject* Object)
	{
		const FRJ Json = Ctx.Json().Get(TEXT("Properties")).Get(TEXT("NaniteOverrideMaterial"));
		if (!Json) return;
		UObject* Override = Ctx.Session.ResolveReference(Json.Get(TEXT("OverrideMaterial")), &Ctx.Package);
		if (!Override)
		{
			const FString Path = Json.Get(TEXT("OverrideMaterialRef")).GetString(TEXT("AssetPathName"));
			if (!Path.IsEmpty() && Path != TEXT("None"))
			{
				const FString Target = Ctx.Session.RemapSoftPath(Path);
				Override = FindObject<UMaterialInterface>(nullptr, *Target);
				if (!Override) Override = LoadObject<UMaterialInterface>(nullptr, *Target, nullptr, LOAD_NoWarn | LOAD_Quiet);
			}
		}
		FStructProperty* Holder = CastField<FStructProperty>(Object->GetClass()->FindPropertyByName(TEXT("NaniteOverrideMaterial")));
		FObjectProperty* Shown = Holder ? CastField<FObjectProperty>(Holder->Struct->FindPropertyByName(TEXT("OverrideMaterialEditor"))) : nullptr;
		if (!Shown || !Cast<UMaterialInterface>(Override)) return;
		void* Value = Holder->ContainerPtrToValuePtr<void>(Object);
		Shown->SetObjectPropertyValue_InContainer(Value, Override);
		if (FBoolProperty* Enabled = CastField<FBoolProperty>(Holder->Struct->FindPropertyByName(TEXT("bEnableOverride"))))
		{
			Enabled->SetPropertyValue_InContainer(Value, Json.GetBool(TEXT("bEnableOverride"), true));
		}
	}

	// ------------------------------------------------------------------ builders

	/** Material and function builders: expressions of classes this engine lacks become marked reroutes. */
	class FGraphOwnerBuilder : public FRefractionBuilder
	{
	public:
		virtual UClass* SubstituteClass(FBuildContext& Ctx, int32 ChildIndex) override
		{
			if (!Ctx.Package.Slots[ChildIndex].Type.StartsWith(TEXT("MaterialExpression"))) return nullptr;
			StandIns.FindOrAdd(&Ctx.Package).Add(ChildIndex);
			return UMaterialExpressionReroute::StaticClass();
		}

	protected:
		/** Files the graph into the editor-only data and marks the stand-ins; returns the reroutes that have only one output. */
		void FileGraph(FBuildContext& Ctx, UObject* Owner, UObject* EditorOnly, FMaterialExpressionCollection& Collection)
		{
			MoveToEditorOnly(Ctx, Owner, EditorOnly, Collection);
			TSet<int32> Children;
			StandIns.RemoveAndCopyValue(&Ctx.Package, Children);
			TMap<UObject*, TArray<int32>> SingleOutput;
			for (int32 Child : Children)
			{
				StandIn(Ctx, Owner, Collection, Child);
				if (UObject* R = Ctx.Package.Slots[Child].Object)
				{
					// A reroute has one output: whatever read another output of the missing node reads it.
					TArray<int32> Remap;
					Remap.Init(0, 64);
					SingleOutput.Add(R, MoveTemp(Remap));
				}
			}
			RemapOutputs(GraphObjects(Owner, EditorOnly, Collection), SingleOutput);
		}

		/** What loading the asset in its own editor would have done to the graph. */
		void FixGraph(FBuildContext& Ctx, UObject* Owner, UObject* EditorOnly, FMaterialExpressionCollection& Collection)
		{
			Collection.Expressions.RemoveAll([](const TObjectPtr<UMaterialExpression>& X) { return X == nullptr; });
			const TArray<UObject*> Objects = GraphObjects(Owner, EditorOnly, Collection);
			PruneMissingAttributes(Ctx, Objects, Collection);
			RefreshFunctionCalls(Objects, Collection);
		}

	private:
		TMap<const FPackageImport*, TSet<int32>> StandIns;
	};

	class FMaterialBuilder : public FGraphOwnerBuilder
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
			FileGraph(Ctx, Material, Material->GetEditorOnlyData(), Collection);
			for (UMaterialExpression* X : Collection.Expressions)
			{
				X->Material = Material;
				X->Function = nullptr;
			}
			for (UMaterialExpressionComment* C : Collection.EditorComments) if (C) C->Material = Material;
			ApplyNaniteOverride(Ctx, Material);
			return true;
		}

		virtual void Finish(FBuildContext& Ctx) override
		{
			UMaterial* Material = Cast<UMaterial>(Ctx.Object());
			if (!Material || !Material->GetEditorOnlyData()) return;
			FMaterialExpressionCollection& Collection = Material->GetExpressionCollection();
			FixGraph(Ctx, Material, Material->GetEditorOnlyData(), Collection);
			if (Collection.Expressions.Num() == 0 && Ctx.Settings().Section(TEXT("materials")).GetBool(TEXT("rebuild_parameter_graph"), true))
			{
				BuildParameterGraph(Ctx, Material, Collection);
			}
			FillLoneTexture(Ctx, Collection);
			PlaceResultNode(Material, Collection);
			Material->UpdateCachedExpressionData();
		}
	};

	class FMaterialFunctionBuilder : public FGraphOwnerBuilder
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
			FileGraph(Ctx, Function, Function->GetEditorOnlyData(), Collection);
			for (UMaterialExpression* X : Collection.Expressions)
			{
				X->Function = Function;
				X->Material = nullptr;
			}
			for (UMaterialExpressionComment* C : Collection.EditorComments) if (C) C->Function = Function;
			return true;
		}

		virtual void Finish(FBuildContext& Ctx) override
		{
			UMaterialFunction* Function = Cast<UMaterialFunction>(Ctx.Object());
			if (!Function || !Function->GetEditorOnlyData()) return;
			FMaterialExpressionCollection& Collection = Function->GetExpressionCollection();
			FixGraph(Ctx, Function, Function->GetEditorOnlyData(), Collection);
			if (Collection.Expressions.Num() == 0)
			{
				Ctx.Warn(FString::Printf(TEXT("%s: cooked without its graph; callers keep it inlined"), *Function->GetName()));
			}
			// Both caches are otherwise only filled on load. A material reaches functions nested below
			// this one only through the dependent candidates, so they must be current before it compiles.
			Function->UpdateInputOutputTypes();
			Function->UpdateDependentFunctionCandidates();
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
			ApplyNaniteOverride(Ctx, Instance);
			return true;
		}

		virtual bool HandlesPostEdit() const override { return true; }

		virtual void Finish(FBuildContext& Ctx) override
		{
			UMaterialInstanceConstant* Instance = Cast<UMaterialInstanceConstant>(Ctx.Object());
			if (!Instance || Ctx.Slot().OuterIndex != INDEX_NONE) return;
			// The edit drops the cooked texture streaming data as stale, but it was built for these very
			// textures and the game streams them by it, so it goes back on afterwards.
			const TArray<FMaterialTextureInfo> Streaming = Instance->GetTextureStreamingData();
			Instance->PostEditChange();
			if (Streaming.Num() > 0 && Instance->GetTextureStreamingData().Num() == 0) Instance->SetTextureStreamingData(Streaming);
		}
	};
}

REFRACTION_BUILDER("Material", FMaterialBuilder);
REFRACTION_BUILDER("MaterialFunction", FMaterialFunctionBuilder);
REFRACTION_BUILDER("MaterialInstanceConstant", FMaterialInstanceBuilder);
