// Private extension of the verified UE 5.9 UHT sources in the project's build cache.
using System;
using System.Collections.Generic;
using System.Linq;
using EpicGames.UHT.Types;
using EpicGames.UHT.Exporters.CodeGen;
[assembly: System.Reflection.AssemblyVersion("5.8.0.0")]

namespace EpicGames.UHT.Utils;
public partial class UhtSession
{
    // Only after all internal workers finished. This host serializes requests.
    public static void FreeReturnedContexts()
    {
        UhtInstanceCache<EpicGames.UHT.Parsers.UhtPropertySpecifierContext>.DiscardReturned();
        UhtInstanceCache<UhtPropertySettings>.DiscardReturned();
    }
    internal UhtSession? Resident { get; private set; }
    internal UhtCodeGenerator? CachedGenerator { get; set; }
    internal IEnumerable<UhtModule> WorkModules => Resident == null ? Modules : _modules.Skip(Resident.Modules.Count);
    internal IReadOnlyList<UhtHeaderFile> WorkHeaders => Resident == null ? _headerFiles :
        _headerFiles.GetRange(Resident.HeaderFiles.Count, _headerFiles.Count - Resident.HeaderFiles.Count);
    public bool CanSeed => Resident == null && CachedGenerator != null && !HasErrors &&
        Modules.Count > 0 && FilesWritten.Count == 0;
    public void SeedFrom(UhtSession r)
    {
        if (!r.CanSeed || Resident != null || Modules.Count != 0 || Tables != r.Tables || Config != r.Config)
            throw new InvalidOperationException("Cannot attach resident.");
        Resident = r;
        _modules.AddRange(r.Modules);
        _headerFiles.AddRange(r.HeaderFiles);
        foreach (var kv in r._headerFileDictionary) _headerFileDictionary.Add(kv.Key,kv.Value);
        _typeCounter.Seed(r._typeCounter);
        _headerFileTypeCount.Seed(r._headerFileTypeCount);
        _packageTypeCount.Seed(r._packageTypeCount);
        _objectTypeCount.Seed(r._objectTypeCount);
        _namespaces.Clear();
        GlobalNamespace = r.GlobalNamespace;
        foreach (var kv in r._namespaces) _namespaces.TryAdd(kv.Key,kv.Value);
        foreach (var kv in r._fullEnumValueLookup) _fullEnumValueLookup.Add(kv.Key,kv.Value);
        foreach (var kv in r._shortEnumValueLookup) _shortEnumValueLookup.Add(kv.Key,kv.Value);
        _scriptStructsValidForNet.UnionWith(r._scriptStructsValidForNet);
        NoExportTypesHeader = r.NoExportTypesHeader;
    }
}
