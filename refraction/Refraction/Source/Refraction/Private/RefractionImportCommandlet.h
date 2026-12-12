#pragma once

#include "Commandlets/Commandlet.h"
#include "RefractionImportCommandlet.generated.h"

/**
 * Headless import, for automation and testing:
 *   UnrealEditor-Cmd.exe Project.uproject -run=RefractionImport -paths=/Game/A;/Game/B [-depth=N]
 * Prism must be running with a profile loaded.
 */
/** The import the commandlet runs, with its parameters; also run in the editor by "Refraction.Import". */
int32 RefractionRunImport(const FString& Params);

UCLASS()
class URefractionImportCommandlet : public UCommandlet
{
	GENERATED_BODY()

public:
	URefractionImportCommandlet();
	virtual int32 Main(const FString& Params) override;
};
