// Animation assets.
//
// Sequences get their bone tracks and curves from Prism's decoder (dense keys,
// additive sequences already rebuilt on their base pose) and are written
// through the animation data controller, so the editor compresses them itself.
// Notifies, sync markers, sections, slots, blend samples and every other
// setting come through the property applier; builders only re-link them.

#include "Builders/BuilderUtils.h"
#include "Animation/AnimationSettings.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimMontage.h"
#include "Animation/AnimComposite.h"
#include "Animation/BlendSpace.h"
#include "Animation/PoseAsset.h"
#include "Animation/Skeleton.h"
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/CurveIdentifier.h"
#include "Curves/RichCurve.h"

namespace
{
	using namespace RefractionUtil;

	FFrameRate RateFor(double Fps)
	{
		if (Fps <= 0.0) return FFrameRate(30, 1);
		const double Rounded = FMath::RoundToDouble(Fps);
		if (FMath::IsNearlyEqual(Fps, Rounded, 1e-3)) return FFrameRate((int32)Rounded, 1);
		if (FMath::IsNearlyEqual(Fps * 1001.0 / 1000.0, Rounded, 1e-3)) return FFrameRate((int32)Rounded * 1000, 1001);
		return FFrameRate(FMath::RoundToInt(Fps * 1000.0), 1000);
	}

	ERichCurveInterpMode InterpFrom(const FString& S)
	{
		if (S.EndsWith(TEXT("Linear"))) return RCIM_Linear;
		if (S.EndsWith(TEXT("Constant"))) return RCIM_Constant;
		if (S.EndsWith(TEXT("None"))) return RCIM_None;
		return RCIM_Cubic;
	}

	/** Notify tracks are editor-only; rebuild them from each notify's track index. */
	void RebuildNotifyTracks(UAnimSequenceBase* Anim, const FRefractionSettings& Settings)
	{
		if (!Settings.Flag(TEXT("animation"), TEXT("import_notifies"), true))
		{
			Anim->Notifies.Empty();
		}
		int32 MaxTrack = 0;
		for (FAnimNotifyEvent& N : Anim->Notifies)
		{
			N.TrackIndex = FMath::Max(0, N.TrackIndex);
			MaxTrack = FMath::Max(MaxTrack, N.TrackIndex);
		}
		while (Anim->AnimNotifyTracks.Num() <= MaxTrack)
		{
			Anim->AnimNotifyTracks.Add(FAnimNotifyTrack(*FString::FromInt(Anim->AnimNotifyTracks.Num() + 1), FLinearColor::White));
		}
		for (FAnimNotifyEvent& N : Anim->Notifies)
		{
			const float Time = N.GetTime();
			const float End = N.GetTime() + N.GetDuration();
			// Montage notifies keep their slot; sequences have only slot 0.
			const int32 Slot = Cast<UAnimMontage>(Anim) ? N.GetSlotIndex() : 0;
			N.Link(Anim, Time, Slot);
			if (N.NotifyStateClass) N.EndLink.Link(Anim, End, Slot);
		}
		Anim->RefreshCacheData();
	}

	class FAnimBaseBuilder : public FRefractionBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			if (UAnimSequenceBase* Anim = Cast<UAnimSequenceBase>(Ctx.Object())) RebuildNotifyTracks(Anim, Ctx.Settings());
		}
	};

	// ------------------------------------------------------------------ sequence

	class FAnimSequenceBuilder : public FAnimBaseBuilder
	{
	public:
		virtual const TCHAR* PayloadOp() const override { return TEXT("anim"); }
		/** Cooked track layout; the keys come from the decoded payload instead. */
		virtual bool SkipProperty(const FString& Name) const override
		{
			return Name == TEXT("TrackToSkeletonMapTable") || Name == TEXT("CompressedTrackOffsets") || Name == TEXT("CompressedScaleOffsets")
				|| Name == TEXT("CompressedByteStream") || Name == TEXT("CompressedSegments") || Name == TEXT("CompressedCurveByteStream");
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			UAnimSequence* Seq = Cast<UAnimSequence>(Ctx.Object());
			if (!Seq) return false;
			// The data model must exist even when the keys cannot be built; notifies and saving read it.
			Seq->GetController().InitializeModel();
			USkeleton* Skeleton = Seq->GetSkeleton();
			if (!Skeleton)
			{
				Ctx.Warn(TEXT("sequence has no skeleton; import its skeleton first"));
				return false;
			}
			const FPrismFrame* Frame = Ctx.Payload(TEXT("anim"));
			if (!Frame) return false;
			const FRJ H = Frame->Head();
			const int32 Keys = FMath::Max<int32>(1, (int32)H.GetInt(TEXT("frames"), 1));
			// N keys span N - 1 frames; older Prism builds reported N / length.
			const double HeadLength = H.GetDouble(TEXT("length"), 0.0);
			const double SourceFps = Keys > 1 && HeadLength > 0.0 ? (Keys - 1) / HeadLength : H.GetDouble(TEXT("fps"), 30.0);
			FFrameRate Rate = RateFor(SourceFps);
			// Compression samples at the project rate and asserts on keys between its frames, so
			// rates that are not a multiple of it (30.667 or 15 fps cooked sequences) are resampled to it.
			const FFrameRate ProjectRate = UAnimationSettings::Get()->GetDefaultFrameRate();
			const bool bResample = Keys > 1 && SourceFps > 0.0 && !Rate.IsMultipleOf(ProjectRate);
			const double Length = Keys > 1 && SourceFps > 0.0 ? (Keys - 1) / SourceFps : 0.0;
			if (bResample) Rate = ProjectRate;
			const bool bAdditiveApplied = H.GetBool(TEXT("additiveApplied"));

			// Additive data Prism could not rebuild on a base sequence: rebuild it on the reference pose.
			const bool bAdditive = Seq->AdditiveAnimType != AAT_None;
			// Cooking drops the base sequence; without it the deltas are kept against the reference pose.
			// A sequence that is additive against one of its own frames has lost that frame too: its
			// cooked keys are already the deltas. On the reference pose they give the same additive.
			const bool bLostBase = (Seq->RefPoseType == ABPT_AnimFrame || Seq->RefPoseType == ABPT_AnimScaled)
				&& (!Seq->RefPoseSeq || Seq->RefPoseSeq == Seq);
			const bool bRebuildOnRefPose = bAdditive && !bAdditiveApplied
				&& Ctx.Settings().Flag(TEXT("animation"), TEXT("rebuild_additive"), true)
				&& (Seq->RefPoseType == ABPT_RefPose || bLostBase);
			if (bRebuildOnRefPose && bLostBase)
			{
				Seq->RefPoseType = ABPT_RefPose;
				Seq->RefPoseSeq = nullptr;
			}
			if (bAdditive && !bAdditiveApplied && !bRebuildOnRefPose)
			{
				Ctx.Warn(TEXT("additive keys could not be rebuilt on their base pose; imported as stored"));
			}
			const FReferenceSkeleton& Ref = Skeleton->GetReferenceSkeleton();

			IAnimationDataController& Controller = Seq->GetController();
			Controller.OpenBracket(NSLOCTEXT("Refraction", "ImportAnim", "Refraction import"), false);
			Controller.InitializeModel();
			Controller.ResetModel(false);
			// The model builds its FK rig once, from the skeleton the sequence had then. A sequence
			// created before its skeleton was assigned (skeleton imported in the same session) has a
			// rig without bones, and every bone track added to it is dropped: rebuild it on the skeleton.
			Controller.NotifyPopulated();
			Controller.UpdateWithSkeleton(Skeleton, false);
			Controller.SetFrameRate(Rate, false);
			// Frames are intervals between keys; a single pose becomes a one-frame hold.
			const int32 OutKeys = bResample ? FMath::Max(2, FMath::RoundToInt(Length * Rate.AsDecimal()) + 1) : FMath::Max(2, Keys);
			Controller.SetNumberOfFrames(FFrameNumber(OutKeys - 1), false);

			const FRJ Tracks = H.Get(TEXT("tracks"));
			TArray<FVector3f> Pos, Scale;
			TArray<FQuat4f> Rot;
			for (int32 T = 0; T < Tracks.Num(); ++T)
			{
				const FName Bone(*Tracks[T].GetString(TEXT("bone")));
				const int32 BoneIndex = Ref.FindBoneIndex(Bone);
				if (BoneIndex == INDEX_NONE) continue;
				const TArrayView<const float> D = Frame->Typed<float>(Tracks[T].Get(TEXT("data")));
				if (D.Num() < Keys * 10) continue;

				FTransform Base = FTransform::Identity;
				if (bRebuildOnRefPose) Base = Ref.GetRefBonePose()[BoneIndex];

				Pos.SetNumUninitialized(OutKeys);
				Rot.SetNumUninitialized(OutKeys);
				Scale.SetNumUninitialized(OutKeys);
				for (int32 K = 0; K < OutKeys; ++K)
				{
					// Source key (and blend to the next one) for this output key.
					double Source = FMath::Min(K, Keys - 1);
					if (bResample) Source = FMath::Clamp(FMath::Min(K / Rate.AsDecimal(), Length) * SourceFps, 0.0, double(Keys - 1));
					const int32 K0 = FMath::FloorToInt32(Source);
					const int32 K1 = FMath::Min(K0 + 1, Keys - 1);
					const float Alpha = float(Source - K0);
					const int32 O = K0 * 10, O1 = K1 * 10;
					FVector3f P = FMath::Lerp(FVector3f(D[O], D[O + 1], D[O + 2]), FVector3f(D[O1], D[O1 + 1], D[O1 + 2]), Alpha);
					FQuat4f Q = FQuat4f::Slerp(FQuat4f(D[O + 3], D[O + 4], D[O + 5], D[O + 6]).GetNormalized(), FQuat4f(D[O1 + 3], D[O1 + 4], D[O1 + 5], D[O1 + 6]).GetNormalized(), Alpha);
					FVector3f S = FMath::Lerp(FVector3f(D[O + 7], D[O + 8], D[O + 9]), FVector3f(D[O1 + 7], D[O1 + 8], D[O1 + 9]), Alpha);
					if (bRebuildOnRefPose)
					{
						// Local-space additive: rotation pre-multiplied, translation added, scale stored as (ratio - 1).
						Q = Q * FQuat4f(Base.GetRotation());
						P += FVector3f(Base.GetTranslation());
						S = FVector3f(Base.GetScale3D()) * (FVector3f::OneVector + S);
					}
					Pos[K] = P;
					Rot[K] = Q.GetNormalized();
					Scale[K] = S;
				}
				Controller.AddBoneCurve(Bone, false);
				Controller.SetBoneTrackKeys(Bone, Pos, Rot, Scale, false);
			}

			if (Ctx.Settings().Flag(TEXT("animation"), TEXT("import_curves"), true))
			{
				const FRJ Curves = H.Get(TEXT("curves"));
				TArray<FRichCurveKey> CurveKeys;
				for (int32 C = 0; C < Curves.Num(); ++C)
				{
					const FString CurveName = Curves[C].GetString(TEXT("name"));
					if (CurveName.IsEmpty() || CurveName == TEXT("None")) continue;
					const FAnimationCurveIdentifier Id(FName(*CurveName), ERawCurveTrackTypes::RCT_Float);
					const FRJ K = Curves[C].Get(TEXT("keys"));
					CurveKeys.Reset();
					for (int32 I = 0; I < K.Num(); ++I)
					{
						FRichCurveKey Key((float)K[I][0].AsDouble(), (float)K[I][1].AsDouble());
						Key.InterpMode = InterpFrom(K[I][2].AsString());
						CurveKeys.Add(Key);
					}
					Controller.AddCurve(Id, AACF_Editable, false);
					Controller.SetCurveKeys(Id, CurveKeys, false);
				}
			}

			Controller.NotifyPopulated();
			Controller.CloseBracket(false);
			return true;
		}
	};

	// ------------------------------------------------------------------ montage / composite

	class FAnimMontageBuilder : public FAnimBaseBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			UAnimMontage* Montage = Cast<UAnimMontage>(Ctx.Object());
			if (!Montage) return;
			for (FCompositeSection& Section : Montage->CompositeSections)
			{
				Section.Link(Montage, Section.GetTime(), Section.GetSlotIndex());
			}
			// Slot groups the skeleton does not know yet.
			if (USkeleton* Skeleton = Montage->GetSkeleton())
			{
				for (const FSlotAnimationTrack& Slot : Montage->SlotAnimTracks)
				{
					// The group list itself: a skeleton imported in this run has no name lookup built yet,
					// and registering a slot again would move it to the default group.
					const bool bKnown = Skeleton->GetSlotGroups().ContainsByPredicate([&](const FAnimSlotGroup& G) { return G.SlotNames.Contains(Slot.SlotName); });
					if (!bKnown) Skeleton->RegisterSlotNode(Slot.SlotName);
				}
			}
			FAnimBaseBuilder::Finish(Ctx);
		}
	};

	// ------------------------------------------------------------------ blend spaces

	class FBlendSpaceBuilder : public FRefractionBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			if (UBlendSpace* Blend = Cast<UBlendSpace>(Ctx.Object()))
			{
				Blend->ValidateSampleData();
				Blend->ResampleData();
			}
		}
	};
}

REFRACTION_BUILDER("AnimSequenceBase", FAnimBaseBuilder);
REFRACTION_BUILDER("AnimSequence", FAnimSequenceBuilder);
REFRACTION_BUILDER("AnimMontage", FAnimMontageBuilder);
REFRACTION_BUILDER("BlendSpace", FBlendSpaceBuilder);
