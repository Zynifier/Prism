// Meshes and skeletons.
//
// Geometry comes decoded from Prism (every LOD, UV channel, color, section and
// skin influence). It is written into editor mesh descriptions so the editor
// owns real source data; normals and tangents are kept exactly as cooked.
// Everything else (materials, LOD settings, sockets, collision, Nanite
// settings, sampling regions ...) arrives through the property applier.

#include "Builders/BuilderUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSocket.h"
#include "Engine/SkeletalMesh.h"
#include "AssetCompilingManager.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Animation/Skeleton.h"
#include "Animation/MorphTarget.h"
#include "PhysicsEngine/BodySetup.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "SkeletalMeshAttributes.h"
#include "BoneWeights.h"
#include "ReferenceSkeleton.h"
#include "Materials/MaterialInterface.h"

namespace
{
	using namespace RefractionUtil;

	/** Decoded LOD geometry views into a frame. */
	struct FLodView
	{
		int32 NumVertices = 0;
		int32 NumUVs = 1;
		TArrayView<const float> Positions, Normals, Tangents, UVs;
		TArrayView<const uint8> Colors;
		TArrayView<const uint32> Indices;
		FRJ Sections;
		float ScreenSize = 0.f;

		bool Read(const FPrismFrame& Frame, FRJ Lod)
		{
			NumVertices = (int32)Lod.GetInt(TEXT("vertices"));
			NumUVs = FMath::Clamp((int32)Lod.GetInt(TEXT("uvChannels"), 1), 1, MAX_MESH_TEXTURE_COORDS_MD);
			Positions = Frame.Typed<float>(Lod.Get(TEXT("positions")));
			Normals = Frame.Typed<float>(Lod.Get(TEXT("normals")));
			Tangents = Frame.Typed<float>(Lod.Get(TEXT("tangents")));
			UVs = Frame.Typed<float>(Lod.Get(TEXT("uvs")));
			Indices = Frame.Typed<uint32>(Lod.Get(TEXT("triangles")));
			if (FRJ C = Lod.Get(TEXT("colors"))) Colors = Frame.Range(C);
			Sections = Lod.Get(TEXT("sections"));
			ScreenSize = (float)Lod.GetDouble(TEXT("screenSize"));
			return NumVertices > 0
				&& Positions.Num() >= NumVertices * 3
				&& Normals.Num() >= NumVertices * 4
				&& Tangents.Num() >= NumVertices * 4
				&& UVs.Num() >= NumVertices * 2 * NumUVs
				&& Indices.Num() >= 3;
		}

		FVector2f UV(int32 Channel, int32 Vertex) const
		{
			const int32 Base = (Channel * NumVertices + Vertex) * 2;
			return FVector2f(UVs[Base], UVs[Base + 1]);
		}

		float BinormalSign(int32 Vertex) const
		{
			const float W = Normals[Vertex * 4 + 3];
			if (W != 0.f) return W < 0.f ? -1.f : 1.f;
			return Tangents[Vertex * 4 + 3] < 0.f ? -1.f : 1.f;
		}
	};

	/**
	 * Fills a mesh description: one polygon group per section (named after its
	 * material slot), per-vertex-instance normals/tangents/UVs/colors.
	 * `VertexMap` maps a decoded vertex to its mesh-description vertex. With `bPerCorner` every
	 * triangle corner gets its own vertex instance: the skeletal mesh build turns each instance
	 * into one wedge and asserts on fewer than three per face.
	 */
	void FillDescription(FMeshDescription& MD, FStaticMeshAttributes& A, const FLodView& L, const TArray<FName>& SlotNames, const TArray<FVertexID>& VertexMap, TArray<int32>& OutSectionMaterials, bool bPerCorner = false)
	{
		TVertexInstanceAttributesRef<FVector3f> InstNormals = A.GetVertexInstanceNormals();
		TVertexInstanceAttributesRef<FVector3f> InstTangents = A.GetVertexInstanceTangents();
		TVertexInstanceAttributesRef<float> InstSigns = A.GetVertexInstanceBinormalSigns();
		TVertexInstanceAttributesRef<FVector2f> InstUVs = A.GetVertexInstanceUVs();
		TVertexInstanceAttributesRef<FVector4f> InstColors = A.GetVertexInstanceColors();
		TPolygonGroupAttributesRef<FName> GroupSlots = A.GetPolygonGroupMaterialSlotNames();
		InstUVs.SetNumChannels(L.NumUVs);

		const bool bColors = L.Colors.Num() >= L.NumVertices * 4;
		TArray<FVertexInstanceID> Instances;
		Instances.Init(INDEX_NONE, L.NumVertices);
		auto Instance = [&](int32 V) -> FVertexInstanceID
		{
			if (!bPerCorner && Instances[V] != INDEX_NONE) return Instances[V];
			const FVertexInstanceID I = MD.CreateVertexInstance(VertexMap[V]);
			InstNormals[I] = FVector3f(L.Normals[V * 4], L.Normals[V * 4 + 1], L.Normals[V * 4 + 2]);
			InstTangents[I] = FVector3f(L.Tangents[V * 4], L.Tangents[V * 4 + 1], L.Tangents[V * 4 + 2]);
			InstSigns[I] = L.BinormalSign(V);
			for (int32 C = 0; C < L.NumUVs; ++C) InstUVs.Set(I, C, L.UV(C, V));
			if (bColors)
			{
				// FColor (BGRA in memory) -> linear, the same conversion the mesh build reverses.
				const FColor Col(L.Colors[V * 4 + 2], L.Colors[V * 4 + 1], L.Colors[V * 4], L.Colors[V * 4 + 3]);
				InstColors[I] = FVector4f(FLinearColor(Col));
			}
			Instances[V] = I;
			return I;
		};

		const int32 NumTris = L.Indices.Num() / 3;
		MD.ReserveNewVertexInstances(bPerCorner ? L.Indices.Num() : L.NumVertices);
		MD.ReserveNewTriangles(NumTris);
		MD.ReserveNewPolygons(NumTris);
		MD.ReserveNewEdges(NumTris * 2);

		// Sections in order; a mesh without section info becomes one group.
		struct FSec { int32 Material; int32 First; int32 Count; };
		TArray<FSec> Secs;
		for (int32 S = 0; S < L.Sections.Num(); ++S)
		{
			const FRJ J = L.Sections[S];
			Secs.Add({ (int32)J.GetInt(TEXT("material")), (int32)J.GetInt(TEXT("firstIndex")), (int32)J.GetInt(TEXT("triangles")) });
		}
		if (Secs.Num() == 0) Secs.Add({ 0, 0, NumTris });

		for (const FSec& S : Secs)
		{
			const FPolygonGroupID Group = MD.CreatePolygonGroup();
			GroupSlots[Group] = SlotNames.IsValidIndex(S.Material) ? SlotNames[S.Material] : FName(*FString::Printf(TEXT("Section_%d"), S.Material));
			OutSectionMaterials.Add(S.Material);
			const int32 FirstTri = S.First / 3;
			const int32 EndTri = FMath::Min(NumTris, FirstTri + S.Count);
			for (int32 T = FirstTri; T < EndTri; ++T)
			{
				const int32 V0 = (int32)L.Indices[T * 3], V1 = (int32)L.Indices[T * 3 + 1], V2 = (int32)L.Indices[T * 3 + 2];
				if (V0 >= L.NumVertices || V1 >= L.NumVertices || V2 >= L.NumVertices) continue;
				// Welded positions can collapse a sliver triangle; it has no area to keep.
				if (VertexMap[V0] == VertexMap[V1] || VertexMap[V1] == VertexMap[V2] || VertexMap[V0] == VertexMap[V2]) continue;
				const FVertexInstanceID Tri[3] = { Instance(V0), Instance(V1), Instance(V2) };
				MD.CreateTriangle(Group, Tri);
			}
		}
	}

	/** Slot names from the cooked material list (deduplicated so the build maps them 1:1). */
	TArray<FName> UniqueSlotNames(TArray<FName> Names)
	{
		TSet<FName> Seen;
		for (int32 I = 0; I < Names.Num(); ++I)
		{
			if (Names[I].IsNone()) Names[I] = FName(*FString::Printf(TEXT("MaterialSlot_%d"), I));
			FName N = Names[I];
			for (int32 K = 1; Seen.Contains(N); ++K) N = FName(*FString::Printf(TEXT("%s_%d"), *Names[I].ToString(), K));
			Seen.Add(N);
			Names[I] = N;
		}
		return Names;
	}

	UMaterialInterface* PayloadMaterial(FBuildContext& Ctx, FRJ Entry)
	{
		const FString Path = Entry.GetString(TEXT("material"));
		if (Path.IsEmpty()) return nullptr;
		const FString Remapped = Ctx.Session.RemapSoftPath(Path);
		return LoadObject<UMaterialInterface>(nullptr, *Remapped, nullptr, LOAD_NoWarn | LOAD_Quiet);
	}

	/**
	 * Fills a mesh's material slots from the cooked list. A re-imported mesh keeps its old slots, so
	 * the cooked material wins over what a slot holds. A material that is not there yet (imported
	 * later in this run) is looked up again at the end; one that never arrives is reported.
	 */
	template <typename MeshType, typename SlotType>
	void FillMaterialSlots(FBuildContext& Ctx, MeshType* Mesh, TArray<SlotType>& Slots, FRJ Cooked, TArray<SlotType>& (*SlotsOf)(MeshType&))
	{
		if (Cooked.Num() > 0 && Slots.Num() != Cooked.Num())
		{
			Slots.Reset();
			for (int32 I = 0; I < Cooked.Num(); ++I)
			{
				const FName Name(*Cooked[I].GetString(TEXT("slot")));
				Slots.Add(SlotType(nullptr, Name, Name));
			}
		}
		for (int32 I = 0; I < Cooked.Num(); ++I)
		{
			const FString Path = Cooked[I].GetString(TEXT("material"));
			if (Path.IsEmpty()) continue;
			if (UMaterialInterface* Material = PayloadMaterial(Ctx, Cooked[I]))
			{
				Slots[I].MaterialInterface = Material;
				continue;
			}
			FImportSession* Session = &Ctx.Session; // runs the callbacks itself
			Session->AfterImport.Add([Session, Weak = TWeakObjectPtr<MeshType>(Mesh), I, Target = Session->RemapSoftPath(Path), SlotsOf]()
			{
				MeshType* M = Weak.Get();
				if (!M || !SlotsOf(*M).IsValidIndex(I)) return;
				if (UMaterialInterface* Material = LoadObject<UMaterialInterface>(nullptr, *Target, nullptr, LOAD_NoWarn | LOAD_Quiet))
				{
					SlotsOf(*M)[I].MaterialInterface = Material;
					M->MarkPackageDirty();
				}
				else Session->Warn(FString::Printf(TEXT("%s: material %s of slot %d is not in the project"), *M->GetOutermost()->GetName(), *Target, I));
			});
		}
	}

	// ------------------------------------------------------------------ static mesh

	/**
	 * A box standing in for geometry Prism could not send. A static mesh without a source
	 * model description asserts whenever the editor builds it, which loading the saved asset
	 * does, so a failed mesh still gets something to build.
	 */
	void MakePlaceholderMesh(FBuildContext& Ctx, UStaticMesh* Mesh)
	{
		if (Mesh->GetNumSourceModels() > 0 && Mesh->IsMeshDescriptionValid(0)) return;
		TArray<FStaticMaterial>& Materials = Mesh->GetStaticMaterials();
		if (Materials.Num() == 0) Materials.Add(FStaticMaterial(nullptr, TEXT("Placeholder"), TEXT("Placeholder")));

		Mesh->SetNumSourceModels(1);
		FStaticMeshSourceModel& Source = Mesh->GetSourceModel(0);
		Source.BuildSettings.bRecomputeNormals = true;
		Source.BuildSettings.bRecomputeTangents = true;
		Source.BuildSettings.bGenerateLightmapUVs = false;

		FMeshDescription* MD = Mesh->CreateMeshDescription(0);
		FStaticMeshAttributes A(*MD);
		A.Register();
		const FPolygonGroupID Group = MD->CreatePolygonGroup();
		A.GetPolygonGroupMaterialSlotNames()[Group] = Materials[0].MaterialSlotName;

		const float H = 50.f;
		FVertexID Corners[8];
		for (int32 I = 0; I < 8; ++I)
		{
			Corners[I] = MD->CreateVertex();
			A.GetVertexPositions()[Corners[I]] = FVector3f(I & 1 ? H : -H, I & 2 ? H : -H, I & 4 ? H : -H);
		}
		// Each face counter-clockwise seen from outside.
		static const int32 Faces[6][4] = { {0,2,3,1}, {4,5,7,6}, {0,1,5,4}, {2,6,7,3}, {0,4,6,2}, {1,3,7,5} };
		for (const auto& Face : Faces)
		{
			const int32 Tris[2][3] = { { Face[0], Face[1], Face[2] }, { Face[0], Face[2], Face[3] } };
			for (const auto& Tri : Tris)
			{
				TArray<FVertexInstanceID> Instances;
				for (int32 Corner : Tri)
				{
					const FVertexInstanceID Instance = MD->CreateVertexInstance(Corners[Corner]);
					A.GetVertexInstanceUVs().Set(Instance, 0, FVector2f::ZeroVector);
					Instances.Add(Instance);
				}
				MD->CreatePolygon(Group, Instances);
			}
		}
		UStaticMesh::FCommitMeshDescriptionParams Params;
		Params.bMarkPackageDirty = false;
		Mesh->CommitMeshDescription(0, Params);
		Ctx.Session.PendingStaticMeshes.AddUnique(Mesh);
		Ctx.Warn(TEXT("Prism sent no geometry for this mesh; a placeholder box stands in so the asset loads"));
	}

	class FStaticMeshBuilder : public FRefractionBuilder
	{
	public:
		virtual const TCHAR* PayloadOp() const override { return TEXT("static_mesh"); }
		virtual bool HandlesPostEdit() const override { return true; }

		virtual bool Build(FBuildContext& Ctx) override
		{
			UStaticMesh* Mesh = Cast<UStaticMesh>(Ctx.Object());
			if (!Mesh) return false;
			const FPrismFrame* Frame = Ctx.Payload(TEXT("static_mesh"));
			if (!Frame)
			{
				MakePlaceholderMesh(Ctx, Mesh);
				return false;
			}
			const FRJ H = Frame->Head();
			const FRJ Lods = H.Get(TEXT("lods"));
			if (Lods.Num() == 0)
			{
				Ctx.Warn(TEXT("mesh has no LODs"));
				MakePlaceholderMesh(Ctx, Mesh);
				return false;
			}

			TArray<FStaticMaterial>& Materials = Mesh->GetStaticMaterials();
			const FRJ PayloadMats = H.Get(TEXT("materials"));
			FillMaterialSlots<UStaticMesh, FStaticMaterial>(Ctx, Mesh, Materials, PayloadMats, [](UStaticMesh& M) -> TArray<FStaticMaterial>& { return M.GetStaticMaterials(); });
			TArray<FName> Names;
			for (const FStaticMaterial& M : Materials) Names.Add(M.MaterialSlotName);
			Names = UniqueSlotNames(Names);
			for (int32 I = 0; I < Materials.Num(); ++I)
			{
				Materials[I].MaterialSlotName = Names[I];
				Materials[I].ImportedMaterialSlotName = Names[I];
			}

			// A Nanite mesh arrives as its full Nanite geometry followed by the cooked LODs, whose
			// first one is the generated fallback. The source keeps the Nanite geometry as LOD 0
			// and lets the build make the fallback again; the other cooked LODs stay.
			TArray<int32> Used;
			const bool bNanite = Lods.Num() > 1 && Lods[0].GetBool(TEXT("nanite")) && !Lods[1].GetBool(TEXT("nanite"));
			for (int32 I = 0; I < Lods.Num(); ++I) if (!(bNanite && I == 1)) Used.Add(I);

			const int32 NumLods = Used.Num();
			Mesh->SetNumSourceModels(NumLods);
			Mesh->GetSectionInfoMap().Clear();
			if (NumLods > 1) Mesh->bAutoComputeLODScreenSize = false;

			for (int32 Lod = 0; Lod < NumLods; ++Lod)
			{
				FLodView L;
				if (!L.Read(*Frame, Lods[Used[Lod]]))
				{
					Ctx.Warn(FString::Printf(TEXT("LOD %d has incomplete geometry"), Lod));
					if (Lod == 0)
					{
						Mesh->SetNumSourceModels(0);
						MakePlaceholderMesh(Ctx, Mesh);
						return false;
					}
					Mesh->SetNumSourceModels(Lod);
					break;
				}

				FStaticMeshSourceModel& Source = Mesh->GetSourceModel(Lod);
				Source.BuildSettings.bRecomputeNormals = false;
				Source.BuildSettings.bRecomputeTangents = false;
				Source.BuildSettings.bUseMikkTSpace = true;
				Source.BuildSettings.bRemoveDegenerates = false;
				Source.BuildSettings.bGenerateLightmapUVs = false; // cooked meshes already carry their lightmap channel
				Source.BuildSettings.bUseFullPrecisionUVs = false;
				Source.ReductionSettings.PercentTriangles = 1.f;
				// LOD 0 of a Nanite mesh takes the screen size of the fallback it replaces.
				const float Screen = bNanite && Lod == 0 ? (float)Lods[1].GetDouble(TEXT("screenSize")) : L.ScreenSize;
				if (Screen > 0.f) Source.ScreenSize.Default = Screen;

				FMeshDescription* MD = Mesh->CreateMeshDescription(Lod);
				FStaticMeshAttributes A(*MD);
				A.Register();

				// Weld identical positions so the mesh is connected (collision, adjacency, Nanite).
				TVertexAttributesRef<FVector3f> Positions = A.GetVertexPositions();
				MD->ReserveNewVertices(L.NumVertices);
				TArray<FVertexID> VertexMap;
				VertexMap.SetNumUninitialized(L.NumVertices);
				TMap<FVector3f, FVertexID> Weld;
				Weld.Reserve(L.NumVertices);
				for (int32 V = 0; V < L.NumVertices; ++V)
				{
					const FVector3f P = Vec3(L.Positions, V);
					if (const FVertexID* Found = Weld.Find(P))
					{
						VertexMap[V] = *Found;
						continue;
					}
					const FVertexID Id = MD->CreateVertex();
					Positions[Id] = P;
					Weld.Add(P, Id);
					VertexMap[V] = Id;
				}

				TArray<int32> SectionMaterials;
				FillDescription(*MD, A, L, Names, VertexMap, SectionMaterials);
				for (int32 S = 0; S < SectionMaterials.Num(); ++S)
				{
					FMeshSectionInfo Info(FMath::Max(0, SectionMaterials[S]));
					if (L.Sections.IsValid() && S < L.Sections.Num())
					{
						Info.bCastShadow = L.Sections[S].GetBool(TEXT("castShadow"), true);
						Info.bEnableCollision = L.Sections[S].GetBool(TEXT("collision"), true);
						Info.bVisibleInRayTracing = true;
					}
					Mesh->GetSectionInfoMap().Set(Lod, S, Info);
				}

				UStaticMesh::FCommitMeshDescriptionParams Params;
				Params.bMarkPackageDirty = false;
				Params.bUseHashAsGuid = true;
				Mesh->CommitMeshDescription(Lod, Params);
			}
			Mesh->GetOriginalSectionInfoMap().CopyFrom(Mesh->GetSectionInfoMap());

			const FRefractionSettings& S = Ctx.Settings();
			// Nanite settings are editor-only; a mesh cooked with Nanite data had it on.
			if (bNanite) Mesh->NaniteSettings.bEnabled = true;
			if (!S.Flag(TEXT("meshes"), TEXT("enable_nanite"), true)) Mesh->NaniteSettings.bEnabled = false;
			if (!S.Flag(TEXT("meshes"), TEXT("import_sockets"), true)) Mesh->Sockets.Empty();
			if (UBodySetup* Body = Mesh->GetBodySetup())
			{
				if (!S.Flag(TEXT("meshes"), TEXT("import_collision"), true)) Body->AggGeom.EmptyElements();
			}
			Ctx.Session.PendingStaticMeshes.AddUnique(Mesh);
			return true;
		}
	};

	// ------------------------------------------------------------------ skeleton

	bool ReadBones(FRJ Bones, FReferenceSkeleton& Out, const USkeleton* Skeleton)
	{
		FReferenceSkeletonModifier Mod(Out, Skeleton);
		TSet<FName> Seen;
		for (int32 I = 0; I < Bones.Num(); ++I)
		{
			const FRJ B = Bones[I];
			const FName Name(*B.GetString(TEXT("name")));
			if (Seen.Contains(Name)) return false;
			Seen.Add(Name);
			const FRJ T = B.Get(TEXT("t")), R = B.Get(TEXT("r")), S = B.Get(TEXT("s"));
			const FTransform Pose(
				FQuat(R[0].AsDouble(), R[1].AsDouble(), R[2].AsDouble(), R[3].AsDouble(1.0)).GetNormalized(),
				FVector(T[0].AsDouble(), T[1].AsDouble(), T[2].AsDouble()),
				FVector(S[0].AsDouble(1.0), S[1].AsDouble(1.0), S[2].AsDouble(1.0)));
			const int32 Parent = (int32)B.GetInt(TEXT("parent"), -1);
			if (Parent >= I) return false;
			Mod.Add(FMeshBoneInfo(Name, Name.ToString(), Parent), Pose, true);
		}
		return Bones.Num() > 0;
	}

	class FSkeletonBuilder : public FRefractionBuilder
	{
	public:
		virtual const TCHAR* PayloadOp() const override { return TEXT("skeleton"); }
		/** The bone tree must exist before the cooked per-bone retarget modes are applied. */
		virtual bool ApplyPropertiesFirst() const override { return false; }

		virtual bool Build(FBuildContext& Ctx) override
		{
			USkeleton* Skeleton = Cast<USkeleton>(Ctx.Object());
			if (!Skeleton) return false;
			const FPrismFrame* Frame = Ctx.Payload(TEXT("skeleton"));
			if (!Frame) return false;

			// Animations built against this skeleton may still be compressing on worker threads;
			// changing its bone tree under them indexes past their bone arrays.
			FAssetCompilingManager::Get().FinishAllCompilation();
			// The bone tree is rebuilt from a throwaway mesh carrying the reference skeleton.
			USkeletalMesh* Temp = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
			FReferenceSkeleton Ref;
			if (!ReadBones(Frame->Head().Get(TEXT("bones")), Ref, nullptr))
			{
				Ctx.Warn(TEXT("skeleton has no valid bone hierarchy"));
				return false;
			}
			Temp->SetRefSkeleton(Ref);
			const bool bOk = Skeleton->RecreateBoneTree(Temp);
			Temp->MarkAsGarbage();
			return bOk;
		}

		virtual void Finish(FBuildContext& Ctx) override
		{
			USkeleton* Skeleton = Cast<USkeleton>(Ctx.Object());
			if (!Skeleton) return;
			RegisterVirtualBones(Skeleton);
			if (const FPrismFrame* Frame = Ctx.Payload(TEXT("skeleton")))
			{
				ApplyRetargetSources(Skeleton, *Frame);
				ApplyCurveNames(Skeleton, *Frame);
			}
		}

	private:
		/** The named reference poses animations retarget from; poses are indexed by skeleton bone. */
		static void ApplyRetargetSources(USkeleton* Skeleton, const FPrismFrame& Frame)
		{
			const FRJ Sources = Frame.Head().Get(TEXT("retargetSources"));
			const TArray<FTransform>& RefPose = Skeleton->GetReferenceSkeleton().GetRefBonePose();
			Skeleton->AnimRetargetSources.Reset();
			for (int32 I = 0; I < Sources.Num(); ++I)
			{
				const TArrayView<const float> D = Frame.Typed<float>(Sources[I].Get(TEXT("data")));
				FReferencePose Pose;
				Pose.PoseName = FName(*Sources[I].GetString(TEXT("pose")));
				// Bones the source does not cover keep the skeleton's own pose: the engine indexes every one.
				Pose.ReferencePose = RefPose;
				for (int32 B = 0; B < RefPose.Num() && (B + 1) * 10 <= D.Num(); ++B)
				{
					const float* V = &D[B * 10];
					Pose.ReferencePose[B] = FTransform(FQuat(V[3], V[4], V[5], V[6]).GetNormalized(), FVector(V[0], V[1], V[2]), FVector(V[7], V[8], V[9]));
				}
				Skeleton->AnimRetargetSources.Add(FName(*Sources[I].GetString(TEXT("name"))), MoveTemp(Pose));
			}
		}

		static void ApplyCurveNames(USkeleton* Skeleton, const FPrismFrame& Frame)
		{
			const FRJ Curves = Frame.Head().Get(TEXT("curves"));
			for (int32 I = 0; I < Curves.Num(); ++I)
			{
				const FString Text = Curves[I].GetString(TEXT("name"));
				if (Text.IsEmpty() || Text == TEXT("None")) continue;
				const FName Name(*Text);
				Skeleton->AddCurveMetaData(Name, false);
				FCurveMetaData* Meta = Skeleton->GetCurveMetaData(Name);
				if (!Meta) continue;
				Meta->Type.bMaterial = Curves[I].GetBool(TEXT("material"));
				Meta->Type.bMorphtarget = Curves[I].GetBool(TEXT("morph"));
				if (const int32 MaxLod = (int32)Curves[I].GetInt(TEXT("maxLod"), 0xFF); MaxLod < 0xFF) Meta->MaxLOD = (uint8)MaxLod;
				const FRJ Bones = Curves[I].Get(TEXT("bones"));
				Meta->LinkedBones.Reset();
				for (int32 B = 0; B < Bones.Num(); ++B) Meta->LinkedBones.Add(FBoneReference(FName(*Bones[B].AsString())));
			}
		}

		static void RegisterVirtualBones(USkeleton* Skeleton)
		{
			if (Skeleton->GetVirtualBones().Num() == 0) return;
			// Virtual bones were set as plain data; register them so they exist in the reference skeleton.
			const TArray<FVirtualBone> Wanted = Skeleton->GetVirtualBones();
			TArray<FName> Names;
			for (const FVirtualBone& V : Wanted) Names.Add(V.VirtualBoneName);
			Skeleton->RemoveVirtualBones(Names);
			for (const FVirtualBone& V : Wanted)
			{
				FName Made;
				if (Skeleton->AddNewVirtualBone(V.SourceBoneName, V.TargetBoneName, Made) && Made != V.VirtualBoneName)
				{
					Skeleton->RenameVirtualBone(Made, V.VirtualBoneName);
				}
			}
		}
	};

	// ------------------------------------------------------------------ skeletal mesh

	class FSkeletalMeshBuilder : public FRefractionBuilder
	{
	public:
		virtual const TCHAR* PayloadOp() const override { return TEXT("skeletal_mesh"); }
		virtual bool HandlesPostEdit() const override { return true; }

		/** Morph targets are regenerated by the mesh build from the description. */
		virtual bool AcceptSubobject(FBuildContext& Ctx, int32 ChildIndex) override
		{
			return Ctx.Package.Slots[ChildIndex].Type != TEXT("MorphTarget");
		}
		virtual bool SkipProperty(const FString& Name) const override
		{
			return Name == TEXT("MorphTargets") || Name == TEXT("bHasVertexColors");
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			USkeletalMesh* Mesh = Cast<USkeletalMesh>(Ctx.Object());
			if (!Mesh) return false;
			const FPrismFrame* Frame = Ctx.Payload(TEXT("skeletal_mesh"));
			if (!Frame) return false;
			const FRJ H = Frame->Head();
			const FRJ Lods = H.Get(TEXT("lods"));
			const FRefractionSettings& S = Ctx.Settings();

			FReferenceSkeleton Ref;
			if (!ReadBones(H.Get(TEXT("bones")), Ref, nullptr) || Lods.Num() == 0)
			{
				Ctx.Warn(TEXT("mesh has no skeleton or LODs"));
				return false;
			}
			Mesh->SetRefSkeleton(Ref);
			Mesh->CalculateInvRefMatrices();

			TArray<FSkeletalMaterial>& Materials = Mesh->GetMaterials();
			const FRJ PayloadMats = H.Get(TEXT("materials"));
			FillMaterialSlots<USkeletalMesh, FSkeletalMaterial>(Ctx, Mesh, Materials, PayloadMats, [](USkeletalMesh& M) -> TArray<FSkeletalMaterial>& { return M.GetMaterials(); });
			TArray<FName> Names;
			for (const FSkeletalMaterial& M : Materials) Names.Add(M.MaterialSlotName);
			Names = UniqueSlotNames(Names);
			for (int32 I = 0; I < Materials.Num(); ++I)
			{
				Materials[I].MaterialSlotName = Names[I];
				Materials[I].ImportedMaterialSlotName = Names[I];
			}

			// Recreate LOD infos (and their source models) from the cooked values.
			const int32 NumLods = Lods.Num();
			TArray<FSkeletalMeshLODInfo> Cooked = Mesh->GetLODInfoArray();
			Mesh->ResetLODInfo();
			FSkeletalMeshModel* Model = Mesh->GetImportedModel();
			Model->LODModels.Empty();
			for (int32 Lod = 0; Lod < NumLods; ++Lod)
			{
				FSkeletalMeshLODInfo Info = Cooked.IsValidIndex(Lod) ? Cooked[Lod] : FSkeletalMeshLODInfo();
				Info.BuildSettings.bRecomputeNormals = false;
				Info.BuildSettings.bRecomputeTangents = false;
				Info.BuildSettings.bUseMikkTSpace = true;
				Info.BuildSettings.bRemoveDegenerates = false;
				Info.bHasBeenSimplified = false;
				Info.ReductionSettings.NumOfTrianglesPercentage = 1.f;
				Info.ReductionSettings.BaseLOD = Lod;
				const float Screen = (float)Lods[Lod].GetDouble(TEXT("screenSize"));
				if (!Cooked.IsValidIndex(Lod) && Screen > 0.f) Info.ScreenSize.Default = Screen;
				Mesh->AddLODInfo(Info);
				Model->LODModels.Add(new FSkeletalMeshLODModel());
			}

			const bool bMorphs = S.Flag(TEXT("meshes"), TEXT("import_morph_targets"), true);
			const FRJ Morphs = H.Get(TEXT("morphs"));
			bool bAnyColors = false;
			for (int32 Lod = 0; Lod < NumLods; ++Lod)
			{
				const FRJ LJ = Lods[Lod];
				FLodView L;
				if (!L.Read(*Frame, LJ))
				{
					Ctx.Warn(FString::Printf(TEXT("LOD %d has incomplete geometry"), Lod));
					return false;
				}
				bAnyColors |= L.Colors.Num() > 0;

				FMeshDescription MD;
				FSkeletalMeshAttributes A(MD);
				A.Register();

				// One vertex per decoded vertex: skin weights live on vertices, so nothing is welded.
				TVertexAttributesRef<FVector3f> Positions = A.GetVertexPositions();
				MD.ReserveNewVertices(L.NumVertices);
				TArray<FVertexID> VertexMap;
				VertexMap.SetNumUninitialized(L.NumVertices);
				for (int32 V = 0; V < L.NumVertices; ++V)
				{
					VertexMap[V] = MD.CreateVertex();
					Positions[VertexMap[V]] = Vec3(L.Positions, V);
				}

				// Skin weights: counts (u8), then bone indices (u16) and weights (f32) in order.
				const TArrayView<const uint8> Counts = Frame->Range(LJ.Get(TEXT("influenceCounts")));
				const TArrayView<const uint16> Bones = Frame->Typed<uint16>(LJ.Get(TEXT("influenceBones")));
				const TArrayView<const float> Weights = Frame->Typed<float>(LJ.Get(TEXT("influenceWeights")));
				FSkinWeightsVertexAttributesRef Skin = A.GetVertexSkinWeights();
				TArray<UE::AnimationCore::FBoneWeight, TInlineAllocator<12>> Influences;
				int32 Cursor = 0;
				const int32 NumBones = Ref.GetRawBoneNum();
				for (int32 V = 0; V < L.NumVertices && V < Counts.Num(); ++V)
				{
					Influences.Reset();
					for (int32 K = 0; K < Counts[V] && Cursor < Bones.Num() && Cursor < Weights.Num(); ++K, ++Cursor)
					{
						if (Bones[Cursor] < NumBones) Influences.Add(UE::AnimationCore::FBoneWeight((FBoneIndexType)Bones[Cursor], Weights[Cursor]));
					}
					if (Influences.Num() == 0) Influences.Add(UE::AnimationCore::FBoneWeight((FBoneIndexType)0, 1.f));
					Skin.Set(VertexMap[V], Influences);
				}

				// Morph targets for this LOD.
				if (bMorphs)
				{
					for (int32 M = 0; M < Morphs.Num(); ++M)
					{
						const FRJ MLods = Morphs[M].Get(TEXT("lods"));
						if (Lod >= MLods.Num()) continue;
						const TArrayView<const float> Deltas = Frame->Typed<float>(MLods[Lod].Get(TEXT("data")));
						if (Deltas.Num() < 7) continue;
						const FName MorphName(*Morphs[M].GetString(TEXT("name")));
						A.RegisterMorphTargetAttribute(MorphName, false);
						TVertexAttributesRef<FVector3f> Delta = A.GetVertexMorphPositionDelta(MorphName);
						const uint32* AsIndex = reinterpret_cast<const uint32*>(Deltas.GetData());
						for (int32 D = 0; D + 6 < Deltas.Num(); D += 7)
						{
							const uint32 V = AsIndex[D];
							if ((int32)V < L.NumVertices) Delta[VertexMap[V]] = FVector3f(Deltas[D + 1], Deltas[D + 2], Deltas[D + 3]);
						}
					}
				}

				TArray<int32> SectionMaterials;
				FillDescription(MD, A, L, Names, VertexMap, SectionMaterials, true);
				Mesh->CreateMeshDescription(Lod, MoveTemp(MD));
				USkeletalMesh::FCommitMeshDescriptionParams Params;
				Params.bMarkPackageDirty = false;
				Mesh->CommitMeshDescription(Lod, Params);
			}

			Mesh->SetHasVertexColors(bAnyColors);
			Mesh->GetMorphTargets().Empty();
			if (!S.Flag(TEXT("meshes"), TEXT("import_physics_assets"), true)) Mesh->SetPhysicsAsset(nullptr);
			if (!S.Flag(TEXT("meshes"), TEXT("import_sockets"), true)) Mesh->GetMeshOnlySocketList().Empty();
			return true;
		}

		virtual void Finish(FBuildContext& Ctx) override
		{
			USkeletalMesh* Mesh = Cast<USkeletalMesh>(Ctx.Object());
			if (!Mesh || Mesh->GetImportedModel()->LODModels.Num() == 0) return;
			Mesh->InvalidateDeriveDataCacheGUID();
			Mesh->Build();

			// Bones the skeleton is missing (meshes can extend a shared skeleton).
			if (USkeleton* Skeleton = Mesh->GetSkeleton())
			{
				const FReferenceSkeleton& Ref = Mesh->GetRefSkeleton();
				for (int32 B = 0; B < Ref.GetRawBoneNum(); ++B)
				{
					if (Skeleton->GetReferenceSkeleton().FindBoneIndex(Ref.GetBoneName(B)) == INDEX_NONE)
					{
						FAssetCompilingManager::Get().FinishAllCompilation();
						Skeleton->MergeAllBonesToBoneTree(Mesh, false);
						break;
					}
				}
			}
		}
	};

	// ------------------------------------------------------------------ physics

	/** Body setups (standalone or inside a physics asset / mesh) rebuild their cooked shapes. */
	class FBodySetupBuilder : public FRefractionBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			if (UBodySetup* Body = Cast<UBodySetup>(Ctx.Object()))
			{
				for (FKConvexElem& Convex : Body->AggGeom.ConvexElems) Convex.UpdateElemBox();
				Body->InvalidatePhysicsData();
			}
		}
	};

	class FPhysicsAssetBuilder : public FRefractionBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			UPhysicsAsset* Asset = Cast<UPhysicsAsset>(Ctx.Object());
			if (!Asset) return;
			// Which body pairs do not collide is native data, written beside the properties.
			const FRJ Table = Ctx.Json().Get(TEXT("CollisionDisableTable"));
			if (Table.IsArray())
			{
				Asset->CollisionDisableTable.Reset();
				for (int32 I = 0; I < Table.Num(); ++I)
				{
					const FRJ Indices = Table[I].Get(TEXT("Key")).Get(TEXT("Indices"));
					if (Indices.Num() < 2) continue;
					Asset->CollisionDisableTable.Add(FRigidBodyIndexPair((int32)Indices[0].AsInt(), (int32)Indices[1].AsInt()), Table[I].GetBool(TEXT("Value")));
				}
			}
			Asset->UpdateBodySetupIndexMap();
			Asset->UpdateBoundsBodiesArray();
			Asset->RefreshPhysicsAssetChange();
		}
	};
}

/** Builds every static mesh of the run at once (the engine parallelizes the batch). */
void RefractionBuildPendingStaticMeshes(FImportSession& Session)
{
	TArray<UStaticMesh*> Meshes;
	for (UObject* O : Session.PendingStaticMeshes)
	{
		if (UStaticMesh* M = Cast<UStaticMesh>(O); IsValid(M)) Meshes.Add(M);
	}
	Session.PendingStaticMeshes.Reset();
	if (Meshes.Num() == 0) return;

	UStaticMesh::FBuildParameters Params;
	Params.bInSilent = true;
	Params.bInRebuildUVChannelData = true;
	Params.bInEnforceLightmapRestrictions = false;
	UStaticMesh::BatchBuild(Meshes, Params);
	for (UStaticMesh* Mesh : Meshes)
	{
		if (UBodySetup* Body = Mesh->GetBodySetup())
		{
			Body->InvalidatePhysicsData();
			Body->CreatePhysicsMeshes();
		}
		Mesh->MarkPackageDirty();
	}
}

REFRACTION_BUILDER("StaticMesh", FStaticMeshBuilder);
REFRACTION_BUILDER("Skeleton", FSkeletonBuilder);
REFRACTION_BUILDER("SkeletalMesh", FSkeletalMeshBuilder);
REFRACTION_BUILDER("BodySetup", FBodySetupBuilder);
REFRACTION_BUILDER("PhysicsAsset", FPhysicsAssetBuilder);
