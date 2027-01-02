# UECling 目录、编辑器设置与异机工具链

适用范围为 Win64、UE 5.9 的脚本资产集成分支。下表列出插件初始化值，项目已有的 INI、手写编译计划和启动参数可能覆盖它们。旧的 `2026.12.24.1` 包没有统一目录选项和函数体页改动。

[编译策略与验收](ExperimentalFeatures.zh-CN.md)列出了开发分支和 R2 的区别、兼容范围与对照方法。

## 改变文件脚本目录

打开 **Project Settings → Plugins → Cling → Script Files**，把 **Script Source Directory** 改成相对于 `.uproject` 的目录，例如 `Gameplay/Abilities`。默认值是 `Scripts`。团队可提交以下项目配置。

```ini
; Config/DefaultCling.ini
[/Script/ClingRuntime.ClingSetting]
ScriptSourceDirectory=Gameplay/Abilities
```

- 已有工程先保存所有草稿，关闭编辑器，将原目录下的文件连同相对层级移到新目录，再打开工程。检查 Typed Script 资产里记住的头文件和实现文件路径，更新代码里带旧根目录的显式引用。插件不会自动移动、复制或删除你的源码。
- 自动模式只使用一个根目录。支持子目录和空格。请使用项目内的真实目录，避开 `..`、绝对路径、符号链接、联接和工程根下的 `Saved`、`Binaries`、`Intermediate`。不要把目录放进会被 UBT 当成原生 C++ 模块的源码树。
- 新建文件、文件浏览、自动 include、脚本结构体镜像、文件监听、编译服务和原生导出都使用这个根。`Game/...`、`UEClingGenerated/...` 仍相对于该目录。独立导出工具从项目 `Config/DefaultCling.ini` 读取设置，不读取个人的 Editor 命令行覆盖。
- 自动脚本包仍然叫 `/Script/<项目名>Scripts`。只换目录并保留类名，无需因此改地图中的类型引用。切换目录后第一次启动会重新验证和构建，匹配后才复用。Script Blueprint 自身的资产路径仍为 `/Game/...`。内嵌源码保存在资产中，引用文件脚本的资产使用其脚本父类。
- 没有脚本时无需提前创建目录。打开新工程不会因此编译空包。外部 IDE 创建目录、写入含自身 `.generated.h` 的反射头，或在编辑器保存首个类后，文件服务会开始工作。独立的 Notebook 或控制台请求也可能按需准备自己的环境。已有地图硬引用脚本类型时，加载该地图需要可用的注册结果。

### 已经有编译计划怎么办

工程下的 `Config/UEClingTypedScripts.json` 具有更高的编译优先级。服务按其中的源文件、`source_roots` 和 `watch` 工作，保留手写内容。目录选项不会重写这个文件或已有资产。自定义计划要另外把新文件加入计划。只有确认不再需要手写计划，才将其移出这个位置，恢复自动发现。独立原生导出要求自动模式。

`Saved/UECling/FileScripts/UEClingTypedScripts.json` 是自动生成的工作副本，可核对 `source_roots`、`objects[].source` 和自定义目录时的 `script_root`。直接改工作副本会被下次构建覆盖。维护者可用 [CreateTypedProfile.py](CreateTypedProfile.py) 的 `--scripts` 或 `--header` 选择输入并显式生成配置，详见 [TypedProfile.md](TypedProfile.md)。

## 文件脚本的默认值

以下设置都在 **Project Settings → Plugins → Cling → Script Files**。除 **Lazy Module Header Lookup** 外，修改后请重启编辑器。日常编辑脚本和改反射字段无需因此重启。

| 设置 | INI 键 | 默认 | 作用 |
| --- | --- | --- | --- |
| Script Source Directory | `ScriptSourceDirectory` | `Scripts` | 自动发现的项目相对路径 |
| Fast Script Debug Info | `bFastScriptDebugInfo` | 开 | 使用 `-gmodules`。需要独立 PDB 中更完整的 UE 类型调试信息时可关闭 |
| Lazy Module Header Lookup | `bLazyModuleHeaderLookup` | 开 | 延迟查找部分模块头。切换时，已有的自动构建会重新检查 |
| Reuse Verified UHT Session | `bReuseScriptUhtSession` | 开 | 兼容且输出核验通过时复用 UHT 会话，减少重复解析原生类型 |
| Reuse Verified Script Dependencies | `bReuseScriptDependencies` | 开 | 验证成功才复用依赖，条件不满足时重新扫描 |
| Reuse PCM Debug Types | `bReuseScriptPcmTypes` | 开 | 快速调试模式下复用已核验的 CodeView 类型信息 |
| Reuse PCM Math Methods (Experimental) | `bReuseScriptPcmMethods` | 关 | 快速调试模式下尝试复用已核验的少量 UE 数学方法，首次验证有开销 |
| Reload Script Functions (Experimental) | `bReloadScriptFunctions` | 关 | 从首版为符合条件的独立定义建立稳定入口，修改方法体时尝试保留静态状态。 |
| Reload Script Struct Methods Only (Experimental) | `bReloadScriptStructMethods` | 关 | 只处理通过资产归属及正文校验的结构体方法。启用上一项时采用上一项的范围。 |
| Prewarm Script Definitions (Experimental) | `bPrewarmScriptDefinitions` | 关 | 在前台编译结束后，最多为一个 CPP 预热前缀与已解析的定义。单层 `#if WITH_EDITOR` 内连续包含头文件时，可预热到第一条声明。 |

[文件脚本热更新说明](NativeReload.zh-CN.md)列出了入口、布局检查、对象迁移和服务注册的边界。函数更新和定义预热彼此独立，均需要配套版本的 Win64 文件 Worker。

启动参数 `-UEClingFullDebug` 优先于 `-UEClingFastDebug`，然后才读取项目的快速调试设置。常驻服务的诊断环境变量也可能覆盖默认行为，例如 `UECLING_PERSISTENT_SEARCH=off` 会在新进程重新检查搜索目录。请只在需要对照时使用这些开关。

## 控制台、Notebook 与编辑器

### 独立的 UE 原生 PCM 环境

已经构建 Win64 Editor 目标的工程无需先创建文件脚本。Script Blueprint 方法和 Notebook 的外部 Worker 使用 `Default` 或空配置时，优先复用已发布且完整的文件脚本 PCM 环境。没有可用环境时，首次编译会请求独立的 UE 原生 PCM。打开空工程或预览编译方式不会生成缓存。冷构建可能需要数十秒，同步调用会等待。

需要当前工程的 Win64 Editor 构建信息、模块导入库、可用的 Python、插件脚本和配套 Worker。插件使用已有 UBT 数据，按当前工具链和调试选项校验 `Saved/UECling/NativeEditor/Win64_Editor`。它只对固定的基础头集合跳过额外的预扫描，用户代码仍需正常包含所用头文件。该服务不创建用户源码或运行文件脚本 UHT。

会话收到一套只读的模块绑定。日志中 `using native Editor environment` 表示使用独立环境，`using adopted file environment` 表示使用文件脚本环境。`prepare_ms` 只计服务内准备，`bytes_reused` 是本次免于重复读取的字节数。准备失败时会报告错误，修复输入后可重试。没有 Editor 目标导出时仍使用原配置。启动参数 `-UEClingLegacyPCH` 可关闭独立准备，已接收的兼容文件环境仍优先。自定义的命名 PCH、嵌入式解释器和 UBT 自身的 PCH 不受此开关影响。

### Editor Compiler

**Editor PCM Layout** 在高级设置中，影响 Win64 独立的原生编辑器环境，供 SBP 和 Notebook 共同使用。默认 **Standard** 先提供基础模块，再按需补充。**Direct** 从直接入口开始，**Observed** 按基础入口实际经过的头文件展开。两种布局均保留完整的循环依赖组，各自使用新的缓存目录。兼容的文件脚本环境仍优先，已采用的模块图保持原样。详见[模块图](HeaderModuleGraph.zh-CN.md)。

### Script Blueprints

在 **Project Settings → Plugins → Cling** 修改设置，重启编辑器后生效。这里的默认值适用于当前 Win64 开发分支。已发布的 R2 没有这些默认策略。脚本工具随插件源码一起更新，并使用配套的 `UEClingScriptCompiler.exe`。旧 Worker 未提供新协议时，仍可走普通编译、原有单方法增量和逐项验证。

| 设置 | 默认 | 使用条件 | 本次启动关闭 |
| --- | --- | --- | --- |
| Input Check Jobs | 0 自动 | 默认最多 4 个任务，用户可填 1 到 8，最多使用物理核心数的一半。只借用空闲的链接 Worker，忙时回到串行 | `-UEClingScriptCheckJobs=1` |
| Preload Imported Modules | 开 | 在一次成功编译后提前读取用到的 PCM。首次编译最多填充两个预热位置。重复编辑会按内存余量保留最近使用的脚本，最多八个。可用物理内存和提交余量取较小值，低于 2 GiB 时停用，2 至 8 GiB 保留一个，达到 8 GiB 后每 4 GiB 可保留一个 | `-UEClingNoWarmScriptModules` |
| Prewarm Template Definitions | 开 | 依赖模块预读，只提前实例化受支持的定义。输入不匹配时正常解析 | `-UEClingNoScriptTemplateWarm` |
| Prepare Container Operations | 开 | 为支持的容器准备模板 PCM 和配套 OBJ，包括部分构造和析构。已有模板可能需要重新生成 | `-UEClingNoScriptContainerWarm` |
| Reuse Verified Class Constructor | 开 | 方法体变化时核对已有 DLL 的输入和新旧布局，再采用已接受的构造入口 | `-UEClingNoScriptConstructorReuse` |
| Group Compatible Scripts Before Play | 开 | PIE 前只处理已加载的独立兄弟资产。优先使用已验证 DLL，必要时才合并链接 | `-UEClingNoBatchScriptDLLs` |

排查问题时可用 `-UEClingSafeScriptCompile` 一次关闭本表的优化，并使用标准独立 PCM 布局。它保留原有的普通热父、方法增量和独立 DLL 缓存。`-UEClingNoScriptMethodReuse` 可用于关闭方法增量，`-UEClingNoScriptDLLCache` 同时禁用基于产物的优化。显式命令行 `-UEClingScriptCheckJobs=0` 为兼容旧参数仍表示串行。项目设置的 0 表示自动。

老的 `-UEClingWarmScriptModules` 和 `-UEClingBatchScriptDLLs` 仍可强制开启相应功能。关闭参数优先。`-UEClingExperimentalMemoryLink` 只用于 Notebook 等非 SBP 会话。运行时在 Output Log 查 `SBP compiler policy` 核对请求的策略，在编译详情和[缓存日志](CacheLayers.zh-CN.md)核对实际命中。

### 预编译头配置

**Project Settings → Plugins → Cling → PCH** 管理预编译头配置。它与文件脚本和交互会话共享的原生 PCM 缓存分开管理。详见[编译环境说明](ScriptBlueprint.zh-CN.md)。

| 配置项 | 默认配置 | 新增配置的初始值 |
| --- | --- | --- |
| Profile Name | `Default` | 需命名 |
| Enabled | 开 | 开 |
| Pool Size | 1，允许 0 至 10 | 同左 |
| Precompile Slate Headers | 开 | 关 |
| Instantiate Templates | 关 | 关 |
| Additional Include Files 和 Runtime Args | 空 | 空 |

附加配置列表默认空。`Pool Size` 不控制文件脚本的并行编译数。按需准备环境，启用配置本身不会要求首次打开空工程就预热全部内容。

同一项目设置页中，`Verbose` 和七项 Clang 警告开关默认关闭。对应的诊断分别为 `invalid-offsetof`、`inconsistent-missing-override`、`deprecated-enum-enum-conversion`、`switch`、`tautological-undefined-compare`、`gnu-string-literal-operator-template` 和 `unused-value`。它们供使用运行参数的会话使用。`Allow Redefine` 初始为开，当前未找到消费它的实现。旧的 `Path For Lambda Script Compile` 和 `Path For Function Library Sync` 分别指向插件 `Source/ClingScript/Private` 下的 `LambdaScript` 和 `FunctionLibrary`，不控制文件脚本目录。

**Editor Preferences → Plugins → ClingEditor** 提供 `Console Auto Include`，默认开启，以及 `Syntax Text Style` 的 15 种样式。[颜色和字体默认值](../../Source/ClingEditor/Private/ClingEditorSetting.cpp)随插件提供。安装并启用兼容的 UECppEditor 后重启，编辑器可选用它提供的代码视图。缺少该插件仍可编辑。`-UEClingBasicEditor` 强制基础视图，`-Clice=<路径>` 可指定 clice。实验性的 `-UEClingExperimentalMemoryLink` 默认关闭。

在 Script Blueprint 中选择函数，进入第四页 **C++ body**。只读签名跟随参数页的草稿更新，结尾的 `}` 也固定显示。只需编辑中间的函数体。`Apply` 应用这次修改，取消会放弃尚未应用的草稿。完整源码视图仍然可用。

## 内部发布的引擎引用了打包机的路径

先分清是哪份输入。日志里某个源文件名包含构建机盘符，单凭这一点不能判断每次都在运行 UBT 或搜索 Visual Studio。

| 看到的内容 | 从哪里来 | 插件如何处理 |
| --- | --- | --- |
| `.../Engine/Source/Runtime/Core` 或 `.../Engine/Binaries/DotNET/UnrealBuildTool/UnrealBuildTool.dll` | 插件根目录 `ModuleBuildInfos.json` 中的 `Modules.Core.Directory`，以及 `Intermediate/Build/Win64/<项目名>Editor/*.uhtmanifest` 中的 `RootLocalPath` 等 | 当前编辑器传入实际 Engine 路径。原目录缺失时，核验引擎、项目、插件的 `UnrealEditor.modules` 中的 BuildId 及工具文件，只在内存重定位完整引擎路径前缀 |
| `VC/Tools/MSVC/<版本>/include`、`Windows Kits/10/Include/<版本>/ucrt` | `Intermediate/Build/Win64/x64/UnrealEditor/Development/<项目名>/<项目名>.Shared.rsp` 的 `/external:I` 或 `-imsvc` | 先用有效的原路径。缺失部分优先参考本地 ClingRuntime、ClingEditor 的响应文件，再按需查询开发环境、Visual Studio 安装和 SDK 注册表，核对同版本头文件和 x64 库 |
| UHT 导出本身就启动不了 | [ClingRuntime.Build.cs](../../Source/ClingRuntime/ClingRuntime.Build.cs) 生成参数，[JsonGenerator.cs](../../Source/UEClingIncludePaths/JsonGenerator.cs) 通过当前引擎的 .NET 和 UBT 运行 JsonExport | 在插件服务启动前就已失败。先修复本地引擎的 UBT 和 .NET，重新构建项目的 Win64 Development Editor 目标 |

成功定位后，常驻服务记住该组合，下一次只复核关键文件和原路径是否恢复。重开服务可能需要重新定位一次。版本缺失、输入相互矛盾或 BuildId 无法核对时会给出诊断。不会自动切换工具集版本、修改对齐或宏，也不会改写原始 UBT 导出。这个机制要求项目的 Editor 构建和导出已经成功。它不修复缺失的开发组件，也不改变 UBT 自身的查找行为。

在 **Build Log** 或 `Saved/UECling/FileScripts/<任务号>/compiler.log` 中查找 `UECling: relocated`，可以看到哪条路径发生了替换。若每次仍很慢，比较同一编辑器中两次构建的任务日志、响应文件中相关的两行和首次出现旧路径的位置。分享前可遮去用户名、公司路径及项目名，保留工具版本、末尾目录和报错即可。
