// Connection to the Prism app.
//
// Prism writes `<app data>/Prism/refraction.json` with its loopback port and a
// session token. FPrismClient keeps a small pool of keep-alive sockets so
// several threads can fetch packages and payloads at once. Every call is
// blocking and thread-safe; heavy calls are made from worker threads.

#pragma once

#include "CoreMinimal.h"
#include "RefractionJson.h"

class FSocket;

/** A PRB1 frame: a JSON header describing byte ranges of a binary blob. */
struct FPrismFrame
{
	TArray<uint8> Bytes;
	FRJDoc Header;
	int64 BlobOffset = 0;

	bool Parse(FString& OutError);
	FRJ Head() const { return Header.Root(); }

	/** Bytes referenced by a `[offset, length]` header pair. */
	TArrayView<const uint8> Range(FRJ Pair) const;

	template <typename T>
	TArrayView<const T> Typed(FRJ Pair) const
	{
		const TArrayView<const uint8> R = Range(Pair);
		return TArrayView<const T>(reinterpret_cast<const T*>(R.GetData()), R.Num() / (int32)sizeof(T));
	}
};

struct FPrismResponse
{
	int32 Status = 0;
	TArray<uint8> Body;
	FString Error;

	bool Ok() const { return Status == 200; }
	FString BodyText() const;
	/** The `error` member of a JSON error body, else the raw body or transport error. */
	FString ErrorMessage() const;
};

class FPrismClient
{
public:
	static FPrismClient& Get();

	/** Reads the discovery file again. Returns false when Prism is not running. */
	bool Discover(FString* OutError = nullptr);
	bool IsConfigured() const;
	FString DiscoveryPath() const;

	FPrismResponse Request(const FString& Method, const FString& Path, const TArray<uint8>* Body = nullptr, float TimeoutSeconds = 120.f);
	FPrismResponse GetJson(const FString& Path, float TimeoutSeconds = 30.f) { return Request(TEXT("GET"), Path, nullptr, TimeoutSeconds); }
	FPrismResponse PostJson(const FString& Path, const FString& Json, float TimeoutSeconds = 300.f);

	/** POST /v1/request with `{"op": ...}` and parse the returned frame. */
	bool Call(const FString& RequestJson, FPrismFrame& OutFrame, FString& OutError);

	/** Close pooled sockets (on shutdown or when Prism restarts). */
	void Reset();

private:
	struct FConnection
	{
		FSocket* Socket = nullptr;
		~FConnection();
	};

	FCriticalSection Lock;
	TArray<TUniquePtr<FConnection>> Idle;
	int32 Port = 0;
	FString Token;
	uint32 Generation = 0;

	TUniquePtr<FConnection> Acquire(FString& OutError);
	void Release(TUniquePtr<FConnection> Conn);
	bool Exchange(FConnection& Conn, const FString& Method, const FString& Path, const TArray<uint8>* Body, float TimeoutSeconds, FPrismResponse& Out);
};
