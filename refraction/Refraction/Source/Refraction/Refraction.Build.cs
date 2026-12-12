using UnrealBuildTool;

public class Refraction : ModuleRules
{
	public Refraction(ReadOnlyTargetRules Target) : base(Target)
	{
		// Private PCH so the definition below applies to engine headers too.
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PrivatePCHHeaderFile = "Private/RefractionPCH.h";
		// MSVC 14.4x+ rejects UE 5.4's use of the clang-only __has_feature in preprocessor checks.
		// Clang has it built in, and redefining it there breaks the build (Mac, Linux, clang-cl).
		if (Target.Platform == UnrealTargetPlatform.Win64 && Target.WindowsPlatform.Compiler.IsMSVC())
		{
			PrivateDefinitions.Add("__has_feature(x)=0");
		}
		bUseUnity = true;

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"Core", "CoreUObject", "Engine", "UnrealEd", "Foliage", "BSPUtils", "Slate", "SlateCore", "InputCore",
			"ToolMenus", "ContentBrowser", "ContentBrowserData", "AssetRegistry", "AssetTools", "EditorFramework",
			"Sockets", "Networking", "Projects", "TargetPlatform",
			"MeshDescription", "StaticMeshDescription", "SkeletalMeshDescription", "MeshUtilitiesCommon",
			"RenderCore", "RHI", "PhysicsCore", "PhysicsUtilities",
			"AnimationCore", "AnimGraph", "AnimGraphRuntime", "AnimationDataController", "AnimationBlueprintLibrary",
			"BlueprintGraph", "Kismet", "KismetCompiler", "GraphEditor",
			"UMG", "UMGEditor",
			"AudioEditor", "AudioExtensions",
			"MaterialEditor",
			"GameplayTags",
			"AIModule", "AIGraph", "BehaviorTreeEditor",
			"MovieScene", "MovieSceneTracks", "LevelSequence", "TemplateSequence",
			"Niagara", "NiagaraCore", "NiagaraEditor",
			"MetasoundEngine", "MetasoundFrontend", "MetasoundEditor",
			"ControlRig", "ControlRigDeveloper", "ControlRigEditor", "RigVM", "RigVMDeveloper",
			"Landscape", "Foliage",
			"Json",
			"libOpus",
		});
	}
}
