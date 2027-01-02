# 自动生成 Clang 头模块图

脚本第一次引用额外的原生头时，独立编译服务可先按文本编译，后台分析可选的补充 PCM。分析和生成复用已有的预处理扫描。等候中的脚本仍能使用之前验证过的基础环境。这里的 PCM 指 Clang 头模块，UE 的 Build.cs、DLL、导入库和反射包的边界不变。

## 选择范围

SBP 的后台补充使用图分析。基础环境可在 **Project Settings → Plugins → Cling → Editor Compiler → Editor PCM Layout** 选择。旧环境变量 `UECLING_EDITOR_PCM_GRAPH` 仍可覆盖项目选项。`-UEClingSafeScriptCompile` 优先指定 Standard。更改后重启编辑器。只作用于独立的原生编辑器环境，兼容的文件脚本环境仍然优先。

若可选图在生成模块、编译基础入口或校验布局时失败，编辑器服务会撤销该轮目录记录和游标，丢弃临时缓存，再用 Standard 尝试一次。只有 Standard 完整验证成功，本次服务才改为沿用它。编译详情会提示回退。普通脚本诊断、已采用的文件包以及超时不主动换图。下次服务启动仍读取原来的选择。

| 设置 | 选择逻辑 |
| --- | --- |
| `off` 或默认 Standard | 沿用当前基础环境的候选模块策略 |
| `direct` | 从基础编辑器入口的直接公共头开始，保留每个涉及的完整环 |
| `observed` | 将基础编辑器入口在当前目标下实际到达的合格公共头纳入候选 |

两个可选模式在各自的 `Graph-direct` 和 `Graph-observed` 目录保存缓存。改变设置后首次准备可能需要新建 PCM 和脚本 DLL。可在 `Saved/UECling/NativeEditor/Win64_Editor` 下查找相应模式的 `cache/native-map-*/<代次>/module.owners.json`，相邻的 `graph` 文件夹包含实际 map 和入口头。补充 PCM 的 `graph.json` 与其 `module.modulemap` 同目录。

基础环境只从约定的编辑器公共入口开始。一个引擎模块的某些头已预编译，其他头仍可按需补充。`observed` 不会把全引擎的公共头强行放进同一个编译任务。保持现有 TypedScript 构建和导入库判定规则。

## 离线查看候选图

在 `Tools/ScriptCompiler` 目录运行下面的命令。用匹配该项目的 Worker 和本机 `ModuleBuildInfos.json`。`--responses` 读取 UECling 生成的可信 `produce.rsp`，其中每行是一个 JSON 字符串，最后一项为现存源文件的绝对路径。直接分析时只运行预处理器。输出目录必须尚不存在。

```powershell
$Tool = ".\AnalyzeHeaderModules.py"
$Target = "D:\Game\Plugins\UECling\ModuleBuildInfos.json"
$Worker = "D:\Game\Plugins\UECling\Source\ThirdParty\ClingLibrary\LLVM\bin\RelWithDebInfo\UEClingScriptCompiler.exe"
$Request = "D:\Game\Saved\Probe\produce.rsp"
python $Tool --ubt $Target --worker $Worker --responses $Request --scope observed --catalog --output D:\Game\Saved\Graph01
```

有现成的成功扫描日志时，可以完全离线运行。

```powershell
python $Tool --ubt $Target --traces .\includes.log --select Core --output D:\Game\Saved\Graph02
```

- `--traces` 要求同一编译环境下未使用 PCH 或 PCM 的 Clang `-H -fshow-skipped-includes` 记录。不能从日志自身证明编译参数一致。`--responses` 会比较转换后的编译参数，拒绝合并不一致的请求。
- `--catalog` 索引 UBT 目标中的标准 Public 和 Classes 目录，未启用的头写成带文件大小的 `textual header`，让 Clang 延后文件查询。大小不能代替内容校验。`--scope direct` 是命令行默认值。`--select` 后跟一个或多个已观察的 UE 模块名。
- `graph.json` 的 `analysis.edges` 保存一条代表性的包含证据，`analysis.cycles` 列出合并组。`active.owner_to_pcm` 是本次裁剪后的逻辑名到物理模块名映射。`imports` 记录跨组导入。`textual` 记录不宜进入 PCM 的头。
- 离线结果只供分析和独立构建。不要把生成文件手工覆盖到正在使用的缓存。修改宏、目标、头搜索顺序或编译器后重新分析。

## 为什么合并环

UBT 提供启用模块、公共头的归属和编译配置。Clang 在目标宏和真实搜索路径下提供包含关系。即便 `#pragma once` 跳过了第二次包含，回边也会保留。分析器沿文本头继续追踪，使用强连通分量把相互依赖的模块合并，裁剪后再次计算依赖。普通有向依赖保持独立。

例如在一个 Win64 编辑器目标中，Core 经 AutoRTFM 头回到 Core，又经 TraceLog 回到 Core。这三个模块属于同一个强连通分量。生成器让它们共享一个顶层模块和可见域。只合并其中两个可能仍有回边。

`--layout submodules` 和 `--layout explicit` 用来验证子模块边界。子模块可以与父模块一起写入一个 PCM，但仍然存在名称和宏的可见性边界。在该 Core 环的实测中，拆分子模块后标准库看不到 `int8_t`。默认 `flat` 共享一个可见域。原来 PropertyEditor 的 API 和 Helpers 属于同一 UE 模块内两个经过验证的独立入口，仍保留其专有边界。

## 为什么还生成入口头

C++20 下一个头后来引入的定义，延迟实例化时可能已经不可达。模块图无环也可能发生。例如一个 Slate 参数构造函数首次引用 SlateCore 定义的样式模板。Clang 可能已经登记了第一次使用，消费者最终却只有该实例的声明。生成器把需要的提供者导入放在入口头前面，按预处理顺序包含选中的头，并保留头到模块的所有权。`--no-preimport` 只用于诊断。

补充生产者保留已有的只读 PCM，重放已在相关入口之前可见且确实需要的基础模块。候选要通过只读消费、宏存在性、文件和搜索清单复核，并把 `undefined-inline` 作为错误。失败时保留先前环境。预处理图只能证明当前配置遇到的路径。宏值、ABI 和未执行过的模板实例仍需用实际消费者验证。
