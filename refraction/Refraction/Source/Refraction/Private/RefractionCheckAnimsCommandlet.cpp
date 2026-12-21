#include "RefractionCheckAnimsCommandlet.h"
#include "Animation/AnimMontage.h"
#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "Animation/DebugSkelMeshComponent.h"
#include "AnimPreviewInstance.h"
#include "AnimPose.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Engine/SkeletalMesh.h"
#include "PreviewScene.h"
#include "Misc/FileHelper.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonSerializer.h"
#include "Policies/CondensedJsonPrintPolicy.h"

DEFINE_LOG_CATEGORY_STATIC(LogRefractionCheckAnims, Log, All);

URefractionCheckAnimsCommandlet::URefractionCheckAnimsCommandlet()
{
	IsClient = false;
	IsEditor = true;
	IsServer = false;
	LogToConsole = true;
}

namespace
{
	double MaxMove(const TArray<FTransform>& A, const TArray<FTransform>& B)
	{
		double M = 0.0;
		for (int32 I = 0; I < FMath::Min(A.Num(), B.Num()); ++I) M = FMath::Max(M, FVector::Dist(A[I].GetTranslation(), B[I].GetTranslation()));
		return M;
	}

	/** Largest world-space bone movement in the source data over the sequence. */
	double DataMove(const UAnimSequenceBase* Anim)
	{
		const UAnimSequenceBase* Seq = Anim;
		if (const UAnimMontage* M = Cast<UAnimMontage>(Anim))
		{
			Seq = nullptr;
			for (const FSlotAnimationTrack& T : M->SlotAnimTracks)
				for (const FAnimSegment& S : T.AnimTrack.AnimSegments)
					if (!Seq) Seq = Cast<UAnimSequence>(S.GetAnimReference());
		}
		if (!Seq || Seq->GetPlayLength() <= 0.f) return -1.0;
		FAnimPoseEvaluationOptions O;
		TArray<TArray<FTransform>> Poses;
		for (double F : {0.0, 0.3, 0.6, 0.9})
		{
			FAnimPose Pose;
			UAnimPoseExtensions::GetAnimPoseAtTime(Seq, Seq->GetPlayLength() * F, O, Pose);
			TArray<FName> Names;
			UAnimPoseExtensions::GetBoneNames(Pose, Names);
			TArray<FTransform>& Out = Poses.AddDefaulted_GetRef();
			for (const FName& N : Names) Out.Add(UAnimPoseExtensions::GetBonePose(Pose, N, EAnimPoseSpaces::World));
		}
		double M = 0.0;
		for (int32 I = 1; I < Poses.Num(); ++I) M = FMath::Max(M, MaxMove(Poses[0], Poses[I]));
		return M;
	}

	TSharedRef<FJsonObject> MontageInfo(const UAnimMontage* M)
	{
		TSharedRef<FJsonObject> J = MakeShared<FJsonObject>();
		J->SetNumberField(TEXT("blendIn"), M->BlendIn.GetBlendTime());
		J->SetNumberField(TEXT("blendOut"), M->BlendOut.GetBlendTime());
		J->SetNumberField(TEXT("blendOutTrigger"), M->BlendOutTriggerTime);
		const USkeleton* Sk = M->GetSkeleton();
		TArray<TSharedPtr<FJsonValue>> Slots;
		for (const FSlotAnimationTrack& T : M->SlotAnimTracks)
		{
			TSharedRef<FJsonObject> S = MakeShared<FJsonObject>();
			S->SetStringField(TEXT("slot"), T.SlotName.ToString());
			if (Sk)
			{
				S->SetStringField(TEXT("group"), Sk->GetSlotGroupName(T.SlotName).ToString());
				int32 Groups = 0;
				for (const FAnimSlotGroup& G : Sk->GetSlotGroups()) Groups += G.SlotNames.Contains(T.SlotName) ? 1 : 0;
				S->SetNumberField(TEXT("groupsContaining"), Groups);
			}
			TArray<TSharedPtr<FJsonValue>> Segs;
			for (const FAnimSegment& G : T.AnimTrack.AnimSegments)
			{
				TSharedRef<FJsonObject> E = MakeShared<FJsonObject>();
				E->SetStringField(TEXT("anim"), GetPathNameSafe(G.GetAnimReference()));
				E->SetBoolField(TEXT("valid"), G.IsValid());
				E->SetNumberField(TEXT("startPos"), G.StartPos);
				E->SetNumberField(TEXT("animStart"), G.AnimStartTime);
				E->SetNumberField(TEXT("animEnd"), G.AnimEndTime);
				E->SetNumberField(TEXT("rate"), G.AnimPlayRate);
				E->SetNumberField(TEXT("loops"), G.LoopingCount);
				Segs.Add(MakeShared<FJsonValueObject>(E));
			}
			S->SetArrayField(TEXT("segments"), Segs);
			Slots.Add(MakeShared<FJsonValueObject>(S));
		}
		J->SetArrayField(TEXT("slots"), Slots);
		TArray<TSharedPtr<FJsonValue>> Sections;
		for (const FCompositeSection& C : M->CompositeSections)
		{
			TSharedRef<FJsonObject> E = MakeShared<FJsonObject>();
			E->SetStringField(TEXT("name"), C.SectionName.ToString());
			E->SetNumberField(TEXT("time"), C.GetTime());
			E->SetStringField(TEXT("next"), C.NextSectionName.ToString());
			Sections.Add(MakeShared<FJsonValueObject>(E));
		}
		J->SetArrayField(TEXT("sections"), Sections);
		return J;
	}

	TSharedRef<FJsonObject> Check(UAnimSequenceBase* Anim)
	{
		TSharedRef<FJsonObject> J = MakeShared<FJsonObject>();
		J->SetStringField(TEXT("asset"), Anim->GetPathName());
		J->SetStringField(TEXT("class"), Anim->GetClass()->GetName());
		J->SetNumberField(TEXT("length"), Anim->GetPlayLength());
		J->SetNumberField(TEXT("rateScale"), Anim->RateScale);
		USkeleton* Sk = Anim->GetSkeleton();
		USkeletalMesh* Mesh = Anim->GetPreviewMesh();
		if (!Mesh && Sk) Mesh = Sk->GetPreviewMesh(true);
		J->SetStringField(TEXT("skeleton"), GetPathNameSafe(Sk));
		J->SetStringField(TEXT("previewMesh"), GetPathNameSafe(Mesh));
		J->SetNumberField(TEXT("dataMove"), DataMove(Anim));
		if (UAnimMontage* M = Cast<UAnimMontage>(Anim)) J->SetObjectField(TEXT("montage"), MontageInfo(M));
		if (!Mesh) return J;

		// What the animation editor does: a preview scene, a debug mesh component and its preview instance.
		FPreviewScene Scene(FPreviewScene::ConstructionValues().SetEditor(true));
		UDebugSkelMeshComponent* C = NewObject<UDebugSkelMeshComponent>(GetTransientPackage());
		C->SetSkeletalMesh(Mesh);
		Scene.AddComponent(C, FTransform::Identity);
		C->EnablePreview(true, Anim);
		if (!C->PreviewInstance) { J->SetStringField(TEXT("error"), TEXT("no preview instance")); return J; }
		C->PreviewInstance->SetLooping(true);
		C->PreviewInstance->SetPlaying(true);
		const TArray<FTransform> First = C->GetComponentSpaceTransforms();
		double Move = 0.0;
		TArray<TSharedPtr<FJsonValue>> Times;
		for (int32 Step = 0; Step < 60; ++Step)
		{
			C->TickAnimation(1.f / 30.f, false);
			C->RefreshBoneTransforms();
			Move = FMath::Max(Move, MaxMove(First, C->GetComponentSpaceTransforms()));
			if (Step % 10 == 9) Times.Add(MakeShared<FJsonValueNumber>(C->PreviewInstance->GetCurrentTime()));
		}
		J->SetNumberField(TEXT("previewMove"), Move);
		J->SetArrayField(TEXT("previewTimes"), Times);
		J->SetBoolField(TEXT("playing"), C->PreviewInstance->IsPlaying());
		J->SetStringField(TEXT("previewAsset"), GetPathNameSafe(C->PreviewInstance->GetCurrentAsset()));
		Scene.RemoveComponent(C);
		return J;
	}
}

int32 URefractionCheckAnimsCommandlet::Main(const FString& Params)
{
	FString Report;
	if (!FParse::Value(*Params, TEXT("report="), Report, false))
	{
		UE_LOG(LogRefractionCheckAnims, Error, TEXT("pass -report=<file>"));
		return 1;
	}
	TArray<FString> Paths;
	FString ListFile, Root;
	if (FParse::Value(*Params, TEXT("list="), ListFile, false)) FFileHelper::LoadFileToStringArray(Paths, *ListFile.TrimQuotes());
	else if (FParse::Value(*Params, TEXT("root="), Root, false))
	{
		IAssetRegistry& AR = IAssetRegistry::GetChecked();
		AR.SearchAllAssets(true);
		TArray<FAssetData> Found;
		FARFilter F;
		F.PackagePaths.Add(FName(*Root));
		F.bRecursivePaths = true;
		F.ClassPaths = {UAnimSequence::StaticClass()->GetClassPathName(), UAnimMontage::StaticClass()->GetClassPathName()};
		AR.GetAssets(F, Found);
		for (const FAssetData& A : Found) Paths.Add(A.GetObjectPathString());
	}
	int32 Max = MAX_int32;
	FParse::Value(*Params, TEXT("max="), Max);
	FString Out;
	int32 Done = 0;
	for (FString P : Paths)
	{
		P.TrimStartAndEndInline();
		if (P.IsEmpty() || Done++ >= Max) continue;
		UAnimSequenceBase* Anim = LoadObject<UAnimSequenceBase>(nullptr, *P);
		TSharedRef<FJsonObject> J = MakeShared<FJsonObject>();
		if (Anim) J = Check(Anim);
		else J->SetStringField(TEXT("asset"), P), J->SetStringField(TEXT("error"), TEXT("does not load"));
		FString Line;
		TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> W = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Line);
		FJsonSerializer::Serialize(J, W);
		Out += Line + TEXT("\n");
		FFileHelper::SaveStringToFile(Out, *Report);
		if (Done % 200 == 0) CollectGarbage(RF_NoFlags);
	}
	return 0;
}
