# UECling 编译与热更新的实验功能

本文按 Win64 编辑器集成分支的源码核对。R2 指 `ue59-llvm22-script-assets-20270101-r2`。表中“已有”表示该标签中能找到入口，仍需匹配的工具包和适用的脚本类型。不要把开发分支的新参数直接加到旧编辑器或旧 Worker 上判断效果。本文不枚举仅供诊断或内部传递状态的参数。

## 先确认现在走的是哪条路径

- **Script Blueprint（SBP）** 在普通 DLL 路径下，符合条件的多方法类已经能单独替换一个方法。先看 `UECling SBP methods` 里的 `compiled=1` 和 `reused`。切回仍保留的实现时也可能是 `compiled=0`。结构变化、未验证的产物或多个新方法可能需要完整编译。
- **文件脚本（Typed Script）** 通常以 CPP 为单位增量编译。文件脚本的指定 CPP 方法编译、稳定函数入口、前缀热父各自解决不同问题。不要用它们的命中情况判断 SBP。
- **磁盘与进程** 已验证的原生 PCM、符合条件的模板 PCM、脚本产物和进程内的热父是不同层。编辑器重启后能复查磁盘产物，热父里已读入的 AST 和刚完成的模板实例化需要重建。磁盘命中不能证明本次子进程跳过了全部语义分析。
- **常规功能** 已有普通热父与克隆、SBP 方法表、适用的补充 PCM 后台构建、经校验的单资产 DLL 恢复和依赖核验。NTFS 日志可用且连续时能减少部分读取。日志不可用时仍要检查内容和头文件搜索结果。

## R2 之后的 SBP 实验

以下四项能力均默认关闭。`-UEClingWarmScriptModules` 同时控制三项，当前不能用单独的参数只开构造入口复用。

| 能力 | 怎么用 | 怎样判断 | 失效和边界 |
| --- | --- | --- | --- |
| 并行核验路径 | `-UEClingScriptCheckJobs=4` | 看 `parallel_paths` 和 `fallback` | 交给空闲的链接 Worker。384 至 20,000 项才可能并行，线程上限受 8 和物理核心数一半约束。过大、不可用或回复不匹配时串行复核。仍要核对二进制输入。 |
| 预读模块 AST | `-UEClingWarmScriptModules` | 看实际子进程的 `SBP module prefetch hits` | 成功编译后在后台准备额外热父。每个配置只保留一个编辑目标。首次、预读未完成、资产切换和输入失配都可能用普通路径。 |
| 模板和头文件前缀预热 | 与模块预读一起启用。添加 `-UEClingNoScriptTemplateWarm` 可只关此环节 | 对照准备记录与子进程实际沿用的定义、范围循环。核对 `script_template_hits`、`script_template_skipped` 和 `script_template_fallback` 等 Worker 字段 | 只重放已核验的简单前缀和受支持的 PCM 声明，覆盖部分容器成员和只读循环。新增调用、脚本自定义重载和不满足条件的模板仍要处理。动态初始化必须完整且只执行一次。 |
| 复用已接受的类构造入口 | 随模块预读开启。关闭模板预热后这项仍然有效 | 看 `constructor_reused=1` | 验证提供构造函数和各方法的旧 DLL 输入，最多 8 份。发布前核对类、父类、字段与调用帧布局。完整重编重新生成构造入口。 |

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
| `-UEClingBatchScriptDLLs` | 进入 PIE 前，将 2 至 8 份满足条件的独立 SBP 合并链接。要有相同的原生父类和兼容输入 | 正常逐资产恢复。重点检查同名符号、静态状态、单资产出错及隔离回退。这条路径不加速单个方法的代码生成 |
| `UECLING_EDITOR_PCM_GRAPH=direct` 或 `observed` | 独立编辑器环境根据直接入口或已观察的入口构造模块图。选取时保留完整强连通分量 | 默认按常规图准备。两种图均需核验循环依赖、宏、插件头和环境缓存分代。与已启用的按需补充模块分开判断 |
| `UECLING_METHOD_SOURCE` | 指定文件脚本的一个 CPP，配合匹配的 `UEClingMethodCompiler.exe` 和克隆工具进行方法级编译 | 默认按翻译单元重编。重点检查新增外部符号、模板、同文件多方法和失败恢复。见[方法编译](MethodIncremental/README.md) |
| `UECLING_BYTE_CACHE_MIB` | 自动文件构建中可指定 1 至 1024 MiB 存储已读取的内容用于比较 | 默认为 0。仍需读取内容。验证内存上限与同大小、同时间戳的改动 |
| `-UEClingExperimentalMemoryLink` | Notebook 的可选内存链接，需要匹配的 `UEClingMemoryLink.dll` | 默认使用 DLL。此开关会影响共用编译路径，做 SBP DLL 缓存、分组和方法复用对照时应关闭 |
| `-UEClingExperimentalScriptReinstance` | 注册 `UECling.ScriptCache.Reinstance` 命令，用于指定代次的 ScriptCache 布局实验 | 常规 SBP 和文件脚本的对象更新不需要这个开关。不能据此承诺任意 C++ 对象可以原地迁移 |

整体进程镜像跨重启恢复、任意子进程 AST 直接导入下一个子进程、按名称复用所有模板实例，以及任意普通 C++ 对象的自动迁移，都没有通用开关。

## 怎样逐项验收

先用同一套插件、工具链、工程和 PCM 固定输入。分开记录首次准备、热父准备、持续编辑和重启后的恢复。正常计时关闭 trace。另跑诊断读取命中及回退原因，比较实际调用值，不能只看编译变快。

| 对照组 | 启动参数 | 能回答的问题 |
| --- | --- | --- |
| A | 无上述实验参数 | 普通方法增量、串行校验下的基线 |
| B | `-UEClingScriptCheckJobs=4` | 与 A 比较校验成本和对改动的判断 |
| C | `-UEClingScriptCheckJobs=4 -UEClingWarmScriptModules -UEClingNoScriptTemplateWarm` | 与 B 比较模块预读和构造复用合计的影响。不能分摊成两项独立收益 |
| D | `-UEClingScriptCheckJobs=4 -UEClingWarmScriptModules` | 与 C 比较预热前缀和模板的增量影响 |

建议先完成 B，再验证 C、D。提为默认前，每项都要能在失败时回退，且满足以下条件。

1. **校验正确**。同大小同时间戳改写、新增同名头、删除、原子替换、日志不可读或断档、链接器忙、错误批次和校验期间输入变化均不得误命中。已经变动的输入不能签发新凭据。
2. **执行等价**。至少覆盖小型 SBP、带容器的 PCG 方法、复杂 Slate 面板和多资产交替编辑。对照完整编译，检查旧实例、新实例、回退版本、构造与析构、动态初始化、跨脚本调用及故意引入的编译错误。
3. **可恢复**。重开编辑器、更换配置和工具代次后不能沿用不匹配的产物。出现错误时保留可用版本。记录拒绝原因并在下一次合法修改时恢复。
4. **性能可解释**。分别报告热父未就绪和已命中时的中位数、尾延迟、峰值内存与保留的旧 DLL 数。复核断点、单步、局部变量和调用栈，防止牺牲调试体验。

### 当前可重复运行的检查

[Worker 测试](tests/test_sbp_artifacts.py) 用独立的小型模块模拟 PCM 成员，既覆盖迭代器已在 PCM 里的情况，也覆盖由脚本首次实例化的情况。它让同一热父的三个子进程分别新增、移除和恢复一个模板特化与外部调用，检查 OBJ 中的导入、实际链接结果和 DLL 调用值。另有用例覆盖动态初始化、校验后出现同名头，以及并行核验返回错误批次或越界结果。

[补充 PCM 测试](tests/test_script_pcm.py) 分别覆盖真实 NTFS 日志命中和拒绝访问时的内容回退。不能读卷日志时关注跳过原因，有关真实日志的用例需在日志可读的测试环境复核。

在 Win64 上指定与源码匹配的 `UECLING_TEST_WORKER` 后，可从 `Tools/ScriptCompiler/tests` 执行 `python -m unittest -v test_sbp_artifacts test_script_pcm test_script_module_imports`。工具测试不能替代在 UE 内调用对象、退出编辑器和调试器验收。
