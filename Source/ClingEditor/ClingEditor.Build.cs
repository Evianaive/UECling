using UnrealBuildTool;

public class ClingEditor : ModuleRules
{
    public ClingEditor(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;

        // Optional code editors register a versioned feature at runtime.
        PublicDependencyModuleNames.AddRange(
            new string[]
            {
                "Core", "CodeEditor"
            }
        );

        PrivateDependencyModuleNames.AddRange(
            new string[]
            {
                "CoreUObject",
                "Engine",
                "Slate",
                "SlateCore",
                "ClingRuntime",
                "UnrealEd",
                "AssetRegistry",
                "AssetTools",
                "Json",
                "EngineSettings",
                "PropertyEditor",
                "Projects",
                "ClingLibrary",
                "DeveloperSettings", 
                "ClingKismet",
                "ClingScript",
                "InputCore",
                "ClingSourceAccess",
                "StructUtils", 
                "StructUtilsEditor", 
                "OutputLog",
                "ToolMenus",
                "ContentBrowserData"
            }
        );
    }
}
