// Import settings, owned by Prism and fetched per job from /v1/settings.
// Refraction keeps no settings of its own.

#pragma once

#include "CoreMinimal.h"
#include "RefractionJson.h"

struct FRefractionSettings
{
	FRJDoc Doc;
	FString Profile;

	// Generic
	bool bSaveOnImport = true;
	bool bImportReferences = true;
	/** Reference levels to follow: all of them, or none when Import references is off. */
	int32 ReferenceDepth() const { return bImportReferences ? MAX_int32 : 0; }
	bool bOverwriteExisting = false;
	bool bRedirectEngineContent = false;
	FString EngineContentFolder = TEXT("/Game/Engine");
	bool bRedirectOnlyMissing = false;
	bool bKeepDirty = false;

	// Blacklist
	TArray<FString> BlacklistTypes;
	bool bBlacklistChildTypes = false;
	TArray<FString> BlacklistAssets;
	TArray<FString> BlacklistFolders;

	struct FPathRule { FString From; FString To; };
	struct FPropertyRule { FString Class; FString From; FString To; };
	TArray<FPathRule> PathRules;
	TArray<FPropertyRule> PropertyRules;
	TMap<FString, FString> ClassRules;

	/** Fetches the current settings from Prism. */
	bool Load(FString& OutError);

	/** A settings section from Prism (e.g. "meshes"), for builder-specific flags. */
	FRJ Section(const TCHAR* Name) const { return Doc.Root().Get(TEXT("assets")).Get(Name); }
	bool Flag(const TCHAR* SectionName, const TCHAR* Key, bool Default = true) const { return Section(SectionName).GetBool(Key, Default); }

	/** "Game/Content/A/B.uasset" -> "/Game/A/B"; Unreal paths pass through. */
	static FString ContainerToPackage(const FString& Path);
	/** Applies engine-content and path redirects to an Unreal package path. */
	FString Redirect(const FString& PackagePath) const;
	/** Inverse of Redirect, for re-importing an asset that is already in the project. */
	FString Unredirect(const FString& PackagePath) const;
	/** ContainerToPackage + Redirect. */
	FString TargetPackage(const FString& PathOrContainer) const { return Redirect(ContainerToPackage(PathOrContainer)); }

	/** Property name to use for a JSON member on Class (property redirects). */
	FString MapProperty(const UClass* Class, const FString& Name) const;
	FString MapClass(const FString& Name) const;

	bool IsBlacklisted(const FString& PackagePath, const FString& TypeName, const UClass* Class) const;
};
