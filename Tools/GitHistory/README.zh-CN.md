# 下载集成分支与检查旧历史

## 新用户

只想使用插件时，直接下载 [GitHub Releases](https://github.com/Evianaive/UECling/releases) 里的完整安装包。在项目中编译 Editor 目标即可。

开发当前功能时，指定集成分支并跳过旧标签。这样保留该分支的完整提交历史，也避免下载只在早期分支里的大 DLL。[Git 单分支克隆说明](https://git-scm.com/docs/git-clone)

~~~powershell
git clone --single-branch --no-tags --branch integration/uecling-script-assets https://github.com/Evianaive/UECling.git UECling
~~~

源码不包含完整 SDK。需要可复现的版本时，将源码检出到所选发行版对应的提交，并将该版本的 `clangCppInterOp.zip` 解压到 `UECling.uplugin` 所在目录。仅克隆集成分支时，可以用 `git fetch --no-tags origin refs/tags/<标签名>` 单独取得一个版本，再核对 `git rev-parse FETCH_HEAD`。

## 已有多个工作树

2026-12-31 的历史清理演练仅处理早期 DLL。演练中 `integration/uecling-script-assets` 和近期 `ue59-llvm22-script-assets-*` 标签的提交不变。已有 ZIP 安装和 UE 项目资产无需迁移。旧 `master`、部分旧实验分支和 v1 至 v3 的旧标签可能需要对照提交号。具体切换时间以维护者公告为准。

在项目根目录执行[只读检查](Check-UEClingHistory.ps1)。也可以把脚本单独下载，检查代码后在 PowerShell 里指定本地仓库。需要支持 `--no-lazy-fetch` 的 Git。

~~~powershell
.\Tools\GitHistory\Check-UEClingHistory.ps1 -Repository . -AllBranches |
    Format-Table Ref, State, OriginalCount
~~~

脚本不联网，不改工作区。它按提交的祖先关系检查当前 HEAD、所有本地分支和游离工作树。远端跟踪分支、标签和未提交文件不在扫描范围内。

| 结果 | 下一步 |
| --- | --- |
| `no-old-commits` | 与演练涉及的旧提交无交集，继续在原工作树更新。 |
| `old-tip` | 当前提交在演练对照表里，等公告后核对新提交。 |
| `old-ancestor` | 本地开发建立在旧历史上，保留原分支，单独迁移自己的改动。 |
| `shallow-unknown` | 浅克隆的祖先不完整，无法排除影响。 |
| `on-preview-history` | 已使用演练中产生的新提交，仍需与实际发布的提交核对。 |
| `mixed-review` | 同时有新旧提交，先检查合并关系，避免把旧对象带回仓库。 |

## 需要接到另一条历史时

先用 `git status` 和 `git remote -v` 核对工作区与远端。保留原工作树和未提交的文件。可以在同一个仓库中另外建一个工作树，无需重新克隆。以下示例接入当前集成分支，使用前确保分支名和目录名均未占用。迁移旧分支时，按公告把示例中的远端分支换成相应的新基线。[Git fetch](https://git-scm.com/docs/git-fetch) 和 [git worktree](https://git-scm.com/docs/git-worktree) 描述了这两步。

~~~powershell
git fetch --no-tags https://github.com/Evianaive/UECling.git refs/heads/integration/uecling-script-assets
git log -1 --oneline FETCH_HEAD
git worktree add -b uecling-migrated ../UECling-migrated FETCH_HEAD
~~~

没有本地提交时可以直接在新工作树验证。已有改动时，先保存自己的提交并核对差异，再在新工作树用 `git cherry-pick <自己的提交>` 按先后顺序选取。包含合并提交的分支需要单独检查。避免把整条旧分支合并回来。切换远端不会自动删除本地旧对象，也无需批量重置本地分支。

使用旧标签、固定 SHA、子模块锁定版本或 CI 缓存的项目，先记下旧提交号，按正式对照表核对后再更新。不要把工具输出的 `PreviewTip` 当作已发布的目标。
