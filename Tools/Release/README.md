# UECling release notes

Each release has a short title, an English download and upgrade guide, and a collapsed Chinese version. The [January 1 R2 example](example.json) uses a real tag. Its contents are a local draft for review.

## Prepare a draft

Use Python 3.11 or later from the repository root. The renderer uses the standard library. It writes `title.txt` and `body.md` locally and makes no network requests.

```powershell
python -B Tools/Release/release_notes.py Tools/Release/example.json --output build/release-preview
python -B -m unittest discover -s Tools/Release -p "test_*.py"
```

Copy `example.json` for the next release. Replace its facts, links and files. Keep staging and draft output in separate directories.

| Field | Convention |
| --- | --- |
| `tag` | Exact immutable Git tag. Keep existing historical tags. |
| `version` | Display version without the product name. New previews use `YYYY.MM.DD` and `YYYY.MM.DD R2` for a second build that day. |
| `stage` | `Preview`, `Release candidate` or `Stable`. Use `Archive` only when reviewing an old single-file distribution. The stage controls copy only. |
| `ue`, `llvm` | Versions of the target Editor and the bundled compiler. Mention additional tested engines in the scope. |
| `assets` | Exact filenames of the attachments. Omit the optional UECppEditor bundle if unavailable. |
| `en`, `zh` | A one-sentence `summary`, an `upgrade` instruction, a short `changes` list and a `scope` paragraph. Use the same facts and units in both languages. |
| `links` | Optional GitHub links to a tag, comparison, documentation or a specific patch. |

Explain what changed for a developer, whether they need a new Worker, and which parts to rebuild. For benchmarks, include the workload, endpoints, cache state, sample count and statistic. Separate first use, reopening and active edits. Put long reports in linked documentation.

## Verify the exact upload set

Stage the base ZIP, optional bundle, `clangCppInterOp.zip` and `SHA256SUMS.txt` together. Use one `<SHA256>  <filename>` line per ZIP. Keep local build products and credentials outside that directory.

```powershell
python -B Tools/Release/release_notes.py build/next-release.json --packages build/upload --output build/notes
```

This checks the exact file set, digests, Windows archive paths and plugin descriptors. The SDK must contain a matching LLVM version and a file list with SHA-256 digests in `binary-manifest.json`. When the SDK includes installation instructions, they must identify the source commit, tag and package version recorded by its manifest. The optional bundle must contain clice and the same UECling files as the base plugin. A successful check verifies consistency within the supplied set. The release owner must still validate the source revision, install the packages, run the Editor checks and confirm the GitHub tag, prerelease flag and Latest selection before publishing. Checksums alone cannot authenticate the publisher.

The structure follows the [LLVM release process](https://llvm.org/docs/HowToReleaseLLVM.html) and the download-first layout of [LLVM 22.1.1](https://github.com/llvm/llvm-project/releases/tag/llvmorg-22.1.1). UECling currently lists SHA-256 checksums. Do not advertise signed packages without an actual signature and verification instructions.

<details>
<summary>中文说明</summary>

从 [example.json](example.json) 复制一份本版说明。标题只放产品名与版本号，UE 目标版本、平台与 LLVM 版本放在正文第一行。下载表之后依次说明安装升级、主要变化与验证边界。中文保持同样的条件和数据，折叠在末尾。

先生成本地草稿。打包完成后用 `--packages` 检查上传目录，防止独立 SDK、单插件包、组合包混入不同版本的 Worker 和插件。普通预览默认保留为 GitHub 预发布版。正式发布前请核对来源、测试记录和 GitHub 的 Latest 设置。此工具只在本机生成与校验文件。

</details>
