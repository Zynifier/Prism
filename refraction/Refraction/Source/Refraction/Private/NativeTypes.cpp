// Native game structs and enums the project does not have, rebuilt as
// user-defined assets from the game's mappings so data that uses them (table
// rows above all) keeps every field. Layouts come from Prism's "schema" op:
// the requested struct plus everything it uses.

#include "ImportSession.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "EdGraphSchema_K2.h"
#include "Engine/UserDefinedEnum.h"
#include "Engine/UserDefinedStruct.h"
#include "Kismet2/EnumEditorUtils.h"
#include "Kismet2/StructureEditorUtils.h"
#include "UObject/Package.h"
#include "UObject/UObjectIterator.h"
#include "UserDefinedStructure/UserDefinedStructEditorData.h"

namespace
{
	/** Where synthesized types go; one folder per run's game, shared by every import. */
	FString NativeTypesFolder(const FImportSession& Session)
	{
		FString Folder = Session.Settings.Section(TEXT("tables")).GetString(TEXT("native_types_folder"), TEXT("/Game/NativeTypes"));
		Folder.RemoveFromEnd(TEXT("/"));
		return Folder;
	}

	template <typename T>
	T* FindNative(const FString& Name)
	{
		// Native types are found by short name in any /Script package.
		for (TObjectIterator<T> It; It; ++It)
		{
			if (It->GetFName() == FName(*Name) && It->GetOutermost()->GetName().StartsWith(TEXT("/Script/"))) return *It;
		}
		return nullptr;
	}

	UObject* FindOrCreateAsset(FImportSession& Session, const FString& Folder, const FString& Name, TFunctionRef<UObject*(UPackage*, FName)> Create, bool& bCreated)
	{
		bCreated = false;
		const FString Path = Folder / Name;
		if (UObject* Existing = StaticLoadObject(UObject::StaticClass(), nullptr, *(Path + TEXT(".") + Name), nullptr, LOAD_NoWarn | LOAD_Quiet))
		{
			return Existing;
		}
		UPackage* Package = CreatePackage(*Path);
		Package->FullyLoad();
		UObject* Object = Create(Package, FName(*Name));
		if (Object)
		{
			bCreated = true;
			Package->MarkPackageDirty();
			Session.TouchedPackages.AddUnique(Package);
		}
		return Object;
	}

	struct FSynth
	{
		FImportSession& Session;
		FRJ Structs;
		FRJ Enums;
		FString Folder;
		TMap<FString, UScriptStruct*>& StructCache;
		TMap<FString, UEnum*>& EnumCache;
		TSet<FString> Building;

		UEnum* Enum(const FString& Name)
		{
			if (UEnum** Found = EnumCache.Find(Name)) return *Found;
			UEnum* Result = FindNative<UEnum>(Name);
			const FRJ Values = Enums.Get(*Name);
			if (!Result && Values)
			{
				bool bCreated = false;
				Result = Cast<UEnum>(FindOrCreateAsset(Session, Folder / TEXT("Enums"), Name, [](UPackage* P, FName N)
				{
					return (UObject*)FEnumEditorUtils::CreateUserDefinedEnum(P, N, RF_Public | RF_Standalone | RF_Transactional);
				}, bCreated));
				if (UUserDefinedEnum* Ude = Cast<UUserDefinedEnum>(Result); Ude && bCreated)
				{
					TArray<TPair<FName, int64>> Pairs;
					for (int32 I = 0; I < Values.Num(); ++I)
					{
						FString Short = Values[I][0].AsString();
						const int32 Sep = Short.Find(TEXT("::"));
						if (Sep != INDEX_NONE) Short = Short.Mid(Sep + 2);
						if (Short.EndsWith(TEXT("_MAX")) && I == Values.Num() - 1) continue;
						Pairs.Emplace(FName(*(Name + TEXT("::") + Short)), Values[I][1].AsInt());
					}
					Ude->SetEnums(Pairs, UEnum::ECppForm::Namespaced, EEnumFlags::None, true);
					// Display names are what the editor and the applier match entries by.
					for (int32 I = 0; I < Pairs.Num(); ++I)
					{
						FString Short = Pairs[I].Key.ToString();
						Short = Short.Mid(Short.Find(TEXT("::")) + 2);
						Ude->DisplayNameMap.Add(Pairs[I].Key, FText::FromString(Short));
					}
					FEnumEditorUtils::EnsureAllDisplayNamesExist(Ude);
					FAssetRegistryModule::AssetCreated(Ude);
				}
			}
			EnumCache.Add(Name, Result);
			return Result;
		}

		bool Pin(FRJ Type, FEdGraphPinType& Out, bool bInContainer)
		{
			const FString T = Type.GetString(TEXT("t"));
			Out = FEdGraphPinType();
			if (T == TEXT("ArrayProperty") || T == TEXT("SetProperty") || T == TEXT("MapProperty"))
			{
				if (bInContainer || !Pin(Type.Get(TEXT("i")), Out, true)) return false;
				if (T == TEXT("MapProperty"))
				{
					FEdGraphPinType Value;
					if (!Pin(Type.Get(TEXT("v")), Value, true)) return false;
					Out.PinValueType = FEdGraphTerminalType::FromPinType(Value);
					Out.ContainerType = EPinContainerType::Map;
				}
				else
				{
					Out.ContainerType = T == TEXT("ArrayProperty") ? EPinContainerType::Array : EPinContainerType::Set;
				}
				return true;
			}
			if (T == TEXT("BoolProperty")) Out.PinCategory = UEdGraphSchema_K2::PC_Boolean;
			else if (T == TEXT("ByteProperty") || T == TEXT("EnumProperty"))
			{
				Out.PinCategory = UEdGraphSchema_K2::PC_Byte;
				if (Type.Has(TEXT("e"))) Out.PinSubCategoryObject = Enum(Type.GetString(TEXT("e")));
			}
			else if (T == TEXT("IntProperty") || T == TEXT("Int8Property") || T == TEXT("Int16Property") || T == TEXT("UInt16Property")) Out.PinCategory = UEdGraphSchema_K2::PC_Int;
			else if (T == TEXT("UInt32Property") || T == TEXT("Int64Property") || T == TEXT("UInt64Property")) Out.PinCategory = UEdGraphSchema_K2::PC_Int64;
			else if (T == TEXT("FloatProperty")) { Out.PinCategory = UEdGraphSchema_K2::PC_Real; Out.PinSubCategory = UEdGraphSchema_K2::PC_Float; }
			else if (T == TEXT("DoubleProperty")) { Out.PinCategory = UEdGraphSchema_K2::PC_Real; Out.PinSubCategory = UEdGraphSchema_K2::PC_Double; }
			else if (T == TEXT("NameProperty")) Out.PinCategory = UEdGraphSchema_K2::PC_Name;
			else if (T == TEXT("StrProperty")) Out.PinCategory = UEdGraphSchema_K2::PC_String;
			else if (T == TEXT("TextProperty")) Out.PinCategory = UEdGraphSchema_K2::PC_Text;
			else if (T == TEXT("StructProperty"))
			{
				UScriptStruct* S = Struct(Type.GetString(TEXT("s")));
				if (!S) return false;
				Out.PinCategory = UEdGraphSchema_K2::PC_Struct;
				Out.PinSubCategoryObject = S;
			}
			// Mappings do not record the class of object references; they keep the path at Object.
			else if (T == TEXT("ObjectProperty") || T == TEXT("WeakObjectProperty") || T == TEXT("LazyObjectProperty") || T == TEXT("InterfaceProperty"))
			{
				Out.PinCategory = UEdGraphSchema_K2::PC_Object;
				Out.PinSubCategoryObject = UObject::StaticClass();
			}
			else if (T == TEXT("ClassProperty")) { Out.PinCategory = UEdGraphSchema_K2::PC_Class; Out.PinSubCategoryObject = UObject::StaticClass(); }
			else if (T == TEXT("SoftObjectProperty")) { Out.PinCategory = UEdGraphSchema_K2::PC_SoftObject; Out.PinSubCategoryObject = UObject::StaticClass(); }
			else if (T == TEXT("SoftClassProperty")) { Out.PinCategory = UEdGraphSchema_K2::PC_SoftClass; Out.PinSubCategoryObject = UObject::StaticClass(); }
			else return false; // delegates, field paths: no struct member type exists
			return true;
		}

		UScriptStruct* Struct(const FString& Name)
		{
			if (UScriptStruct** Found = StructCache.Find(Name)) return *Found;
			if (UScriptStruct* Native = FindNative<UScriptStruct>(Name))
			{
				StructCache.Add(Name, Native);
				return Native;
			}
			const FRJ Layout = Structs.Get(*Name);
			if (!Layout || Building.Contains(Name)) return nullptr; // unknown, or a cycle through itself
			Building.Add(Name);

			bool bCreated = false;
			UUserDefinedStruct* Result = Cast<UUserDefinedStruct>(FindOrCreateAsset(Session, Folder, Name, [](UPackage* P, FName N)
			{
				return (UObject*)FStructureEditorUtils::CreateUserDefinedStruct(P, N, RF_Public | RF_Standalone | RF_Transactional);
			}, bCreated));
			if (Result && bCreated)
			{
				TArray<FStructVariableDescription> Vars;
				const FRJ Props = Layout.Get(TEXT("props"));
				for (int32 I = 0; I < Props.Num(); ++I)
				{
					const FString Member = Props[I].GetString(TEXT("name"));
					FEdGraphPinType Type;
					// Fixed-size arrays have no struct member form; they become arrays.
					const bool bStatic = Props[I].GetInt(TEXT("dim"), 1) > 1;
					if (!Pin(Props[I].Get(TEXT("type")), Type, false)) continue;
					if (bStatic && Type.ContainerType == EPinContainerType::None) Type.ContainerType = EPinContainerType::Array;
					FStructVariableDescription D;
					D.VarName = FName(*Member);
					D.FriendlyName = Member;
					D.VarGuid = FGuid::NewGuid();
					D.SetPinType(Type);
					Vars.Add(MoveTemp(D));
				}
				if (Vars.Num() > 0)
				{
					FStructureEditorUtils::GetVarDesc(Result) = MoveTemp(Vars);
				}
				FStructureEditorUtils::OnStructureChanged(Result, FStructureEditorUtils::Unknown);
				FAssetRegistryModule::AssetCreated(Result);
			}
			Building.Remove(Name);
			StructCache.Add(Name, Result);
			return Result;
		}
	};
}

UScriptStruct* RefractionNativeStruct(FImportSession& Session, const FString& Name, TMap<FString, UScriptStruct*>& StructCache, TMap<FString, UEnum*>& EnumCache)
{
	if (UScriptStruct** Found = StructCache.Find(Name)) return *Found;
	FPrismFrame Frame;
	FString Error;
	if (!FPrismClient::Get().Call(FString::Printf(TEXT("{\"op\":\"schema\",\"structs\":[\"%s\"]}"), *RJEscape(Name)), Frame, Error))
	{
		Session.Warn(FString::Printf(TEXT("struct %s: %s"), *Name, *Error));
		StructCache.Add(Name, nullptr);
		return nullptr;
	}
	FSynth Synth{ Session, Frame.Head().Get(TEXT("structs")), Frame.Head().Get(TEXT("enums")), NativeTypesFolder(Session), StructCache, EnumCache };
	return Synth.Struct(Name);
}
