"""Restrict a disposable UHT pass to the current target's reflected types.

The index is produced by the plugin's UHT exporter, never by inspecting the
compiled code or adding includes. It can only select existing manifest paths.
"""
from functools import lru_cache
from pathlib import Path
import re

from TypedReflectionDiscovery import _tokens
from EditorTargetPaths import remap_path


FIELDS = ("ClassesHeaders", "PublicHeaders", "PrivateHeaders", "InternalHeaders")
INDEX = "UEClingUhtDependencies.tsv"


def _id(name):
    return name.replace("\\", "/").casefold()


class NativeTypes:
    def __init__(self, text, fingerprint, move=None):
        lines = iter(text.splitlines())
        magic, stamp, size = next(lines, "").split("\t")
        if magic != "UEClingUHT1" or stamp.lower() != fingerprint.lower():
            raise ValueError("UHT manifest changed")
        self.files = []
        self.edges = []
        self.types = {}
        for i, row in enumerate(lines):
            name, types, deps = row.split("\t")
            self.files.append(_id(remap_path(name, move)))
            self.edges.append(tuple(int(d) for d in deps.split(",")) if deps else ())
            for spelling in types.split("|"):
                if spelling:
                    self.types.setdefault(spelling, []).append(i)
        self.file_set = set(self.files)
        if (not self.files or len(self.files) != int(size) or len(self.file_set) != len(self.files)
                or any(d < 0 or d >= len(self.files) for edges in self.edges for d in edges)):
            raise ValueError("Incomplete UHT dependency index")

    def select(self, source, modules):
        # Use actual declaration names. Merely including UserWidget.h does
        # not make every widget declaration relevant to a UObject script.
        names = {t.text for t in _tokens(source) if t.kind == "identifier"}
        for within in re.findall(r"\bWithin\s*=\s*(\w+)", source):
            names.update(("U" + within, "A" + within))
        pending = [i for name in names for i in self.types.get(name, ())]
        selected = set()
        while pending:
            i = pending.pop()
            if i not in selected:
                selected.add(i)
                pending.extend(self.edges[i])
        required = {self.files[i] for i in selected}
        available = set()
        filtered = []
        for m in modules:
            core = m["Name"] == "CoreUObject"
            paths = {}
            for field in FIELDS:
                keep = []
                for path in m.get(field, ()):
                    file_id = _id(path)
                    available.add(file_id)
                    if core or file_id in required:
                        keep.append(path)
                paths[field] = keep
            if any(paths.values()):
                filtered.append(dict(m, **paths))
        # UHT ignores some manifest entries, but every indexed file must
        # belong to this very target, including project and plugin modules.
        if not self.file_set.issubset(available) or not any(m["Name"] == "CoreUObject" for m in filtered):
            raise ValueError("Header inventory does not match the target")
        return filtered

    def missing_only(self, header, log):
        """A direct unknown type absent from the full index cannot be fixed by widening.

        Any dependency error, alias, nested type, or different diagnostic needs
        the unfiltered pass. Only handle exact UE names in the authored header.
        """
        found = False
        for line in log.read_text(encoding="utf-8", errors="replace").splitlines():
            if "error:" not in line.lower():
                continue
            match = re.fullmatch(r"(.+?)\(\d+(?:,\d+)?\): Error: Unable to find [^:\n]+ with name '([AUFEI][A-Z]\w*)'", line)
            if not match or _id(match[1]) != _id(str(header)):
                return False
            name = match[2]
            if name in self.types or name[1:] in self.types:
                return False
            found = True
        return found


@lru_cache(maxsize=1)
def load(path: Path, index_digest: str, manifest_digest: str, move=()):
    # The build already fingerprints both inputs. Reuse the parsed index
    # across requests in the same service, but never across a target change.
    import hashlib
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != index_digest:
        raise ValueError("UHT index changed while planning")
    return NativeTypes(data.decode("utf-8-sig"), manifest_digest, move)
