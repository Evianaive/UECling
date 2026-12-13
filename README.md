# UECling

在 UE Editor 中编写、编译和调试 C++ 脚本。这个集成分支面向 **UE 5.9 Win64 Development Editor**，在 CL 61469031 上验证。提供脚本资产和增量 Notebook 两个入口。只热更新项目的脚本，保留引擎和项目原生模块的构建流程。

## 先运行一个脚本

以下步骤需要一个能正常构建的 C++ 工程和配套的 UECling 工具链。此仓库保存源码，编译器和 LLVM 运行库需单独准备。

1. 将插件放在工程的 `Plugins/UECling`。如需嵌入增强编辑器，可同时安装提供 `CppEditorHost.h` 的可选 `Plugins/UECppEditor`。
2. 启用插件并构建工程的 Editor 目标。UBT 和 UHT 扩展会导出当前工程的编译环境。请让每个项目使用自己的插件目录和缓存。
3. 在内容浏览器的 **Miscellaneous** 中创建 **UECling Typed Script**，双击打开。若尚无脚本，点 **Create Script Draft**，检查头文件和实现文件，再点 **Save and Build**。草稿保存时才会写入项目的 `Scripts` 目录。
4. 状态变为 **Active** 后，修改示例的 `Compute` 函数体，按 Ctrl+S 或 F7。用蓝图或反射调用同一对象，观察返回值。编译出错时可点诊断跳回源码，已有成功版本继续工作。

脚本使用普通 C++ 头文件、实现文件和模板。引入 `#include "Blueprint/UserWidget.h"` 等原生头时，插件根据工程目标导出和实际包含关系查找可见模块、头文件与导入库。自动发现模式下无需单独编写脚本 Build.cs、模块列表或逐函数绑定。已有 `Config/UEClingTypedScripts.json` 的项目优先使用手写配置。

## 怎样判断模块缓存是否正常

第一次使用一组 UE 头文件和编译选项时，状态栏可能显示 **Preparing UE header modules**。插件把适合模块化的原生头编译成 PCM，保存在该工程的 `Saved/UECling/TypedActions-*/pcm` 下。日常编辑保留这个目录，重启 Editor 后仍可使用。普通脚本头按文本编译。同目录脚本头使用 `#include "Helper.h"`，子目录用相对路径。

- **PCM … cached, … new** 统计本次编译实际检查的缓存中已有和新建的文件数。多个编译步骤用到同一份 PCM 只计一次。缓存中的模块未必都被脚本引用。
- **Up to date** 表示已有产物可直接使用，本次没有生成、编译或链接动作。
- 只改方法体、加普通辅助文件，通常无需重建原有的 UE 模块。第一次引入 UMG 等额外依赖时，编译器可能需要另一套模块。同名模块在不同宏、头文件搜索顺序或模块映射下可以有多个版本。
- 修改目标、工具链、原生头、编译宏或调试模式后，允许重新准备模块。若多次只改同一方法体仍看到新建 PCM，请保留相邻任务的 **Build Log** 和 `Saved/UECling/FileScripts/<任务 ID>/result.json`。其中的 `pcm_cache` 可用于核对具体路径。

评估保存速度时，分别记录首次准备、重启后使用现有缓存和连续修改到原对象执行新版的耗时。

## 从源码准备编译工具

- 准备 Visual Studio 2022 C++ 工具链、Windows SDK、CMake 3.24 以上、Python 3.12 以上和匹配的 LLVM、Clang、LLD 22.1.1。测试使用了引擎自带的 Python 3.13。初始化 [CppInterOp 子模块](.gitmodules)，对照[版本记录](Source/ThirdParty/ClingLibrary/CppInterOp.lock.json)准备同一代 Win64 RelWithDebInfo SDK。
- 对 LLVM 22.1.1 的 Clang 应用[错误清理修正](Tools/ScriptCompiler/patches/llvm22-using-directive-cleanup.patch)，重建 clangInterpreter 及其依赖后构建下列工具。下面的 PowerShell 示例从插件根目录运行。将 `$Llvm` 指向有三个 CMake 包的构建或安装根目录，`$Sdk` 指向已准备的 CppInterOp SDK。

```powershell
cmake -S Tools/ScriptCompiler -B build/ScriptCompiler -G "Visual Studio 17 2022" -A x64 `
    "-DLLVM_DIR=$Llvm/lib/cmake/llvm" "-DClang_DIR=$Llvm/lib/cmake/clang" `
    "-DLLD_DIR=$Llvm/lib/cmake/lld" "-DCPPINTEROP_ARTIFACT_ROOT=$Sdk" -DLLVM_COMPILER_JOBS=1
cmake --build build/ScriptCompiler --config RelWithDebInfo --parallel 4 `
    --target UEClingScriptCompiler UEClingFileCompileCloneWorker UEClingMemoryLink
```

在 `Source/ThirdParty/ClingLibrary/LLVM` 下按以下布局放置匹配的一组文件，随后再构建 UE 工程。

| 目录 | 内容 |
| --- | --- |
| `include/` | 对应的 CppInterOp、clang-c 与 clang 头文件 |
| `lib/RelWithDebInfo/` | `clangCppInterOp.lib` |
| `lib/clang/22/include/` | 同版本 Clang 内置头文件 |
| `bin/RelWithDebInfo/` | `clangCppInterOp.dll`、`UEClingScriptCompiler.exe`、`UEClingFileCompileCloneWorker.exe` 和可选的 `UEClingMemoryLink.dll` |

## 使用边界

- 自动发现支持一个带反射的头文件，里面可以有多个类，配套同名实现文件和其他文件名各异的普通 .cpp。反射生成器支持的字段与方法签名见[脚本示例](Tools/ScriptCompiler/AuthoringTypedScript.md)。非反射代码仍可使用原生 C++。
- 独立 Worker 负责脚本编译。文件脚本按依赖重建对象文件并生成一代 DLL/PDB。Notebook 使用独立的增量会话。两者可以共享经过验证的原生头模块。脚本原生代码在 UE 中执行，只运行可信源码。
- 修改方法体通常可以保留已有实例。改变类布局、声明依赖、编译环境或仍被持有的原生回调可能需要重启。普通 C++ 成员没有通用的自动状态迁移机制。
- 自动配置默认开启快速调试信息。如需更完整的 UE 类型，启动时指定 `-UEClingFullDebug`。Notebook 内存链接由 `-UEClingExperimentalMemoryLink` 单独开启，默认用普通 DLL。

更多细节见[编辑器和调试](Tools/ScriptCompiler/TypedProfile.md)、[编译器与缓存](Tools/ScriptCompiler/README.md)及[驱动测试](Tools/ScriptCompiler/tests)。
