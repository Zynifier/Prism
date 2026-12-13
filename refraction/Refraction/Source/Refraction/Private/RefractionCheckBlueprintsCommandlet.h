#pragma once

#include "Commandlets/Commandlet.h"
#include "RefractionCheckBlueprintsCommandlet.generated.h"

/**
 * Loads and compiles every Blueprint under a content folder and reports the ones that fail:
 *   UnrealEditor-Cmd.exe Project.uproject -run=RefractionCheckBlueprints -report=<file> [-root=/Game;/Game/Other] [-max=300] [-list=<file of package paths>] [-graphs]
 * One JSON line per Blueprint goes to the report as it is checked, and a line naming the
 * Blueprint goes in before it loads, so a run that crashes shows which one did it. A run stops
 * after -max Blueprints; run again with the same report and it carries on after the last one
 * checked, skipping one that crashed.
 */
UCLASS()
class URefractionCheckBlueprintsCommandlet : public UCommandlet
{
	GENERATED_BODY()

public:
	URefractionCheckBlueprintsCommandlet();
	virtual int32 Main(const FString& Params) override;
};
