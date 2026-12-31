// Optional private process. The stock UHT host and the installed engine
// never load this assembly. No script session survives a successful request.
using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;
using System.Text;
using System.Text.Json;
using EpicGames.Core;
using EpicGames.UHT.Tables;
using EpicGames.UHT.Utils;
using UnrealBuildBase;
using UnrealBuildTool.Modes;

internal static class ResidentUhtHost
{
    public static int Main(string[] args)
    {
        Console.InputEncoding = Console.OutputEncoding = new UTF8Encoding(false);
        // Keep UBT and all other managed/native dependencies in the engine.
        // The only private dependency lives next to this host.
        var resolver = new AssemblyDependencyResolver(args[2]);
        var context = AssemblyLoadContext.Default;
        context.Resolving += (loader, name) =>
            resolver.ResolveAssemblyToPath(name) is string path ? loader.LoadFromAssemblyPath(path) : null;
        context.ResolvingUnmanagedDll += (assembly, name) =>
            resolver.ResolveUnmanagedDllToPath(name) is string path ?
                System.Runtime.InteropServices.NativeLibrary.Load(path) : IntPtr.Zero;
        context.LoadFromAssemblyPath(Path.Combine(AppContext.BaseDirectory, "EpicGames.UHT.dll"));
        return Run(args[0]);
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int Run(string project)
    {
        var logger = new NativeUhtHost();
        var options = new CommandLineArguments(Array.Empty<string>());
        var tables = new UhtTables();
        var config = new UhtConfigImpl(options);
        string directory = Path.GetDirectoryName(project)!;
        config.ProjectSpecificConfigs(directory);

        UhtSession Make(ScriptInputs files) => new(logger)
        {
            Tables = tables, Config = config, FileManager = files,
            EngineDirectory = Unreal.EngineDirectory.FullName, ProjectFile = project,
            ProjectDirectory = directory, GoWide = Environment.ProcessorCount > 1
        };
        UhtSession? seed = null;
        string? seedKey = null;
        string? request;
        while ((request = Console.ReadLine()) != null)
        {
            var watch = Stopwatch.StartNew();
            try
            {
                // Digests are whitespace-free. The manifest path may contain spaces.
                string[] parts = request.Split(' ', 3);
                string key = parts[0], expected = parts[1], manifest = parts[2];
                bool reuse = seed != null && seedKey == key;
                if (!reuse)
                {
                    string native = Path.ChangeExtension(manifest, ".native.uhtmanifest");
                    var inputs = new ScriptInputs();
                    seed = Make(inputs);
                    seed.Run(native, options);
                    if (!seed.CanSeed || !inputs.Reads.TryRemove(native, out var hash) ||
                        !string.Equals(hash, expected, StringComparison.OrdinalIgnoreCase) ||
                        seed.HeaderFiles.Count != inputs.Reads.Count)
                        throw new InvalidDataException("Native UHT inputs could not be isolated");
                    seedKey = key;
                }

                var files = new ScriptInputs();
                var session = Make(files);
                session.SeedFrom(seed!);
                session.Run(manifest, options);
                session.LogMessages();
                if (session.HasErrors)
                {
                    // Re-run diagnostics with the stock host. A user typo
                    // must not permanently disable the accelerator.
                    seed = null;
                    seedKey = null;
                    UhtSession.FreeReturnedContexts();
                    Console.WriteLine("UECLING_UHT_RESULT 1 0 0 0");
                    continue;
                }
                // Return the digests of the exact bytes originally decoded by
                // the seed, including on every reuse. The owner checks them
                // against its current native snapshot and again before use.
                if (seed!.FileManager is not ScriptInputs inherited)
                    throw new InvalidDataException("The native UHT session lost its read receipts");
                foreach (var item in inherited.Reads)
                    if (files.Reads.GetOrAdd(item.Key, item.Value) != item.Value)
                        throw new InvalidDataException("An inherited native header changed");
                File.WriteAllBytes(Path.ChangeExtension(manifest, ".reads.json"),
                    JsonSerializer.SerializeToUtf8Bytes(files.Reads));
                UhtSession.FreeReturnedContexts();
                Console.WriteLine($"UECLING_SEED {(reuse ? "hit" : "built")} {seed.HeaderFiles.Count}");
                Console.WriteLine(FormattableString.Invariant(
                    $"UECLING_UHT_RESULT 0 {watch.Elapsed.TotalMilliseconds:F3} {session.HeaderFiles.Count} {session.FilesWritten.Count}"));
            }
            catch (Exception ex)
            {
                Console.WriteLine(ex);
                Console.WriteLine("UECLING_UHT_RESULT 2 0 0 0");
                return 2;
            }
        }
        return 0;
    }
}
