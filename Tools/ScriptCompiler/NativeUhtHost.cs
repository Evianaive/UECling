// Compiled on demand with the Editor's own SDK and managed assemblies.
// One worker per script service. Never retain a UhtSession across requests.
using System;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using EpicGames.Core;
using EpicGames.UHT.Tables;
using EpicGames.UHT.Utils;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;
using UnrealBuildTool.Modes;

// Bind the result to the bytes actually decoded, even if a save was
// undone before UHT returned. One instance belongs to a single UhtSession.
internal sealed class ScriptInputs : IUhtFileManager
{
    readonly UhtStdFileManager output = new();
    public readonly ConcurrentDictionary<string, string> Reads = new(StringComparer.OrdinalIgnoreCase);
    public bool ReadSource(string path, out UhtSourceFragment fragment)
    {
        fragment = default;
        try
        {
            byte[] bytes = File.ReadAllBytes(path);
            string digest = Convert.ToHexString(SHA256.HashData(bytes));
            if (Reads.GetOrAdd(Path.GetFullPath(path), digest) != digest)
                return false;
            Encoding encoding = FileUtils.GetEncoding(bytes, out int skip);
            fragment = new UhtSourceFragment { FilePath = path, LineNumber = 0,
                Data = new StringView(encoding.GetString(bytes.AsSpan(skip)).AsMemory()) };
            return true;
        }
        catch (IOException) { return false; }
        catch (UnauthorizedAccessException) { return false; }
    }

    public string GetFullFilePath(string path) => output.GetFullFilePath(path);
    public bool ReadOutput(string path, out UhtPoolBuffer<char> data) => output.ReadOutput(path, out data);
    public bool WriteOutput(string path, ReadOnlySpan<char> data) => output.WriteOutput(path, data);
    public bool RenameOutput(string src, string dst) => output.RenameOutput(src, dst);
}

internal sealed class NativeUhtHost : ILogger
{
    public bool IsEnabled(LogLevel level) => level >= LogLevel.Information;
    public IDisposable? BeginScope<TState>(TState state) where TState : notnull => null;
    public void Log<TState>(LogLevel level, EventId id, TState state, Exception? error,
        Func<TState, Exception?, string> formatter)
    {
        if (IsEnabled(level))
            Console.WriteLine(formatter(state, error));
    }

    public static int Main(string[] args)
    {
        Console.InputEncoding = Console.OutputEncoding = new UTF8Encoding(false);
        var logger = new NativeUhtHost();
        string project = args[0];
        string directory = Path.GetDirectoryName(project)!;
        var options = new CommandLineArguments(Array.Empty<string>());
        var tables = new UhtTables();
        var config = new UhtConfigImpl(options);
        config.ProjectSpecificConfigs(directory);
        // Use UE's parallel header walks inside a fresh session. The launcher
        // caps Environment.ProcessorCount and the requests themselves stay serial.
        bool parallel = Environment.ProcessorCount > 1 &&
            Environment.GetEnvironmentVariable("UECLING_SERIAL_BUILD") != "1";
        string? manifest;
        while ((manifest = Console.ReadLine()) != null)
        {
            var watch = Stopwatch.StartNew();
            var files = new ScriptInputs();
            var session = new UhtSession(logger)
            {
                Tables = tables, Config = config, FileManager = files,
                EngineDirectory = Unreal.EngineDirectory.FullName,
                ProjectFile = project, ProjectDirectory = directory, GoWide = parallel
            };
            session.Run(manifest, options);
            session.LogMessages();
            // A failed deserialization can leave WasCached set. Never attest
            // such a session, even if UHT reports no diagnostic.
            var cached = session.HeaderFiles.Where(h => h.WasCached).Select(h => Path.GetFullPath(h.FilePath)).ToArray();
            bool cacheFailed = session.FilesCacheReadErrors.Count != 0 || cached.Length != session.FilesCacheRead.Count;
            if (!session.HasErrors)
            {
                File.WriteAllBytes(Path.ChangeExtension(manifest, ".reads.json"),
                    JsonSerializer.SerializeToUtf8Bytes(files.Reads));
                File.WriteAllBytes(Path.ChangeExtension(manifest, ".cached.json"),
                    JsonSerializer.SerializeToUtf8Bytes(cached));
            }
            Console.WriteLine(FormattableString.Invariant(
                $"UECLING_UHT_RESULT {(cacheFailed ? 2 : session.HasErrors ? 1 : 0)} {watch.Elapsed.TotalMilliseconds:F3} {session.HeaderFiles.Count} {session.FilesWritten.Count}"));
        }
        return 0;
    }
}
