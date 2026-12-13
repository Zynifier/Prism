// Animation Blueprint graphs rebuilt from the compiled class.

#pragma once

#include "ImportSession.h"

class UAnimBlueprint;

class UAnimGraphNode_Base;

namespace RefractionAnim
{
	/** Whether a cooked class member is compiler output of the anim graph (node data, folded data, extensions). */
	bool IsCompiledMember(const FString& Name, FRJ Property = FRJ());

	/** Whether a cooked function is compiler output of the anim graph rather than a user function. */
	bool IsCompiledFunction(FBuildContext& Ctx, const FString& Name);

	/**
	 * Rebuilds the anim graph, its state machines, cached poses and the variable bindings of
	 * node inputs from the compiled node data. Needs the blueprint compiled once, so its own
	 * variables exist as class members. Returns the rebuilt editor node of each cooked node
	 * member, so the inputs computed by blueprint logic can be wired to them afterwards.
	 */
	TMap<FString, UAnimGraphNode_Base*> Rebuild(FBuildContext& Ctx, UAnimBlueprint* BP);
}
