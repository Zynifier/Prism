// Blueprint graphs rebuilt from compiled Kismet bytecode.

#pragma once

#include "ImportSession.h"

class UBlueprint;
class UEdGraphNode;

namespace RefractionGraphs
{
	/** Whether a compiled function is an event: a stub that enters the event graph's script. */
	bool IsEventStub(FRJ FunctionJson);

	/**
	 * Turns the compiled script of every function and of the event graph back into
	 * blueprint nodes. Needs the blueprint compiled once (so its own functions and
	 * components exist as class members). Returns every node it placed.
	 */
	TArray<UEdGraphNode*> Rebuild(FBuildContext& Ctx, UBlueprint* BP);

	/**
	 * Compiles the blueprint and takes out rebuilt nodes the compiler rejects, keeping
	 * the execution flow through them. When the graphs still don't compile, every
	 * rebuilt node is removed so the blueprint keeps working with its signatures.
	 */
	void CompileAndPrune(FBuildContext& Ctx, UBlueprint* BP, TArray<UEdGraphNode*>& Created);
}
