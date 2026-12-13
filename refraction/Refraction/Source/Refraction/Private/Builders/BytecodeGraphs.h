// Blueprint graphs rebuilt from compiled Kismet bytecode.

#pragma once

#include "ImportSession.h"

class UBlueprint;
class UEdGraphNode;

class UAnimGraphNode_Base;

namespace RefractionGraphs
{
	/** Whether a compiled function is an event: a stub that enters the event graph's script. */
	bool IsEventStub(FRJ FunctionJson);
	/** Update, finished and event functions of a timeline; made by the timeline's node, not rebuilt. */
	bool IsTimelineCallback(const FString& Name);

	/**
	 * Turns the compiled script of every function and of the event graph back into
	 * blueprint nodes. Needs the blueprint compiled once (so its own functions and
	 * components exist as class members). For an Animation Blueprint, `AnimNodes` (cooked node
	 * member -> rebuilt editor node) lets the functions computing node inputs be wired to the
	 * nodes' pins. Returns every node it placed.
	 */
	TArray<UEdGraphNode*> Rebuild(FBuildContext& Ctx, UBlueprint* BP, const TMap<FString, UAnimGraphNode_Base*>& AnimNodes = {});

	/**
	 * Compiles the blueprint and takes out rebuilt nodes the compiler rejects, keeping
	 * the execution flow through them. When the graphs still don't compile, every
	 * rebuilt node is removed so the blueprint keeps working with its signatures.
	 */
	void CompileAndPrune(FBuildContext& Ctx, UBlueprint* BP, TArray<UEdGraphNode*>& Created);
}
