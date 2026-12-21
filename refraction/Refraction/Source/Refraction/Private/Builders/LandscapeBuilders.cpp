// Landscapes. A cooked landscape keeps, per component, its section and the
// heightmap and weightmap textures it reads, but none of the editor data
// (edit sources, layer setup, landscape info). Rather than patch the cooked
// components into something the editor accepts, the builder reads the height
// and paint values back out of those textures and imports them the way the
// editor imports a heightmap: the proxy gets fresh components, textures,
// material instances and collision, and the cooked ones are dropped.

#include "Builders/BuilderUtils.h"
#include "Landscape.h"
#include "LandscapeProxy.h"
#include "LandscapeComponent.h"
#include "LandscapeHeightfieldCollisionComponent.h"
#include "LandscapeInfo.h"
#include "LandscapeLayerInfoObject.h"
#include "Engine/Texture2D.h"

namespace
{
	using namespace RefractionUtil;

	bool IsCookedLandscapePart(const FString& Type)
	{
		return Type == TEXT("LandscapeComponent") || Type == TEXT("LandscapeHeightfieldCollisionComponent")
			|| Type == TEXT("LandscapeMeshCollisionComponent");
	}

	/** Mip 0 of a texture the import rebuilt, as B,G,R,A bytes. */
	struct FTexels
	{
		TArray64<uint8> Data;
		int32 Width = 0, Height = 0;
		bool IsValid() const { return Width > 0 && Data.Num() >= (int64)Width * Height * 4; }
		const uint8* At(int32 X, int32 Y) const { return Data.GetData() + ((int64)FMath::Clamp(Y, 0, Height - 1) * Width + FMath::Clamp(X, 0, Width - 1)) * 4; }
	};

	/** "Name[2]" -> "Name". */
	FString PropertyBaseName(const FString& Name)
	{
		int32 Bracket;
		return Name.FindChar('[', Bracket) ? Name.Left(Bracket) : Name;
	}

	/** Filters a cooked component's properties down to what the import does not work out itself. */
	class FLandscapeComponentFilter : public FRefractionBuilder
	{
	public:
		virtual bool SkipProperty(const FString& Name) const override
		{
			static const TSet<FString> Rebuilt = {
				TEXT("SectionBaseX"), TEXT("SectionBaseY"), TEXT("ComponentSizeQuads"), TEXT("SubsectionSizeQuads"), TEXT("NumSubsections"),
				TEXT("HeightmapTexture"), TEXT("HeightmapScaleBias"), TEXT("XYOffsetmapTexture"), TEXT("WeightmapScaleBias"),
				TEXT("WeightmapSubsectionOffset"), TEXT("WeightmapTextures"), TEXT("WeightmapLayerAllocations"), TEXT("MaterialInstance"),
				TEXT("MaterialInstances"), TEXT("GrassData"), TEXT("CollisionComponent"), TEXT("CachedLocalBox"), TEXT("AttachParent"),
				TEXT("AttachChildren"), TEXT("RelativeLocation"), TEXT("BodyInstance"), TEXT("LODStreamingProxy"),
			};
			return Name.StartsWith(TEXT("Mobile")) || Rebuilt.Contains(PropertyBaseName(Name));
		}
	};

	class FLandscapeProxyBuilder : public FRefractionBuilder
	{
	public:
		virtual bool SkipProperty(const FString& Name) const override
		{
			return Name == TEXT("LandscapeComponents") || Name == TEXT("CollisionComponents");
		}

		/** The cooked components are not made: the import below creates their replacements. */
		virtual bool AcceptSubobject(FBuildContext& Ctx, int32 ChildIndex) override
		{
			return !IsCookedLandscapePart(Ctx.Package.Slots[ChildIndex].Type);
		}

		virtual void PostFinish(FBuildContext& Ctx) override
		{
			ALandscapeProxy* Proxy = Cast<ALandscapeProxy>(Ctx.Object());
			if (!Proxy) return;

			struct FCooked
			{
				FIntPoint Base;
				FRJ Props;
			};
			TArray<FCooked> Components;
			int32 SizeQuads = 0, SubsectionQuads = 0, Subsections = 1;
			for (int32 Child : ChildrenOf(Ctx.Package, Ctx.Index))
			{
				const FExportSlot& Slot = Ctx.Package.Slots[Child];
				if (Slot.Type != TEXT("LandscapeComponent")) continue;
				const FRJ P = Slot.Json.Get(TEXT("Properties"));
				FCooked& C = Components.AddDefaulted_GetRef();
				C.Base = FIntPoint((int32)P.GetInt(TEXT("SectionBaseX")), (int32)P.GetInt(TEXT("SectionBaseY")));
				C.Props = P;
				SizeQuads = (int32)P.GetInt(TEXT("ComponentSizeQuads"), SizeQuads);
				SubsectionQuads = (int32)P.GetInt(TEXT("SubsectionSizeQuads"), SubsectionQuads);
				Subsections = (int32)P.GetInt(TEXT("NumSubsections"), Subsections);
			}
			if (Components.IsEmpty() || SizeQuads <= 0 || SubsectionQuads <= 0 || Subsections <= 0)
			{
				if (!Components.IsEmpty()) Ctx.Warn(TEXT("landscape components have no usable size; landscape left empty"));
				return;
			}

			FIntPoint Min(MAX_int32, MAX_int32), Max(MIN_int32, MIN_int32);
			TSet<FIntPoint> Present;
			for (const FCooked& C : Components)
			{
				Min = Min.ComponentMin(C.Base);
				Max = Max.ComponentMax(C.Base + FIntPoint(SizeQuads, SizeQuads));
				Present.Add(C.Base);
			}
			const int32 VertsX = Max.X - Min.X + 1, VertsY = Max.Y - Min.Y + 1;
			const int32 Missing = ((Max.X - Min.X) / SizeQuads) * ((Max.Y - Min.Y) / SizeQuads) - Components.Num();

			TArray<uint16> Heights;
			Heights.Init(32768, VertsX * VertsY);
			// Layer name -> weights; layer infos as the cooked components name them.
			TMap<FName, TArray<uint8>> Weights;
			TMap<FName, ULandscapeLayerInfoObject*> LayerInfos;
			TMap<int32, FTexels> Textures;
			int32 Unread = 0;

			auto Texels = [&](FRJ Ref) -> const FTexels*
			{
				const int32 Index = ExportIndexOf(Ref);
				if (!Ctx.Package.Slots.IsValidIndex(Index)) return nullptr;
				if (FTexels* Known = Textures.Find(Index)) return Known->IsValid() ? Known : nullptr;
				FTexels& T = Textures.Add(Index);
				UTexture2D* Texture = Cast<UTexture2D>(Ctx.Package.Slots[Index].Object);
				if (Texture && Texture->Source.IsValid() && Texture->Source.GetFormat() == TSF_BGRA8)
				{
					T.Width = Texture->Source.GetSizeX();
					T.Height = Texture->Source.GetSizeY();
					Texture->Source.GetMipData(T.Data, 0);
				}
				return T.IsValid() ? &T : nullptr;
			};

			const int32 SubVerts = SubsectionQuads + 1;
			for (const FCooked& C : Components)
			{
				// Heights: R is the high byte, G the low one. Each subsection has its own block of
				// texels, edges repeated, at the component's offset in the shared texture.
				const FTexels* Height = Texels(C.Props.Get(TEXT("HeightmapTexture")));
				const FRJ HeightBias = C.Props.Get(TEXT("HeightmapScaleBias"));
				if (!Height)
				{
					++Unread;
					continue;
				}
				const int32 HX = FMath::RoundToInt(HeightBias.GetDouble(TEXT("Z")) * Height->Width);
				const int32 HY = FMath::RoundToInt(HeightBias.GetDouble(TEXT("W")) * Height->Height);
				auto ForEachVertex = [&](int32 OffsetX, int32 OffsetY, TFunctionRef<void(int32 Vertex, int32 TexX, int32 TexY)> Visit)
				{
					for (int32 SY = 0; SY < Subsections; ++SY)
					for (int32 SX = 0; SX < Subsections; ++SX)
					for (int32 Y = 0; Y < SubVerts; ++Y)
					for (int32 X = 0; X < SubVerts; ++X)
					{
						const int32 GX = C.Base.X - Min.X + SX * SubsectionQuads + X;
						const int32 GY = C.Base.Y - Min.Y + SY * SubsectionQuads + Y;
						Visit(GY * VertsX + GX, OffsetX + SX * SubVerts + X, OffsetY + SY * SubVerts + Y);
					}
				};
				ForEachVertex(HX, HY, [&](int32 V, int32 TX, int32 TY)
				{
					const uint8* P = Height->At(TX, TY);
					Heights[V] = (uint16)((P[2] << 8) | P[1]);
				});

				// Paint layers: each allocation names a texture and the channel holding its weights.
				const FRJ Bias = C.Props.Get(TEXT("WeightmapScaleBias"));
				const FRJ Maps = C.Props.Get(TEXT("WeightmapTextures"));
				const FRJ Allocations = C.Props.Get(TEXT("WeightmapLayerAllocations"));
				for (int32 A = 0; A < Allocations.Num(); ++A)
				{
					const FRJ Alloc = Allocations[A];
					const FRJ InfoRef = Alloc.Get(TEXT("LayerInfo"));
					ULandscapeLayerInfoObject* Info = Cast<ULandscapeLayerInfoObject>(Ctx.Session.ResolveReference(InfoRef, &Ctx.Package));
					FName Layer = Info ? Info->LayerName : NAME_None;
					if (Layer.IsNone())
					{
						FString Name = InfoRef.GetString(TEXT("ObjectName"));
						Name.Split(TEXT("'"), nullptr, &Name);
						Name.RemoveFromEnd(TEXT("'"));
						Name.RemoveFromEnd(TEXT("_LayerInfo"));
						Layer = FName(*Name);
					}
					if (Layer.IsNone()) continue;
					if (Info) LayerInfos.Add(Layer, Info);
					else LayerInfos.FindOrAdd(Layer, nullptr);
					const FTexels* Map = Texels(Maps[(int32)Alloc.GetInt(TEXT("WeightmapTextureIndex"))]);
					if (!Map) continue;
					// Channel 0..3 is R, G, B, A; texels are stored B, G, R, A.
					static const int32 ByteOf[4] = {2, 1, 0, 3};
					const int32 Byte = ByteOf[FMath::Clamp((int32)Alloc.GetInt(TEXT("WeightmapTextureChannel")), 0, 3)];
					TArray<uint8>& W = Weights.FindOrAdd(Layer);
					if (W.IsEmpty()) W.SetNumZeroed(VertsX * VertsY);
					// The offset points at a texel's center (half a texel in), so it is floored, not rounded.
					ForEachVertex(FMath::FloorToInt(Bias.GetDouble(TEXT("Z")) * Map->Width + 0.01), FMath::FloorToInt(Bias.GetDouble(TEXT("W")) * Map->Height + 0.01),
						[&](int32 V, int32 TX, int32 TY) { W[V] = Map->At(TX, TY)[Byte]; });
				}
			}
			if (Unread == Components.Num())
			{
				Ctx.Warn(TEXT("no landscape heightmap could be read; landscape left empty"));
				return;
			}

			TArray<FLandscapeImportLayerInfo> Layers;
			for (const TPair<FName, ULandscapeLayerInfoObject*>& L : LayerInfos)
			{
				FLandscapeImportLayerInfo& Info = Layers.AddDefaulted_GetRef();
				Info.LayerName = L.Key;
				Info.LayerInfo = L.Value;
				if (TArray<uint8>* W = Weights.Find(L.Key)) Info.LayerData = MoveTemp(*W);
				if (!L.Value) Ctx.Warn(FString::Printf(TEXT("landscape layer %s has no layer info here; its paint is not kept"), *L.Key.ToString()));
			}

			// Heights at the component grid with the cooked guid; the proxy's material and
			// settings were already applied, so the import builds material instances from them.
			FGuid Guid = Proxy->GetLandscapeGuid();
			if (!Guid.IsValid()) Guid = FGuid::NewGuid();
			TMap<FGuid, TArray<uint16>> HeightData;
			HeightData.Add(FGuid(), MoveTemp(Heights));
			TMap<FGuid, TArray<FLandscapeImportLayerInfo>> LayerData;
			LayerData.Add(FGuid(), MoveTemp(Layers));
			// Re-importing into a level saved by an earlier import: the landscape it built is still
			// here, and the engine only imports into an empty proxy.
			if (!Proxy->LandscapeComponents.IsEmpty() || !Proxy->CollisionComponents.IsEmpty())
			{
				ULandscapeInfo* Existing = Proxy->GetLandscapeInfo();
				for (ULandscapeComponent* C : Proxy->LandscapeComponents)
				{
					if (!C) continue;
					if (Existing) Existing->UnregisterActorComponent(C);
					C->DestroyComponent();
				}
				for (ULandscapeHeightfieldCollisionComponent* C : Proxy->CollisionComponents)
				{
					if (!C) continue;
					if (Existing) Existing->UnregisterCollisionComponent(C);
					C->DestroyComponent();
				}
				Proxy->LandscapeComponents.Empty();
				Proxy->CollisionComponents.Empty();
			}
			Proxy->Import(Guid, Min.X, Min.Y, Max.X, Max.Y, Subsections, SubsectionQuads, HeightData, TEXT(""), LayerData, ELandscapeImportAlphamapType::Additive);

			// The import fills the whole rectangle. Components the game does not have (deleted ones, or
			// those another streaming proxy holds) would be flat slabs, so they go again.
			ULandscapeInfo* LandscapeInfo = Proxy->GetLandscapeInfo();
			const auto Collisions = Proxy->CollisionComponents; // copies: both lists shrink below
			for (ULandscapeHeightfieldCollisionComponent* C : Collisions)
			{
				if (!C || Present.Contains(C->GetSectionBase())) continue;
				if (LandscapeInfo) LandscapeInfo->UnregisterCollisionComponent(C);
				Proxy->CollisionComponents.Remove(C);
				C->DestroyComponent();
			}
			TMap<FIntPoint, ULandscapeComponent*> Rebuilt;
			const auto Sections = Proxy->LandscapeComponents;
			for (ULandscapeComponent* C : Sections)
			{
				if (!C) continue;
				if (Present.Contains(C->GetSectionBase()))
				{
					Rebuilt.Add(C->GetSectionBase(), C);
					continue;
				}
				if (LandscapeInfo) LandscapeInfo->UnregisterActorComponent(C);
				Proxy->LandscapeComponents.Remove(C);
				C->DestroyComponent();
			}

			// Everything else a cooked component carries: material overrides, LOD and lighting settings.
			for (const FCooked& C : Components)
			{
				ULandscapeComponent* const* Component = Rebuilt.Find(C.Base);
				if (!Component) continue;
				FLandscapeComponentFilter Filter;
				RefractionApplyStruct(Ctx.Session, &Ctx.Package, (*Component)->GetClass(), *Component, C.Props, *Component, &Filter, true);
				if (C.Props.Has(TEXT("OverrideMaterial")) || C.Props.Has(TEXT("OverrideHoleMaterial"))) (*Component)->UpdateMaterialInstances();
			}

			// Cooked textures and material instances the old components used are now unreferenced.
			for (const TPair<int32, FTexels>& T : Textures)
			{
				if (UObject* Old = Ctx.Package.Slots[T.Key].Object)
				{
					Old->ClearFlags(RF_Public | RF_Standalone);
					Old->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional);
					Ctx.Package.Slots[T.Key].Object = nullptr;
				}
			}
			for (FExportSlot& Slot : Ctx.Package.Slots)
			{
				if (Slot.Type == TEXT("LandscapeMaterialInstanceConstant") && Slot.Object && Slot.OuterIndex == INDEX_NONE)
				{
					Slot.Object->ClearFlags(RF_Public | RF_Standalone);
					Slot.Object->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional);
					Slot.Object = nullptr;
				}
			}

			Ctx.Warn(FString::Printf(TEXT("landscape rebuilt from %d cooked component(s) (%dx%d vertices, %d layer(s))%s%s"),
				Components.Num(), VertsX, VertsY, LayerData[FGuid()].Num(),
				Missing > 0 ? *FString::Printf(TEXT("; %d hole(s) in the component grid kept"), Missing) : TEXT(""),
				Unread > 0 ? *FString::Printf(TEXT("; %d component(s) had no readable heightmap"), Unread) : TEXT("")));
		}
	};
}

REFRACTION_BUILDER("LandscapeProxy", FLandscapeProxyBuilder);
