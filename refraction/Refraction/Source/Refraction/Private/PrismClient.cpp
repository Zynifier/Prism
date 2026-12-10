#include "PrismClient.h"

#include "HAL/PlatformMisc.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "IPAddress.h"
#include "Sockets.h"
#include "SocketSubsystem.h"

// ------------------------------------------------------------------ frame

bool FPrismFrame::Parse(FString& OutError)
{
	if (Bytes.Num() < 8 || FMemory::Memcmp(Bytes.GetData(), "PRB1", 4) != 0)
	{
		OutError = TEXT("Prism returned an invalid frame");
		return false;
	}
	uint32 HeaderLen = 0;
	FMemory::Memcpy(&HeaderLen, Bytes.GetData() + 4, 4);
	if (8 + (int64)HeaderLen > Bytes.Num())
	{
		OutError = TEXT("Prism frame header is truncated");
		return false;
	}
	BlobOffset = 8 + HeaderLen;
	return Header.Parse(Bytes.GetData() + 8, HeaderLen, &OutError);
}

TArrayView<const uint8> FPrismFrame::Range(FRJ Pair) const
{
	if (!Pair.IsArray() || Pair.Num() < 2) return {};
	const int64 Offset = Pair[0].AsInt();
	const int64 Len = Pair[1].AsInt();
	if (Offset < 0 || Len <= 0 || BlobOffset + Offset + Len > Bytes.Num()) return {};
	return TArrayView<const uint8>(Bytes.GetData() + BlobOffset + Offset, (int32)Len);
}

// ------------------------------------------------------------------ response

FString FPrismResponse::BodyText() const
{
	FUTF8ToTCHAR Conv(reinterpret_cast<const ANSICHAR*>(Body.GetData()), Body.Num());
	return FString(Conv.Length(), Conv.Get());
}

FString FPrismResponse::ErrorMessage() const
{
	if (!Error.IsEmpty()) return Error;
	FRJDoc Doc;
	if (Body.Num() > 0 && Doc.Parse(Body.GetData(), Body.Num()) && Doc.Root().IsObject())
	{
		const FString Msg = Doc.Root().GetString(TEXT("error"));
		if (!Msg.IsEmpty()) return Msg;
	}
	return Body.Num() > 0 ? BodyText() : FString::Printf(TEXT("HTTP %d"), Status);
}

// ------------------------------------------------------------------ client

FPrismClient& FPrismClient::Get()
{
	static FPrismClient Instance;
	return Instance;
}

FPrismClient::FConnection::~FConnection()
{
	if (Socket)
	{
		Socket->Close();
		ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->DestroySocket(Socket);
	}
}

FString FPrismClient::DiscoveryPath() const
{
#if PLATFORM_WINDOWS
	// Prism uses the roaming application data folder.
	const FString Base = FPlatformMisc::GetEnvironmentVariable(TEXT("APPDATA"));
#elif PLATFORM_MAC
	const FString Base = FPaths::Combine(FPlatformMisc::GetEnvironmentVariable(TEXT("HOME")), TEXT("Library/Application Support"));
#else
	FString Base = FPlatformMisc::GetEnvironmentVariable(TEXT("XDG_DATA_HOME"));
	if (Base.IsEmpty()) Base = FPaths::Combine(FPlatformMisc::GetEnvironmentVariable(TEXT("HOME")), TEXT(".local/share"));
#endif
	return FPaths::Combine(Base, TEXT("Prism"), TEXT("refraction.json"));
}

bool FPrismClient::Discover(FString* OutError)
{
	FString Text;
	const FString Path = DiscoveryPath();
	if (!FFileHelper::LoadFileToString(Text, *Path))
	{
		if (OutError) *OutError = TEXT("Prism is not running (start Prism and load a profile).");
		return false;
	}
	FRJDoc Doc;
	if (!Doc.Parse(Text) || !Doc.Root().IsObject())
	{
		if (OutError) *OutError = FString::Printf(TEXT("%s is not valid JSON."), *Path);
		return false;
	}
	const int32 NewPort = (int32)Doc.Root().GetInt(TEXT("port"));
	const FString NewToken = Doc.Root().GetString(TEXT("token"));
	FScopeLock L(&Lock);
	if (NewPort != Port || NewToken != Token)
	{
		Port = NewPort;
		Token = NewToken;
		Idle.Reset();
		++Generation;
	}
	return Port > 0 && !Token.IsEmpty();
}

bool FPrismClient::IsConfigured() const
{
	return Port > 0 && !Token.IsEmpty();
}

void FPrismClient::Reset()
{
	FScopeLock L(&Lock);
	Idle.Reset();
}

TUniquePtr<FPrismClient::FConnection> FPrismClient::Acquire(FString& OutError)
{
	int32 UsePort;
	{
		FScopeLock L(&Lock);
		if (Idle.Num() > 0) return Idle.Pop(EAllowShrinking::No);
		UsePort = Port;
	}
	if (UsePort <= 0 && !Discover(&OutError)) return nullptr;
	{
		FScopeLock L(&Lock);
		UsePort = Port;
	}

	ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	FSocket* Socket = Subsystem->CreateSocket(NAME_Stream, TEXT("Refraction"), false);
	if (!Socket)
	{
		OutError = TEXT("Could not create a socket.");
		return nullptr;
	}
	Socket->SetNoDelay(true);
	int32 Actual = 0;
	Socket->SetReceiveBufferSize(4 * 1024 * 1024, Actual);
	Socket->SetSendBufferSize(1024 * 1024, Actual);

	TSharedRef<FInternetAddr> Addr = Subsystem->CreateInternetAddr();
	Addr->SetIp(0x7F000001u);
	Addr->SetPort(UsePort);
	if (!Socket->Connect(*Addr))
	{
		Subsystem->DestroySocket(Socket);
		OutError = FString::Printf(TEXT("Could not connect to Prism on port %d. Is Prism running?"), UsePort);
		return nullptr;
	}
	TUniquePtr<FConnection> Conn = MakeUnique<FConnection>();
	Conn->Socket = Socket;
	return Conn;
}

void FPrismClient::Release(TUniquePtr<FConnection> Conn)
{
	FScopeLock L(&Lock);
	if (Idle.Num() < 16) Idle.Add(MoveTemp(Conn));
}

static bool SendAll(FSocket* S, const uint8* Data, int32 Len)
{
	while (Len > 0)
	{
		int32 Sent = 0;
		if (!S->Send(Data, Len, Sent) || Sent <= 0) return false;
		Data += Sent;
		Len -= Sent;
	}
	return true;
}

bool FPrismClient::Exchange(FConnection& Conn, const FString& Method, const FString& Path, const TArray<uint8>* Body, float TimeoutSeconds, FPrismResponse& Out)
{
	FString TokenCopy;
	{
		FScopeLock L(&Lock);
		TokenCopy = Token;
	}
	const int32 BodyLen = Body ? Body->Num() : 0;
	const FString Head = FString::Printf(
		TEXT("%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Prism-Token: %s\r\nContent-Length: %d\r\nConnection: keep-alive\r\n\r\n"),
		*Method, *Path, *TokenCopy, BodyLen);
	FTCHARToUTF8 HeadUtf8(*Head);
	if (!SendAll(Conn.Socket, (const uint8*)HeadUtf8.Get(), HeadUtf8.Length())) return false;
	if (BodyLen > 0 && !SendAll(Conn.Socket, Body->GetData(), BodyLen)) return false;

	// Read until the header terminator, then exactly Content-Length bytes.
	TArray<uint8> Buf;
	Buf.Reserve(64 * 1024);
	int64 HeaderEnd = INDEX_NONE;
	int64 ContentLength = -1;
	const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;
	uint8 Chunk[64 * 1024];
	while (true)
	{
		if (HeaderEnd != INDEX_NONE && ContentLength >= 0 && Buf.Num() >= HeaderEnd + ContentLength) break;
		const double Left = Deadline - FPlatformTime::Seconds();
		if (Left <= 0)
		{
			Out.Error = TEXT("Timed out waiting for Prism.");
			return false;
		}
		if (!Conn.Socket->Wait(ESocketWaitConditions::WaitForRead, FTimespan::FromSeconds(FMath::Min(Left, 1.0))))
		{
			continue;
		}
		int32 Read = 0;
		if (!Conn.Socket->Recv(Chunk, sizeof(Chunk), Read) || Read <= 0) return false;
		Buf.Append(Chunk, Read);

		if (HeaderEnd == INDEX_NONE)
		{
			for (int64 I = 3; I < Buf.Num(); ++I)
			{
				if (Buf[I - 3] == '\r' && Buf[I - 2] == '\n' && Buf[I - 1] == '\r' && Buf[I] == '\n')
				{
					HeaderEnd = I + 1;
					break;
				}
			}
			if (HeaderEnd != INDEX_NONE)
			{
				const FString Headers = FString(FUTF8ToTCHAR((const ANSICHAR*)Buf.GetData(), (int32)HeaderEnd).Length(),
					FUTF8ToTCHAR((const ANSICHAR*)Buf.GetData(), (int32)HeaderEnd).Get());
				TArray<FString> Lines;
				Headers.ParseIntoArrayLines(Lines);
				if (Lines.Num() > 0)
				{
					TArray<FString> Parts;
					Lines[0].ParseIntoArrayWS(Parts);
					Out.Status = Parts.Num() > 1 ? FCString::Atoi(*Parts[1]) : 0;
				}
				ContentLength = 0;
				for (const FString& Line : Lines)
				{
					if (Line.StartsWith(TEXT("Content-Length:"), ESearchCase::IgnoreCase))
						ContentLength = FCString::Atoi64(*Line.Mid(15).TrimStartAndEnd());
				}
				Buf.Reserve(HeaderEnd + ContentLength);
			}
		}
	}
	Out.Body.SetNumUninitialized((int32)ContentLength);
	if (ContentLength > 0) FMemory::Memcpy(Out.Body.GetData(), Buf.GetData() + HeaderEnd, ContentLength);
	return true;
}

FPrismResponse FPrismClient::Request(const FString& Method, const FString& Path, const TArray<uint8>* Body, float TimeoutSeconds)
{
	FPrismResponse Out;
	// One retry covers a pooled socket that Prism closed, or Prism restarting on a new port.
	for (int32 Attempt = 0; Attempt < 2; ++Attempt)
	{
		FString Err;
		TUniquePtr<FConnection> Conn = Acquire(Err);
		if (!Conn)
		{
			if (Attempt == 0 && Discover()) continue;
			Out.Error = Err;
			return Out;
		}
		Out = FPrismResponse();
		if (Exchange(*Conn, Method, Path, Body, TimeoutSeconds, Out))
		{
			Release(MoveTemp(Conn));
			return Out;
		}
		if (!Out.Error.IsEmpty()) return Out; // a timeout is not retried
		Reset();
		Discover();
	}
	if (Out.Error.IsEmpty()) Out.Error = TEXT("Lost the connection to Prism.");
	return Out;
}

FPrismResponse FPrismClient::PostJson(const FString& Path, const FString& Json, float TimeoutSeconds)
{
	FTCHARToUTF8 Utf8(*Json);
	TArray<uint8> Body((const uint8*)Utf8.Get(), Utf8.Length());
	return Request(TEXT("POST"), Path, &Body, TimeoutSeconds);
}

bool FPrismClient::Call(const FString& RequestJson, FPrismFrame& OutFrame, FString& OutError)
{
	FPrismResponse R = PostJson(TEXT("/v1/request"), RequestJson);
	if (!R.Ok())
	{
		OutError = R.ErrorMessage();
		return false;
	}
	OutFrame.Bytes = MoveTemp(R.Body);
	return OutFrame.Parse(OutError);
}
