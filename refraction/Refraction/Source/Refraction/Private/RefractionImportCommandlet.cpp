#include "RefractionImportCommandlet.h"
#include "ImportSession.h"

URefractionImportCommandlet::URefractionImportCommandlet()
{
	IsClient = false;
	IsEditor = true;
	IsServer = false;
	LogToConsole = true;
}

int32 URefractionImportCommandlet::Main(const FString& Params)
{
	FString PathList;
	FParse::Value(*Params, TEXT("paths="), PathList, false);
	int32 Depth = -1;
	FParse::Value(*Params, TEXT("depth="), Depth);

	TArray<FString> Paths;
	PathList.TrimQuotes().ParseIntoArray(Paths, TEXT(";"), true);
	if (Paths.Num() == 0)
	{
		UE_LOG(LogTemp, Error, TEXT("Refraction: pass -paths=/Game/A;/Game/B"));
		return 1;
	}

	FImportSession Session;
	FString Error;
	if (Depth < 0)
	{
		FRefractionSettings S;
		Depth = S.Load(Error) && S.bImportReferences ? FMath::Max(1, S.ReferenceDepth) : 0;
	}
	const bool bOk = Session.Run(Paths, Depth, 0, Error);
	const FImportReport& R = Session.Report;
	UE_LOG(LogTemp, Display, TEXT("Refraction: imported=%d skipped=%d failed=%d unplaced=%d warnings=%d"),
		R.Imported, R.Skipped, R.Failed.Num(), R.Unplaced, R.Warnings.Num());
	for (const TPair<FString, FString>& F : R.Failed) UE_LOG(LogTemp, Warning, TEXT("Refraction failed: %s: %s"), *F.Key, *F.Value);
	TArray<FString> Unplaced = R.UnplacedNames.Array();
	Unplaced.Sort();
	for (const FString& U : Unplaced) UE_LOG(LogTemp, Display, TEXT("Refraction unplaced: %s"), *U);
	if (!bOk) UE_LOG(LogTemp, Error, TEXT("Refraction: %s"), *Error);
	return bOk && R.Failed.Num() == 0 ? 0 : 1;
}
