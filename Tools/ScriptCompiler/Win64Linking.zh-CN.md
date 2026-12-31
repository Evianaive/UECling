# 一份 UE 脚本是怎么变成可执行代码的

本文跟踪 UECling 的 Win64 Development Editor 文件脚本。**全局分配函数要与 UE 一致，脚本 DLL 的线程局部存储要独立**。同一个导入库同时提供两者，就可能在一次成功的链接中做错选择。

## 先看使用成本

| 你在做什么 | 实际会用到什么 | 何时需要 |
|---|---|---|
| 构建工程和插件 | UE 的 UBT、UHT，工程选用的原生 C++ 工具链 | 首次安装、改动插件原生源文件、更新引擎等。这里测的是 MSVC 构建的 UE |
| 编辑并保存文件脚本 | 随包提供的 Clang Worker、LLD、Python 编译服务、UE 公共头、已构建的目标信息和导入库 | 编译服务使用 Python 3.11 或更新版本。这里使用 UE 自带的 Python 3.13。复杂反射还会使用引擎自带的 UHT 与配套 .NET |
| 为 Win64 目标生成代码 | MSVC 的 C++ 标准库头和运行库，Windows SDK 的 UCRT、系统头和库 | 自动配置从当前工程的 UBT 响应文件取路径，保留与工程匹配的安装 |
| 可选编辑增强 | UECppEditor | 加强编辑体验。基础脚本资产、编译和运行可以独立使用 |
| 对比两个编译器 | `cl.exe`、`link.exe`、`llvm-readobj`、`llvm-nm` 等 | 本次兼容性研究与复现。脚本作者不用安装第二套 LLVM 或维护 MSVC 补件 |

预览包中的工具已编译好。自己重建工具还涉及 CMake、LLVM、Clang、LLD 和 CppInterOp，见[仓库说明](../../README.md)。更新到本次修复时，需要重新构建插件所在的 Editor 目标并重启。只换 Python 脚本会留下旧的 `ClingLoadModule.lib`，新校验会给出重建提示。

### 升级实际改变了哪些 DLL 依赖

把修复前的插件与本次重建的插件放在同一套 UE 5.9 Win64 Development Editor 环境中比较。逐个比对普通导入的 DLL 名称、延迟加载的 DLL 名称和直接导入的 CRT 符号，六个模块的这三项都没有变化。

| 插件模块 | 直接导入的 DLL 数量 | 延迟加载 | 普通导入的符号数量变化 |
|---|---:|---|---:|
| ClingEditor | 23 | 无 | 1164 → 1177 |
| ClingKismet | 14 | 无 | 498 → 498 |
| ClingLoadModule | 8 | 无 | 65 → 65 |
| ClingRuntime | 17 | `clangCppInterOp.dll` | 1607 → 1607 |
| ClingScript | 10 | 无 | 223 → 223 |
| ClingSourceAccess | 6 | 无 | 91 → 91 |

新增的 13 个符号来自已经使用的 Engine、UnrealEd、Core、CoreUObject 和 Slate。例如 Actor 测试要用到 `SpawnActor`。这说明“多调用几个函数”和“用户要多装一个运行库”是两件事。此表覆盖六个插件模块，不能判断脚本自行加载的库，或其他工程和引擎版本的依赖。

## 从一行 C++ 追到 DLL

```cpp
#include "Blueprint/UserWidget.h"

UWidget* FindLabel(UUserWidget& Panel, FName Name)
{
    return Panel.GetWidgetFromName(Name);
}
```

1. **定位声明**。从工程的 UBT 导出、UHT 清单和实际头文件路径查到 UMG。普通 F 类也可以通过公开头找到，不要求有 UHT 记录。
2. **读取头**。Clang 按目标的宏和搜索路径解析头。能安全复用的 UE 声明由 PCM 提供。PCM 存的是供编译器读取的语法和预处理信息，不能代替 UMG 的机器码。[Clang 模块说明](https://clang.llvm.org/docs/Modules.html)
3. **产生 OBJ**。Clang 已能生成调用方指令，仍需要知道被调用函数的位置。带 `dllimport` 的符号在这里通常表现为对 `__imp_` 加修饰名的引用。C++ 修饰名还编码命名空间、参数等信息。两边只写了同一个函数名还不够。[微软对数据导入的说明](https://learn.microsoft.com/en-us/cpp/build/importing-data-using-declspec-dllimport?view=msvc-170)
4. **生成脚本 DLL**。LLD 读取脚本 OBJ 和导入库。直接模块由头文件确定。若某个公开头的内联实现还引用了另一模块，插件只在实际读过的公开头和已声明的公开依赖内为缺失的 C++ 导入匹配唯一提供者。有歧义时保留诊断。
5. **加载和调用**。Windows 依据导入表找到实际的 DLL 和导出符号，填入本次进程中的地址。脚本 DLL 还要完成自身初始化。UECling 检查代次和注册兼容性后才启用它。一次调用通过，也要单独验证热更新后老对象走的是哪一代。

```text
源码 + UE 头或 PCM ──Clang──► 脚本.obj
                                │
UMG.lib ── 指明 UE 的导出 ────────┤
msvcrt.lib ── 提供启动代码 ───────┼──LLD──► 脚本.dll + .pdb
其他输入 ────────────────────────┘             │
                                       Windows 加载和初始化
                                               │
                                       调用 UnrealEditor-UMG.dll
```

### 两种文件都叫 .lib

- **导入库**。例如 `UnrealEditor-UMG.lib`，让链接器建立对相应 DLL 的导入。具体函数仍在引擎 DLL 中。
- **静态归档**。里面存放可被链接器选入当前镜像的 OBJ。例如本次 `/MD` 目标里的 `msvcrt.lib` 提供本机 CRT 启动代码，包含 `tlssup.obj`。`msvcprt.lib` 又承担 C++ 标准库动态版的导入。看到 MSVC 库名，不能据此判断编译脚本的是哪一个编译器。[微软 CRT 与 STL 文件对照](https://learn.microsoft.com/en-us/cpp/c-runtime-library/crt-library-features?view=msvc-170)

Clang 需要遵守 MSVC 目标的二进制接口，包括名字修饰、参数传递、类布局、虚表和异常处理约定。这也解释了为什么两个编译器都接受某段源代码，生成物仍可能无法一起运行。[Clang 的 MSVC 兼容性说明](https://clang.llvm.org/docs/MSVCCompatibility.html)

### 怎样判断到底增加了什么依赖

先把四个问题分开。下表中的版本来自本轮 UE 5.9 工程，其他工程跟随自己的 UBT 配置。

| 要查的东西 | 在哪里查 | 本次实际结果 |
|---|---|---|
| 谁把脚本编成 OBJ | 编译服务的 Worker 路径和编译记录 | 插件随包的 Clang 22。构建插件本身仍由 UE 的工具链负责 |
| 声明、模板和目标平台定义从哪里来 | `profile.json` 的 `system_include_dirs` | Clang 内置头、MSVC 14.44.35207 的 C++ 头、Windows SDK 10.0.22621.0 的 UCRT、shared、um 和 winrt |
| 链接时用了哪些库 | 链接动作的 `link.rsp` | 文件脚本显式列出 `msvcprt.lib`、`msvcrt.lib`、`vcruntime.lib` 和 `ucrt.lib`，另有 `kernel32.lib` 和 UE 模块导入库 |
| 启动后到底需要加载什么 | 最终 DLL 的导入表 | 只保留实际需要的导入。有些 OBJ 直接进了脚本 DLL，有些函数来自运行库 DLL。某个库出现在 `link.rsp` 里不等于它对应的 DLL 一定出现在导入表里 |

普通 Actor 示例的导入表包含 `VCRUNTIME140.dll` 的 `__CxxFrameHandler3` 和 `memcpy` 等符号，未直接导入 `MSVCP140.dll`。给同一组脚本加上实验用 MSVC 模板补件后，和 Clang 补件相比多出 `VCRUNTIME140_1.dll` 的 `__CxxFrameHandler4`。UE 的 `Core.dll`、插件 `ClingRuntime.dll` 和两种 Worker 本身已经直接依赖 `VCRUNTIME140_1.dll`。在这套安装上，脚本多一个直接导入不需要用户再装一个运行库。

检查时也要分清两种安装需求。要生成脚本，开发机必须具备当前工程匹配的头和链接库。仅有能运行 UE 的 VC++ 运行库并不能提供这些文件。已经可以正常构建这个 Win64 C++ 工程的开发机，不必为了这次兼容修复再安装一套编译器。以上核对的是普通 PE 导入表，不覆盖延迟加载、手动加载或其他目标平台。

这里的路径由 [CreateTypedProfile.py](CreateTypedProfile.py) 从 UBT 响应文件提取。[BuildIncremental.py](BuildIncremental.py) 的 `configure_dynamic_crt` 负责把同一套运行库配置应用到脚本、预编译头和生成代码。Python 中的 `import msvcrt` 是 Windows 文件操作接口，和脚本链接动作中的 `msvcrt.lib` 各有用途。

## 第一个现场，为什么 new 要共享，TLS 要分开

假设脚本创建一个堆对象，把所有权交给引擎。引擎销毁它时，如果两侧选择了互不兼容的内存分配实现，就有跨分配器释放的风险。UECling 让 UBT 构建的 `ClingLoadModule` 提供 Win64 全局 `new/delete` 系列，覆盖普通、数组、带大小、对齐和 nothrow 等 24 个入口。类自己的分配函数、第三方私有堆和任意手写的 `malloc/free` 配对仍由相应代码负责。

再看一个变量。

```cpp
thread_local int32 Score = 11;
```

同一份脚本在游戏线程写入 59，另一个新线程仍应该从 11 开始。两个同时存在的脚本 DLL 也各自拥有自己的这份状态。概念上可以这样看。

| 线程 | 脚本 DLL 第一代 | 脚本 DLL 第二代 |
|---|---:|---:|
| 游戏线程 | 改成 59 | 初始 11 |
| 新工作线程 | 初始 11 | 初始 11 |

这里的 TLS 指 Thread Local Storage。Windows 知道每个含静态 TLS 的镜像需要多少初始数据，并给该镜像分配索引。镜像的 TLS 目录中有 `AddressOfIndex`，加载器把分配的索引写到那里。编译器生成的访问代码结合当前线程、镜像索引和变量偏移定位数据。`_tls_index` 保存镜像索引，和线程 ID、`TlsAlloc` 返回的动态槽位是不同概念。[Windows PE 格式中的 TLS 目录](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format#the-tls-section)

### 出错经过

1. 旧插件为了 JIT 按名查询，在 `ClingLoadModule.dll` 导出了 `_tls_index` 和 `__tlregdtor`。生成的导入库也包含它们。
2. 为了让 UE 接管分配，插件把这份导入库排在 CRT 库之前。遇到使用 TLS 的输入，链接器也在前面找到了 `_tls_index`。
3. 加载失败的样本中，链接映射把这个名字指向 `UnrealEditor-ClingLoadModule.dll`，脚本自己的 TLS 目录为空。Windows 报 1114。这个错误号只说明 DLL 初始化失败，需要导入表和对照实验才能定位。
4. 在生成导入库的源头把这些 CRT 符号标成 `PRIVATE`。DLL 仍可按名查询它们，导入库不会把它们提供给别的 DLL。新旧脚本使用的全局分配入口保持一致。[微软 EXPORTS 说明](https://learn.microsoft.com/en-us/cpp/build/reference/exports?view=msvc-170)

| 用同一批脚本 OBJ 重链 | 修复前 | 修复后 |
|---|---|---|
| ClingLoadModule 的 DLL 导出名数量 | 28 | 28 |
| 配套导入库的符号数 | 28 | 26 |
| 配套导入库提供的全局分配入口 | 24 | 24 |
| 脚本的 `_tls_index` 来源 | 其他 DLL 的导入 | `msvcrt.lib` 里的 `tlssup.obj` |
| 脚本的 TLS 目录 | 空 | 有 `AddressOfIndex` 和回调表 |
| 这个样本实际导入的 4 个分配入口 | ClingLoadModule | 仍为 ClingLoadModule |

直接把 CRT 库移到最前可能改变分配函数的选择。单独强制加入 `_tls_used` 也在旧库组合下试过，结果是 `_tls_index` 重复定义。控制分配器库能提供哪些名字，直接消除了两个需求之间的冲突。

还可以从两份链接映射追下去。`__dyn_tls_init` 在两次链接里都来自 `msvcrt:tlsdyn.obj`，说明初始化函数本来就在。修复后，`_tls_used` 和 `_tls_index` 才一起来自 `msvcrt:tlssup.obj`。逐项对比脚本 PE 的直接导入表，DLL 名单完全相同，唯一消失的导入是旧的 `ClingLoadModule!_tls_index`。这也说明给加载器描述 TLS 布局的目录与负责执行初始化的函数是两件事。

`__tlregdtor` 用于登记线程局部对象的析构回调，不能把它误当成 `_tls_index` 的别名。实测样本直接导入差异只有索引。`__tlregdtor` 以及启用 `USE_THREADSAFE_STATICS` 时的四个 `_Init_thread_*` 名字一起按模块隔离处理。本次配置的导入库只少了两个名字。[导出定义](../../Source/ClingLoadModule/Private/ClingLoadModule.cpp) 和 [旧库校验](Win64Allocation.py) 可以一起读。

实际在 UE 里用 `thread_local int32` 做了两轮验证。每轮游戏线程先从 11 写到 59，先后创建的两个 UE 工作线程都从 11 开始，改成 31 后退出。各线程的 C++ 析构回调各执行一次，游戏线程仍读到 59。换成下一代 DLL 后，游戏线程也重新从 11 开始。

### Notebook 的边界

文件脚本、Notebook 默认 DLL 路径、Notebook 实验内存链接路径要分开看。上面的两代 Actor 测试走文件脚本。Notebook 默认路径由 [ClingInterpreterWorker.cpp](../../Source/ClingRuntime/Private/ClingInterpreterWorker.cpp) 在链接前把分配器导入库排到 CRT 前面。它也能受益于这次导入库修复。

打开 `-UEClingExperimentalMemoryLink` 后，[NotebookMemoryLink.cpp](NotebookMemoryLink.cpp) 检查 OBJ 中的 `.CRT` 或 `.tls` 节，遇到这类输入会拒绝当前链接并提示使用常规 DLL。普通 `thread_local` 的成功样本不能外推到这条路径。内存链接能接通 24 个全局分配入口，和实现 Windows 加载器管理的 TLS 生命周期，是两项独立能力。

**为什么只有几行 include 也会触发写入异常？** 头文件里的模板可以产生需要初始化的静态数据。一次 Win64 Notebook 实验只加入纹理和网格组件的头，OBJ 就带入了 `TIntVector3<int>::ZeroValue` 的初始化代码和 12 字节的可写数据。该 OBJ 本身没有未解析的外部符号。

在同一工具链下，独立进程能初始化这份样本，旧版内存链接器在 Editor 中却会报写入异常。检查源码可以发现，RuntimeDyld 默认允许代码和数据分开申请。这里的 `IMAGE_REL_AMD64_REL32` 只能用有符号 32 位距离表示目标位置。实际在 Editor 中拦截到数据段相对首个代码段相隔 3,258,777,472 字节，超出约 2 GiB 的范围。定位这种问题需要记录本次装载的段间距，重复编译同一批 UE 头对判断没有帮助。

新版通过 LLVM 的 `SectionMemoryManager` 为每个 OBJ 一次预留空间，再按代码、只读和可写数据分区。交出执行入口前会核对实际加载的节跨度。检查失败时停止发布该格，提示改用默认 DLL 链接。启用实验选项时，Editor 还会检查 `UEClingMemoryLinkVersion()`，拒绝缺少此修复的旧工具包。默认 DLL 路径继续在进程外链接。

对应实现见 [ClingLoadModule.cpp](../../Source/ClingLoadModule/Private/ClingLoadModule.cpp)、[编译服务校验](Win64Allocation.py) 和 [Editor 校验](../../Source/ClingRuntime/Private/ClingAllocationProvider.cpp)。

### 为什么同一个 Notebook 中还要隔着函数访问

增量编译能让下一个 Cell 知道前一个 Cell 的声明。默认 DLL 路径下，两个 Cell 仍可能是两个独立的 PE 映像。把以下三行依次交给三个 Cell，每个 Cell 提交一行。

```cpp
extern "C" int& ScriptSlot() { static thread_local int number = 11; return number; }
extern "C" int NextNumber(int delta) { return ScriptSlot() += delta; }
extern "C" int CheckNumber() { return ScriptSlot(); }
```

在隔离的 Notebook Worker 和 DLL 宿主中，用相同编译参数对比了六组。主线程先加 48，另一个线程再加 20，最后回到主线程读值。

| 第一个 Cell 提供什么 | 后续 Cell 如何访问 | 主线程 | 新线程 | 主线程再读 |
|---|---|---|---|---|
| 普通全局 `int` | 直接用变量名 | 11 → 59 | 59 → 79 | 79 |
| 全局 `thread_local int` | 直接用变量名 | 第二个 Cell 链接失败 | 未运行 | 未运行 |
| 同一全局 TLS，第一格也有读取函数 | 直接用变量名 | 第二个 Cell 链接失败 | 未运行 | 未运行 |
| 同一全局 TLS | 通过第一格的函数取引用 | 11 → 59 | 11 → 31 | 59 |
| 函数内的 TLS | 调用上面的 `ScriptSlot` | 11 → 59 | 11 → 31 | 59 |
| 带析构的 TLS 对象 | 由第一格的函数返回成员引用 | 11 → 59 | 11 → 31 | 59 |

看第二格的 OBJ 就能定位差别。直接引用全局 TLS 时，代码要求 `?ScriptNumber@@3HA` 和本映像的 `_tls_index`，第一格的导入库提供的是 `__imp_?ScriptNumber@@3HA`。仅给符号改名也无法替调用方选对 TLS 块。函数版本走 `__imp_ScriptSlot`，由拥有变量的 DLL 在**调用线程**上查找自己的那一份。不要把引用跨线程传递，也不要保留到线程退出、Notebook 重置或 DLL 卸载之后。只需读取和修改时，可以直接提供读写函数，避免引用离开拥有者。

这组对照测的是 Worker、链接和独立宿主。上面的文件脚本测试则是在真实 Editor 中观察工作线程退出与析构。两组证据各自覆盖不同的阶段。

## 第二个现场，链接通过为什么还不能运行

先把 UE 去掉。两份普通 C++ 文件就能演示一次错误选择。

```cpp
// caller.cpp
extern "C" __declspec(dllimport) int Add(int);
extern "C" __declspec(dllimport) int Data;
extern "C" __declspec(dllexport) int Check(int x)
{
    return Add(x) + Data;
}
```

```cpp
// definition.cpp
extern "C"
{
    __declspec(noinline) int Add(int x) { return x + 3; }
    int Data = 5;
}
```

调用方说 `Add` 和 `Data` 来自另一个 DLL，但两份 OBJ 最后都链接进同一个 DLL。链接器需要在当前 DLL 内为 `__imp_Add` 和 `__imp_Data` 两个间接引用提供地址。这会产生 [LNK4217](https://learn.microsoft.com/en-us/cpp/error-messages/tool-errors/linker-tools-warning-lnk4217?view=msvc-170)。一般开发中，如果两份源码都由自己维护，应先修正导入、导出宏和链接边界。

`/Gy` 和 `/Gw` 让链接器可以单独保留或丢弃函数和数据。`/OPT:REF` 从仍被使用的符号出发，只保留它认为可达的内容。这里存在一条间接关系。

```text
Check ──► __imp_Add 的地址槽 ──► 本 DLL 中的 Add 函数
      └─► __imp_Data 的地址槽 ─► 本 DLL 中的 Data 变量
```

这组输入中，两个版本的 LLD 都保留了地址槽，却漏掉第二段关系。地址槽里的值变成了镜像基址加 0。那里是 PE 文件头，既没有 `Add` 的函数体，也没有 `Data` 的值。记录的 0 是相对偏移，不能理解成 C++ 空指针。

| 同一对 OBJ，不执行可疑 DLL | `/OPT:REF` | `/OPT:NOREF` | `/OPT:REF` 并显式保留 Add 和 Data |
|---|---|---|---|
| UECling 内置 LLD 22 | 两个目标都落在文件头 | 函数在 .text，变量在 .data | 正确 |
| 独立 LLD 23.1.6 | 同样出错 | 正确 | 正确 |
| MSVC link.exe 14.44 | 正确 | 正确 | 正确 |

在 UE 的失败样本里，19 个移动构造的地址槽都指到了镜像头。用原样 OBJ 重链，保留定义后这 19 个错误地址全部消失。当前文件脚本先按原计划链接，遇到相应警告时用 `/OPT:NOREF` 重链。显式屏蔽这条警告的计划直接保留定义。首轮结果不会交给 UE。重链也失败时不发布新代。代价是命中时多一次链接，最终镜像可能更大。旧式单次链接入口直接保留定义。详见 [BuildIncremental.py](BuildIncremental.py)、[最小回归测试](tests/test_local_imports.py) 和 [微软的链接优化说明](https://learn.microsoft.com/en-us/cpp/build/reference/opt-optimizations?view=msvc-170)。

## 第三个现场，为什么还拿 MSVC 做对照

### 一份头文件可以描述两组完全不同的符号

在这一版 UE 里，`Microsoft/MinimalWindowsApi.h` 根据编译器选择调用 UE 的 `Windows::` C++ 包装函数，或直接引用 Win32 的 C 入口。脚本编译器与编译 Core 的编译器不同时，Clang 能见到合法声明，实际安装的 Core DLL 却可能没有对应的包装函数。

判断依据是这个目标的 Core 导入库。需要兼容时先按正常方式读 `CoreTypes.h`，只在这个特定头的选择点暂时切换分支，随即恢复宏。其余代码仍由 Clang 按原环境编译。对应 [MsvcCoreWindows.h](Preambles/MsvcCoreWindows.h) 与 [模块生成器](GenerateHeaderModules.py)。这个处理不能推广为对所有引擎头取消 `__clang__`。

这里可以拿 `Windows::GetCurrentThreadId` 做练习。直接用 Clang 的默认分支时，OBJ 要求链接 `Windows::` 命名空间里带有 C++ 修饰名的包装函数。改为与本机 Core 匹配的分支后，最终 DLL 的提供者是 `KERNEL32.dll`，导入名为 `GetCurrentThreadId`。调用者仍然可以照原来的方式写 C++。

| 同一组 32 个函数，按声明签名取地址 | Clang 22 | MSVC 14.44 | 插件自动生成 PCM 的路径 |
|---|---|---|---|
| 不加适配的对照组 | 编译成功，缺 32 个包装函数 | 32 项通过 | 未测 |
| 先包含 `CoreTypes.h` | 32 项通过 | 32 项通过 | 32 项来自 KERNEL32 |
| 先包含 `CoreMinimal.h` | 32 项通过 | 32 项通过 | 32 项来自 KERNEL32 |
| 再引入 `Windows/WindowsHWrapper.h` | 32 项通过 | 32 项通过 | 32 项来自 KERNEL32 |

表中每行都是编译、链接和导入表检查。运行测试另外在 UE 中调用了线程编号、高精度计时和 TLS 接口。没有逐个运行文件加载等带副作用的函数。这个区分很重要，导入表全对仍不能证明传入的对象和参数满足接口要求。

### 有 DLL 导入标记，函数体就一定来自 DLL 吗

试着在链接之前判断下面的 `Apply<Plus>` 最终会在哪里。这份源码不需要 UE 头文件。

```cpp
struct Query
{
    template<class T> static __declspec(dllimport) int Apply(T F);
};
template<class T> int Query::Apply(T F) { return F(42); }
struct Plus { int operator()(int X) const { return X + 1; } };
extern "C" __declspec(dllexport) int Example() { return Query::Apply(Plus{}); }
```

在 C++20、Win64、关闭优化的对照中，Clang 22 和独立的 Clang 23 都在调用方 OBJ 中生成了 `Apply<Plus>`。MSVC 14.44 只读到模板定义就报 [C2491](https://learn.microsoft.com/en-us/cpp/error-messages/compiler-errors-1/compiler-error-c2491?view=msvc-170)，即使删掉 `Example` 也一样。对这份自写样例，去掉模板上的导入标记，或在声明和定义处都加 `inline`，三者都能编译，并且都能在 OBJ 中找到实例。这里的 `inline` 允许头文件定义，和把调用指令优化掉是两件事。不要据此批量改写 UE 的宏。

在 UE 5.9 的 `SpatialAlgo/PCGOctreeQueries.h` 上也观察到这个差别。以下四行实验复用了同一份 PCG 的 PCM。每次检查脚本 OBJ 和 DLL，没有执行空间查询。

| 代码内容 | UECling 的 Clang 22 | MSVC 文本头对照 |
|---|---|---|
| 仅包含头文件 | 可链接，没有查询函数引用 | C2491 |
| 普通函数 `GetClosestPointIndex` | OBJ 需要外部定义，最终 DLL 从 PCG 导入 | C2491 |
| `ForEachPointInsideSphere` 传入 lambda | 专属于这个 lambda 的实例在脚本 OBJ 内 | C2491 |
| 同一模板传入 `TFunctionRef` | 这个实例也在脚本 OBJ 内 | C2491 |

模板体还可能用到 PCG 的其他导出。局部生成一个函数，不能推出整个脚本不再依赖 PCG。另一方面，NiagaraEditor 有一个非内联的自由函数模板，导入标记直接出现在定义上。两套编译器和 PCM 路径都拒绝了该头。先定位标记究竟在哪个声明或定义上，再讨论怎么处理。

### 链接全对，为什么还可能读错 UE 成员

假设脚本里只有一行 `return Component->ForcedLodModel;`。编译器知道 `Component` 指向 `UStaticMeshComponent`。访问一个普通成员时，它可以直接在对象起点上加一个偏移，再读出一个 `int32`。这个偏移没有导入符号，链接器无法替它检查。

本次测试目标的 UE 插件由 UBT 调用 MSVC 编译。分别从两个插件 DLL 配对的 PDB 读取公开字段记录，再把同一组头文件交给脚本编译器，比较它写进 OBJ 的常量。表内数字均为字节，偏移从对象起点 0 算起。

| 量 | UE 插件 PDB | 脚本原配置 | 脚本同步 UBT 后 |
|---|---:|---:|---:|
| `sizeof(UStaticMeshComponent)` | 2048 | 2064 | 2048 |
| `ForcedLodModel` | 1712 | 1720 | 1712 |
| `MinLOD` | 1716 | 1724 | 1716 |
| `SubDivisionStepSize` | 1720 | 1728 | 1720 |
| `WorldPositionOffsetDisableDistance` | 1744 | 1752 | 1744 |
| `sizeof(UTexture2D)` | 1360 | 1376 | 1360 |
| `UTexture2D::FirstResourceMemMip` | 1240 | 1248 | 1240 |

**1720 是另一个合法成员的位置。** 原脚本可能把 `SubDivisionStepSize` 当成 `ForcedLodModel`，得到一个看似正常的整数。验证时只读取编译产物中的数值，没有用原来的偏移去访问任何实例。

阅读源码时，留意 `StaticMeshComponent.h` 中位于第一个属性之前的 `UE_DECLARE_COMPONENT_ACTOR_INTERFACE(StaticMeshComponent)`。它在 `ComponentInterfaces.h` 中展开为一个实际成员。两份 UBT 插件的 PDB 都显示，基类 `UMeshComponent` 独立占 1712 字节，最后一个缓存成员从 1688 起占 16 字节。派生类把 8 字节的 `StaticMeshComponentInterface` 从 1704 开始放置。接下来的 `ForcedLodModel` 才从 1712 开始。只读 `UPROPERTY` 声明会跳过这个接口成员。

#### 为什么基类大小一样，派生类的第一个成员却能差 8 字节

这个 C++20 例子可以脱离 UE 验证。

```cpp
struct __declspec(align(16)) Pair { void* Head; void* Tail; };
struct Base {
    Pair Queue;
    long long Count;
    float A, B, C;
};
struct Block { unsigned long long A, B; };
struct Child : Base { Block Container; int UpdateIndex; };
struct Composed { Base Member; Block Container; int UpdateIndex; };
```

在这台 Win64 机器上，`Pair` 占 16 字节，`Count` 占 8 字节，三个 `float` 占 12 字节，有效数据到 36。显式对齐让独立的 `Base` 占 48 字节，对齐为 16。派生类里的基类子对象可能允许复用尾部的填充。对照中的 `Child` 从 40 或 48 放置 `Container`，取决于编译目标的成员对齐选项。换成按值包含 `Base` 的 `Composed`，两边都从 48 开始。

| 编译配置 | `sizeof(Base)` | `Child::Container` 偏移 | `sizeof(Child)` |
|---|---:|---:|---:|
| MSVC 14.44 默认值或 `/Zp16` | 48 | 48 | 80 |
| Clang 22 和 23.1.6 默认值 | 48 | 48 | 80 |
| MSVC 14.44 使用本目标的 `/Zp8` | 48 | 40 | 64 |
| Clang 22 和 23.1.6 使用 `-fpack-struct=8` | 48 | 40 | 64 |

这里的 8 是普通成员对齐上限。显式对齐、继承和具体 ABI 仍然会影响最终结果。微软说明了 [`/Zp` 的取值和 SDK 限制](https://learn.microsoft.com/en-us/cpp/build/reference/zp-struct-member-alignment?view=msvc-170)。可在 [Clang 22 的选项定义](https://github.com/llvm/llvm-project/blob/llvmorg-22.1.1/clang/include/clang/Options/Options.td#L9326-L9331) 查到两个参数的对应关系。再读 [MicrosoftRecordLayoutBuilder](https://github.com/llvm/llvm-project/blob/llvmorg-22.1.1/clang/lib/AST/RecordLayoutBuilder.cpp#L2743-L2788)，留意记录 `NonVirtualSize` 与最终对齐的先后顺序。

#### 插件怎么保持一致

- 文件脚本从当前目标的 `*.Shared.rsp` 读取 UBT 明确写出的打包选项，传给反射解析、PCM、生成的注册代码和脚本。采用该环境的 Notebook 与 Cling 控制台继承同一套参数。已有自动模块配置如果仍引用这份响应文件，构建时也会核对冲突。
- 未采用文件脚本环境的 PCH 路径从 UBT 的 `Target.WindowsPlatform.StructMemberAlignment` 取得相同设置。PCH 的生成与消费共用配置。请重建工程 Editor 目标并重启，让旧缓存按新参数更新。
- 无需改 UE 或 LLVM，不要在自写头里全局强制 `#pragma pack(8)`。手工提供完整编译命令且没有目标信息时，应核对实际工程设置。不同目标的打包值可能不同。
- 对照使用大小、对齐和选定成员偏移。它不能证明所有位域、虚表、调用约定和模板分支都相同。PDB 仅用于复核，日常脚本编译不需要先读取这些 PDB。

本机同一份 Win64 Development Editor 样本中，只改成员对齐参数，10,659 个类型的大小或对齐差异从 109 个降到 0。另查 529 个类型中的 4,996 个公开非位域成员，偏移差异从 71 个降到 0。其中 28 个成员属于 `USkinnedMeshComponent` 和 `FSlateApplication`，原本只看类的大小和对齐就会漏掉它们。

#### 怎样先从代码找出问题

先找产生设置的地方，再跟到使用这些设置的代码。这个工程里，`VCToolChain.cs` 生成命令行，`PlainGame.Shared.rsp` 给出目标实际值。还要看 `PlainGame.cpp.obj.rsp`，因为单个源文件可能追加参数。然后检查 [自动配置](CreateTypedProfile.py)、[旧配置和增量构建](BuildIncremental.py) 以及[独立 PCH](../../Source/ClingRuntime/Private/ClingSetting.cpp)。比较的对象是最终生效的选择。原生模块内部的私有宏不能原样转交给脚本。

例如 `_DISABLE_EXTENDED_ALIGNED_STORAGE` 没写在工程导出的共享定义头内，实际编译时由 UBT 单独传给 MSVC。这会影响[微软标准库中的条件分支](https://github.com/microsoft/STL/blob/vs-2022-17.14/stl/inc/type_traits#L1120-L1140)。只需检查 `std::aligned_storage_t<32, 32>` 的类型就能区分这些选择。启用和禁用扩展对齐会得到不同布局。在这版标准库中，两者都没有选时，实例化上述类型会触发静态断言。插件只传递目标明确选择的定义。写新代码时，不能假定这块存储一定能容纳要求 32 字节对齐的对象。

再看 `/MD`。自动文件脚本已经选择动态运行库。对于本机使用动态发布版运行库的目标，独立 PCH 和使用它的命令也传递 `-fms-runtime-lib=dll`，这样标准库解析时能看到 `_MT` 与 `_DLL`。只在链接列表写 `msvcrt.lib` 无法回头更改编译阶段选中的头文件分支。

单独编译一个只包含 `<type_traits>` 的文件也能确认。只补 `-fpack-struct=8` 时上面的实例化失败。补上目标宏后，脚本和 MSVC 都得到 32 字节的大小、8 字节的对齐。再单独拿掉运行库选项，编译仍通过，但 `_MT` 和 `_DLL` 均未定义。这个检查没有启动 UE。

代码审查可以定位参数在哪条路径丢失。最小编译用于确定目标工具链实际生成的结果。每次更改脚本无需重新扫描 UE。若只改了某个选项的传递，优先看受影响分支和已知失败的几个类型。切换引擎、工具链或整体 ABI 配置时，再考虑扩大抽样。

### 类型一样大，模板走的分支也一样吗

```cpp
struct Sample
{
    int Value;
    Sample() = default;
    Sample(const Sample&) = delete;
    Sample& operator=(const Sample&) = delete;
};
```

两边都测得这个类与 `int` 一样大。编译 `Sample Copy(const Sample& X) { return X; }` 时，三套编译器都拒绝调用已删除的构造函数。单独查询 `__is_trivially_copyable(Sample)`，Clang 22 和 23 返回真，MSVC 14.44 返回假。C++ 工作草案对该属性还要求至少存在一个符合条件的复制或移动特殊成员，见 [class.prop](https://eel.is/c++draft/class.prop)。

这个差异可以传到 UE 头文件中。`Templates/TypeCompatibleBytes.h` 里的 `BitCast` 在选择模板时检查源和目标的大小以及 `std::is_trivially_copyable_v`。用同样大小的字节结构作目标，检查表达式能否匹配，`Sample`、`UE::FRecursiveMutex` 和 `FCoreTexts` 等在 Clang 22 里满足条件，在 MSVC 对照里没有匹配。检查仅使用 `requires`，没有复制任何互斥锁或含引用的对象。相同样本的 `TIsTriviallyCopyConstructible` 在两边都为假。

因此检查普通 C++ 类型时要分别问三个问题。类型的大小和对齐是否一致，模板选择是否一致，最后在边界上传递这种对象的方式是否确实可用。锁、所有权和长寿命引用仍应通过原有 API 管理。不能用一条类型特征证明复制这些对象是安全的。

### 看得到模板源码也可能缺机器码

`extern template` 用来约束模板实例由哪一个翻译单元产生。若头文件还标记了 DLL 导入，调用端可能等待引擎提供特定实例。引擎实际导出的成员集合与当前脚本的需要有可能不同。[微软显式实例化说明](https://learn.microsoft.com/en-us/cpp/cpp/explicit-instantiation?view=msvc-170)

这次一类调用要移动已经带数据的网格属性层，另一类对静态常量取地址。下面两句可以有不同的链接需求。

```cpp
using FVolume = Chaos::TBoundingVolume<int32, Chaos::FReal, 3>;
constexpr int32 Dim = FVolume::D;             // 编译器能直接使用值 3
const int* GetDimAddress() { return &FVolume::D; } // 调用方要求实际存储
```

拿 MSVC 编译额外的对照 OBJ，可以回答“确实缺定义，还是连调用约定都对不上”。同一个 Actor 上，19 个 GeometryCore 移动构造和 8 个 Chaos 常量都连续通过两代。8 个常量的地址在第二代全部变化，`UObject::StaticClass()` 的地址保持一致。提供一份值相同的局部定义，无法证明它就等价于引擎进程中的唯一对象。不要把别的 DLL 的缓存键、注册表或跨代指针建立在这些临时地址上。

### 一定要再启动一次 cl.exe 吗

我们用同一批脚本 OBJ 做了第二轮对照，改用随包的 Clang Worker 编译两个独立的辅助翻译单元。结果说明这两个例子可以完全由 Clang 生成所缺的代码。这仍然要用相同的 MSVC 头和库。

| 仅改变辅助翻译单元的编译方式 | GeometryCore 的 19 个移动构造 | Chaos 的 8 个常量 |
|---|---:|---:|
| Clang 直接照现有头编译 | 0 | 0 |
| Clang 在现有声明后显式实例化 | 0 | 0 |
| 只对目标头选择另一条编译器宏分支 | 19 | 6 |
| 只对目标头使用已合并模块的宏分支 | 19 | 8 |
| MSVC 按原有头编译 | 19 | 8 |

最后一种 Clang 实验在辅助翻译单元中暂时选择 `UE_MERGED_MODULES` 分支，再恢复宏。预处理对照中，去掉对应的 19 条和 2 条 `extern template` 之后，分别有 161,035 和 203,994 行文本在去掉空行及行首尾空白后相同。Clang 和 MSVC 两组使用方的 OBJ 哈希逐一相同。Clang 那组在 UE 里两代都通过 27 项，常量地址也同样发生变化。

这个开关本来描述 UE 的模块组织，在别的头中可能影响更多内容。**没有全局打开这个宏，也没有给插件加一个自动运行 MSVC 补件的步骤。** 这些补件只存在于实验中。

### 怎样决定还要不要写兼容处理

还要看原生 C++ 模块是否也会失败。例如，在这套引擎中分别测试构造与序列化 `Chaos::TGeometryParticles<float, 3>`，两套编译器都缺少私有实现，涉及 `SerializeGeometryParticleHelper` 和 `UpdateShapesArray`。改用 UE 当前配置的 `FGeometryParticles`，或测试另一种 `TGeometryClothParticles<float, 3>`，两种用法分别都能链接。这三个类型含义不同，脚本应按真实业务语义选择。把所有 `float` 改成 `double`，或者强制用 MSVC 编译，都没有通用依据。

| 在哪一步看到问题 | 处理范围 | UECling 现在怎么做 |
|---|---|---|
| 编译器找不到公开头，或者内联实现又需要其他模块 | 通用 | 根据工程导出、实际读到的头和 OBJ 中缺少的导入找唯一提供者。见 [Win64UeImports.py](Win64UeImports.py) |
| 模块之间经文本头形成包含环 | 通用 | 在这次编译的包含图中选择一部分头回到文本解析，其他模块继续使用 PCM |
| 特定模块组合让模板实例看不到完整定义 | 有条件 | 在本次源文件确实用到相关头时处理 `InputCore` 或 `PropertyEditor` 边界。见 [select_textual_modules](GenerateHeaderModules.py) |
| MSVC 版 Core 和 Clang 看到不同 Windows 声明 | 有条件 | 根据目标导入库，只在 `MinimalWindowsApi.h` 的作用范围内选择兼容分支 |
| 同一 DLL 内有导入和定义，LLD 报 LNK4217 | 有条件 | 在发布前重链，保留本地定义 |
| 公开声明对应的实现实际未导出，或跨代存储身份拿不准 | 保留诊断 | 不默认复制 UE 的私有实现，也不把实验补件加入用户构建 |

### 某个 UE 头要读第三方 SDK，用户还得另装吗

`LoreCoreAPI.h` 是一个实测例子。它间接包含 `LoreArgs.h`，后者要读 `lore.h`。UBT 把提供这个头的 `Lore` 列在 `LoreCore` 的私有依赖中。SDK 头已随本次引擎安装存在，脚本的搜索路径起初并没有它。

现在插件先让预处理器报告缺失的头。如果没有普通的 UE 公开头匹配，插件会检查本次读到的 UE 公开头是否写了对应的 `#include`，再核对所属模块已声明的 `External` 依赖和它公开的系统头路径。只展开唯一匹配的编译环境，不扫描整台机器，也不自动追加第三方二进制库。多个提供者同时匹配会报错。

仅包含 `LoreCoreAPI.h` 并获取 `LoreCore::LoreAuthClear` 地址的 PCM 样本，直接导入来自 `UnrealEditor-LoreCore.dll`。实验没有执行 SDK 调用。依赖的实际内容和工具安装要分开看。如果另一个 UE 安装本来就缺某个 SDK，插件不能凭空补出它的头或实现。

### 案例，公开头上写着 CORE_API 就一定能用吗

在这台机器的 UE 5.9 中，`UObject/NameTypes.h` 声明了 `FScriptName::ToUtf8String()`。给脚本加上 `Containers/Utf8String.h` 可以消除返回类型不完整的编译错误，随后链接仍会报告找不到这个函数。检查 Core 的导入库、DLL 和源文件，没有找到对应实现。源码中另一个函数 `FScriptName::ToString()` 则会先把脚本名字转成 `FName`。

```cpp
#include "CoreMinimal.h"
#include "Containers/Utf8String.h"
#include "UObject/NameTypes.h"

int32 GetUtf8Length(const FScriptName& Name)
{
    return ScriptNameToName(Name).ToUtf8String().Len();
}
```

在同一个工程上，分别用 Clang 文本头、MSVC 文本头和 UECling 的 PCM 进行编译与链接。下表记录是否成功链接，没有运行这些调用。

| 调用 | 三条路径的共同结果 | 对照 |
|---|---|---|
| `FScriptName::ToUtf8String` | 缺少定义 | 上述写法和 `FScriptName::ToString` 均成功，返回的字符串类型不同 |
| `FConfigFile::AddDynamicLayerToHierarchy` | 缺少定义 | `FConfigBranch` 提供了同名操作。两种对象的职责不同 |
| `FGenericPlatformProcess::BaseDir` | 缺少定义 | `FPlatformProcess::BaseDir` 会选用当前目标的 Windows 实现 |

`CORE_API` 让编译器知道边界上该如何引用这个函数。它不能保证引擎的某次构建真的编译并导出了相应的函数体。遇到这种情况，切换编译器、重复生成 PCM 或追加相同库都无济于事。插件保留原始诊断，不会自动把用户代码替换成另一种语义。

### DLL 已经导出了，为什么源代码还是编不过

来看相反的一例。`FSlateUser::Create` 的名字能从 Slate 的导入库和 DLL 中同时找到，用工具解码 C++ 修饰名甚至会看到 `public`。但脚本调用方在编译阶段就会收到访问权限错误。

1. `Slate.Build.cs` 把 `SLATE_MODULE=1` 加入了该模块自己的私有定义。
2. `SlateScope.h` 根据这个定义把 `SLATE_SCOPE` 选成 `public`，外部模块则得到 `protected`。
3. `Framework/Application/SlateUser.h` 在这批函数的前面使用了 `SLATE_SCOPE:`。函数在 DLL 内部的可见性和脚本编译时看到的访问权限由此不同。

在本机这版 UE 中，对 `FSlateUser` 抽取的 78 个候选方法有 49 个可以从普通调用方取得地址并导入，例如 `HasValidFocusPath`。余下 29 个在 DLL 和库中都有精确名字，Clang 和 MSVC 都报 `protected`。对照前面的 `FScriptName`，一个在编译时没权限，另一个在链接时没定义，排查方向完全不同。

UECling 使用项目调用方的公开环境。不会把模块的私有宏塞给脚本。需要通过公开 API 操作对象时，先找它的管理入口。对普通 C++ 代码，是否能在 DLL 中按名找到一个地址，只能回答链接可见性的一部分。

### 脚本里的模板文件怎么拆

普通脚本可以照常写模板。若只需几个固定类型，把定义放到由一个 `.cpp` 包含的 `.inl` 并显式实例化，其他文件只看声明。若每个调用方都要实例化任意类型，定义必须可见，改动定义时所有实际依赖者都可能需要重编。单独改文件扩展名不会改变依赖关系。在这个示例里，给同一个 `Scale<int32>` 函数做了两轮顺序相反的对照。每种安排各改 12 次，同一 Editor 内核对每次的返回值，两组新增 PCM 都为 0。

| 定义如何被包含 | 每次重编 OBJ 数 | 编译服务中位 | 从保存到观测到新版的中位 |
|---|---:|---:|---:|
| 仅 ScoreRules.cpp 包含 .inl | 1 | 453 毫秒 | 597 毫秒 |
| 公共 .hpp 包含 .inl | 3 | 2,217 毫秒 | 2,330 毫秒 |

两组链接中位都约 111 毫秒，多出的时间主要发生在处理受影响的编译输入时。计时不含第一次准备原生模块。见 [Actor、普通 F 类与模板样例](examples/ActorAndNative/README.zh-CN.md)。

### 引擎头没动，为什么还会重建六个 PCM

Clang 能在 PCM 中记录 Module Map 的路径。以前每次重新探测都会得到一个新目录。哪怕两份映射的内容相同，缓存仍会看见新的输入路径。现在自动生成器把映射内容的 SHA-256 用作目录名。相同内容沿用原文件和时间戳。手写的映射可能包含相对头路径，继续使用用户指定的目录。

下面是一个独立 Worker 编译并链接 `GetWidgetFromName` 的对照。每组按顺序做四次构建。两组的脚本、编译器、目标导出、映射内容与有效编译参数都已核对。第三步换用同一工程另一版 UBT 和 UHT 导出，差异涉及编辑器模块依赖，UMG 的映射和实际输入没有变。

| 步骤 | 原流程新建 PCM | 新流程新建 PCM | 原流程耗时 | 新流程耗时 |
|---|---:|---:|---:|---:|
| 首次准备 | 6 | 6 | 50.33 s | 49.83 s |
| 原样再构建 | 0 | 0 | 1.78 s | 1.78 s |
| 更换无关的工程导出信息 | 6 | 0 | 47.78 s | 5.65 s |
| 修改脚本函数体 | 0 | 0 | 2.18 s | 2.19 s |

第三步仍会重新查询依赖。新流程复用了原 OBJ 和 DLL。第四步两组都重新编译并链接，保留原有 PCM。以上是单次构建观测，没有运行脚本或使用预热克隆。它不能代表常驻服务下的编辑延迟。升级到新路径后可能要先建一次缓存。

仍需要检查编译器、宏和参数、搜索顺序、目录清单、实际头与 PCM 文件。只固定映射路径，不能跳过这些检查。回归测试还会在文件大小和时间戳均保持不变的情况下修改一个被导入的头，确认旧 PCM 失效。

## 自己怎么检查

在安装了 LLVM 检查工具的开发环境中，以下命令只读取构建产物。把路径换成本次生成的文件。它们用于学习和排查，日常写脚本无需运行。

```powershell
llvm-nm --undefined-only --just-symbol-name .\Caller.obj
llvm-nm --defined-only --just-symbol-name .\UnrealEditor-ClingLoadModule.lib
llvm-readobj --coff-exports .\UnrealEditor-ClingLoadModule.dll
llvm-readobj --coff-imports --coff-tls-directory .\PlainGameScripts.dll
```

- **找不到头或类型**，从编译命令、预处理和 PCM 的输入查起。
- **链接报缺少符号**，比较 OBJ 所需的完整名字、配套导入库提供的名字和真实 DLL 导出。区别是否只有 `__imp_`，以及函数参数、命名空间、模板实参是否一致。
- **链接成功但初始化失败**，看链接日志、映射文件、实际导入对象、TLS 目录和静态初始化。未使用静态 TLS 的 DLL 可以没有 TLS 目录。
- **能运行但热更新没生效**，分开检查反射入口、普通直接调用、虚函数、旧委托、函数指针和新对象。重新生成一个 DLL 不能自动改写所有旧对象持有的地址。
