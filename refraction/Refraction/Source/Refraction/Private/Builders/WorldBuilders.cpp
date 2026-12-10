// Maps: the world and its persistent level are created the editor's way, actors
// and their components come through the session and applier, and the level's
// actor list is rebuilt from the cooked one, filtered by the level settings.

#include "Builders/BuilderUtils.h"
#include "Engine/World.h"
#include "Engine/Level.h"
#include "Engine/LevelStreaming.h"
#include "GameFramework/WorldSettings.h"

namespace
{
	using namespace RefractionUtil;

	enum class EActorMode { Everything, NoBlueprints, StaticMeshesOnly, HlodsOnly, Nothing };

	EActorMode ActorMode(const FRefractionSettings& S)
	{
		const FString M = S.Section(TEXT("levels")).GetString(TEXT("actor_mode"), TEXT("Everything"));
		if (M == TEXT("NoBlueprints")) return EActorMode::NoBlueprints;
		if (M == TEXT("StaticMeshesOnly")) return EActorMode::StaticMeshesOnly;
		if (M == TEXT("HlodsOnly")) return EActorMode::HlodsOnly;
		if (M == TEXT("Nothing")) return EActorMode::Nothing;
		return EActorMode::Everything;
	}

	class FWorldBuilder : public FRefractionBuilder
	{
	public:
		virtual UObject* Create(FBuildContext& Ctx, UObject* Outer, UClass* Class, FName Name, EObjectFlags Flags) override
		{
			UWorld* World = UWorld::CreateWorld(EWorldType::Inactive, false, Name, Ctx.Package.Package, false);
			if (World) World->SetFlags(RF_Public | RF_Standalone | RF_Transactional);
			return World;
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			UWorld* World = Cast<UWorld>(Ctx.Object());
			if (!World) return false;
			const FRJ Streaming = Ctx.Json().Get(TEXT("StreamingLevels"));
			if (Streaming.Num() > 0)
			{
				TArray<ULevelStreaming*> Levels;
				for (int32 I = 0; I < Streaming.Num(); ++I)
				{
					if (ULevelStreaming* L = Cast<ULevelStreaming>(Streaming[I] ? Ctx.Session.ResolveReference(Streaming[I], &Ctx.Package) : nullptr)) Levels.Add(L);
				}
				World->SetStreamingLevels(MoveTemp(Levels));
			}
			if (Ctx.Json().Has(TEXT("WorldPartition")) || Ctx.Json().Get(TEXT("Properties")).Has(TEXT("WorldPartition")))
			{
				Ctx.Warn(TEXT("world partition actors are stored outside the map package and are not imported"));
			}
			return true;
		}
	};

	class FLevelBuilder : public FRefractionBuilder
	{
	public:
		virtual bool AcceptSubobject(FBuildContext& Ctx, int32 ChildIndex) override
		{
			const FExportSlot& Child = Ctx.Package.Slots[ChildIndex];
			const FRJ Props = Ctx.Json().Get(TEXT("Properties"));
			// The level blueprint is not rebuilt; its actor instance is dropped with it.
			if (ExportIndexOf(Props.Get(TEXT("LevelScriptActor"))) == ChildIndex) return false;
			if (ExportIndexOf(Props.Get(TEXT("WorldSettings"))) == ChildIndex) return true;
			if (!Child.Json.Has(TEXT("Properties")) && !Child.Type.EndsWith(TEXT("Actor"))) return true; // model, bounds data
			const FString Type = Child.Type;
			const bool bBlueprint = Child.Json.GetString(TEXT("Class")).StartsWith(TEXT("BlueprintGeneratedClass"));
			switch (ActorMode(Ctx.Settings()))
			{
			case EActorMode::Nothing: return Type == TEXT("Model") || Type.Contains(TEXT("LevelBounds"));
			case EActorMode::NoBlueprints: return !bBlueprint;
			case EActorMode::StaticMeshesOnly: return Type.Contains(TEXT("StaticMeshActor")) || Type == TEXT("Model");
			case EActorMode::HlodsOnly: return Type.Contains(TEXT("HLOD")) || Type.Contains(TEXT("LODActor")) || Type == TEXT("Model");
			default: return true;
			}
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			ULevel* Level = Cast<ULevel>(Ctx.Object());
			if (!Level) return false;
			TArray<AActor*> Previous = ObjectPtrDecay(Level->Actors);

			TArray<AActor*> Actors;
			const FRJ List = Ctx.Json().Get(TEXT("Actors"));
			for (int32 I = 0; I < List.Num(); ++I)
			{
				const int32 Index = ExportIndexOf(List[I]);
				if (!Ctx.Package.Slots.IsValidIndex(Index)) continue;
				if (AActor* Actor = Cast<AActor>(Ctx.Package.Slots[Index].Object)) Actors.AddUnique(Actor);
			}
			// World settings come first. The cooked ones replace the defaults the new world spawned;
			// when the cooked ones could not be created, the defaults stay so the level stays valid.
			AWorldSettings* Settings = nullptr;
			for (AActor* A : Actors) if ((Settings = Cast<AWorldSettings>(A)) != nullptr) break;
			if (!Settings)
			{
				for (AActor* Old : Previous) if ((Settings = Cast<AWorldSettings>(Old)) != nullptr) break;
			}
			if (Settings)
			{
				Actors.Remove(Settings);
				Actors.Insert(Settings, 0);
			}
			for (AActor* Old : Previous)
			{
				if (Old && !Actors.Contains(Old))
				{
					Old->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional | REN_ForceNoResetLoaders);
					Old->MarkAsGarbage();
				}
			}
			Level->Actors.Reset();
			for (AActor* A : Actors) Level->Actors.Add(A);
			if (Settings) Level->SetWorldSettings(Settings);
			return true;
		}
	};
}

REFRACTION_BUILDER("World", FWorldBuilder);
REFRACTION_BUILDER("Level", FLevelBuilder);
