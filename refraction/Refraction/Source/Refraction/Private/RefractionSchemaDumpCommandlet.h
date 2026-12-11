#pragma once

#include "Commandlets/Commandlet.h"
#include "RefractionSchemaDumpCommandlet.generated.h"

/**
 * Writes this editor's layout of every class and struct for Prism:
 *   UnrealEditor-Cmd.exe Project.uproject -run=RefractionSchemaDump -out=EngineSchema-5.4.json
 * Prism completes game mappings that lack editor-only properties from it, so
 * editor-saved data (UEFN companions) reads into the right properties when no
 * editor binary is there to generate editor mappings from.
 */
UCLASS()
class URefractionSchemaDumpCommandlet : public UCommandlet
{
	GENERATED_BODY()

public:
	URefractionSchemaDumpCommandlet();
	virtual int32 Main(const FString& Params) override;
};
