// Copyright Epic Games, Inc. All Rights Reserved.

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Text;
using EpicGames.Core;
using EpicGames.UHT.Utils;
using EpicGames.UHT.Tables;
using EpicGames.UHT.Exporters.CodeGen;
using EpicGames.UHT.Types;
using UnrealBuildBase;
using UnrealBuildTool;

namespace Plugins.ClingRuntime.UEClingIncludePathsPlugin;

[UnrealHeaderTool]
class GeneratedCodeModifier
{
	[UhtExporter(Name = "UEClingIncludePathsPlugin", Description = "Modify the thunk function of UFUNCTION", Options = UhtExporterOptions.Default, ModuleName="ClingRuntime")]
	private static void ScriptGeneratorExporter(IUhtExportFactory Factory)
	{
		// Factory.Session.LogInfo("This is a log44");
		new GeneratedCodeModifier(Factory).Modify();
	}
	
	GeneratedCodeModifier(IUhtExportFactory inFactory)
	{
		Factory = inFactory;
	}

	void Modify()
	{
		string PluginRoot = Path.GetFullPath(Path.Combine(Factory.PluginModule!.BaseDirectory, "..", ".."));
		if (Factory.Session.Manifest != null)
		{
			// Launch UBT through the engine SDK even when the parent did not set DOTNET_ROOT.
			string ExportArgs = File.ReadAllText(Path.Combine(PluginRoot, "ExportModuleBuildInfos.bat"));
			string Result = UnrealBuildTool.Utils.RunLocalProcessAndReturnStdOut(
				Unreal.DotnetPath.FullName, $"\"{Unreal.UnrealBuildToolDllPath.FullName}\" {ExportArgs}",
				ExitCode: out int ExitCode, LogOutput: false);
			Factory.Session.LogInfo(Result);

			FileInfo Output = new FileInfo(Path.Combine(PluginRoot, "ModuleBuildInfos.json"));
			if (ExitCode != 0 || !Output.Exists || Output.Length == 0)
			{
				Factory.Session.LogError($"UECling JsonExport failed (exit {ExitCode}). Expected {Output.FullName}. See UBT output above.");
			}
		}
		
		// Create file of Generated Header Include Paths
		string GeneratedHeaderPathsFile = Path.Combine(PluginRoot, "GeneratedHeaderPaths.txt");
		List<string> GeneratedHeaderPaths = new List<string>();
#if UE_5_5_OR_LATER
		foreach (UhtModule package in Factory.Session.Modules)
#else
		foreach (UhtPackage package in Factory.Session.Packages)
#endif
		{
			GeneratedHeaderPaths.Add(package.Module.OutputDirectory);
		}
		File.WriteAllLines(GeneratedHeaderPathsFile,GeneratedHeaderPaths);
#if UE_5_5_OR_LATER
		ExportScriptTypeHeaders(PluginRoot);
#endif
#if UE_5_9_OR_LATER
		ExportScriptDependencies(PluginRoot);
#endif
	}

#if UE_5_9_OR_LATER
	// UHT can resolve types that never need a registered singleton in the
	// generated C++. In particular, track object pointers, Within, nested
	// container elements, and TInstancedStruct's argument explicitly.
	static IEnumerable<UhtHeaderFile> TypeDependencies(UhtType type)
	{
		if (type is UhtClass cls && cls.ClassWithin != null) yield return cls.ClassWithin.HeaderFile;
		if (type is UhtStruct st)
		{
			if (st.Super != null) yield return st.Super.HeaderFile;
			foreach (var b in st.Bases) yield return b.HeaderFile;
		}
		if (type is UhtProperty p)
		{
			foreach (var reference in p.EnumerateReferencedTypes())
				if (reference != null && reference is not UhtPackage) yield return reference.HeaderFile;
			if (p is UhtTemplateStructProperty wrapper) yield return wrapper.TemplateArgumentStruct.HeaderFile;
			if (p is UhtContainerBaseProperty container)
				foreach (var h in TypeDependencies(container.ValueProperty)) yield return h;
			if (p is UhtMapProperty map)
				foreach (var h in TypeDependencies(map.KeyProperty)) yield return h;
		}
		foreach (var child in type.Children)
			foreach (var h in TypeDependencies(child)) yield return h;
	}

	static IEnumerable<UhtHeaderFile> HeaderDependencies(UhtHeaderFile header)
	{
		const UhtSingletonTypeFlag kinds = UhtSingletonTypeFlag.Registered | UhtSingletonTypeFlag.Unregistered
			| UhtSingletonTypeFlag.ConstInit | UhtSingletonTypeFlag.Statics;
		foreach (var obj in header.References.InternalObjects.SortReferences(kinds)
			.Concat(header.References.ExternalObjects.SortReferences(kinds)))
			if (obj is not UhtPackage) yield return obj.HeaderFile;
		foreach (var field in header.References.ForwardDeclarations) yield return field.HeaderFile;
		foreach (var child in header.Children)
			foreach (var dependency in TypeDependencies(child)) yield return dependency;
	}

	void ExportScriptDependencies(string pluginRoot)
	{
		string? manifest = Factory.Session.ManifestFile?.MessageSource?.MessageFullFilePath;
		if (String.IsNullOrEmpty(manifest) || !File.Exists(manifest)) return;
		var headers = Factory.Session.HeaderFiles.OrderBy(h => h.FilePath, StringComparer.Ordinal).ToArray();
		var ids = headers.Select((h, id) => (h, id)).ToDictionary(pair => pair.h, pair => pair.id);
		var rows = new StringBuilder();
		string fingerprint = Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(File.ReadAllBytes(manifest)));
		rows.Append("UEClingUHT1\t").Append(fingerprint).Append('\t').Append(headers.Length).Append('\n');
		foreach (var h in headers)
		{
			var references = HeaderDependencies(h).Where(r => r != h).Select(r => ids[r]).Distinct().OrderBy(id => id);
			var names = h.Children.Select(t => t.SourceName).Distinct().OrderBy(t => t, StringComparer.Ordinal);
			rows.Append(h.FilePath).Append('\t').Append(String.Join("|", names)).Append('\t')
				.Append(String.Join(",", references)).Append('\n');
		}
		string output = Path.Combine(pluginRoot, "UEClingUhtDependencies.tsv");
		string content = rows.ToString();
		if (!File.Exists(output) || File.ReadAllText(output) != content)
		{
			File.WriteAllText(output, content, new UTF8Encoding(false));
		}
	}
#endif

#if UE_5_5_OR_LATER
	// One public header may declare many types. Keep collisions for the
	// editor to reject instead of guessing from the order of the modules.
	void ExportScriptTypeHeaders(string pluginRoot)
	{
		SortedSet<string> rows = new(StringComparer.Ordinal);
		foreach (UhtHeaderFile header in Factory.Session.HeaderFiles)
		{
			if (header.HeaderFileType is not (UhtHeaderFileType.Public or UhtHeaderFileType.Classes))
			{
				continue;
			}
			string include = header.IncludeFilePath.Replace('\\', '/');
			if (String.IsNullOrEmpty(include) || include.EndsWith("NoExportTypes.h", StringComparison.OrdinalIgnoreCase)
				|| Path.IsPathRooted(include) || include.Split('/').Contains(".."))
			{
				continue;
			}
			foreach (UhtType type in header.Children)
			{
				if (type is UhtClass or UhtScriptStruct or UhtEnum)
				{
					rows.Add($"{type.SourceName}\t{include}\t{header.Module.Module.Name}");
				}
			}
		}
		string output = Path.Combine(pluginRoot, "UEClingTypeHeaders.tsv");
		string content = String.Join("\n", rows) + "\n";
		if (!File.Exists(output) || File.ReadAllText(output) != content)
		{
			File.WriteAllText(output, content, new UTF8Encoding(false));
		}
	}
#endif

	void ModifyHeaderGenFile(UhtHeaderFile headerFile)
	{
		// Function Line Map Cache
		string[] allLines = {};
		Dictionary<string,int> lineIndices = new Dictionary<string,int>();
	
		string cppFilePath = Path.Combine(
#if UE_5_5_OR_LATER
			headerFile.Module.Module.OutputDirectory, 
#else
			headerFile.Package.Module.OutputDirectory,
#endif
			headerFile.FileNameWithoutExtension) + ".gen.cpp";
		Factory.Session.LogInfo(cppFilePath);
		Func<string, string, string, string> PARAM_PASSED_BY_REF = (string ParamName, string PropertyType, string ParamType)
			=> String.Format("\tuint64 {0}Temp;{2}& {0} = Stack.StepCompiledInRef<{1}, {2}>(&{0}Temp);", ParamName,
				PropertyType, ParamType);
		foreach (UhtType type in headerFile.Children)
		{
			UhtClass? classObj = (UhtClass?)type;
			if (classObj == null)
			{
				Factory.Session.LogInfo("  NotClass");
				continue;
			}

			foreach (UhtFunction function in classObj.Functions)
			{
				Factory.Session.LogInfo("  ", function.ToString());
				if (!function.MetaData.ContainsKey("BlueprintPtr"))
					continue;
				//Lazy Loading and Init .gen.cpp file
				if (allLines.Length == 0)
				{
					allLines = File.ReadAllLines(cppFilePath);
					for (int i = 0; i < allLines.Length; i++)
					{
						if (allLines[i].Contains("DEFINE_FUNCTION("))
						{
							int funcNameStart = allLines[i].IndexOf("::exec",15, StringComparison.CurrentCulture);
							if(funcNameStart==-1)
								Factory.Session.LogInfo("Failed to parse func");
							lineIndices.Add(allLines[i].Substring(funcNameStart+6, allLines[i].Length - 7 - funcNameStart),i);
						}
					}
				}
				if (allLines.Length == 0)
					Factory.Session.LogError("Failed to load .gen.cpp file!");					
					
				int lineIndex = lineIndices[function.CppImplName];
				Factory.Session.LogInfo("    ",lineIndex.ToString());
				lineIndex = lineIndex + 1;
				foreach (UhtType parameter in function.ParameterProperties.Span)
				{
					lineIndex++;
					UhtProperty? property = (UhtProperty?)parameter;
					if (property == null)
						continue;

					if (!property.MetaData.ContainsKey("Ptr"))
						continue;
					
					if (property.ArrayDimensions!=null)
					{
						//Static array with certain count
						// builder.AppendFunctionThunkParameterArrayType(this).Append(',');
						Factory.Session.LogError("Static Array Property is not supported");
						continue;
					}
					
					if (!property.PropertyFlags.HasAnyFlags(EPropertyFlags.OutParm))
						continue;
					
					bool pGetPassAsNoPtr = GetValue<bool>("PGetPassAsNoPtr", property);
					if (pGetPassAsNoPtr)
					{
						// builder.Append("_REF_NO_PTR");
						Factory.Session.LogError("REF_NO_PTR is not supported");
						continue;
					}
					
					
					using BorrowStringBuilder borrower = new(StringBuilderCache.Big);
					StringBuilder builder = borrower.StringBuilder;
					UhtPGetArgumentType argType = GetValue<UhtPGetArgumentType>("PGetTypeArgument", property);
					switch (argType)
					{
						case UhtPGetArgumentType.None:
							break;
						case UhtPGetArgumentType.EngineClass:
							builder.Append('F').Append(property.EngineClassName);
							break;
						case UhtPGetArgumentType.TypeText:
							builder.AppendPropertyText(property, UhtPropertyTextType.FunctionThunkParameterArgType);
							break;
					}

					string paramType = builder.ToString();
					builder.Clear();
					builder.AppendFunctionThunkParameterName(property);
					string paramName = builder.ToString();
					
					string? pGetMacroText = GetValue<string>("PGetMacroText", property);
					if (pGetMacroText == null)
					{
						Factory.Session.LogError("failed to get pGetMacroText");
						continue;
					}
					Factory.Session.LogInfo(pGetMacroText);

					switch (pGetMacroText)
					{
						case "STRUCT":   allLines[lineIndex] = PARAM_PASSED_BY_REF(paramName, "FStructProperty", paramType);break;
						case "PROPERTY": allLines[lineIndex] = PARAM_PASSED_BY_REF(paramName, paramType, paramType+"::TCppType");break;
						case "TARRAY":   allLines[lineIndex] = PARAM_PASSED_BY_REF(paramName, "FArrayProperty", "TArray<"+paramType+">");break;
						case "TMAP":     allLines[lineIndex] = PARAM_PASSED_BY_REF(paramName, "FMapProperty", "TMap<"+paramType+">");break;
						case "TSET":     allLines[lineIndex] = PARAM_PASSED_BY_REF(paramName, "FSetProperty", "TSet<"+paramType+">");break;
						case "ENUM":     allLines[lineIndex] = PARAM_PASSED_BY_REF(paramName, "FEnumProperty", paramType);break;
					}
				}
			}
		}
		if(allLines.Length>0)
			File.WriteAllLines(cppFilePath,allLines);
	}

    static T? GetValue<T>(string name, UhtProperty instance)
	{
		PropertyInfo? prop = instance.GetType().GetProperty(
			name,
			BindingFlags.Instance |BindingFlags.Public |BindingFlags.NonPublic
			|BindingFlags.GetProperty|BindingFlags.Static|BindingFlags.GetField);
		if (prop != null)
		{
			return (T?)prop.GetValue(instance);
		}
		return default;
	}
	
	private IUhtExportFactory Factory;
}

