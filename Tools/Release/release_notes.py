# Copyright 2027 Evianaive
# SPDX-License-Identifier: Apache-2.0
"""Render a GitHub release locally. This command never authenticates or publishes."""
from __future__ import annotations

import argparse
import hashlib
import json
import re
from pathlib import Path
from urllib.parse import urlsplit
from zipfile import ZipFile

REPO = "https://github.com/Evianaive/UECling"
SUMS = "SHA256SUMS.txt"
SDK = "clangCppInterOp.zip"
DEMO = "cling-demo.zip"
TOOLCHAIN = "Source/ThirdParty/ClingLibrary/LLVM/"
MANIFEST = TOOLCHAIN + "binary-manifest.json"
SDK_NOTES = TOOLCHAIN + "README-clangCppInterOp.txt"
BIN = TOOLCHAIN + "bin/RelWithDebInfo/"
CLICE = "Plugins/UECppEditor/Binaries/ThirdParty/clice/bin/clice.exe"

# Fixed display order, regardless of how the author groups the input.
SECTIONS = {
    "added": ("Added", "新增"),
    "fixed": ("Fixed", "修复"),
    "changed": ("Changed", "变更"),
    "removed": ("Removed", "移除"),
    "performance": ("Performance", "性能"),
}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def line(s, key):
    require(isinstance(s, str) and s == s.strip() and s and len(s.splitlines()) == 1, f"Invalid {key}")
    require(not re.search(r"<\s*/?\s*(?:details|summary|script|iframe)\b", s, re.I), f"Unexpected HTML in {key}")
    return s


def bilingual(item, key):
    require(isinstance(item, dict) and set(item) == {"en", "zh"}, f"Expected en and zh for {key}")
    for locale, value in item.items():
        line(value, f"{key}.{locale}")
        require("/releases/download/" not in value, "Keep attachment links in GitHub Assets")


def validate(spec):
    tag = line(spec["tag"], "tag")
    require(re.fullmatch(r"[\w.-]+", tag, re.ASCII) and ".." not in tag, "Invalid release tag")
    require(re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9. -]*", line(spec["version"], "version")), "Invalid version")
    require(re.fullmatch(r"\d+(\.\d+){0,2}", spec["llvm"]), "Invalid LLVM version")
    require(spec["stage"] in ("Preview", "Release candidate", "Stable", "Archive"), "Invalid release stage")
    archives = spec["stage"] == "Archive"
    names = spec["assets"]
    require(isinstance(names, list) and names and len(set(names)) == len(names), "Missing or duplicate assets")
    if archives:
        require(names == [DEMO] or names == [SDK], "Historical releases need exactly one original archive")
        require(re.fullmatch(r"[0-9a-f]{64}", spec["sha256"]), "Missing archive SHA-256")
    else:
        ue = spec["ue"]
        require(re.fullmatch(r"\d+\.\d+(\.\d+)?", ue), "Invalid UE version")
        base, bundle = package_names(ue)
        require({base, SDK, SUMS} <= set(names) <= {base, bundle, SDK, SUMS}, "Missing, mismatched or unlisted packages")
    changes = spec.get("changes")
    require(isinstance(changes, dict), "Group bilingual changes by category as shown in example.json")
    require(not changes.keys() - SECTIONS.keys(), "Unknown change category")
    for key, items in changes.items():
        require(isinstance(items, list), f"Expected a list for {key}")
        for i, item in enumerate(items):
            bilingual(item, f"{key}[{i}]")
    require(any(changes.values()), "Describe at least one change")
    if "measurement" in spec:
        require(changes.get("performance"), "Measurement needs a performance entry")
        bilingual(spec["measurement"], "measurement")
    if "upgrade" in spec:
        bilingual(spec["upgrade"], "upgrade")
    for link in spec.get("links", []):
        require(not re.search(r"[\[\]]", line(link["label"], "link label")), "Invalid link label")
        url = urlsplit(line(link["url"], "link target"))
        require(url.scheme == "https" and url.netloc == "github.com" and
                not re.search(r"[\s()<>]", link["url"]), "Links must use HTTPS on github.com")
        require("/releases/download/" not in url.path, "Keep attachment links in GitHub Assets")


def package_names(ue):
    return f"UECling-UE{ue}-Win64.zip", f"UECling-UECppEditor-clice-UE{ue}-Win64.zip"


def stream_digest(f):
    hasher = hashlib.sha256()
    for block in iter(lambda: f.read(1024 * 1024), b""):
        hasher.update(block)
    return hasher.hexdigest()


def digest(path):
    with path.open("rb") as f:
        return stream_digest(f)


def verify_contents(spec, tables):
    """Verify even when every ZIP has a valid checksum but belongs to a different SDK build."""
    base, bundle = package_names(spec["ue"])
    require(set(tables) == set(spec["assets"]) - {SUMS}, "Missing package inventory")
    plugin, kit = tables[base], tables[SDK]
    require("UECling/UECling.uplugin" in plugin and all(p.startswith("UECling/") for p in plugin),
            "Expected the UECling folder")
    for filename in ("clangCppInterOp.dll", "UEClingScriptCompiler.exe"):
        require(BIN + filename in kit, "Missing SDK binary " + filename)
    require(MANIFEST in kit and all(p.startswith(TOOLCHAIN) for p in kit), "Expected only the compiler SDK")
    for member, checksum in kit.items():
        require(plugin.get("UECling/" + member) == checksum, "Mismatched SDK file " + member)
    if bundle in tables:
        contents = tables[bundle]
        require("Plugins/UECppEditor/UECppEditor.uplugin" in contents, "Missing UECppEditor")
        require(CLICE in contents, "Missing clice")
        subset = {p.removeprefix("Plugins/"): h for p, h in contents.items() if p.startswith("Plugins/UECling/")}
        require(subset == plugin, "Bundle contains a different UECling build")


def verify_sdk(spec, kit, manifest, readme=None):
    """Reject stale tool inventories even if all delivered archives agree with one another."""
    require(manifest["llvm_version"] == spec["llvm"], "LLVM version does not match the SDK")
    if "uecling_tag" in manifest:
        require(manifest["uecling_tag"] == spec["tag"], "Wrong release tag in the SDK")
    if readme is not None:
        # The human-readable guide is outside the manifest's hashed payload.
        # Matching ZIP hashes alone cannot catch stale installation advice.
        for field in ("uecling_commit", "uecling_tag", "package_version"):
            if field in manifest:
                value = line(manifest[field], field)
                require(re.search(r"(?<![\w.-])" + re.escape(value) + r"(?![\w-]|\.\w)", readme),
                        "Stale SDK instructions for " + field)
    files = manifest["files"]
    expected = {item["path"]: item["sha256"] for item in files}
    require(len(expected) == len(files), "Duplicate SDK manifest entry")
    payload = {p: h for p, h in kit.items() if p not in (MANIFEST, SDK_NOTES)}
    require(expected == payload, "SDK inventory does not match binary-manifest.json")


def verify_packages(spec, root):
    """Compare only the files intended for upload, from a dedicated staging directory."""
    validate(spec)
    names = set(spec["assets"])
    require({f.name for f in root.iterdir() if f.is_file()} == names, "Staging directory must match the asset list")
    if spec["stage"] == "Archive":
        require(digest(root / spec["assets"][0]) == spec["sha256"], "Wrong archive digest")
        return
    expected = {}
    for row in (root / SUMS).read_text(encoding="utf-8-sig").splitlines():
        if not row.strip():
            continue
        matched = re.fullmatch(r"([0-9a-fA-F]{64})[ \t]+\*?([^/\\]+)", row)
        require(matched and matched[2] not in expected, "Invalid or duplicate SHA-256 entry")
        expected[matched[2]] = matched[1].lower()
    require(expected.keys() == names - {SUMS}, "Checksums must cover every ZIP exactly once")
    tables = {}
    for name, checksum in expected.items():
        path = root / name
        require(digest(path) == checksum, "Wrong SHA-256 for " + name)
        with ZipFile(path) as z:
            entries = {p.casefold() for p in z.namelist()}
            require(len(entries) == len(z.namelist()) and entries, "Duplicate entries or empty ZIP")
            require(all("\\" not in p and not p.startswith("/") and ":" not in p and ".." not in p.split("/")
                        for p in entries), "Invalid extraction path in " + name)
            tables[name] = {}
            for item in z.infolist():
                if not item.is_dir():
                    with z.open(item) as f:
                        tables[name][item.filename] = stream_digest(f)
    verify_contents(spec, tables)
    with ZipFile(root / SDK) as z:
        instructions = z.read(SDK_NOTES).decode("utf-8-sig") if SDK_NOTES in tables[SDK] else None
        verify_sdk(spec, tables[SDK], json.loads(z.read(MANIFEST)), instructions)


def render(spec):
    """Render only what changed. GitHub lists the verified files under Assets."""
    validate(spec)

    def sections(locale):
        blocks = []
        for key, labels in SECTIONS.items():
            items = spec["changes"].get(key)
            if items:
                heading = labels[0 if locale == "en" else 1]
                blocks.append(f"### {heading}")
                blocks.append("\n".join("- " + item[locale] for item in items))
        if "measurement" in spec:
            blocks.append(f"*{spec['measurement'][locale]}*")
        if "upgrade" in spec:
            label = "Upgrade" if locale == "en" else "升级提示"
            blocks.append(f"> **{label}**  \n> {spec['upgrade'][locale]}")
        return blocks

    body = sections("en")
    body += ["<details>\n<summary>中文说明</summary>", *sections("zh"), "</details>"]
    if spec.get("links"):
        body.append(" · ".join(f"[{link['label']}]({link['url']})" for link in spec["links"]))
    return spec["version"], "\n\n".join(body) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path, help="UTF-8 release description in JSON")
    parser.add_argument("--output", type=Path, required=True, help="Local draft directory")
    parser.add_argument("--packages", type=Path, help="Verify a directory of actual release attachments")
    args = parser.parse_args()
    spec = json.loads(args.input.read_text(encoding="utf-8-sig"))
    title, body = render(spec)
    if args.packages:
        verify_packages(spec, args.packages)
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / "title.txt").write_text(title + "\n", encoding="utf-8", newline="\n")
    (args.output / "body.md").write_text(body, encoding="utf-8", newline="\n")
    print(title)
    print("Verified local packages." if args.packages else "Draft only. Package files were not checked.")


if __name__ == "__main__":
    main()
