// Audio: sound waves get their PCM source from Prism's decoder; sound cues get
// their editor graph rebuilt from the cooked node tree. Sound classes, mixes,
// attenuation, concurrency, submixes and MetaSound documents are plain
// properties and come through the applier.

#include "Builders/BuilderUtils.h"
#include "Sound/SoundWave.h"
#include "Sound/SoundWaveProcedural.h"
#include "Sound/SoundCue.h"
#include "Sound/SoundNode.h"
#include "Sound/SoundNodeAssetReferencer.h"
#include "Audio.h"
#include "AudioDecompress.h"
#include "Interfaces/IAudioFormat.h"
#include "Modules/ModuleManager.h"
#include "Misc/ScopeExit.h"
#include "EdGraph/EdGraphNode.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#endif

THIRD_PARTY_INCLUDES_START
#include "opus.h"
THIRD_PARTY_INCLUDES_END

namespace
{
	using namespace RefractionUtil;

	constexpr uint8 UE4OpusId[] = { 'U', 'E', '4', 'O', 'P', 'U', 'S', 0 };

	/**
	 * UE4's Opus container ("UE4OPUS": sample rate, sample count, channels, frame count, then
	 * size-prefixed Opus packets). UE5's decoder only reads its newer container, so these streams
	 * are decoded here with libopus.
	 */
	bool DecodeUE4Opus(TArrayView<const uint8> Data, TArray<uint8>& OutWav, FString& OutError)
	{
		constexpr int32 HeaderSize = sizeof(UE4OpusId) + 2 + 4 + 1 + 2;
		OutWav.Reset();
		if (Data.Num() < HeaderSize)
		{
			OutError = TEXT("truncated UE4 Opus header");
			return false;
		}
		const uint8* P = Data.GetData() + sizeof(UE4OpusId);
		const int32 SampleRate = P[0] | (P[1] << 8);
		const uint32 SampleCount = uint32(P[2]) | (uint32(P[3]) << 8) | (uint32(P[4]) << 16) | (uint32(P[5]) << 24);
		const int32 Channels = P[6];
		const int32 Frames = P[7] | (P[8] << 8);
		// Opus supports at most 120 ms of samples per packet. Each packet needs a size and payload.
		const int32 MaxFrameSamples = SampleRate * 120 / 1000;
		const int64 PcmBytes = int64(SampleCount) * Channels * sizeof(int16);
		if ((Channels != 1 && Channels != 2) || SampleCount == 0 ||
			Frames > (Data.Num() - HeaderSize) / 3 || SampleCount > int64(Frames) * MaxFrameSamples ||
			PcmBytes > MAX_int32 - 44)
		{
			OutError = TEXT("invalid UE4 Opus header");
			return false;
		}
		int Err = OPUS_OK;
		OpusDecoder* Decoder = opus_decoder_create(SampleRate, Channels, &Err);
		if (!Decoder)
		{
			OutError = FString::Printf(TEXT("libopus refused %d Hz, %d channel(s): %d"), SampleRate, Channels, Err);
			return false;
		}
		ON_SCOPE_EXIT { opus_decoder_destroy(Decoder); };

		const int32 TotalSamples = int32(SampleCount) * Channels;
		TArray<int16> Pcm;
		TArray<int16> Block;
		Block.SetNumUninitialized(MaxFrameSamples * Channels);
		int32 Offset = HeaderSize;
		for (int32 F = 0; F < Frames; ++F)
		{
			if (Data.Num() - Offset < 2)
			{
				OutError = FString::Printf(TEXT("missing UE4 Opus packet %d"), F);
				return false;
			}
			const int32 Size = Data[Offset] | (Data[Offset + 1] << 8);
			Offset += 2;
			if (Size == 0 || Size > Data.Num() - Offset)
			{
				OutError = FString::Printf(TEXT("invalid UE4 Opus packet %d size: %d"), F, Size);
				return false;
			}
			const int Decoded = opus_decode(Decoder, Data.GetData() + Offset, Size, Block.GetData(), MaxFrameSamples, 0);
			if (Decoded <= 0)
			{
				OutError = FString::Printf(TEXT("libopus rejected UE4 Opus packet %d: %d"), F, Decoded);
				return false;
			}
			Offset += Size;
			// The encoder may pad the last frame; keep only the declared samples.
			Pcm.Append(Block.GetData(), FMath::Min(Decoded * Channels, TotalSamples - Pcm.Num()));
		}
		if (Pcm.Num() != TotalSamples)
		{
			OutError = TEXT("UE4 Opus stream decoded fewer samples than declared");
			return false;
		}
		SerializeWaveFile(OutWav, reinterpret_cast<const uint8*>(Pcm.GetData()), int32(PcmBytes), Channels, SampleRate);
		return true;
	}

	bool DecodeWithEngine(const FString& Format, TArrayView<const uint8> Data, TArray<uint8>& OutWav, FString& OutError)
	{
		if (Format.Equals(TEXT("opus"), ESearchCase::IgnoreCase) && Data.Num() >= sizeof(UE4OpusId) &&
			FMemory::Memcmp(Data.GetData(), UE4OpusId, sizeof(UE4OpusId)) == 0)
		{
			OutError.Reset();
			return DecodeUE4Opus(Data, OutWav, OutError);
		}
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

#if WITH_DEV_AUTOMATION_TESTS
	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRefractionLegacyOpusTest, "Refraction.Audio.LegacyOpus",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

	bool FRefractionLegacyOpusTest::RunTest(const FString& Parameters)
	{
		constexpr int32 Rate = 24000;
		constexpr int32 Channels = 2;
		constexpr int32 FrameSamples = Rate / 50;
		constexpr int32 OutputSamples = 2 * FrameSamples - 1;
		int Err = OPUS_OK;
		OpusEncoder* Encoder = opus_encoder_create(Rate, Channels, OPUS_APPLICATION_AUDIO, &Err);
		if (!TestNotNull(TEXT("Opus encoder"), Encoder)) return false;
		ON_SCOPE_EXIT { opus_encoder_destroy(Encoder); };

		TArray<uint8> Stream;
		Stream.Append(UE4OpusId, UE_ARRAY_COUNT(UE4OpusId));
		auto AppendLE = [&Stream](uint32 Value, int32 Bytes)
		{
			for (int32 I = 0; I < Bytes; ++I) Stream.Add(uint8(Value >> (8 * I)));
		};
		AppendLE(Rate, 2);
		AppendLE(OutputSamples, 4);
		AppendLE(Channels, 1);
		AppendLE(2, 2);
		int16 Input[FrameSamples * Channels]{};
		for (int32 I = 0; I < FrameSamples; ++I)
		{
			Input[I * Channels] = I % 60 < 30 ? 2000 : -2000;
			Input[I * Channels + 1] = -Input[I * Channels];
		}
		for (int32 Frame = 0; Frame < 2; ++Frame)
		{
			uint8 Packet[1275];
			const int32 Bytes = opus_encode(Encoder, Input, FrameSamples, Packet, sizeof(Packet));
			if (!TestTrue(TEXT("Generated Opus packet"), Bytes > 0)) return false;
			AppendLE(Bytes, 2);
			Stream.Append(Packet, Bytes);
		}

		TArray<uint8> Wave;
		FString Error;
		if (!TestTrue(TEXT("Decode generated stereo stream"), DecodeWithEngine(TEXT("OPUS"), Stream, Wave, Error)))
		{
			AddError(Error);
			return false;
		}
		FWaveModInfo Info;
		if (!TestTrue(TEXT("Read PCM WAV header"), Info.ReadWaveInfo(Wave.GetData(), Wave.Num()))) return false;
		TestEqual(TEXT("Sample rate"), *Info.pSamplesPerSec, uint32(Rate));
		TestEqual(TEXT("Channels"), *Info.pChannels, uint16(Channels));
		TestEqual(TEXT("Bits per sample"), *Info.pBitsPerSample, uint16(16));
		TestEqual(TEXT("Trim final padding"), Info.SampleDataSize, uint32(OutputSamples * Channels * sizeof(int16)));
		bool bNonzero = false;
		for (uint32 I = 0; I < Info.SampleDataSize; ++I) bNonzero |= Info.SampleDataStart[I] != 0;
		TestTrue(TEXT("PCM is not silent"), bNonzero);

		TestFalse(TEXT("Reject truncated header"), DecodeWithEngine(TEXT("OPUS"), MakeArrayView(Stream.GetData(), 8), Wave, Error));
		TestEqual(TEXT("Header error"), Error, FString(TEXT("truncated UE4 Opus header")));
		TestFalse(TEXT("Reject truncated packet"), DecodeWithEngine(TEXT("OPUS"), MakeArrayView(Stream.GetData(), Stream.Num() - 1), Wave, Error));
		TestTrue(TEXT("No partial WAV"), Wave.IsEmpty());

		const uint32 TooManySamples = 2 * FrameSamples + 1;
		for (int32 I = 0; I < 4; ++I) Stream[10 + I] = uint8(TooManySamples >> (8 * I));
		TestFalse(TEXT("Reject incorrect sample count"), DecodeWithEngine(TEXT("OPUS"), Stream, Wave, Error));
		TestEqual(TEXT("Sample count error"), Error, FString(TEXT("UE4 Opus stream decoded fewer samples than declared")));
		return true;
	}
#endif

	class FSoundWaveBuilder : public FRefractionBuilder
	{
	public:
		virtual void Finish(FBuildContext& Ctx) override
		{
			// USoundWave::Serialize turns the deprecated flag into VirtualizationMode, so a wave saved
			// with it set writes a name its first save pass never saw and the save fails. Convert it here,
			// after the cooked properties are applied.
			USoundWave* Wave = Cast<USoundWave>(Ctx.Object());
			FBoolProperty* Old = FindFProperty<FBoolProperty>(USoundWave::StaticClass(), TEXT("bVirtualizeWhenSilent"));
			if (Wave && Old && Old->GetPropertyValue_InContainer(Wave))
			{
				Old->SetPropertyValue_InContainer(Wave, false);
				Wave->VirtualizationMode = EVirtualizationMode::PlayWhenSilent;
			}
		}

		virtual const TCHAR* PayloadOp() const override { return TEXT("audio"); }

		virtual bool Build(FBuildContext& Ctx) override
		{
			USoundWave* Wave = Cast<USoundWave>(Ctx.Object());
			if (!Wave) return false;
			if (!Ctx.Settings().Flag(TEXT("audio"), TEXT("import_audio_data"), true)) return true;
			// Procedural and imported-at-runtime waves have no stored source.
			if (Wave->IsA<USoundWaveProcedural>()) return true;

			const FPrismFrame* Frame = Ctx.Payload(TEXT("audio"));
			// Media sound waves play a media source and cook no audio; others may stream it from
			// elsewhere. Either way the wave keeps its settings.
			if (!Frame) return true;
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
			// Wave players hold their waves as soft references: load them, or the cached duration is 0.
			for (USoundNode* Node : Cue->AllNodes) if (USoundNodeAssetReferencer* R = Cast<USoundNodeAssetReferencer>(Node)) R->LoadAsset();
			Cue->CacheAggregateValues();
		}
	};
}

REFRACTION_BUILDER("SoundWave", FSoundWaveBuilder);
REFRACTION_BUILDER("SoundCue", FSoundCueBuilder);
