# Copyright 2027 Evianaive
# SPDX-License-Identifier: Apache-2.0
"""Render a GitHub release locally. This command never authenticates or publishes."""
from __future__ import annotations

import argparse
import hashlib
import json
import re
from pathlib import Path
from urllib.parse import quote, urlsplit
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


def require(ok, message):
    if not ok:
        raise ValueError(message)


def line(s, key):
    require(isinstance(s, str) and s == s.strip() and s and len(s.splitlines()) == 1, f"Invalid {key}")
    require(not re.search(r"<\s*/?\s*(?:details|summary|script|iframe)\b", s, re.I), f"Unexpected HTML in {key}")
    return s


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
    for locale in ("en", "zh"):
        note = spec[locale]
        for key in ("summary", "scope") + (() if archives else ("upgrade",)):
            line(note[key], locale + "." + key)
        changes = note.get("changes", [])
        require(isinstance(changes, list) and (archives or changes), "Describe the changes")
        for item in changes:
            line(item, "change")
    for link in spec.get("links", []):
        line(link["label"], "link label")
        url = urlsplit(line(link["url"], "link target"))
        require(url.scheme == "https" and url.netloc == "github.com" and
                not re.search(r"[\s()<>]", link["url"]), "Links must use HTTPS on github.com")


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
    """Return (release title, Markdown body). Keep all links pinned to the chosen tag."""
    validate(spec)
    tag = spec["tag"]
    assets = spec["assets"]
    en, zh = spec["en"], spec["zh"]
    title = "UECling " + spec["version"]
    archive = spec["stage"] == "Archive"
    source = f"{REPO}/tree/{tag}"

    def asset(name, label=None):
        require(name in assets, f"Missing attachment {name}")
        return f"[{label or name}]({REPO}/releases/download/{tag}/{quote(name)})"

    def bullets(note):
        return "\n".join("- " + item for item in note.get("changes", []))

    if archive:
        engine = "Cling demo" if assets == [DEMO] else "CppInterOp / clang-repl"
        caption = f"Earlier release · {engine} · LLVM {spec['llvm']}"
    else:
        base, bundle = package_names(spec["ue"])
        caption = f"{spec['stage']} · UE {spec['ue']} · Win64 Development Editor · LLVM {spec['llvm']}"
    body = [f"**{caption}**", en["summary"], "## Downloads"]
    chinese = [zh["summary"]]
    if archive:
        name = assets[0]
        body += [f"{asset(name)} · [Tagged source]({source})",
                 "Use this file with the matching tag. This archive predates the current installation bundles.",
                 f"**SHA-256** `{spec['sha256']}`"]
        chinese += ["这是历史版本。请按对应标签的说明使用上方附件，安装方式与当前完整包不同。"]
    else:
        rows = ["| Package | Use it for | Extract to |", "| --- | --- | --- |",
                f"| {asset(base, 'UECling')} | Built-in editor and SDK | `<Project>/Plugins/` |"]
        if bundle in assets:
            rows.append(f"| {asset(bundle, 'UECling + UECppEditor + clice')} | C++ completion and navigation, with SDK | `<Project>/` |")
        rows.append(f"| {asset(SDK, 'Compiler SDK only')} | [Matching source checkout]({source}) | Folder containing `UECling.uplugin` |")
        body += ["Choose **one ZIP**. GitHub's source archives require the matching SDK.", "\n".join(rows),
                 f"Before extracting, compare the ZIP hash with {asset(SUMS)}. In PowerShell, run `Get-FileHash .\\*.zip -Algorithm SHA256`.",
                 "## Installation and upgrades",
                 "Save your work, close Unreal Editor and back up the project. Extract into a clean plugin directory as shown above. "
                 "Enable the plugin and build your project's **Win64 Development Editor** target.",
                 en["upgrade"]]
        chinese += ["**安装与升级**", "上方 ZIP 任选一个。内置编辑器版解压到工程的 `Plugins/`。"
                    + ("组合包解压到 `.uproject` 所在目录。" if bundle in assets else "")
                    + "已检出同一标签源码的用户只需将 SDK 解压到 `UECling.uplugin` 所在目录。"
                    "先核对 SHA-256，保存工作并关闭编辑器，备份后安装到干净目录。启用插件并在本机编译项目的 **Win64 Development Editor** 目标。",
                    zh["upgrade"]]
    if en.get("changes"):
        body += ["## What's changed", bullets(en)]
    if zh.get("changes"):
        chinese += ["**主要变化**", bullets(zh)]
    body += ["## Compatibility", en["scope"]]
    chinese += ["**适用范围**", zh["scope"]]
    links = [f"[{item['label']}]({item['url']})" for item in spec.get("links", [])]
    if not archive:
        links.insert(0, f"[Source at `{tag}`]({source})")
    if links:
        body.append(" · ".join(links))
    body += ["<details>\n<summary>中文说明</summary>", *chinese, "</details>"]
    return title, "\n\n".join(body) + "\n"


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
    (args.output / "title.txt").write_text(title + "\n", encoding="utf-8")
    (args.output / "body.md").write_text(body, encoding="utf-8")
    print(title)
    print("Verified local packages." if args.packages else "Draft only. Package files were not checked.")


if __name__ == "__main__":
    main()
