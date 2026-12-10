#include "RefractionJson.h"

namespace
{
	const FString EmptyString;
}

// ------------------------------------------------------------------ FRJ

ERJType FRJ::Type() const { return Doc->Nodes[Index].Type; }

int32 FRJ::Num() const
{
	if (!IsValid()) return 0;
	const FRJDoc::FNode& N = Doc->Nodes[Index];
	return (N.Type == ERJType::Array || N.Type == ERJType::Object) ? N.Count : 0;
}

FRJ FRJ::At(int32 I) const
{
	if (I < 0 || I >= Num()) return FRJ();
	return FRJ(Doc, Doc->Children[Doc->Nodes[Index].First + I]);
}

const FString& FRJ::KeyAt(int32 I) const
{
	const FRJ C = At(I);
	if (!C.IsValid()) return EmptyString;
	const int32 K = Doc->Nodes[C.Index].Key;
	return K == INDEX_NONE ? EmptyString : Doc->Strings[K];
}

FRJ FRJ::Get(const TCHAR* Key) const
{
	if (!IsObject()) return FRJ();
	const FRJDoc::FNode& N = Doc->Nodes[Index];
	for (int32 I = 0; I < N.Count; ++I)
	{
		const int32 Child = Doc->Children[N.First + I];
		const int32 K = Doc->Nodes[Child].Key;
		if (K != INDEX_NONE && Doc->Strings[K].Equals(Key, ESearchCase::IgnoreCase)) return FRJ(Doc, Child);
	}
	return FRJ();
}

const FString& FRJ::Str() const
{
	if (!IsString()) return EmptyString;
	return Doc->Strings[Doc->Nodes[Index].First];
}

double FRJ::Number() const { return IsNumber() ? Doc->Nodes[Index].Num : 0.0; }
int64 FRJ::Int() const { return IsNumber() ? Doc->Nodes[Index].Int : 0; }
bool FRJ::Bool() const { return IsBool() && Doc->Nodes[Index].bBool; }

FString FRJ::AsString() const
{
	if (!IsValid()) return FString();
	switch (Type())
	{
	case ERJType::String: return Str();
	case ERJType::Bool: return Bool() ? TEXT("true") : TEXT("false");
	case ERJType::Number:
	{
		const FRJDoc::FNode& N = Doc->Nodes[Index];
		return N.bInt ? FString::Printf(TEXT("%lld"), N.Int) : FString::SanitizeFloat(N.Num);
	}
	case ERJType::Null: return FString();
	default: return ToString();
	}
}

double FRJ::AsDouble(double Default) const
{
	if (IsNumber()) return Number();
	if (IsBool()) return Bool() ? 1.0 : 0.0;
	if (IsString())
	{
		const FString& S = Str();
		if (S.Equals(TEXT("NaN"), ESearchCase::IgnoreCase)) return 0.0;
		if (S.Contains(TEXT("Infinity"))) return S.StartsWith(TEXT("-")) ? -UE_BIG_NUMBER : UE_BIG_NUMBER;
		if (S.IsNumeric()) return FCString::Atod(*S);
	}
	return Default;
}

int64 FRJ::AsInt(int64 Default) const
{
	if (IsNumber()) return Doc->Nodes[Index].bInt ? Int() : (int64)Number();
	if (IsBool()) return Bool() ? 1 : 0;
	if (IsString())
	{
		const FString& S = Str();
		if (S.StartsWith(TEXT("0x"))) return FParse::HexNumber64(*S.Mid(2));
		if (S.IsNumeric()) return FCString::Atoi64(*S);
	}
	return Default;
}

bool FRJ::AsBool(bool Default) const
{
	if (IsBool()) return Bool();
	if (IsNumber()) return Number() != 0.0;
	if (IsString()) return Str().ToBool();
	return Default;
}

FString RJEscape(const FString& S)
{
	FString Out;
	Out.Reserve(S.Len() + 2);
	for (TCHAR C : S)
	{
		switch (C)
		{
		case '"': Out += TEXT("\\\""); break;
		case '\\': Out += TEXT("\\\\"); break;
		case '\n': Out += TEXT("\\n"); break;
		case '\r': Out += TEXT("\\r"); break;
		case '\t': Out += TEXT("\\t"); break;
		default:
			if (C < 0x20) Out += FString::Printf(TEXT("\\u%04x"), (int32)C);
			else Out.AppendChar(C);
		}
	}
	return Out;
}

FString FRJ::ToString() const
{
	if (!IsValid()) return TEXT("null");
	switch (Type())
	{
	case ERJType::Null: return TEXT("null");
	case ERJType::Bool: return Bool() ? TEXT("true") : TEXT("false");
	case ERJType::Number: return AsString();
	case ERJType::String: return TEXT("\"") + RJEscape(Str()) + TEXT("\"");
	case ERJType::Array:
	{
		FString Out = TEXT("[");
		for (int32 I = 0; I < Num(); ++I) { if (I) Out += TEXT(","); Out += At(I).ToString(); }
		return Out + TEXT("]");
	}
	case ERJType::Object:
	{
		FString Out = TEXT("{");
		for (int32 I = 0; I < Num(); ++I)
		{
			if (I) Out += TEXT(",");
			Out += TEXT("\"") + RJEscape(KeyAt(I)) + TEXT("\":") + At(I).ToString();
		}
		return Out + TEXT("}");
	}
	}
	return TEXT("null");
}

// ------------------------------------------------------------------ parser

void FRJDoc::Fail(const TCHAR* Msg)
{
	if (!bFailed)
	{
		bFailed = true;
		Err = FString::Printf(TEXT("%s at byte %lld"), Msg, (int64)(End - P));
	}
}

void FRJDoc::SkipWs()
{
	while (P < End && (*P == ' ' || *P == '\n' || *P == '\r' || *P == '\t')) ++P;
}

static void AppendUtf32(TArray<TCHAR>& Out, uint32 Cp)
{
	if (sizeof(TCHAR) == 2 && Cp > 0xFFFF)
	{
		Cp -= 0x10000;
		Out.Add((TCHAR)(0xD800 + (Cp >> 10)));
		Out.Add((TCHAR)(0xDC00 + (Cp & 0x3FF)));
	}
	else
	{
		Out.Add((TCHAR)Cp);
	}
}

bool FRJDoc::ParseString(FString& Out)
{
	// P is just past the opening quote.
	const uint8* Start = P;
	bool bSimple = true;
	while (P < End && *P != '"')
	{
		if (*P == '\\' || *P >= 0x80) bSimple = false;
		if (*P == '\\') ++P;
		++P;
	}
	if (P >= End) { Fail(TEXT("Unterminated string")); return false; }

	const int32 Len = (int32)(P - Start);
	if (bSimple)
	{
		// Pure ASCII without escapes: widen directly.
		TArray<TCHAR>& Chars = Out.GetCharArray();
		Chars.SetNumUninitialized(Len + 1);
		for (int32 I = 0; I < Len; ++I) Chars[I] = (TCHAR)Start[I];
		Chars[Len] = 0;
		++P;
		return true;
	}

	TArray<TCHAR> Chars;
	Chars.Reserve(Len + 1);
	const uint8* Q = Start;
	while (Q < P)
	{
		uint8 C = *Q++;
		if (C == '\\')
		{
			const uint8 E = *Q++;
			switch (E)
			{
			case 'n': Chars.Add('\n'); break;
			case 't': Chars.Add('\t'); break;
			case 'r': Chars.Add('\r'); break;
			case 'b': Chars.Add('\b'); break;
			case 'f': Chars.Add('\f'); break;
			case 'u':
			{
				if (P - Q < 4) { Fail(TEXT("Bad \\u escape")); return false; }
				uint32 Cp = 0;
				for (int32 I = 0; I < 4; ++I)
				{
					const uint8 H = *Q++;
					Cp = (Cp << 4) | (H <= '9' ? H - '0' : (H | 0x20) - 'a' + 10);
				}
				Chars.Add((TCHAR)Cp); // surrogate pairs arrive as two escapes in order
				break;
			}
			default: Chars.Add((TCHAR)E); break;
			}
		}
		else if (C < 0x80)
		{
			Chars.Add((TCHAR)C);
		}
		else
		{
			// UTF-8 multi-byte sequence.
			int32 Extra = C >= 0xF0 ? 3 : C >= 0xE0 ? 2 : 1;
			uint32 Cp = C & (0x3F >> Extra);
			for (int32 I = 0; I < Extra && Q < P; ++I) Cp = (Cp << 6) | (*Q++ & 0x3F);
			AppendUtf32(Chars, Cp);
		}
	}
	Chars.Add(0);
	Out = FString(MoveTemp(Chars));
	++P;
	return true;
}

int32 FRJDoc::ParseValue(int32 Depth)
{
	if (Depth > 512) { Fail(TEXT("Nesting too deep")); return INDEX_NONE; }
	SkipWs();
	if (P >= End) { Fail(TEXT("Unexpected end")); return INDEX_NONE; }

	const int32 Me = Nodes.AddDefaulted();
	const uint8 C = *P;
	if (C == '{' || C == '[')
	{
		const bool bObject = C == '{';
		const uint8 Close = bObject ? '}' : ']';
		++P;
		const int32 ScratchStart = Scratch.Num();
		SkipWs();
		if (P < End && *P == Close)
		{
			++P;
		}
		else
		{
			while (!bFailed)
			{
				int32 KeyIndex = INDEX_NONE;
				if (bObject)
				{
					SkipWs();
					if (P >= End || *P != '"') { Fail(TEXT("Expected member name")); break; }
					++P;
					FString Key;
					if (!ParseString(Key)) break;
					KeyIndex = Strings.Add(MoveTemp(Key));
					SkipWs();
					if (P >= End || *P != ':') { Fail(TEXT("Expected ':'")); break; }
					++P;
				}
				const int32 Child = ParseValue(Depth + 1);
				if (Child == INDEX_NONE) break;
				Nodes[Child].Key = KeyIndex;
				Scratch.Add(Child);
				SkipWs();
				if (P < End && *P == ',') { ++P; continue; }
				if (P < End && *P == Close) { ++P; break; }
				Fail(TEXT("Expected ',' or closing bracket"));
				break;
			}
		}
		FNode& N = Nodes[Me];
		N.Type = bObject ? ERJType::Object : ERJType::Array;
		N.First = Children.Num();
		N.Count = Scratch.Num() - ScratchStart;
		Children.Append(Scratch.GetData() + ScratchStart, N.Count);
		Scratch.SetNum(ScratchStart, EAllowShrinking::No);
		return bFailed ? INDEX_NONE : Me;
	}
	if (C == '"')
	{
		++P;
		FString S;
		if (!ParseString(S)) return INDEX_NONE;
		Nodes[Me].Type = ERJType::String;
		Nodes[Me].First = Strings.Add(MoveTemp(S));
		return Me;
	}
	if (C == 't' && End - P >= 4) { P += 4; Nodes[Me].Type = ERJType::Bool; Nodes[Me].bBool = true; return Me; }
	if (C == 'f' && End - P >= 5) { P += 5; Nodes[Me].Type = ERJType::Bool; Nodes[Me].bBool = false; return Me; }
	if (C == 'n' && End - P >= 4) { P += 4; Nodes[Me].Type = ERJType::Null; return Me; }

	// Number
	const uint8* Start = P;
	bool bFloat = false;
	if (P < End && (*P == '-' || *P == '+')) ++P;
	while (P < End && ((*P >= '0' && *P <= '9') || *P == '.' || *P == 'e' || *P == 'E' || *P == '-' || *P == '+'))
	{
		if (*P == '.' || *P == 'e' || *P == 'E') bFloat = true;
		++P;
	}
	if (P == Start) { Fail(TEXT("Unexpected character")); return INDEX_NONE; }
	char Buf[64];
	const int32 L = FMath::Min<int32>((int32)(P - Start), 63);
	FMemory::Memcpy(Buf, Start, L);
	Buf[L] = 0;
	FNode& N = Nodes[Me];
	N.Type = ERJType::Number;
	if (!bFloat)
	{
		N.bInt = true;
		N.Int = FCStringAnsi::Strtoi64(Buf, nullptr, 10);
		// Values above int64 (unsigned 64-bit) keep their double approximation.
		N.Num = FCStringAnsi::Atod(Buf);
		if (Buf[0] != '-' && N.Num > 9.2e18) N.Int = (int64)FCStringAnsi::Strtoui64(Buf, nullptr, 10);
	}
	else
	{
		N.Num = FCStringAnsi::Atod(Buf);
		N.Int = (int64)N.Num;
	}
	return Me;
}

bool FRJDoc::Parse(const uint8* Data, int64 Length, FString* Error)
{
	Nodes.Reset();
	Children.Reset();
	Strings.Reset();
	Scratch.Reset();
	bFailed = false;
	Err.Reset();
	P = Data;
	End = Data + Length;
	// Rough capacity guess keeps reallocation rare on large documents.
	Nodes.Reserve((int32)FMath::Min<int64>(Length / 12 + 16, 1 << 24));
	Children.Reserve(Nodes.Max());
	ParseValue(0);
	if (bFailed)
	{
		if (Error) *Error = Err;
		Nodes.Reset();
		return false;
	}
	return true;
}

bool FRJDoc::Parse(const FString& Text, FString* Error)
{
	FTCHARToUTF8 Utf8(*Text);
	return Parse((const uint8*)Utf8.Get(), Utf8.Length(), Error);
}
