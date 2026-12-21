#pragma once

#include "Commandlets/Commandlet.h"
#include "RefractionCheckAnimsCommandlet.generated.h"

/**
 * Plays animation assets the way the animation editor previews them, without a window:
 *   UnrealEditor-Cmd Project.uproject -run=RefractionCheckAnims -report=<file> (-list=<file of object paths> | -root=/Game) [-max=N]
 * One JSON line per asset: how far the preview's bones move over two seconds, the preview time,
 * how far the source data moves, and for montages their slots, segments and sections.
 */
UCLASS()
class URefractionCheckAnimsCommandlet : public UCommandlet
{
	GENERATED_BODY()

public:
	URefractionCheckAnimsCommandlet();
	virtual int32 Main(const FString& Params) override;
};
