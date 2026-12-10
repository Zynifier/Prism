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

	class FTextureBuilder : public FRefractionBuilder
	{
	public:
		virtual const TCHAR* PayloadOp() const override { return TEXT("texture"); }

		virtual bool Build(FBuildContext& Ctx) override
		{
			UTexture* Texture = Cast<UTexture>(Ctx.Object());
			if (!Texture) return false;
			// Render targets and media textures have no cooked pixels; their properties are enough.
			const bool bHasSource = Texture->IsA<UTexture2D>() || Texture->IsA<UTextureCube>() || Texture->IsA<UTexture2DArray>() || Texture->IsA<UVolumeTexture>();
			if (!bHasSource) return true;

			if (Ctx.Settings().Flag(TEXT("textures"), TEXT("skip_existing"), false) && Texture->Source.IsValid())
			{
				return true;
			}

			const FPrismFrame* Frame = Ctx.Payload(TEXT("texture"));
			if (!Frame) return false;
			const FRJ H = Frame->Head();
			const int32 Width = (int32)H.GetInt(TEXT("width"));
			const int32 Height = (int32)H.GetInt(TEXT("height"));
			const int32 Slices = FMath::Max<int32>(1, (int32)H.GetInt(TEXT("slices"), 1));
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
			Texture->Source.Init(Width, Height, NumSlices, 1, Format, Pixels.GetData());

			// Cooked mips were generated from this source; let the editor generate them again.
			if (Texture->MipGenSettings == TMGS_LeaveExistingMips) Texture->MipGenSettings = TMGS_FromTextureGroup;
			if (!Ctx.Settings().Flag(TEXT("textures"), TEXT("keep_virtual_texturing"), true)) Texture->VirtualTextureStreaming = false;
			Texture->DeferCompression = Ctx.Settings().Flag(TEXT("textures"), TEXT("defer_compression"), true);
			Texture->UpdateResource();
			return true;
		}
	};
}

REFRACTION_BUILDER("Texture", FTextureBuilder);
