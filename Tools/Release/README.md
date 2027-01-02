# UECling release notes

Use the version as the GitHub title. Start the body with what changed for developers. Write short English bullets and put the corresponding Chinese text in a single collapsed section. See the [January 1 R2 example](example.json), a local draft based on a real release.

This format follows the changelogs in [UnLua 2.3.6](https://github.com/Tencent/UnLua/releases/tag/v2.3.6) and [2.3.5](https://github.com/Tencent/UnLua/releases/tag/v2.3.5). UECling adds a performance section when there are useful measurements. The [project README](../../README.md) covers installation and supported configurations. GitHub lists the files under **Assets**.

## Prepare a draft

From the repository root, run with Python 3.11 or later. The renderer uses the standard library, writes `title.txt` and `body.md` locally and makes no network requests.

```powershell
python -B Tools/Release/release_notes.py Tools/Release/example.json --output build/release-preview
python -B -m unittest discover -s Tools/Release -p "test_*.py"
```

Copy `example.json` and update its version, contents and attachment inventory. A release with one fix needs just this `changes` field in addition to its version and package information.

```json
{
  "changes": {
    "fixed": [
      {
        "en": "Fixed a crash when including `PCGEditor.h` in a Script Blueprint.",
        "zh": "修复脚本蓝图包含 `PCGEditor.h` 时的崩溃。"
      }
    ]
  }
}
```

- **Changes** appear in the order `added`, `fixed`, `changed`, `removed`, `performance`. Each entry has a matching `en` and `zh` sentence. Omit categories with no changes. Include an issue or pull request link when it helps explain the change.
- **Performance** entries describe observed results. Use the optional bilingual `measurement` for workload, cache state, timing endpoints, statistic and sample size. Separate first use, reopening, new edits and restoring old code.
- **Upgrade** is an optional bilingual note for actions specific to this release, such as replacing a Worker, regenerating methods after an ABI change or migrating saved data. Mention changes to support in the relevant bullet. Keep routine setup instructions and internal test totals out of release notes.
- **Links** are optional GitHub links to a comparison or a relevant guide. Each has a `label` and `url`. Omit a link if the destination is unavailable.

The `version` field supplies the entire title. Use `YYYY.MM.DD` for previews and add `R2` for a second release on the same date. Preserve existing tags verbatim in `tag`. When updating an older draft, move its English and Chinese text into paired entries under `changes`.

## Package information

Use `stage` (`Preview`, `Release candidate` or `Stable`), `ue`, `llvm` and the exact `assets` filenames to check the distribution. Omit the optional UECppEditor bundle if unavailable. Use `Archive` with `sha256` for a historical single-file package. None of these fields adds boilerplate to the Markdown or changes GitHub settings.

## Verify the exact upload set

Stage the base ZIP, optional bundle, `clangCppInterOp.zip` and `SHA256SUMS.txt` together. Use one `<SHA256>  <filename>` line per ZIP. Keep local build products and credentials outside that directory.

```powershell
python -B Tools/Release/release_notes.py build/next-release.json --packages build/upload --output build/notes
```

This checks the exact file set, digests, Windows archive paths and plugin descriptors. The SDK must contain a matching LLVM version and a file list with SHA-256 digests in `binary-manifest.json`. When the SDK includes installation instructions, they must identify the source commit, tag and package version recorded by its manifest. The optional bundle must contain clice and the same UECling files as the base plugin. A successful check verifies consistency within the supplied set. The release owner must still validate the source revision, install the packages, run the Editor checks and confirm the GitHub tag, prerelease flag and Latest selection before publishing. Checksums alone cannot authenticate the publisher.

<details>
<summary>中文说明</summary>

标题只写版本号。按新增、修复、变更、移除、性能分类，每条在 `en` 和 `zh` 中写同一件事。没有内容的分类会自动省略。性能数字可用 `measurement` 补充计时条件。只有该版本要求用户采取额外操作时才填写 `upgrade`。

以 [example.json](example.json) 为起点，保留标签和附件清单用于本地校验。GitHub 在 Assets 展示附件，常规安装和环境信息见项目 README。用 `--packages` 检查实际安装包，避免把不同版本的插件、SDK 或 Worker 混在一起。此命令不访问 GitHub。

</details>
