// Copyright Epic Games, Inc. All Rights Reserved.

using UnrealBuildTool;
using System.Reflection;
using System.Collections.Generic;
using System.IO;

public class ClingRuntime : ModuleRules
{
	public ClingRuntime(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;
		if (Target.Platform == UnrealTargetPlatform.Win64 && Target.WindowsPlatform.StructMemberAlignment is int Alignment)
		{
			PrivateDefinitions.Add($"UECLING_WIN64_STRUCT_MEMBER_ALIGNMENT={Alignment}");
		}
	
		// Let UBT export GlobalDefines of build
		var Field = Target.GetType().GetField("Inner",BindingFlags.Instance|BindingFlags.NonPublic);
		TargetRules TargetInner = (TargetRules) Field.GetValue(Target);
		TargetInner.ExportPublicHeader = Path.GetFullPath(Path.Combine(ModuleDirectory, "..", "BuildGlobalDefines.h"));
		
		// Defer JsonExport to UHT. Running UBT here would recursively evaluate these rules.
		string JsonFile = Path.Combine(ModuleDirectory,"..","..","ModuleBuildInfos.json");
		File.WriteAllText(Path.Combine(ModuleDirectory,"..","..","ExportModuleBuildInfos.bat"),
		Utils.FormatCommandLine(new List<string>(new string[]
		{
			Target.Name,Target.Platform.ToString(),Target.Configuration.ToString(),"-Mode=JsonExport","-Project="+Target.ProjectFile,"-NoMutex","-OutputFile="+JsonFile
		}))
        );
		
		PublicIncludePaths.AddRange(
			new string[] {
				// ... add public include paths required here ...
			}
			);
		
		PrivateIncludePaths.AddRange(
			new string[] {
				// ... add other private include paths required here ...
			}
			);
			
		
		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"ClingLibrary",
				"Projects",
				"Engine",
				"CoreUObject",
				"StructUtils"
				// ... add other public dependencies that you statically link with here ...
			}
			);
		
		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"Engine",
				"DeveloperSettings",
				"Json",
				"JsonUtilities"
				// ... add private dependencies that you statically link with here ...	
			}
			);
		
		if (Target.bBuildEditor)
		{
			PrivateDependencyModuleNames.AddRange(
				new string[]
				{
					"ClingSourceAccess",
					"DirectoryWatcher"
				}
			);
		}
		
		
		DynamicallyLoadedModuleNames.AddRange(
			new string[]
			{
				// ... add any modules that your module loads dynamically here ...
			}
			);
	}
}
