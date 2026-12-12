#pragma once

#include "RefractionJson.h"

class UControlRigBlueprint;
struct FBuildContext;

namespace RefractionRig
{
	/** Rebuild the editable model from the cooked VM's operands and control-flow ranges. */
	void RestoreGraph(FBuildContext& Ctx, UControlRigBlueprint& Blueprint, FRJ VM);
}
