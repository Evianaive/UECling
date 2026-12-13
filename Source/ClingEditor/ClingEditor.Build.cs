using System;
using System.IO;
using System.Linq;
using UnrealBuildTool;

public class ClingEditor : ModuleRules
{
    public ClingEditor(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;

        // Only the project-local plugin with the hosted document API is compatible.
        // Projects without it keep the original Slate editor and no link dependency.
        bool WithCppEditor = Target.Platform == UnrealTargetPlatform.Win64 && Target.ProjectFile != null
            && !Target.DisablePlugins.Contains("UECppEditor", StringComparer.OrdinalIgnoreCase)
            && File.Exists(Path.Combine(Target.ProjectFile.Directory.FullName, "Plugins", "UECppEditor",
                "Source", "CppEditorSlate", "Public", "CppEditorHost.h"))
            && !(ProjectDescriptor.FromFile(Target.ProjectFile).Plugins?.Any(p =>
                p.Name.Equals("UECppEditor", StringComparison.OrdinalIgnoreCase) && !p.bEnabled) ?? false);
        PrivateDefinitions.Add("WITH_UECLING_CPP_EDITOR=" + (WithCppEditor ? "1" : "0"));
        if (WithCppEditor)
        {
            PrivateDependencyModuleNames.Add("CppEditorSlate");
        }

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
