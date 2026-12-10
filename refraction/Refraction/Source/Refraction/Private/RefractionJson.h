// A small, fast JSON DOM used for everything Refraction reads from Prism.
//
// The whole document lives in one flat node array: each object/array stores a
// contiguous range of child indices, so a document is three allocations
// (nodes, child indices, string pool) instead of one per value. Strings are
// decoded once into FString; numbers keep both double and exact int64.

#pragma once

#include "CoreMinimal.h"

class FRJDoc;

enum class ERJType : uint8 { Null, Bool, Number, String, Array, Object };

/** A lightweight handle to one value inside an FRJDoc. Copy freely. */
struct FRJ
{
	const FRJDoc* Doc = nullptr;
	int32 Index = INDEX_NONE;

	FRJ() = default;
	FRJ(const FRJDoc* InDoc, int32 InIndex) : Doc(InDoc), Index(InIndex) {}

	bool IsValid() const { return Doc != nullptr && Index != INDEX_NONE; }
	explicit operator bool() const { return IsValid() && !IsNull(); }

	ERJType Type() const;
	bool IsNull() const { return !IsValid() || Type() == ERJType::Null; }
	bool IsBool() const { return IsValid() && Type() == ERJType::Bool; }
	bool IsNumber() const { return IsValid() && Type() == ERJType::Number; }
	bool IsString() const { return IsValid() && Type() == ERJType::String; }
	bool IsArray() const { return IsValid() && Type() == ERJType::Array; }
	bool IsObject() const { return IsValid() && Type() == ERJType::Object; }

	/** Children of an array/object (0 otherwise). */
	int32 Num() const;
	FRJ At(int32 I) const;
	/** Member name of the I-th child of an object. */
	const FString& KeyAt(int32 I) const;
	/** Object member lookup (case-insensitive). Invalid handle when missing. */
	FRJ Get(const TCHAR* Key) const;
	FRJ operator[](const TCHAR* Key) const { return Get(Key); }
	FRJ operator[](int32 I) const { return At(I); }
	bool Has(const TCHAR* Key) const { return Get(Key).IsValid(); }

	const FString& Str() const;
	double Number() const;
	int64 Int() const;
	bool Bool() const;

	/** Lenient conversions: numbers from strings, strings from numbers/bools. */
	FString AsString() const;
	double AsDouble(double Default = 0.0) const;
	int64 AsInt(int64 Default = 0) const;
	bool AsBool(bool Default = false) const;

	FString GetString(const TCHAR* Key, const FString& Default = FString()) const { FRJ V = Get(Key); return V ? V.AsString() : Default; }
	double GetDouble(const TCHAR* Key, double Default = 0.0) const { FRJ V = Get(Key); return V ? V.AsDouble(Default) : Default; }
	int64 GetInt(const TCHAR* Key, int64 Default = 0) const { FRJ V = Get(Key); return V ? V.AsInt(Default) : Default; }
	bool GetBool(const TCHAR* Key, bool Default = false) const { FRJ V = Get(Key); return V ? V.AsBool(Default) : Default; }

	/** Re-serializes this value (used for diagnostics and ImportText fallbacks). */
	FString ToString() const;
};

class FRJDoc
{
public:
	struct FNode
	{
		ERJType Type = ERJType::Null;
		bool bInt = false;
		bool bBool = false;
		int32 First = 0;   // child range start in Children / string index for strings
		int32 Count = 0;   // child count
		int32 Key = INDEX_NONE; // string index of the member name when inside an object
		double Num = 0.0;
		int64 Int = 0;
	};

	/** Parses UTF-8 text. Returns false and fills Error on malformed input. */
	bool Parse(const uint8* Data, int64 Length, FString* Error = nullptr);
	bool Parse(const FString& Text, FString* Error = nullptr);

	FRJ Root() const { return Nodes.Num() > 0 ? FRJ(this, 0) : FRJ(); }

	TArray<FNode> Nodes;
	TArray<int32> Children;
	TArray<FString> Strings;

private:
	const uint8* P = nullptr;
	const uint8* End = nullptr;
	bool bFailed = false;
	FString Err;
	TArray<int32> Scratch;

	void SkipWs();
	int32 ParseValue(int32 Depth);
	bool ParseString(FString& Out);
	void Fail(const TCHAR* Msg);
};

/** Escapes a string for embedding in a JSON document. */
FString RJEscape(const FString& S);
