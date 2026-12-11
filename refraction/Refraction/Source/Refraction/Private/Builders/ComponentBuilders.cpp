// Placed static mesh components.
//
// What makes a placed mesh look like the game's is partly outside its
// properties: an instanced component's instances and their custom data, and
// the vertex colors painted onto a component. CUE4Parse writes both beside the
// properties ("PerInstanceSMData", "LODData"); the painted colors themselves
// come from the bridge, with the cooked mesh's vertices so the editor can move
// them onto the mesh it rebuilt when the vertex order differs.

#include "Builders/BuilderUtils.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "StaticMeshComponentLODInfo.h"
#include "Rendering/ColorVertexBuffer.h"
#include "Misc/App.h"

namespace
{
	using namespace RefractionUtil;

	/** Whether any LOD of the component carries painted colors. */
	bool HasPaintedColors(FRJ Json)
	{
		const FRJ Lods = Json.Get(TEXT("LODData"));
		for (int32 I = 0; I < Lods.Num(); ++I)
		{
			if (Lods[I].Get(TEXT("OverrideVertexColors")).GetInt(TEXT("NumVertices")) > 0) return true;
		}
		return false;
	}

	class FStaticMeshComponentBuilder : public FRefractionBuilder
	{
	public:
		virtual bool Build(FBuildContext& Ctx) override
		{
			UStaticMeshComponent* Component = Cast<UStaticMeshComponent>(Ctx.Object());
			if (!Component) return true;
			// The mesh was written straight into the property, as the details panel does; tell the
			// component the same way, so its record of the mesh matches before anything reads it.
			if (FProperty* MeshProp = UStaticMeshComponent::StaticClass()->FindPropertyByName(UStaticMeshComponent::GetMemberNameChecked_StaticMesh()))
			{
				FPropertyChangedEvent Changed(MeshProp, EPropertyChangeType::ValueSet);
				Component->PostEditChangeProperty(Changed);
			}
			if (HasPaintedColors(Ctx.Json())) ApplyPaintedColors(Ctx, Component);
			return true;
		}

	private:
		void ApplyPaintedColors(FBuildContext& Ctx, UStaticMeshComponent* Component)
		{
			const FPrismFrame* Frame = Ctx.Payload(TEXT("vertex_colors"), FString::Printf(TEXT("\"index\":%d"), Ctx.Index));
			if (!Frame) return;
			const FRJ Lods = Frame->Head().Get(TEXT("lods"));
			if (Lods.Num() == 0) return;

			Component->SetLODDataCount(Lods.Num(), Lods.Num());
			int32 Painted = 0;
			for (int32 L = 0; L < Lods.Num(); ++L)
			{
				const FRJ Lod = Lods[L];
				const TArrayView<const FColor> Colors = Frame->Typed<FColor>(Lod.Get(TEXT("colors")));
				if (Colors.Num() == 0) continue;
				FStaticMeshComponentLODInfo& Info = Component->LODData[L];
				if (Info.OverrideVertexColors) Info.ReleaseOverrideVertexColorsAndBlock();

				Info.OverrideVertexColors = new FColorVertexBuffer;
				Info.OverrideVertexColors->InitFromColorArray(Colors.GetData(), Colors.Num());
				if (FApp::CanEverRender()) BeginInitResource(Info.OverrideVertexColors);

				// The cooked vertices the colors belong to. The editor matches them by position
				// against the mesh it built and moves the colors over when the counts differ.
				Info.PaintedVertices.Reset();
				const TArrayView<const float> Positions = Frame->Typed<float>(Lod.Get(TEXT("positions")));
				const TArrayView<const float> Normals = Frame->Typed<float>(Lod.Get(TEXT("normals")));
				if (Positions.Num() == Colors.Num() * 3)
				{
					const bool bNormals = Normals.Num() == Positions.Num();
					Info.PaintedVertices.SetNum(Colors.Num());
					for (int32 V = 0; V < Colors.Num(); ++V)
					{
						FPaintedVertex& P = Info.PaintedVertices[V];
						P.Position = FVector(Vec3(Positions, V));
						P.Normal = bNormals ? FVector4(FVector(Vec3(Normals, V)), 0.0) : FVector4(0, 0, 1, 0);
						P.Color = Colors[V];
					}
				}
				++Painted;
			}
			if (Painted > 0)
			{
				// No derived data key: the editor checks the colors against the mesh when the map loads.
				Component->StaticMeshDerivedDataKey.Reset();
				Component->MarkRenderStateDirty();
			}
		}
	};

	class FInstancedMeshComponentBuilder : public FStaticMeshComponentBuilder
	{
	public:
		virtual bool Build(FBuildContext& Ctx) override
		{
			FStaticMeshComponentBuilder::Build(Ctx);
			UInstancedStaticMeshComponent* Component = Cast<UInstancedStaticMeshComponent>(Ctx.Object());
			if (!Component || !Ctx.Json().Get(TEXT("PerInstanceSMData")).IsArray()) return true;
			const TArray<FTransform> Transforms = InstanceTransforms(Ctx.Json());

			// Custom data is one flat array, NumCustomDataFloats per instance.
			const FRJ Custom = Ctx.Json().Get(TEXT("PerInstanceSMCustomData"));
			TArray<float> CustomData;
			CustomData.Reserve(Custom.Num());
			for (int32 I = 0; I < Custom.Num(); ++I) CustomData.Add((float)Custom[I].AsDouble());
			int32 PerInstance = Component->NumCustomDataFloats;
			if (PerInstance <= 0 && Transforms.Num() > 0 && CustomData.Num() % Transforms.Num() == 0) PerInstance = CustomData.Num() / Transforms.Num();

			Component->ClearInstances();
			Component->SetNumCustomDataFloats(FMath::Max(PerInstance, 0));
			Component->AddInstances(Transforms, false, false, false);
			if (PerInstance > 0 && CustomData.Num() >= PerInstance * Transforms.Num())
			{
				for (int32 I = 0; I < Transforms.Num(); ++I)
				{
					Component->SetCustomData(I, TArrayView<const float>(CustomData.GetData() + I * PerInstance, PerInstance));
				}
			}
			else if (CustomData.Num() > 0)
			{
				Ctx.Warn(FString::Printf(TEXT("%s: %d custom data value(s) do not divide among %d instance(s)"), *Component->GetName(), CustomData.Num(), Transforms.Num()));
			}
			return true;
		}
	};
}

REFRACTION_BUILDER("StaticMeshComponent", FStaticMeshComponentBuilder);
REFRACTION_BUILDER("InstancedStaticMeshComponent", FInstancedMeshComponentBuilder);
