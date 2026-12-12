// Camera animations. UE4's CameraAnim is a Matinee group (a camera group with
// move and property tracks); UE5 has no Matinee and plays camera animations
// from a CameraAnimationSequence (a template sequence bound to a camera). The
// builder rebuilds the group as one: a spawnable camera carrying the base FOV
// and post-process settings, a transform track from the move track (split axes
// or the combined position/rotation curves) and a property track for every
// float and color track, keys and interpolation kept.

#include "Builders/BuilderUtils.h"
#include "CameraAnimationSequence.h"
#include "MovieScene.h"
#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "Tracks/MovieSceneFloatTrack.h"
#include "Sections/MovieSceneFloatSection.h"
#include "Tracks/MovieSceneColorTrack.h"
#include "Sections/MovieSceneColorSection.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "Channels/MovieSceneFloatChannel.h"
#include "Channels/MovieSceneChannelProxy.h"

namespace
{
	using namespace RefractionUtil;

	/** Matinee interpolation as a sequencer key: mode, tangent mode and per-frame tangents. */
	template <typename ValueType>
	ValueType MakeKey(double Value, double Arrive, double Leave, const FString& Mode, FFrameRate Tick)
	{
		ValueType Key(Value);
		if (Mode == TEXT("CIM_Linear")) Key.InterpMode = RCIM_Linear;
		else if (Mode == TEXT("CIM_Constant")) Key.InterpMode = RCIM_Constant;
		else
		{
			Key.InterpMode = RCIM_Cubic;
			// Matinee tangents are per second, sequencer tangents per tick.
			const bool bUser = Mode == TEXT("CIM_CurveUser") || Mode == TEXT("CIM_CurveBreak");
			Key.TangentMode = Mode == TEXT("CIM_CurveBreak") ? RCTM_Break : bUser ? RCTM_User : RCTM_Auto;
			Key.Tangent.ArriveTangent = (float)(Arrive / Tick.AsDecimal());
			Key.Tangent.LeaveTangent = (float)(Leave / Tick.AsDecimal());
		}
		return Key;
	}

	/**
	 * Keys of an FInterpCurve (Points of InVal/OutVal/tangents/InterpMode) into a channel; for a
	 * vector or color curve, `Component` picks the field of OutVal and the tangents.
	 */
	template <typename ChannelType, typename ValueType>
	int32 AddCurve(ChannelType& Channel, FRJ Curve, FFrameRate Tick, const TCHAR* Component = nullptr)
	{
		const FRJ Points = Curve.Get(TEXT("Points"));
		auto Read = [Component](FRJ V) { return Component ? (V.IsObject() ? V.GetDouble(Component) : 0.0) : V.AsDouble(); };
		for (int32 I = 0; I < Points.Num(); ++I)
		{
			const FRJ P = Points[I];
			const FFrameNumber Frame = Tick.AsFrameNumber(P.GetDouble(TEXT("InVal")));
			Channel.GetData().AddKey(Frame, MakeKey<ValueType>(Read(P.Get(TEXT("OutVal"))), Read(P.Get(TEXT("ArriveTangent"))),
				Read(P.Get(TEXT("LeaveTangent"))), P.GetString(TEXT("InterpMode"), TEXT("CIM_Linear")), Tick));
		}
		Channel.AutoSetTangents();
		return Points.Num();
	}

	/** Where a Matinee camera property lives on a UE5 camera actor. */
	FString CameraPropertyPath(const FString& Name)
	{
		if (Name == TEXT("FOVAngle")) return TEXT("CameraComponent.FieldOfView");
		if (Name == TEXT("AspectRatio")) return TEXT("CameraComponent.AspectRatio");
		if (Name.StartsWith(TEXT("CameraComponent."))) return Name;
		if (ACameraActor::StaticClass()->FindPropertyByName(*Name.Left(Name.Find(TEXT(".")) < 0 ? Name.Len() : Name.Find(TEXT("."))))) return Name;
		return TEXT("CameraComponent.") + Name;
	}

	/** A post-process field a track animates only takes effect with its override flag set. */
	void EnableOverride(UCameraComponent* Camera, const FString& Path)
	{
		const FString Prefix = TEXT("CameraComponent.PostProcessSettings.");
		if (!Camera || !Path.StartsWith(Prefix)) return;
		const FString Field = Path.Mid(Prefix.Len());
		if (FBoolProperty* Flag = CastField<FBoolProperty>(FPostProcessSettings::StaticStruct()->FindPropertyByName(*(TEXT("bOverride_") + Field))))
			Flag->SetPropertyValue_InContainer(&Camera->PostProcessSettings, true);
	}

	class FCameraAnimBuilder : public FRefractionBuilder
	{
	public:
		/** Every cooked field is Matinee data the builder reads itself. */
		virtual bool SkipProperty(const FString& Name) const override { return true; }

		/** The Matinee group and tracks become sequence tracks, not objects. */
		virtual bool AcceptSubobject(FBuildContext& Ctx, int32 ChildIndex) override
		{
			return !Ctx.Package.Slots[ChildIndex].Type.StartsWith(TEXT("Interp"));
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			UCameraAnimationSequence* Sequence = Cast<UCameraAnimationSequence>(Ctx.Object());
			if (!Sequence) return false;
			const FRJ Props = Ctx.Json().Get(TEXT("Properties"));

			if (!Sequence->GetMovieScene()) Sequence->Initialize();
			UMovieScene* Scene = Sequence->GetMovieScene();
			if (!Scene) return false;
			const FFrameRate Tick = Scene->GetTickResolution();
			const double Length = Props.GetDouble(TEXT("AnimLength"), 3.0);
			Scene->SetDisplayRate(FFrameRate(30, 1));
			Scene->SetPlaybackRange(0, FMath::Max(1, Tick.AsFrameTime(Length).CeilToFrame().Value));
			Sequence->BoundActorClass = ACameraActor::StaticClass();

			// The camera the sequence plays on, with the animation's base settings.
			ACameraActor* Camera = NewObject<ACameraActor>(Scene, ACameraActor::StaticClass(), TEXT("CameraActor"), RF_Transactional);
			UCameraComponent* CameraComponent = Camera->GetCameraComponent();
			if (CameraComponent)
			{
				if (Props.Has(TEXT("BaseFOV"))) CameraComponent->FieldOfView = (float)Props.GetDouble(TEXT("BaseFOV"), 90.0);
				if (const FRJ PP = Props.Get(TEXT("BasePostProcessSettings")))
					RefractionApplyStruct(Ctx.Session, &Ctx.Package, FPostProcessSettings::StaticStruct(), &CameraComponent->PostProcessSettings, PP, Sequence, nullptr, false);
				CameraComponent->PostProcessBlendWeight = (float)Props.GetDouble(TEXT("BasePostProcessBlendWeight"), 1.0);
			}
			const FGuid Binding = Scene->AddSpawnable(TEXT("Camera"), *Camera);

			int32 Tracks = 0, Keys = 0;
			TArray<FString> Dropped;
			const FRJ Group = Deref(Ctx, Props.Get(TEXT("CameraInterpGroup")));
			const FRJ TrackRefs = Group.Get(TEXT("Properties")).Get(TEXT("InterpTracks"));
			for (int32 T = 0; T < TrackRefs.Num(); ++T)
			{
				const FRJ Track = Deref(Ctx, TrackRefs[T]);
				const FString Type = Track.GetString(TEXT("Type"));
				const FRJ TP = Track.Get(TEXT("Properties"));
				if (Type == TEXT("InterpTrackMove"))
				{
					UMovieScene3DTransformTrack* Transform = Scene->AddTrack<UMovieScene3DTransformTrack>(Binding);
					UMovieScene3DTransformSection* Section = Cast<UMovieScene3DTransformSection>(Transform->CreateNewSection());
					Transform->AddSection(*Section);
					Section->SetRange(TRange<FFrameNumber>::All());
					TArrayView<FMovieSceneDoubleChannel*> Channels = Section->GetChannelProxy().GetChannels<FMovieSceneDoubleChannel>();
					if (Channels.Num() < 6) continue;
					// Split tracks: one curve per axis (location X/Y/Z, then roll/pitch/yaw in degrees).
					const FRJ Sub = TP.Get(TEXT("SubTracks"));
					for (int32 S = 0; S < Sub.Num(); ++S)
					{
						const FRJ Axis = Deref(Ctx, Sub[S]).Get(TEXT("Properties"));
						static const TCHAR* AxisNames[] = { TEXT("AXIS_TranslationX"), TEXT("AXIS_TranslationY"), TEXT("AXIS_TranslationZ"),
							TEXT("AXIS_RotationX"), TEXT("AXIS_RotationY"), TEXT("AXIS_RotationZ") };
						const FString Name = Axis.GetString(TEXT("MoveAxis"), AxisNames[0]);
						int32 Channel = 0;
						for (int32 A = 0; A < 6; ++A) if (Name == AxisNames[A]) Channel = A;
						Keys += AddCurve<FMovieSceneDoubleChannel, FMovieSceneDoubleValue>(*Channels[Channel], Axis.Get(TEXT("FloatTrack")), Tick);
					}
					// Combined tracks: a position curve and an euler curve.
					if (const FRJ Pos = TP.Get(TEXT("PosTrack")))
						for (int32 A = 0; A < 3; ++A)
							Keys += AddCurve<FMovieSceneDoubleChannel, FMovieSceneDoubleValue>(*Channels[A], Pos, Tick, A == 0 ? TEXT("X") : A == 1 ? TEXT("Y") : TEXT("Z"));
					if (const FRJ Euler = TP.Get(TEXT("EulerTrack")))
						for (int32 A = 0; A < 3; ++A)
							Keys += AddCurve<FMovieSceneDoubleChannel, FMovieSceneDoubleValue>(*Channels[3 + A], Euler, Tick, A == 0 ? TEXT("X") : A == 1 ? TEXT("Y") : TEXT("Z"));
					++Tracks;
				}
				else if (Type == TEXT("InterpTrackFloatProp") || Type == TEXT("InterpTrackLinearColorProp") || Type == TEXT("InterpTrackColorProp"))
				{
					const FString Path = CameraPropertyPath(TP.GetString(TEXT("PropertyName")));
					FString Leaf = Path;
					int32 Dot;
					if (Path.FindLastChar('.', Dot)) Leaf = Path.Mid(Dot + 1);
					EnableOverride(CameraComponent, Path);
					if (Type == TEXT("InterpTrackFloatProp"))
					{
						UMovieSceneFloatTrack* Float = Scene->AddTrack<UMovieSceneFloatTrack>(Binding);
						Float->SetPropertyNameAndPath(FName(*Leaf), Path);
						UMovieSceneFloatSection* Section = Cast<UMovieSceneFloatSection>(Float->CreateNewSection());
						Float->AddSection(*Section);
						Section->SetRange(TRange<FFrameNumber>::All());
						Keys += AddCurve<FMovieSceneFloatChannel, FMovieSceneFloatValue>(Section->GetChannel(), TP.Get(TEXT("FloatTrack")), Tick);
					}
					else
					{
						UMovieSceneColorTrack* Color = Scene->AddTrack<UMovieSceneColorTrack>(Binding);
						Color->SetPropertyNameAndPath(FName(*Leaf), Path);
						UMovieSceneColorSection* Section = Cast<UMovieSceneColorSection>(Color->CreateNewSection());
						Color->AddSection(*Section);
						Section->SetRange(TRange<FFrameNumber>::All());
						TArrayView<FMovieSceneFloatChannel*> Channels = Section->GetChannelProxy().GetChannels<FMovieSceneFloatChannel>();
						const FRJ Curve = TP.Get(Type == TEXT("InterpTrackLinearColorProp") ? TEXT("LinearColorTrack") : TEXT("ColorTrack"));
						static const TCHAR* Fields[] = { TEXT("R"), TEXT("G"), TEXT("B"), TEXT("A") };
						for (int32 C = 0; C < Channels.Num() && C < 4; ++C)
							Keys += AddCurve<FMovieSceneFloatChannel, FMovieSceneFloatValue>(*Channels[C], Curve, Tick, Fields[C]);
					}
					++Tracks;
				}
				else if (!Type.IsEmpty())
				{
					Dropped.AddUnique(Type);
				}
			}
			Ctx.Warn(FString::Printf(TEXT("Matinee camera animation rebuilt as a camera animation sequence: %d track(s), %d key(s)%s"),
				Tracks, Keys, Dropped.IsEmpty() ? TEXT("") : *(TEXT("; no sequencer counterpart for ") + FString::Join(Dropped, TEXT(", ")))));
			return true;
		}
	};
}

REFRACTION_BUILDER("CameraAnimationSequence", FCameraAnimBuilder);
