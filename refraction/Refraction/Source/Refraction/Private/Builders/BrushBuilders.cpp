// Brushes and volumes.
//
// Cooking strips a brush's polygons; what is left of its shape is the collision
// its component keeps (convex hulls and boxes on the brush body setup). The
// faces of that collision become the brush's polygons again, so a volume has
// its shape in the editor and can be edited like one placed by hand.

#include "Builders/BuilderUtils.h"
#include "Engine/Brush.h"
#include "Components/BrushComponent.h"
#include "Engine/Polys.h"
#include "Model.h"
#include "PhysicsEngine/BodySetup.h"
#include "BSPOps.h"
#include "Algo/Reverse.h"

namespace
{
	using namespace RefractionUtil;

	struct FFace
	{
		FVector Normal;
		double Offset = 0.0;
		TArray<FVector> Corners;
	};

	void AddCorner(TArray<FVector>& Corners, const FVector& P)
	{
		for (const FVector& C : Corners) if (FVector::DistSquared(C, P) < 0.01) return;
		Corners.Add(P);
	}

	/** The flat faces of one convex piece, each with its corners, normals pointing out. */
	void HullFaces(const TArray<FVector>& Vertices, const TArray<int32>& Indices, TArray<FFace>& Faces)
	{
		FVector Centroid = FVector::ZeroVector;
		for (const FVector& V : Vertices) Centroid += V;
		Centroid /= FMath::Max(1, Vertices.Num());

		for (int32 T = 0; T + 2 < Indices.Num(); T += 3)
		{
			if (!Vertices.IsValidIndex(Indices[T]) || !Vertices.IsValidIndex(Indices[T + 1]) || !Vertices.IsValidIndex(Indices[T + 2])) continue;
			const FVector A = Vertices[Indices[T]], B = Vertices[Indices[T + 1]], C = Vertices[Indices[T + 2]];
			FVector N = FVector::CrossProduct(B - A, C - A);
			if (!N.Normalize()) continue;
			if (FVector::DotProduct(N, (A + B + C) / 3.0 - Centroid) < 0.0) N = -N;
			const double D = FVector::DotProduct(N, A);

			FFace* Face = Faces.FindByPredicate([&](const FFace& F) { return FVector::DotProduct(F.Normal, N) > 0.9999 && FMath::Abs(F.Offset - D) < 0.1; });
			if (!Face)
			{
				Face = &Faces.AddDefaulted_GetRef();
				Face->Normal = N;
				Face->Offset = D;
			}
			AddCorner(Face->Corners, A);
			AddCorner(Face->Corners, B);
			AddCorner(Face->Corners, C);
		}
	}

	void BoxFaces(const FKBoxElem& Box, TArray<FFace>& Faces)
	{
		const FTransform T = Box.GetTransform();
		const FVector H(Box.X * 0.5, Box.Y * 0.5, Box.Z * 0.5);
		TArray<FVector> Vertices;
		for (int32 I = 0; I < 8; ++I) Vertices.Add(T.TransformPosition(FVector(I & 1 ? H.X : -H.X, I & 2 ? H.Y : -H.Y, I & 4 ? H.Z : -H.Z)));
		static const int32 Quads[6][4] = { {0, 2, 6, 4}, {1, 5, 7, 3}, {0, 4, 5, 1}, {2, 3, 7, 6}, {0, 1, 3, 2}, {4, 6, 7, 5} };
		TArray<int32> Indices;
		for (const auto& Q : Quads) Indices.Append({ Q[0], Q[1], Q[2], Q[0], Q[2], Q[3] });
		HullFaces(Vertices, Indices, Faces);
	}

	/** A brush polygon for one face, wound so the brush knows its inside from its outside. */
	bool MakePoly(FFace& Face, FPoly& Out)
	{
		if (Face.Corners.Num() < 3) return false;
		FVector Centre = FVector::ZeroVector;
		for (const FVector& C : Face.Corners) Centre += C;
		Centre /= Face.Corners.Num();
		FVector Right = (Face.Corners[0] - Centre).GetSafeNormal();
		const FVector Up = FVector::CrossProduct(Face.Normal, Right);
		Face.Corners.Sort([&](const FVector& A, const FVector& B)
		{
			return FMath::Atan2(FVector::DotProduct(A - Centre, Up), FVector::DotProduct(A - Centre, Right))
				 < FMath::Atan2(FVector::DotProduct(B - Centre, Up), FVector::DotProduct(B - Centre, Right));
		});
		const FVector Wound = FVector::CrossProduct(Face.Corners[1] - Face.Corners[0], Face.Corners[2] - Face.Corners[0]);
		if (FVector::DotProduct(Wound, Face.Normal) < 0.0) Algo::Reverse(Face.Corners);

		Out.Init();
		Out.Base = FVector3f(Face.Corners[0]);
		Out.PolyFlags = 0;
		Out.Material = nullptr;
		for (const FVector& C : Face.Corners) Out.Vertices.Add(FVector3f(C));
		return Out.Finalize(nullptr, 1) == 0;
	}

	class FBrushBuilder : public FRefractionBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			ABrush* Brush = Cast<ABrush>(Ctx.Object());
			UBrushComponent* Component = Brush ? Brush->GetBrushComponent() : nullptr;
			if (!Component) return;
			// Cooked models never carry their editor polygons, and the editor's brush proxy reads
			// them unconditionally: a model left without a UPolys crashes the map when it is opened.
			for (UModel* Model : { Brush->Brush.Get(), Component->Brush.Get() })
			{
				if (Model && !Model->Polys) Model->Polys = NewObject<UPolys>(Model, NAME_None, Model->GetFlags() & (RF_Transient | RF_Transactional));
			}
			// A brush that came through with its polygons (editor data) keeps them.
			if (Brush->Brush && Brush->Brush->Polys && Brush->Brush->Polys->Element.Num() > 0) return;
			UBodySetup* Body = Component->BrushBodySetup;
			if (!Body) return;

			TArray<FFace> Faces;
			for (const FKBoxElem& Box : Body->AggGeom.BoxElems) BoxFaces(Box, Faces);
			for (const FKConvexElem& Convex : Body->AggGeom.ConvexElems)
			{
				TArray<FFace> Piece;
				HullFaces(Convex.VertexData, Convex.IndexData, Piece);
				Faces.Append(Piece);
			}
			TArray<FPoly> Polys;
			for (FFace& Face : Faces)
			{
				FPoly Poly;
				if (MakePoly(Face, Poly)) Polys.Add(MoveTemp(Poly));
			}
			if (Polys.Num() == 0)
			{
				if (Body->AggGeom.GetElementCount() > 0) Ctx.Warn(FString::Printf(TEXT("%s: its collision has no faces a brush can be cut from"), *Brush->GetName()));
				return;
			}

			Brush->PreEditChange(nullptr);
			const EObjectFlags Flags = Brush->GetFlags() & (RF_Transient | RF_Transactional);
			Brush->PolyFlags = 0;
			if (!Brush->Brush) Brush->Brush = NewObject<UModel>(Brush, NAME_None, Flags);
			Brush->Brush->Initialize(nullptr, true);
			Brush->Brush->Polys = NewObject<UPolys>(Brush->Brush, NAME_None, Flags);
			Brush->Brush->Polys->Element = MoveTemp(Polys);
			Component->Brush = Brush->Brush;
			FBSPOps::csgPrepMovingBrush(Brush);
			Brush->PostEditChange();
			Component->MarkRenderStateDirty();
		}
	};
}

REFRACTION_BUILDER("Brush", FBrushBuilder);
