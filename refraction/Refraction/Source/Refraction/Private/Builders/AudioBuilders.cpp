// Audio: sound waves get their PCM source from Prism's decoder; sound cues get
// their editor graph rebuilt from the cooked node tree. Sound classes, mixes,
// attenuation, concurrency, submixes and MetaSound documents are plain
// properties and come through the applier.

#include "Builders/BuilderUtils.h"
#include "Sound/SoundWave.h"
#include "Sound/SoundWaveProcedural.h"
#include "Sound/SoundCue.h"
#include "Sound/SoundNode.h"
#include "Audio.h"
#include "AudioDecompress.h"
#include "Interfaces/IAudioFormat.h"
#include "Modules/ModuleManager.h"
#include "EdGraph/EdGraphNode.h"

namespace
{
	using namespace RefractionUtil;

	/**
	 * Cooked codec streams (Bink, Opus, Vorbis, ADPCM, RAD) decoded with the engine's own
	 * decoders, so the editor gets PCM source data no matter what the game shipped.
	 */
	bool DecodeWithEngine(const FString& Format, TArrayView<const uint8> Data, TArray<uint8>& OutWav, FString& OutError)
	{
		static const TCHAR* DecoderModules[] = { TEXT("BinkAudioDecoder"), TEXT("OpusAudioDecoder"), TEXT("VorbisAudioDecoder"), TEXT("AdpcmAudioDecoder"), TEXT("RadAudioDecoder") };
		static bool bLoaded = false;
		if (!bLoaded)
		{
			bLoaded = true;
			for (const TCHAR* Module : DecoderModules)
			{
				if (FModuleManager::Get().ModuleExists(Module)) FModuleManager::Get().LoadModule(Module);
			}
		}
		const FName Codec(*Format.ToUpper());
		TUniquePtr<ICompressedAudioInfo> Info(IAudioInfoFactoryRegistry::Get().Create(Codec));
		if (!Info)
		{
			OutError = FString::Printf(TEXT("this editor has no %s decoder"), *Codec.ToString());
			return false;
		}
		FSoundQualityInfo Quality{};
		if (!Info->ReadCompressedInfo(Data.GetData(), Data.Num(), &Quality) || Quality.SampleDataSize == 0 || Quality.NumChannels == 0)
		{
			OutError = FString::Printf(TEXT("%s stream could not be read"), *Codec.ToString());
			return false;
		}
		TArray<uint8> Pcm;
		Pcm.SetNumZeroed(Quality.SampleDataSize);
		// Decode in blocks: ExpandFile needs a streaming wave proxy for chunked codecs such as Bink.
		const uint32 Block = FMath::Max<uint32>(Quality.NumChannels * 2, (64 * 1024 / (Quality.NumChannels * 2)) * Quality.NumChannels * 2);
		for (uint32 Offset = 0; Offset < Quality.SampleDataSize;)
		{
			const uint32 Size = FMath::Min(Block, Quality.SampleDataSize - Offset);
			const bool bEnd = Info->ReadCompressedData(Pcm.GetData() + Offset, false, Size);
			Offset += Size;
			if (bEnd) break;
		}
		SerializeWaveFile(OutWav, Pcm.GetData(), Pcm.Num(), Quality.NumChannels, Quality.SampleRate);
		return true;
	}

	class FSoundWaveBuilder : public FRefractionBuilder
	{
	public:
		virtual const TCHAR* PayloadOp() const override { return TEXT("audio"); }

		virtual bool Build(FBuildContext& Ctx) override
		{
			USoundWave* Wave = Cast<USoundWave>(Ctx.Object());
			if (!Wave) return false;
			if (!Ctx.Settings().Flag(TEXT("audio"), TEXT("import_audio_data"), true)) return true;
			// Procedural and imported-at-runtime waves have no stored source.
			if (Wave->IsA<USoundWaveProcedural>()) return true;

			const FPrismFrame* Frame = Ctx.Payload(TEXT("audio"));
			if (!Frame) return false;
			const FRJ H = Frame->Head();
			TArrayView<const uint8> Data = Frame->Range(H.Get(TEXT("data")));
			const FString Format = H.GetString(TEXT("format"));
			TArray<uint8> Decoded;
			if (Format != TEXT("wav"))
			{
				FString Error;
				if (!DecodeWithEngine(Format, Data, Decoded, Error))
				{
					Ctx.Warn(FString::Printf(TEXT("audio could not be decoded to PCM (%s); settings only"), *Error));
					return true;
				}
				Data = Decoded;
			}

			FWaveModInfo Info;
			FString Error;
			if (!Info.ReadWaveInfo(Data.GetData(), Data.Num(), &Error) || *Info.pBitsPerSample != 16)
			{
				Ctx.Warn(FString::Printf(TEXT("unsupported wave data: %s"), Error.IsEmpty() ? TEXT("not 16-bit PCM") : *Error));
				return true;
			}
			const int32 Channels = *Info.pChannels;
			const int32 Rate = (int32)*Info.pSamplesPerSec;
			const int32 Frames = (int32)(Info.SampleDataSize / (2 * FMath::Max(1, Channels)));

			Wave->ChannelOffsets.Reset();
			Wave->ChannelSizes.Reset();
			if (Channels <= 2)
			{
				Wave->RawData.UpdatePayload(FSharedBuffer::Clone(Data.GetData(), Data.Num()), Wave);
			}
			else
			{
				// The editor stores multichannel sound as one mono RIFF file per channel.
				TArray<uint8> All;
				TArray<int16> Mono;
				Mono.SetNumUninitialized(Frames);
				const int16* Samples = reinterpret_cast<const int16*>(Info.SampleDataStart);
				for (int32 C = 0; C < Channels; ++C)
				{
					for (int32 F = 0; F < Frames; ++F) Mono[F] = Samples[F * Channels + C];
					TArray<uint8> File;
					SerializeWaveFile(File, reinterpret_cast<const uint8*>(Mono.GetData()), Frames * 2, 1, Rate);
					Wave->ChannelOffsets.Add(All.Num());
					Wave->ChannelSizes.Add(File.Num());
					All.Append(File);
				}
				Wave->RawData.UpdatePayload(FSharedBuffer::Clone(All.GetData(), All.Num()), Wave);
			}

			Wave->NumChannels = Channels;
			Wave->SetSampleRate(Rate);
			Wave->SetImportedSampleRate(Rate);
			Wave->Duration = Rate > 0 ? (float)Frames / Rate : 0.f;
			Wave->TotalSamples = (float)Frames * Channels;
			Wave->InvalidateCompressedData(true, false);
			return true;
		}
	};

	class FSoundCueBuilder : public FRefractionBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			USoundCue* Cue = Cast<USoundCue>(Ctx.Object());
			if (!Cue) return;

			// Nodes are the cue's subobjects; AllNodes is editor-only and stripped on cook.
			Cue->AllNodes.Reset();
			for (int32 Child : ChildrenOf(Ctx.Package, Ctx.Index))
			{
				if (USoundNode* Node = Cast<USoundNode>(Ctx.Package.Slots[Child].Object)) Cue->AllNodes.AddUnique(Node);
			}
			if (Cue->FirstNode) Cue->AllNodes.AddUnique(Cue->FirstNode);

			if (Ctx.Settings().Flag(TEXT("audio"), TEXT("rebuild_cue_graphs"), true))
			{
				Cue->CreateGraph();
				for (USoundNode* Node : Cue->AllNodes)
				{
					if (Node && !Node->GetGraphNode()) Cue->SetupSoundNode(Node, false);
				}
				Cue->LinkGraphNodesFromSoundNodes();

				// Lay out right to left by depth from the output.
				TMap<USoundNode*, int32> Depth;
				TArray<USoundNode*> Queue;
				if (Cue->FirstNode) { Depth.Add(Cue->FirstNode, 1); Queue.Add(Cue->FirstNode); }
				for (int32 Q = 0; Q < Queue.Num(); ++Q)
				{
					for (USoundNode* Child : Queue[Q]->ChildNodes)
					{
						if (Child && !Depth.Contains(Child)) { Depth.Add(Child, Depth[Queue[Q]] + 1); Queue.Add(Child); }
					}
				}
				TMap<int32, int32> RowsAtDepth;
				for (USoundNode* Node : Cue->AllNodes)
				{
					UEdGraphNode* GraphNode = Node ? Node->GetGraphNode() : nullptr;
					if (!GraphNode) continue;
					const int32 D = Depth.Contains(Node) ? Depth[Node] : 0;
					int32& Row = RowsAtDepth.FindOrAdd(D);
					GraphNode->NodePosX = -320 * D;
					GraphNode->NodePosY = 140 * Row++;
				}
			}
			Cue->CacheAggregateValues();
		}
	};
}

REFRACTION_BUILDER("SoundWave", FSoundWaveBuilder);
REFRACTION_BUILDER("SoundCue", FSoundCueBuilder);
