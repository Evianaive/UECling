# 单个 C++ 方法的增量编译

这是可独立构建的 Win64 编译器和 Python 接口。它为一个 CPP 生成基线 OBJ，之后只为内容变化的可支持方法生成 OBJ。调用方保留原有表入口，将本次有效的全部增量 OBJ 链接为一份新代码 DLL。普通插件构建、TypedScript、Script Blueprint 和 Notebook 的默认行为保持不变。

## 从源码构建

使用与编译参数和 PCM 一致的 Clang、LLVM 22.1.1 及 Win64 MSVC 开发环境。在 `Tools/ScriptCompiler` 目录运行。下列两个 CMake 目录应指向实际的 LLVM 构建树。

```powershell
cmake -S MethodIncremental -B build-method -G "Visual Studio 17 2022" -A x64 `
    "-DLLVM_DIR=$env:LLVM_BUILD/lib/cmake/llvm" "-DClang_DIR=$env:LLVM_BUILD/lib/cmake/clang"
cmake --build build-method --config Release --target UEClingMethodCompiler --parallel 1
$env:UECLING_TEST_METHOD_COMPILER = (Resolve-Path build-method/Release/UEClingMethodCompiler.exe).Path
python -B -m unittest discover -s tests -p test_method_incremental.py -v
```

支持 Python 3.11 及以上版本。独立构建无需 CppInterOp。测试会生成一个没有引擎依赖的小型 CPP，切换两个方法、增加模板实例、恢复旧版本、制造编译错误并修改依赖头。可选的 `UECLING_METHOD_TEST_OBSERVERS` 只用于隔离宿主读取方法结果，默认关闭。

## 在一个会话里连续编译

参数文件是可信的 Windows Clang 驱动参数，首项是 `clang`，末项是 `-c`。不含输入源文件、OBJ 路径或依赖输出。可从以下最小输入开始。

```text
clang --no-default-config -nostdinc -std=c++20 -fno-exceptions -O0 -gcodeview -g -c
```

```cpp
struct Panel {
    int First() const { return 4; }
    int Second() const { return First() + 1; }
};
extern "C" __declspec(dllexport) int Run() { return Panel{}.Second(); }
```

```powershell
python -B -m MethodIncremental --compiler "$env:UECLING_TEST_METHOD_COMPILER" `
    --flags C:/Example/clang.rsp --source C:/Example/Panel.cpp `
    --output C:/Example/new-session --jobs 2
```

先收到一行 JSON，包含基线 OBJ 和每个方法的槽位 ID。在原路径修改 First 的返回值，保存后从标准输入发送一行 `build`。再改 Second 并发送 `build`，查看 `compiled`、`cached` 和 `objects`。发送 `quit` 结束。每次新会话使用独立的空输出路径。默认一个编译任务，调用者按 CPU、内存及同时执行的其他构建设置预算。

## 宿主集成边界

- 使用前由上层正常验证编译器、目标、宏、头文件搜索顺序及完整 PCM 代次。传入固定参数、只读的显式 PCM 和原编译工作目录。通过 `--watch` 或 `watch` 加入额外的配置文件。禁止把仍在生成的 PCM 当成只读输入。
- Python 接口为 `with Session(compiler, flags, source, output, cwd=..., watch=..., jobs=...) as session`。基线对象在 `session.base`，`session.slots` 按顺序给出限定名和 ID。每个 ID 对应现有 FPlan 的一个单槽单元。编译通过后使用 `revision = session.update()`，按 `revision.objects` 链接本代所有仍生效的变化。空列表表示回到全部基线实现。恢复较早的内容可以复用已核对的 OBJ。
- 在宿主发布前再次调用 `session.verify(revision)`，检查源码、依赖、快照、OBJ 和仍然有效的宿主代次。主 DLL 的身份、导入库、链接检查、在途调用保护及旧代回收仍由宿主负责。见 [ClingFunctionReload.cpp](../../../Source/ClingRuntime/Private/ClingFunctionReload.cpp)。CLI 只产出对象和诊断，不加载 DLL。
- 输入变化、失败或 `full-build-required` 时丢弃本次候选，维持现有版本。重新发现环境、走常规整文件编译或修正错误后重试。不要把新增特化或重载叠加到已经产生旧实例的快照。磁盘上的对象仅在当前会话内复用。

## 为什么限定到类的结尾

基线由 Clang 输出类及方法的源码范围。另一次准备只解析到类声明结束，避免文件末尾才出现的函数、特化和宏影响类内方法。旧快照只在独立编译进程里打开。方法识别依赖实际字节区间，类外声明、签名、上下文或不支持的预处理变化会退出增量路径。头文件和未命中的查找通过文件系统记录复核，NTFS 日志不可用时检查文件内容。宏、布局和工具变化需要新一代环境。

当前限单个全局作用域类中直接写出的类内定义，非静态、非虚、无参、无重载的 const 方法，返回 bool、32 位整数、指针或匹配的 FText。要求 x64 MSVC ABI、CodeView、关闭 C++ 异常和优化。局部静态、TLS、Lambda、局部类型、复杂宏、未知数据依赖等会被保守拒绝。不能依靠本工具更新跨 CPP 内联副本、已捕获的私有实现地址或任意对象布局。
