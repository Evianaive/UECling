# 文件脚本热更新

本文针对 UE 5.9 Win64 Development Editor 的项目文件脚本。适用于自动发现的反射头、C++ 实现和 Script Struct 生成的头。Notebook 和内嵌源码的 Script Blueprint 各有自己的编译路径。请同时更新插件、Python 驱动和文件 Worker，再构建项目的 Editor 目标。

## 如何试用

打开 **Project Settings → Plugins → Cling → Script Files**。修改编译模式后重新打开项目，让首个 DLL 具备相应的入口。普通脚本编辑继续在同一个 Editor 中完成。

| 选项 | 默认 | 适用场景 |
| --- | --- | --- |
| Reload Script Functions (Experimental) | 关闭 | 保留函数入口、同一代全局状态和既有对象的虚调用。为符合条件的函数增加一次分派和读者计数。 |
| Reload Script Struct Methods Only (Experimental) | 关闭 | 仅为 Script Struct 生成的独立方法启用稳定入口。普通文件脚本、注册文件和函数库沿用原编译参数。 |
| Prewarm Script Definitions (Experimental) | 关闭 | 反复编辑同一个 CPP 靠后的函数。空闲时准备一个能复用前面声明和定义的父进程。 |
| 原生布局检查 | 随配套 Worker 启用 | 检查包括普通 C++ 成员在内的真实布局。代码或证据不足时保持严格判定。 |

只试用资产方法时，请关闭 **Reload Script Functions**，打开 **Reload Script Struct Methods Only**。前者覆盖全部符合条件的文件，打开后优先于后者。显式环境变量优先于项目设置。`UECLING_FUNCTION_RELOAD=struct` 只选结构体方法，`1` 使用原有全局范围，`0` 关闭。`UECLING_SCRIPT_LAYOUT=0` 会停用布局证据和函数入口。每个项目继续维护自己的 PCM。

`UECLING_FILE_PREFIX=1` 和 `UECLING_DEEP_PREFIX=1` 一起开启定义预热，仅开启前者保留头部预热。

### 验证一次 Script Struct 方法修改

1. 在已发布的结构体中修改一个类外定义的方法体。例如把 `return Adjusted() * Scale;` 改为 `return Adjusted() * Scale + 100;`。保持声明和行数不变。Script Blueprint 的内嵌方法已有独立的绑定表，无需启用这个选项。
2. 查看 `Saved/UECling/FileScripts` 对应任务的 `compiler.log`。`function partition` 行的 `changed=1 base_obj_reused=1` 表明复用了原始 OBJ。撤销到原始实现时可以看到 `reason=restored`，已有的缓存也可能直接命中。
3. 查看 Editor 日志。`file_script adoption=functions` 表明本次只更新了入口对应的实现。完整 DLL 和 PDB 仍会为冷启动保留。只有 Worker 生成增量的日志还不足以证明 Editor 使用了它。

驱动检查脚本目录下的 `UEClingGenerated/ClingMethods_F*.cpp` 和它引用的 `Game/...h`。两份生成文件必须有相同的资产 ID 和各自有效的正文校验值。仅在计算函数外代码的指纹时，Worker 忽略首行随正文改变的 32 个十六进制字符组成的校验值。文件本身、缓存、依赖、资产 ID 和 Clang 布局证据仍按原规则校验。修改声明、函数集合、源映射或其他输入时，允许回退到常规构建。请通过资产修改源码，避免直接编辑镜像文件。

## 一次编辑怎样生效

| 修改 | 处理方式 | 应观察的证据 |
| --- | --- | --- |
| 改动支持的函数实现 | 对照首版 IR、外层代码、引用集合和依赖，复用原 OBJ，生成改动函数的 OBJ。运行中只装入无初始化入口的代码 DLL。 | 编译日志 `base_obj_reused=1`，UE 日志 `adoption=functions` |
| 改回首版实现 | 如果基线仍然匹配，重新指向首版函数。 | `adoption=functions` 和 `changes=0` |
| 添加独立声明头 | Clang 仍然编译受影响文件，UHT 仍然验证注册。只有布局、类定义、生成声明和其余输入均一致时，允许继续使用已有实例。 | `checked Clang layout` |
| 同时扩展脚本类、普通内嵌值或按值脚本结构体 | 对整个受影响集合做一次预检，保存字段，注册并由 UE 重建对象，最后恢复匹配字段。 | `adoption=native_batch` 及 `classes`、`structs`、`instances`、`restored` |
| 改动不满足局部替换条件 | 尝试常规 DLL 路径和既有的属性或结构体更新路径。原生静态状态及旧指针不享有函数更新的保证。 | `adoption=body`、`properties`、`schema` 或 `defaults` 等 |
| 源码编译失败 | 继续使用上一代。修复后再保存。 | `build_failed` |
| 项目持有者拒绝更新 | 保留当前服务与类型。先处理日志中的拒绝原因。 | `update_rejected` |
| 迁移证据不足 | 尝试在单独的会话包提供新类型。现有资产仍绑定原类型。 | `migration_required`，勿把会话路径存入资产 |

一旦 UE 已接收注册器，通用回滚就不可靠了。`registration_incomplete` 表示原生注册已进入这个阶段。保留相关 DLL，并将后续定义隔离到会话包。不要在此状态下继续保存依赖半完成注册的资产。

## 函数、虚表和旧代码

适用范围是 Win64、未优化、无 C++ 异常的独立定义。普通函数、类外定义的成员函数、虚函数和取得它们的地址都能共用首版入口。构造、析构、编译器桩、内联、模板、变参、特殊调用约定和无法证明安全的引用仍用原路径。新增符号、改变静态初始化、改变源映射或外层 IR 都可能导致常规构建。缓存以原始 OBJ 为基准，连续修改时一次补丁包含相对原版的所有差异。

Worker 仍会分析源文件并生成足够的 IR 来判断改了什么。成功分离时只为改动部分生成机器码。驱动还为冷启动准备完整 DLL 和 PDB。工具不会按函数数量硬切整包替换。

**Editor 条件下的预热。** 当编译参数只定义一次 `WITH_EDITOR=1`，CPP 开头的单层 `#if WITH_EDITOR` 内有直接写出路径的 include 时，可预热到第一条声明。Worker 保留原指令，并用 Clang 确认实际读到了该位置。若前面的头关闭了这个分支，或预热位置之前出现复合、嵌套条件，就按普通方式编译。这个分支内不继续向后寻找方法切点。

**后台预热独立于 OBJ 复用。** 开启定义预热后，单文件按 Clang 记录的函数边界和最近一次修改位置选择前缀。一次有两三个 CPP 同时需要重编时，优先保留仍在用的热父，否则按实际克隆耗时选一个文件。多个文件首次同时变化、缺少编辑历史时先预热头文件。其他 CPP 仅因头文件变化而重编时，保留正在编辑的文件的热父，但继续核对其依赖。整批超过三个候选时跳过。只使用当前工程的只读 PCM。前缀、编译参数或依赖变化时重新验证，准备工作尚未完成时让前台编译先走。

函数调用通过当前线程持有的版本表进入实现。同一次嵌套调用保持原版本，另一个独立调用可看到新实现。代码只通过原 DLL 解析已有的全局变量、函数内 static 和本线程的 TLS。最后一个使用者返回后由游戏线程回收脱离的纯代码 DLL。拥有类型、虚表、析构、线程存储或外部回调的完整 DLL 保留到进程结束。不同编译基线之间不承诺静态状态、裸地址或指向内部成员的指针继续有效。

**代码仍可执行和对象仍有效是两个条件。** 在 UE 将要重建对象或重启服务前，若检测到仍有调用持有本代或旧代的函数表，状态会变为 `waiting_for_safe_update`。编辑器在后续帧重试，保存更新的源码会取代等待中的请求。该检查只覆盖经过入口的在途调用。它不会暂停任意 C++ 线程，也无法阻止宿主在检查后发起新任务。宿主必须停止向即将迁移的对象派发工作，并在预检时拒绝仍有外部借用的更新。

## 在已有脚本包中新增 Script Struct

编辑器可以把新增的 Script Struct 注册到当前会话。除纯数据定义外，还支持一部分带有普通内联成员函数的资产，例如继承 `FTableRowBase` 并提供只读查询的结构体。驱动会核对编辑器生成的头文件校验值、Clang 记录的基类、大小、对齐和字段偏移，以及每个注册文件实际读到的依赖。新增结构体单独使用的头文件随该结构体记录，共用的头文件和库仍参与包级校验。

日志中的 `adoption=struct_append` 表示仅追加了新类型，已有类型和实例继续使用原来的实现。此路径要求旧类型及其依赖没有变化。若同时修改旧布局，或新的内联声明包含静态存储、虚方法等不受支持的内容，驱动交给常规兼容性检查。出现 `migration_required` 时，旧版本仍然生效。

## 实例迁移的边界

- UHT 生成注册代码。Clang 提供每个类型的尺寸、对齐、基类、字段偏移和虚函数信息。旧 UE 类型、注册器和候选 DLL 必须分别通过检查。
- 支持添加成员，也检查总大小不变时的字段重排。旧字段按完整成员路径和声明匹配，新增成员使用新构造获得的默认值。直接反射属性继续使用 UE 的复制逻辑。嵌套的普通 F 类和按值脚本 USTRUCT 会展开，保存可识别的叶子值。支持整数、布尔、浮点、`FString`、`FName`、`TArray<int32>` 和一组常用 UE 数学值。迁移不复制整个对象、虚表指针、填充或分配器状态。
- 只有 UE 能发现并重建的对象才自动进入迁移。外部堆对象、栈对象、任意容器、未追踪的指针、未知资源和带特殊所有权的字段由持有者处理。遇到未覆盖的结构体参数、数组步长、外部按值存储或原生继承时，优先保留旧类型。
- UE 5.9 通过 `UE::StructUtils::FStructReinstancer` 收集受 UE 引用系统追踪的 `FInstancedStruct` 所有者。这个接口在引擎中标为内部 API，升级引擎要重新验证。这类间接持有的内容依赖 UE 的属性序列化，不能保证保留其中的未反射字段。普通 C++ 管理器另存的行标识、列映射、撤销记录和预览缓存仍需项目处理。

## 项目如何管理外部服务

已初始化的 Subsystem 集合可通过 `UCLASS(meta=(UEClingAutoActivate="true"))` 选择加入。只切换函数实现时保留当前实例。完整实现 DLL 更换时，即使 UClass 指针不变，旧实例的虚表也可能仍指向旧实现。此时先停用旧实例，在游戏线程安全时机用新的构造函数创建服务。服务若有需要保留的状态，请在宿主中根据 `Change.RestartedServices` 保存并恢复。是否创建实例依旧受具体集合、Outer 和 `ShouldCreateSubsystem` 控制。

若要随脚本包安装 Details 定制或第三方注册器，可以在整个脚本目录中提供一个导出工厂。模块构造函数只准备数据。实际的外部注册放在 `StartupModule`，在 `ShutdownModule` 对称解除。

```cpp
#include "Modules/ModuleInterface.h"

class FMyScriptServices final : public IModuleInterface
{
public:
    void StartupModule() override { /* 注册回调并记住句柄 */ }
    void ShutdownModule() override { /* 解除回调并释放句柄 */ }
};

extern "C" __declspec(dllexport) IModuleInterface* UEClingCreateScriptModule()
{
    return new FMyScriptServices();
}
```

这个工厂由 UECling 管理，不创建额外的 UBT 模块。只有完整基线更换才重建服务。命令行工具、会话包和失败的编译不会启动第二套服务。已经打开的 Details 面板若持有旧定制对象，仍需由项目刷新或释放。

需要处理独立缓存的**宿主模块**可依赖 `ClingRuntime` 并包含 `ClingFileScriptWorkspace.h`，在生命周期足够长的对象中注册以下委托。使用 `AddRaw` 时在关闭模块前用原句柄 `Remove`。脚本普通调用无需这个接口。

```cpp
Hook = ClingFileScripts::OnPackageLifecycle().AddRaw(this, &FMyModule::OnPackage);

void FMyModule::OnPackage(ClingFileScripts::EPackagePhase Phase,
                         const ClingFileScripts::FPackageChange& Change,
                         TArray<FString>& Errors)
{
    using namespace ClingFileScripts;
    if (!Change.ReplacedTypes.Contains(TEXT("/Script/DemoScripts.Row"))) return;
    if (Phase == EPackagePhase::Check && IsEditingRows())
        Errors.Add(TEXT("Finish the row edit first."));
    if (Phase == EPackagePhase::BeforeReplace) SaveRowsWithOldSchema();
    if (Phase == EPackagePhase::Committed) RestoreRowsByName();
    if (Phase == EPackagePhase::Cancelled) ReattachOldSchema();
    if (Phase == EPackagePhase::Incomplete) KeepSnapshotAndDisableEditing();
}
```

`Check` 只做只读判断。所有监听者在 `BeforeReplace` 都还能读取旧类型和正在运行的服务，之后才进入 `Deactivating`。成功后按稳定的类型路径重新查询字段，避免保留旧 `FProperty*`。`Shutdown` 是独立的包退出通知，不依赖上面的类型过滤。项目侧仅恢复自己拥有的缓存，避免第二次迁移 UE 已经恢复的值。

### 普通 C++ 对象由谁迁移

- UObject 内的值成员可以从外层对象找到，自动迁移以新旧两份布局和字段名为准。普通字段无需改成 `UPROPERTY`。它们仍然没有自动存盘、垃圾回收引用追踪或蓝图可见性。
- 对单独创建的 `FHandle`，宿主持有者应维护稳定 ID 到实例的映射。用 `Check` 拒绝仍有编辑事务、借用指针或后台读者的替换。在 `BeforeReplace` 按 ID 保存业务值，仍由创建方解除委托并销毁旧实例。在 `Committed` 用新工厂重建，按 ID 恢复值和引用。在 `Cancelled` 用旧工厂恢复。若只切换函数实现且对象布局不变，跳过重建。
- 宿主不应该靠遍历堆内存猜测对象类型。栈对象、指向成员的裸指针和容器外部缓存的元素地址都没有可自动重定向的身份。换代前由所属代码结束借用或拒绝此次操作。
- 载入正式类型失败时先看输出日志中的具体字段和阶段。批量迁移不会自动放行字段改名、删除、改类型以及未知原生存储。原有的单类属性路径仍可处理[已验证的属性转换](ScriptClasses.zh-CN.md#在同一次-editor-会话更新属性)。临时会话包中的候选定义可用于检查，不能替代资产正在引用的正式类型。

### 与发布版本的边界

这些开关只作用于 Win64 Editor 的文件脚本。编辑器在本机按工程构建 PCM。缓存键、编译器参数、指针和 DLL 地址不构成发布资产的身份。未来接入原生打包时，必须单独核对目标平台、编译宏和对齐，维持正式 `/Script/模块.类型` 引用，并保证脚本注册早于依赖它的资产。当前不向游戏分发编辑器 PCM、脚本编译服务或代码更新 DLL。
