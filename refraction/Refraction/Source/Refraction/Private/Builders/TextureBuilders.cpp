// Textures: source pixels from the decoded cooked mips. Every texture setting
// (compression, sRGB, LOD group, addressing, virtual texturing, ...) comes from
// the cooked properties through the applier; the engine then rebuilds mips.

#include "Builders/BuilderUtils.h"
#include "Engine/Texture2D.h"
#include "Engine/Texture2DArray.h"
#include "Engine/TextureCube.h"
#include "Engine/VolumeTexture.h"
#include "Engine/TextureLightProfile.h"

namespace
{
	ETextureSourceFormat SourceFormat(const FString& F, int32& OutBpp)
	{
		if (F == TEXT("G8")) { OutBpp = 1; return TSF_G8; }
		if (F == TEXT("G16")) { OutBpp = 2; return TSF_G16; }
		if (F == TEXT("RGBA16F")) { OutBpp = 8; return TSF_RGBA16F; }
		if (F == TEXT("RGBA32F")) { OutBpp = 16; return TSF_RGBA32F; }
		OutBpp = 4;
		return TSF_BGRA8;
	}

	/** Waits for any derived-data build still reading the old source, so it is never replaced under it. */
	void QuiesceTexture(UTexture* Texture)
	{
		Texture->PreEditChange(nullptr);
		Texture->BlockOnAnyAsyncBuild();
		Texture->ReleaseResource();
	}

	/**
	 * A texture whose source could not be rebuilt still has to hold pixels: the editor's
	 * background texture build asserts on a source with no slices. It gets a small grey
	 * placeholder and a warning instead.
	 */
	void EnsurePlaceholder(FBuildContext& Ctx, UTexture* Texture)
	{
		if (Texture->Source.IsValid()) return;
		int32 Slices = 1;
		if (Texture->IsA<UTextureCube>()) Slices = 6;
		TArray<uint8> Grey;
		Grey.Init(128, 4 * 4 * 4 * Slices);
		QuiesceTexture(Texture);
		Texture->Source.Init(4, 4, Slices, 1, TSF_BGRA8, Grey.GetData());
		Ctx.Warn(TEXT("texture pixels could not be imported; a grey placeholder was used"));
	}

	class FTextureBuilder : public FRefractionBuilder
	{
	public:
		virtual bool ApplyPropertiesFirst() const override { return false; }

		virtual const TCHAR* PayloadOp() const override { return TEXT("texture"); }
		virtual const TCHAR* PayloadOpForClass(const UClass* Class) const override
		{
			// Render targets and media textures have no cooked pixels to fetch.
			const bool bSource = Class->IsChildOf<UTexture2D>() || Class->IsChildOf<UTextureCube>() || Class->IsChildOf<UTexture2DArray>() || Class->IsChildOf<UVolumeTexture>();
			return bSource ? PayloadOp() : nullptr;
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			UTexture* Texture = Cast<UTexture>(Ctx.Object());
			if (!Texture)
			{
				Ctx.Warn(TEXT("not a texture in this engine"));
				return false;
			}
			// Render targets and media textures have no cooked pixels; their properties are enough.
			if (!HasSource(Texture)) return true;

			if (Ctx.Settings().Flag(TEXT("textures"), TEXT("skip_existing"), false) && Texture->Source.IsValid())
			{
				return true;
			}

			const FPrismFrame* Frame = Ctx.Payload(TEXT("texture"));
			if (!Frame)
			{
				Ctx.Warn(TEXT("Prism sent no pixels for this texture"));
				return false;
			}
			const FRJ H = Frame->Head();
			const int32 Width = (int32)H.GetInt(TEXT("width"));
			int32 Height = (int32)H.GetInt(TEXT("height"));
			int32 Slices = FMath::Max<int32>(1, (int32)H.GetInt(TEXT("slices"), 1));
			// A cube sent as one vertical strip of six faces: the same bytes as six square slices.
			// Cube faces must be square; anything else overflows the GPU upload.
			if (Texture->IsA<UTextureCube>() && Height == Width * 6)
			{
				Height = Width;
				Slices = 6;
			}
			int32 Bpp = 4;
			const ETextureSourceFormat Format = SourceFormat(H.GetString(TEXT("format")), Bpp);
			const TArrayView<const uint8> Pixels = Frame->Range(H.Get(TEXT("data")));
			const int64 Expected = (int64)Width * Height * Slices * Bpp;
			if (Width <= 0 || Height <= 0 || Pixels.Num() < Expected)
			{
				Ctx.Warn(FString::Printf(TEXT("decoded texture is %d bytes, expected %lld"), Pixels.Num(), Expected));
				return false;
			}

			int32 NumSlices = Slices;
			if (Texture->IsA<UTexture2D>()) NumSlices = 1;
			if (Texture->IsA<UTextureCube>()) NumSlices = 6;
			if (NumSlices > Slices)
			{
				Ctx.Warn(TEXT("cube map has fewer than six faces"));
				return false;
			}
			if (Texture->IsA<UTextureCube>() && Width != Height)
			{
				Ctx.Warn(FString::Printf(TEXT("cube map faces are %dx%d; they must be square"), Width, Height));
				return false;
			}
			QuiesceTexture(Texture);
			Texture->Source.Init(Width, Height, NumSlices, 1, Format, Pixels.GetData());

			// Cooked mips were generated from this source; let the editor generate them again.
			if (Texture->MipGenSettings == TMGS_LeaveExistingMips) Texture->MipGenSettings = TMGS_FromTextureGroup;
			if (!Ctx.Settings().Flag(TEXT("textures"), TEXT("keep_virtual_texturing"), true)) Texture->VirtualTextureStreaming = false;
			Texture->DeferCompression = Ctx.Settings().Flag(TEXT("textures"), TEXT("defer_compression"), true);
			return true;
		}

		/** Rebuilds the texture only once it is known to have a source. */
		virtual void Finish(FBuildContext& Ctx) override
		{
			UTexture* Texture = Cast<UTexture>(Ctx.Object());
			if (!Texture || Ctx.Slot().OuterIndex != INDEX_NONE) return;
			if (HasSource(Texture)) EnsurePlaceholder(Ctx, Texture);
			Texture->PostEditChange();
		}

		virtual bool HandlesPostEdit() const override { return true; }

	private:
		static bool HasSource(const UTexture* Texture)
		{
			return Texture->IsA<UTexture2D>() || Texture->IsA<UTextureCube>() || Texture->IsA<UTexture2DArray>() || Texture->IsA<UVolumeTexture>();
		}
	};
}

REFRACTION_BUILDER("Texture", FTextureBuilder);
