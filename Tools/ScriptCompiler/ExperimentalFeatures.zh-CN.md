# UECling 编译策略与实验功能

本文按 Win64 编辑器集成分支的源码核对。R2 指 `ue59-llvm22-script-assets-20270101-r2`。表中“已有”表示该标签中能找到入口，仍需匹配的工具包和适用的脚本类型。不要把开发分支的新参数直接加到旧编辑器或旧 Worker 上判断效果。本文不枚举仅供诊断或内部传递状态的参数。

## 先确认现在走的是哪条路径

- **Script Blueprint（SBP）** 在普通 DLL 路径下，符合条件的多方法类已经能单独替换一个方法。先看 `UECling SBP methods` 里的 `compiled=1` 和 `reused`。切回仍保留的实现时也可能是 `compiled=0`。结构变化、未验证的产物或多个新方法可能需要完整编译。
- **文件脚本（Typed Script）** 通常以 CPP 为单位增量编译。文件脚本的指定 CPP 方法编译、稳定函数入口、前缀热父各自解决不同问题。不要用它们的命中情况判断 SBP。
- **磁盘与进程** 已验证的原生 PCM、符合条件的模板 PCM、脚本产物和进程内的热父是不同层。编辑器重启后能复查磁盘产物，热父里已读入的 AST 和刚完成的模板实例化需要重建。磁盘命中不能证明本次子进程跳过了全部语义分析。
- **常规功能** 已有普通热父与克隆、SBP 方法表、适用的补充 PCM 后台构建、经校验的单资产 DLL 恢复和依赖核验。NTFS 日志可用且连续时能减少部分读取。日志不可用时仍要检查内容和头文件搜索结果。

## 当前分支的 SBP 默认策略

六项策略都能从[项目设置](Settings.zh-CN.md#script-blueprints)单独控制。R2 仍按该标签原来的配置运行。新 Worker 通过创建响应申明编辑协议版本。协议不匹配时，继续使用普通方法编译、单资产恢复与串行检查。已验证的磁盘 PCM 和本进程预读的 AST 分别判断。

| 能力 | 默认使用条件 | 观察实际结果 |
| --- | --- | --- |
| 并行核验 | 链接进程空闲且有 384 至 20,000 条路径 | `parallel_paths`、`fallback` 与 `jobs` |
| 模块预读 | 当前配置、资产与前缀匹配，输入已验证，后台热父就绪 | `module prefetch hits` 和 `slots` |
| 模板预热 | 模块预读可用，定义、参数和初始化兼容 | `prewarmed definitions` 和 `ranges`，初始化变化则按原始输入重试 |
| 容器操作 | 受支持的 TMap 和 TArray 组合，模板 PCM 和 OBJ 均通过校验 | `ContainerTemplates` 和脚本 PCM 记录 |
| 复用构造入口 | 单方法变更，构造和所有方法的来源合计不超过 8 份，输入及布局匹配 | `constructor_reused=1` |
| PIE 批量恢复 | 2 至 8 个兼容且已加载的独立脚本 | `group hit`、`group standalone`、`group built` 或逐一恢复 |

`-UEClingSafeScriptCompile` 暂时关闭这六项，并选用标准的独立编辑器 PCM 布局。它保留先前已支持的单方法增量。额外热父按可用物理内存与提交余量收缩。共享服务的 [Editor PCM Layout](HeaderModuleGraph.zh-CN.md) 默认 Standard，另外两种布局分别使用新的缓存目录。

可对照 [编辑器端的增量决策](../../Source/ClingRuntime/Private/ClingScriptArtifact.cpp)、[并行核验](ScriptPathChecks.h)、[模块预读](ScriptModuleWarm.h) 和 [模板预热](ScriptTemplateWarm.h)。[缓存分层](CacheLayers.zh-CN.md) 说明了模板选择和额外内存的来源。

## 先前已有的可选路径

### 项目设置中的四项

位置为 **Project Settings → Plugins → Cling → Script Files**。四项均默认关闭。英文名称及其他默认值见[设置说明](Settings.zh-CN.md)。

| 配置项 | 作用 | 稳定性验收重点 |
| --- | --- | --- |
| `bReuseScriptPcmMethods` | 快速调试模式下复用三个经过验证的 UECore 数学方法。默认启用的 `bReuseScriptPcmTypes` 只负责调试类型 | 机器码、重定位、编译选项和 PDB 符号一致。更换工具链或 PCM 后恢复正常生成 |
| `bPrewarmScriptDefinitions` | 空闲时为文件脚本中的一个 CPP 提前解析前缀和可复用定义 | 同一 CPP 多方法交替编辑，条件宏、包含顺序、模板参数变化及内存开销 |
| `bReloadScriptStructMethods` | 只为能确认资产和正文归属的 Script Struct 独立方法建立稳定入口 | 只改方法体后旧调用者得到新版，布局改变时转到结构迁移流程。单测此项时关闭下一项 |
| `bReloadScriptFunctions` | 文件脚本中更大范围的稳定入口，启用时覆盖上一项的范围 | 活跃调用、旧对象的析构、静态数据、TLS、跨 CPP、委托与异常路径。不覆盖任意原生类型的布局迁移 |

### 其他按需开启的试验和专用工具

| 入口 | 适用范围 | 默认关闭时与风险边界 |
| --- | --- | --- |
| `UECLING_METHOD_SOURCE` | 指定文件脚本的一个 CPP，配合匹配的 `UEClingMethodCompiler.exe` 和克隆工具进行方法级编译 | 默认按翻译单元重编。重点检查新增外部符号、模板、同文件多方法和失败恢复。见[方法编译](MethodIncremental/README.md) |
| `UECLING_BYTE_CACHE_MIB` | 自动文件构建中可指定 1 至 1024 MiB 存储已读取的内容用于比较 | 默认为 0。仍需读取内容。验证内存上限与同大小、同时间戳的改动 |
| `-UEClingExperimentalMemoryLink` | Notebook 等非 SBP 会话。需要匹配的 `UEClingMemoryLink.dll` | SBP 始终沿用独立 Worker 和 DLL 绑定，可与此选项同时使用 |
| `-UEClingExperimentalScriptReinstance` | 注册 `UECling.ScriptCache.Reinstance` 命令，用于指定代次的 ScriptCache 布局实验 | 常规 SBP 和文件脚本的对象更新不需要这个开关。不能据此承诺任意 C++ 对象可以原地迁移 |

整体进程镜像跨重启恢复、任意子进程 AST 直接导入下一个子进程、按名称复用所有模板实例，以及任意普通 C++ 对象的自动迁移，都没有通用开关。

## 怎样逐项验收

先用同一套插件、工具链、工程和 PCM 固定输入。分开记录首次准备、热父准备、持续编辑和重启后的恢复。正常计时关闭 trace。另跑诊断读取命中及回退原因，比较实际调用值，不能只看编译变快。

| 对照组 | 启动参数 | 能回答的问题 |
| --- | --- | --- |
| A | `-UEClingScriptCheckJobs=1 -UEClingNoWarmScriptModules -UEClingNoScriptConstructorReuse` | 固定同一套容器 PCM，保留普通方法增量 |
| B | `-UEClingNoWarmScriptModules -UEClingNoScriptConstructorReuse` | 相对 A 观察并行复核 |
| C | `-UEClingNoWarmScriptModules` | 相对 B 观察构造入口复用 |
| D | `-UEClingNoScriptTemplateWarm` | 相对 C 观察仅预读模块 |
| E | 默认设置 | 相对 D 观察预热模板 |
| F | `-UEClingNoScriptContainerWarm` | 相对 E 观察容器操作。模板代次可能变化，先等新缓存就绪 |

持续编辑时分开统计第一次完整构建、第一次修改、后续新修改、切回已保留的正文以及预期编译失败。PIE 批量恢复另与 `-UEClingNoBatchScriptDLLs` 比较。检查以下条件。

1. **校验正确**。同大小同时间戳改写、新增同名头、删除、原子替换、日志不可读或断档、链接器忙、错误批次和校验期间输入变化均不得误命中。已经变动的输入不能签发新凭据。
2. **执行等价**。至少覆盖小型 SBP、带容器的 PCG 方法、复杂 Slate 面板和多资产交替编辑。对照完整编译，检查旧实例、新实例、回退版本、构造与析构、动态初始化、跨脚本调用及故意引入的编译错误。
3. **可恢复**。重开编辑器、更换配置和工具代次后不能沿用不匹配的产物。出现错误时保留可用版本。记录拒绝原因并在下一次合法修改时恢复。
4. **性能可解释**。分别报告热父未就绪和已命中时的中位数、尾延迟、峰值内存与保留的旧 DLL 数。复核断点、单步、局部变量和调用栈，防止牺牲调试体验。

### 当前可重复运行的检查

[Worker 测试](tests/test_sbp_artifacts.py) 用独立的小型模块模拟 PCM 成员，既覆盖迭代器已在 PCM 里的情况，也覆盖由脚本首次实例化的情况。它让同一热父的三个子进程分别新增、移除和恢复一个模板特化与外部调用，检查 OBJ 中的导入、实际链接结果和 DLL 调用值。另有用例覆盖动态初始化、校验后出现同名头，以及并行核验返回错误批次或越界结果。

[补充 PCM 测试](tests/test_script_pcm.py) 分别覆盖真实 NTFS 日志命中和拒绝访问时的内容回退。不能读卷日志时关注跳过原因，有关真实日志的用例需在日志可读的测试环境复核。

在 Win64 上指定与源码匹配的 `UECLING_TEST_WORKER` 后，可从 `Tools/ScriptCompiler/tests` 执行 `python -m unittest -v test_sbp_artifacts test_script_pcm test_script_module_imports`。工具测试不能替代在 UE 内调用对象、退出编辑器和调试器验收。
