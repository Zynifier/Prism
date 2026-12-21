// One import job: resolves the dependency closure in Prism, fetches packages
// and payloads on worker threads, and rebuilds them on the game thread in
// dependency order.

#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "UObject/Package.h"
#include "Async/Future.h"
#include "UObject/GCObject.h"
#include "PrismClient.h"
#include "RefractionSettings.h"

class FImportSession;
class FRefractionBuilder;
struct FPackageImport;

/** One export of a game package and the editor object made for it. */
struct FExportSlot
{
	FRJ Json;
	FString Name;        // object name in the project
	FString SourceName;  // export name in the game
	FString Type;
	UClass* Class = nullptr;
	UObject* Object = nullptr;
	FRefractionBuilder* Builder = nullptr;
	int32 OuterIndex = INDEX_NONE; // INDEX_NONE = package
	bool bCreated = false;
	bool bVisiting = false;
	bool bSkip = false;
	bool bIsDefaultObject = false;
};

/** A package being imported (or already present in the project). */
struct FPackageImport
{
	FString SourcePath;  // container path in the game
	FString TargetPath;  // Unreal package path in the project
	UPackage* Package = nullptr;
	TSharedPtr<FPrismFrame> Frame;
	TSharedPtr<FRJDoc> ExportsDoc;
	FRJ Exports;
	TArray<FExportSlot> Slots;
	int32 MainIndex = INDEX_NONE;
	bool bExisting = false;   // left untouched; only used to resolve references
	bool bIsMap = false;

	TMap<FString, TSharedPtr<FPrismFrame>> Payloads; // op -> frame
	FString PayloadError;

	UObject* MainObject() const { return Slots.IsValidIndex(MainIndex) ? Slots[MainIndex].Object : nullptr; }
};

/** Context handed to builders. */
struct FBuildContext
{
	FImportSession& Session;
	FPackageImport& Package;
	int32 Index;

	FExportSlot& Slot() const { return Package.Slots[Index]; }
	FRJ Json() const { return Package.Slots[Index].Json; }
	UObject* Object() const { return Package.Slots[Index].Object; }
	const FRefractionSettings& Settings() const;

	/** The decoded payload for `Op` (prefetched when possible). Null on failure. */
	const FPrismFrame* Payload(const TCHAR* Op, const FString& ExtraJson = FString());
	void Warn(const FString& Message) const;
};

/**
 * Builders handle data that is not plain UPROPERTY state (geometry, pixels,
 * graphs). Everything else goes through the property applier.
 */
class FRefractionBuilder
{
public:
	virtual ~FRefractionBuilder() = default;

	/** Bridge op whose payload this builder needs, fetched ahead of time. */
	virtual const TCHAR* PayloadOp() const { return nullptr; }
	/** The payload to prefetch for exports of one class this builder handles; PayloadOp unless overridden. */
	virtual const TCHAR* PayloadOpForClass(const UClass* Class) const { return PayloadOp(); }

	/** Creates the object. Default: NewObject. */
	virtual UObject* Create(FBuildContext& Ctx, UObject* Outer, UClass* Class, FName Name, EObjectFlags Flags);

	/** When false, Build runs before the cooked properties are applied. */
	virtual bool ApplyPropertiesFirst() const { return true; }

	/** Properties the applier must leave alone (builder sets them). */
	virtual bool SkipProperty(const FString& Name) const { return false; }

	/** Rebuilds non-property data. Return false to report the asset as failed. */
	virtual bool Build(FBuildContext& Ctx) { return true; }

	/** Runs after every export of the package is built (compile, rebuild). */
	virtual void Finish(FBuildContext& Ctx) {}

	/** Runs after every export of the package has finished. */
	virtual void PostFinish(FBuildContext& Ctx) {}

	/** Whether the session creates the export at ChildIndex inside this object. False leaves it to this builder. */
	virtual bool AcceptSubobject(FBuildContext& Ctx, int32 ChildIndex) { return true; }

	/**
	 * The class to create for the export at ChildIndex inside this object when this engine has
	 * no class for it (or only an abstract one). Null leaves it out of the import.
	 */
	virtual UClass* SubstituteClass(FBuildContext& Ctx, int32 ChildIndex) { return nullptr; }

	/** True when Finish does the rebuild, so the session skips PostEditChange. */
	virtual bool HandlesPostEdit() const { return false; }
};

/** Class name -> builder. Lookup walks the class hierarchy. */
class FBuilderRegistry
{
public:
	static FBuilderRegistry& Get();
	void Register(const TCHAR* ClassName, TSharedRef<FRefractionBuilder> Builder);
	FRefractionBuilder* Find(const UClass* Class) const;
	/** Payload op for a cooked type name, safe to call from worker threads after Freeze. */
	const TCHAR* PayloadOpFor(const FString& TypeName) const;
	/** Resolves every registered class and its native subclasses on the game thread. */
	void Freeze();

private:
	TMap<FName, TSharedRef<FRefractionBuilder>> Builders;
	TMap<FString, const TCHAR*> PayloadByType;
	bool bFrozen = false;
};

struct FAutoRegisterBuilder
{
	FAutoRegisterBuilder(const TCHAR* ClassName, TSharedRef<FRefractionBuilder> Builder)
	{
		FBuilderRegistry::Get().Register(ClassName, Builder);
	}
};

#define REFRACTION_BUILDER(ClassName, Type) \
	static FAutoRegisterBuilder PREPROCESSOR_JOIN(GRefractionBuilder_, __COUNTER__)(TEXT(ClassName), MakeShared<Type>())

struct FImportReport
{
	int32 Imported = 0;
	int32 Skipped = 0;
	int32 Unplaced = 0;
	TArray<TPair<FString, FString>> Failed;
	TArray<FString> Warnings;
	TSet<FString> UnplacedNames; // "Class.Property" pairs, reported once
	/** Warnings by asset, sent to Prism's import log: (asset package, message). */
	TArray<TPair<FString, FString>> Issues;
};

/**
 * One import. Start() returns at once; Tick() does a slice of the work each
 * frame so the editor stays usable, and Run() drives it to completion in one
 * call (commandlets). The session keeps every object it made alive across
 * frames, since garbage collection can run between slices.
 */
class FImportSession : public FGCObject
{
public:
	FImportSession();
	virtual ~FImportSession() override;

	/** Imports `Roots` (container or Unreal package paths) and their references, blocking until done. */
	bool Run(const TArray<FString>& Roots, int32 Depth, int64 JobId, FString& OutError);

	/** Starts an import without blocking: settings and the dependency closure load on a worker thread. */
	void Start(const TArray<FString>& Roots, int32 Depth, int64 JobId);
	/**
	 * Advances the import by roughly BudgetSeconds of game-thread work. With bBlock it waits
	 * for fetches instead of returning early. Returns true once the import has finished.
	 */
	bool Tick(double BudgetSeconds, bool bBlock = false);
	/** Stops after the package being built; what was imported is still finished and saved. */
	void Cancel() { bCancelled = true; }
	bool IsDone() const { return Step == EStep::Done; }
	bool Succeeded() const { return Step == EStep::Done && RunError.IsEmpty(); }
	const FString& GetError() const { return RunError; }
	/** Packages handled so far and in total (0 total while resolving). */
	int32 NumDone() const { return NextEntry; }
	int32 NumTotal() const { return Entries.Num(); }
	const FString& CurrentTarget() const { return CurrentPath; }
	bool IsResolving() const { return Step == EStep::Resolving; }

	// FGCObject
	virtual void AddReferencedObjects(FReferenceCollector& Collector) override;
	virtual FString GetReferencerName() const override { return TEXT("FImportSession"); }

	FRefractionSettings Settings;
	FImportReport Report;
	/** When set, replaces the "overwrite existing" setting for this session (batch imports skip what is already there). */
	TOptional<bool> OverwriteExistingOverride;
	/** Save every touched package at the end, whatever the save settings say: a commandlet exits without saving dirty packages. */
	bool bForceSave = false;
	/** Packages left out of this session, as if blacklisted (the commandlet's -exclude=). */
	TArray<FString> ExtraBlacklist;

	// ---- used by the applier and builders

	/** Resolves a CUE4Parse object reference ({ObjectName, ObjectPath}). */
	UObject* ResolveReference(FRJ Ref, FPackageImport* Current, UClass* Expected = nullptr);
	/** Resolves a soft path string ("/Game/A/B.B:Sub") after redirects. */
	FString RemapSoftPath(const FString& Path) const;
	UClass* ResolveClass(const FString& ClassRef, FPackageImport* Current, FRJ Export, int32 ExportIndex = INDEX_NONE);
	/** Engine class for a game class nobody describes, inferred from how export Index is used. */
	UClass* InferNativeClass(FPackageImport& Pkg, int32 Index, bool bBlueprintParent);
	FPackageImport* FindPackage(const FString& SourcePath);
	void Warn(const FString& Message);
	void NoteUnplaced(const UStruct* Struct, const FString& Name);

	/** A native game struct the project lacks, rebuilt as a user-defined struct from the mappings. Null when unknown. */
	UScriptStruct* NativeStruct(const FString& Name);

	/** Runs the property applier on one object. */
	void ApplyProperties(UObject* Object, FRJ Props, FPackageImport* Pkg, FRefractionBuilder* Builder);
	void ApplyRootFields(UObject* Object, FRJ Export, FPackageImport* Pkg);

	/** Fetches a payload synchronously (used when it was not prefetched). */
	TSharedPtr<FPrismFrame> FetchPayload(const FString& SourcePath, const FString& ExportName, const TCHAR* Op, const FString& ExtraJson, FString& OutError) const;

	TArray<UPackage*> TouchedPackages;
	bool bCancelled = false;

	/** Static meshes built together at the end of the run (parallel batch build). */
	TArray<UObject*> PendingStaticMeshes;
	/** Work that needs every package of the run (compiles, graph links). Runs before saving. */
	TArray<TFunction<void()>> AfterImport;

private:
	TArray<TUniquePtr<FPackageImport>> Packages;
	TMap<FString, FPackageImport*> ByPath; // lower-case source path and target path
	TMap<FString, UClass*> ClassCache;
	TMap<FString, UScriptStruct*> NativeStructs;
	TMap<FString, UEnum*> NativeEnums;
	TSet<FString> PendingTargets;        // lower-case target packages this run will import
	TSet<FPackageImport*> RetryPackages; // referenced a package imported after them
	TSet<FString> ReportedMissing;
	/** Package whose import is running, for warnings that do not name their asset. */
	FString ActiveAsset;
	/** Issues already sent to Prism with a progress update. */
	int32 SentIssues = 0;
	TSet<FString> IssueKeys;
	bool bRetrying = false;
	TMap<FString, TArray<FString>> SuperChains;
	int64 JobId = 0;
	double LastProgress = 0;

	enum class EStep { Idle, Resolving, Importing, Finishing, Done };
	struct FEntry { FString Source; FString Target; bool bIsMap = false; bool bSkip = false; };

	EStep Step = EStep::Idle;
	TArray<FString> Roots;
	int32 RefDepth = 0;
	FString RunError;
	FString CurrentPath;
	TFuture<TSharedPtr<FPrismFrame>> ResolveFuture;
	TArray<FEntry> Entries;
	TArray<TFuture<TSharedPtr<FPackageImport>>> Futures;
	int32 Launched = 0;
	int32 NextEntry = 0;

	void BeginImport(const FPrismFrame& Resolved);
	void LaunchFetches(int32 Limit);
	bool ImportNext(bool bBlock);
	bool FinishRun(bool bBlock);

	TSharedPtr<FPackageImport> FetchPackage(const FString& Source, bool bIsMap) const;
	void PreloadReferences(const FPackageImport& Pkg);
	bool ImportPackage(FPackageImport& Pkg);
	bool CreateSlot(FPackageImport& Pkg, int32 Index);
	void RegisterExisting(FPackageImport& Pkg);
	void SaveAll();
	void PostProgress(int32 Done, int32 Total, const FString& Current, bool bFinished, const FString& Error);
	UObject* FindInPackage(FPackageImport* Pkg, int32 ExportIndex, const FString& ObjectName);
};

/** Cooked "Outer:Name" / "Class'Outer:Name'" -> components. */
void ParseObjectName(const FString& ObjectName, FString& OutClass, TArray<FString>& OutPath);
