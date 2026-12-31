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
                "Core",
                // Public settings and syntax styles expose these UE types.
                "CoreUObject",
                "DeveloperSettings",
                "Slate",
                "SlateCore"
            }
        );

        PrivateDependencyModuleNames.AddRange(
            new string[]
            {
                "Engine",
                "ClingRuntime",
                "UnrealEd",
                "EditorSubsystem",
                "ApplicationCore",
                "AssetRegistry",
                "AssetTools",
                "Json",
                "EngineSettings",
                "PropertyEditor",
                "Projects",
                "ClingLibrary",
                "ClingKismet",
                "ClassViewer",
                "BlueprintEditorLibrary",
                "Kismet",
                "KismetWidgets",
                "KismetCompiler",
                "UMG",
                "UMGEditor",
                "SubobjectEditor",
                "SubobjectDataInterface",
                "BlueprintGraph",
                "GraphEditor",
                "ClingScript",
                "InputCore",
                "ClingSourceAccess",
                "StructUtils", 
                "StructUtilsEditor", 
                "OutputLog",
                "ToolMenus",
                "ContentBrowser",
                "ContentBrowserData"
            }
        );
    }
}
