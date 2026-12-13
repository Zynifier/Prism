// Smaller asset families that need a step after their properties are applied.

#include "Builders/BuilderUtils.h"
#include "Engine/FontFace.h"
#include "Engine/Font.h"
#include "Particles/ParticleSystem.h"
#include "Particles/ParticleEmitter.h"
#include "Particles/ParticleLODLevel.h"
#include "Particles/ParticleModule.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "VectorField/VectorFieldStatic.h"
#include "Framework/Application/SlateApplication.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

int32 RefractionRestoreDistributions(UObject* Object, FRJ Properties);

namespace
{
	using namespace RefractionUtil;

	/** The engine font a cooked face was made from ("<anything>/Engine/Content/<rest>"), read from this engine's content. */
	bool LoadEngineFont(const FString& SourceFilename, TArray<uint8>& Out)
	{
		FString Path = SourceFilename.Replace(TEXT("\\"), TEXT("/"));
		int32 At = Path.Find(TEXT("/Engine/Content/"), ESearchCase::IgnoreCase);
		if (At == INDEX_NONE) return false;
		const FString Local = FPaths::Combine(FPaths::EngineContentDir(), Path.Mid(At + 16));
		return FPaths::FileExists(Local) && FFileHelper::LoadFileToArray(Out, *Local);
	}

	/** The engine asserts on empty data, and on a face that has its data already (a reimport keeps it). */
	bool InitFace(FBuildContext& Ctx, UFontFace* Face, const FString& Source, const uint8* Data, int32 Size)
	{
		if (Face->GetFontFaceData()->HasData()) return true;
		if (!Data || Size <= 0)
		{
			Ctx.Warn(TEXT("font data is empty"));
			return false;
		}
		Face->InitializeFromBulkData(Source, Face->Hinting, Data, Size);
		Face->CacheSubFaces();
		return true;
	}

	/** Font faces: the font file is stored next to the package (.ufont) or inline. */
	class FFontFaceBuilder : public FRefractionBuilder
	{
	public:
		/** Font edits flush Slate's font cache, which only exists with a UI (not in commandlets). */
		virtual bool HandlesPostEdit() const override { return true; }
		virtual void Finish(FBuildContext& Ctx) override
		{
			if (FSlateApplication::IsInitialized() && Ctx.Object()) Ctx.Object()->PostEditChange();
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			UFontFace* Face = Cast<UFontFace>(Ctx.Object());
			if (!Face) return false;
			const FString Request = FString::Printf(TEXT("{\"op\":\"file\",\"path\":\"%s.ufont\"}"), *RJEscape(Ctx.Package.SourcePath));
			FPrismFrame Frame;
			FString Error;
			if (!FPrismClient::Get().Call(Request, Frame, Error))
			{
				// No .ufont beside the package: the face keeps its font inline (UE4 fonts).
				const FString Inline = FString::Printf(TEXT("{\"op\":\"font_face\",\"path\":\"%s\",\"export\":\"%s\"}"),
					*RJEscape(Ctx.Package.SourcePath), *RJEscape(Ctx.Slot().SourceName));
				FString InlineError;
				if (!FPrismClient::Get().Call(Inline, Frame, InlineError))
				{
					// Cooked without its data: an engine font this engine still ships can be read from disk.
					TArray<uint8> EngineFont;
					if (LoadEngineFont(Face->SourceFilename, EngineFont))
					{
						if (InitFace(Ctx, Face, FPaths::GetCleanFilename(Face->SourceFilename), EngineFont.GetData(), EngineFont.Num())) Ctx.Warn(FString::Printf(TEXT("font cooked without its data; this engine's %s was used"), *FPaths::GetCleanFilename(Face->SourceFilename)));
						return true;
					}
					Ctx.Warn(FString::Printf(TEXT("font data not found: %s; %s"), *Error, *InlineError));
					return true;
				}
			}
			const TArrayView<const uint8> Data = Frame.Range(Frame.Head().Get(TEXT("data")));
			const FString Source = Face->SourceFilename.IsEmpty() ? Face->GetName() + TEXT(".ttf") : FPaths::GetCleanFilename(Face->SourceFilename);
			InitFace(Ctx, Face, Source, Data.GetData(), Data.Num());
			return true;
		}
	};

	class FFontBuilder : public FRefractionBuilder
	{
	public:
		virtual bool HandlesPostEdit() const override { return true; }
		virtual void Finish(FBuildContext& Ctx) override
		{
			if (FSlateApplication::IsInitialized() && Ctx.Object()) Ctx.Object()->PostEditChange();
		}
	};

	/** Cascade: module lists and emitter instances are derived data. */
	class FParticleSystemBuilder : public FRefractionBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			UParticleSystem* System = Cast<UParticleSystem>(Ctx.Object());
			if (!System) return;

			// Distribution objects are stripped on cook; rebuild them from the baked tables.
			for (FExportSlot& Slot : Ctx.Package.Slots)
			{
				if (Slot.Object) RefractionRestoreDistributions(Slot.Object, Slot.Json.Get(TEXT("Properties")));
			}

			// References that could not be rebuilt leave holes; the engine assumes none.
			bool bComplete = true;
			System->Emitters.RemoveAll([](const TObjectPtr<UParticleEmitter>& E) { return E == nullptr; });
			for (UParticleEmitter* Emitter : System->Emitters)
			{
				Emitter->LODLevels.RemoveAll([](const TObjectPtr<UParticleLODLevel>& L) { return L == nullptr; });
				for (UParticleLODLevel* LOD : Emitter->LODLevels)
				{
					LOD->Modules.RemoveAll([](const TObjectPtr<UParticleModule>& M) { return M == nullptr; });
					if (!LOD->RequiredModule || !LOD->SpawnModule) bComplete = false;
				}
				if (Emitter->LODLevels.Num() == 0) bComplete = false;
			}
			if (!bComplete)
			{
				Ctx.Warn(TEXT("particle system has emitters without required or spawn modules; emitter instances not rebuilt"));
				return;
			}
			System->UpdateAllModuleLists();
			System->BuildEmitters();
		}
	};

	/** Static vector fields: the voxel grid is bulk data, not a property. */
	class FVectorFieldBuilder : public FRefractionBuilder
	{
	public:
		virtual const TCHAR* PayloadOp() const override { return TEXT("vector_field"); }

		virtual bool Build(FBuildContext& Ctx) override
		{
			UVectorFieldStatic* Field = Cast<UVectorFieldStatic>(Ctx.Object());
			if (!Field) return false;
			const FPrismFrame* Frame = Ctx.Payload(TEXT("vector_field"));
			if (!Frame) return false;
			const FRJ H = Frame->Head();
			const TArrayView<const uint8> Data = Frame->Range(H.Get(TEXT("data")));
			Field->SizeX = (int32)H.GetInt(TEXT("sizeX"), Field->SizeX);
			Field->SizeY = (int32)H.GetInt(TEXT("sizeY"), Field->SizeY);
			Field->SizeZ = (int32)H.GetInt(TEXT("sizeZ"), Field->SizeZ);
			Field->SourceData.Lock(LOCK_READ_WRITE);
			FMemory::Memcpy(Field->SourceData.Realloc(Data.Num()), Data.GetData(), Data.Num());
			Field->SourceData.Unlock();
			return true;
		}

		virtual void Finish(FBuildContext& Ctx) override
		{
			// Loaded fields create their render resource in PostLoad; edits expect it to exist.
			if (UVectorFieldStatic* Field = Cast<UVectorFieldStatic>(Ctx.Object()))
			{
				Field->UpdateCPUData(false);
				// A field imported over one that was already loaded has its resource from PostLoad.
				if (Field->Resource) Field->PostEditChange(); // its edit path refreshes the resource
				else Field->InitResource();
			}
		}
	};

	class FCurveAtlasBuilder : public FRefractionBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			if (UCurveLinearColorAtlas* Atlas = Cast<UCurveLinearColorAtlas>(Ctx.Object()))
			{
				// The atlas texture is generated from its curves.
				Atlas->Source.Init(Atlas->TextureSize, Atlas->bSquareResolution ? Atlas->TextureSize : Atlas->TextureHeight, 1, 1, TSF_RGBA16F);
				Atlas->UpdateTextures();
			}
		}
	};
}

REFRACTION_BUILDER("FontFace", FFontFaceBuilder);
REFRACTION_BUILDER("Font", FFontBuilder);
REFRACTION_BUILDER("ParticleSystem", FParticleSystemBuilder);
REFRACTION_BUILDER("CurveLinearColorAtlas", FCurveAtlasBuilder);
REFRACTION_BUILDER("VectorFieldStatic", FVectorFieldBuilder);
