# 在 UECling 里写 C++ 脚本类

本文适用于 UE 5.9 Win64 Development Editor 集成版。需要可构建的 C++ 工程、Visual Studio C++ 工具链、Windows SDK、引擎配套的 .NET SDK 和 Python 3.11 或更新版本。测试用的是 CL 61469031 和引擎自带的 Python 3.13。

## 编辑同一份源码

1. 从[配套预览版本](https://github.com/Evianaive/UECling/releases/tag/ue59-llvm22-script-api-20261215) 下载 `UECling-UE5.9-Win64.zip`，解压到项目的 `Plugins` 目录，检查 `Plugins/UECling/UECling.uplugin` 是否存在。已经检出同版源码时只需下载工具包 `clangCppInterOp.zip`，解压到 `UECling.uplugin` 所在目录。
2. 启用 UECling，构建工程的 Win64 Development Editor 目标。UBT 和 UHT 导出当前目标的编译环境、公共类型和依赖关系。更换引擎、原生插件或构建目标后重新构建。
3. 在内容浏览器创建 **Miscellaneous → UECling Typed Script** 并打开。使用本分支的空项目可点 **Create UObject Draft** 或 **Create Actor Draft**。旧版的 **Create Script Draft** 生成 UObject。第一次 **Save and Build** 才把草稿写进项目的 `Scripts/`。已有源码也可以先放在这个目录，再创建资产。
4. 在 UE 内的源码页或外部 IDE 中修改相同的 UTF-8 文件。**Ctrl+S** 保存，**F7** 保存并编译，外部保存也可触发构建。源码有未保存改动时，外部修改会提示冲突。先保留自己的改动，再重新加载。编译失败时点击诊断跳到相应文件和行。
5. 状态变为 **Active** 后，类注册到 `/Script/<项目名>Scripts`。保持包名和类名稳定。可从蓝图调用公开函数，或从其他脚本通过普通 C++ 语法访问。

已有 `Config/UEClingTypedScripts.json` 的项目优先使用手动配置。自动模式无需为脚本手写这个文件、Build.cs、UMG 依赖或逐函数绑定。自动配置和每次构建记录在 `Saved/UECling/FileScripts/`，可从 **Build Log** 查到当前日志。

## Actor、组件和普通 C++ 文件

[完整的计分板示例](examples/ActorAndNative/README.zh-CN.md) 在同一个脚本包里组合了 `AActor`、`UActorComponent`、反射结构体、普通 `F` 类和模板。要生成 Actor，给 `AActor` 的派生类写 `UCLASS()` 和 `GENERATED_BODY()`，保留 A 前缀。自动模式会调用引擎的 UHT。

**UECling Typed Script** 是管理脚本源码的编辑器资产。普通 `FScoreLedger` 随包编译，组件可像使用其他 C++ 成员一样持有它。需要反射的值类型可以单独声明为 `USTRUCT`。目前纯普通类目录不能独自成为自动注册包，至少保留一个有配对实现的反射类。

在本分支构建的自动模式编辑器里，用 **Files** 搜索并打开 `Scripts/` 下的 `.h`、`.cpp`、`.hpp` 和 `.inl`。打开辅助文件不会改变资产中保存的实现文件列表。脚本编译器只把 `.cpp` 当作独立编译单元。修改模板定义的影响范围取决于谁包含了定义。有限类型可以采用示例里的显式实例化方式。

## 最小例子

在 `Scripts/ScriptGreeting.h` 中写标准 UE 反射声明。文件名、`.generated.h` 和实现文件的基本名称要一致。

```cpp
#pragma once
#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "ScriptGreeting.generated.h"

UCLASS(BlueprintType, Blueprintable)
class UScriptGreeting : public UObject
{
    GENERATED_BODY()
public:
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    FString Prefix = TEXT("Hello, ");

    UFUNCTION(BlueprintCallable, Category="Script")
    FString Greet(const FString& Name) const;
};
```

在 `Scripts/ScriptGreeting.cpp` 中写实现。

```cpp
#include "ScriptGreeting.h"

FString UScriptGreeting::Greet(const FString& Name) const
{
    return Prefix + Name;
}
```

[ScriptRich.h](examples/NativeReflection/ScriptRich.h) 和 [ScriptRich.cpp](examples/NativeReflection/ScriptRich.cpp) 是包含多参数、输出参数、容器、枚举、结构、动态多播委托、静态函数和蓝图事件的实测示例。只复制这对文件即可独立使用。要测试跨文件继承，再把 [Widgets](examples/NativeReflection/Widgets) 子目录连同目录结构复制到同一项目的 `Scripts` 下。

## 让 UE 编辑器处理 include

- **Show includes** 展开文件头，**Fold includes** 收起安全的连续 include 区域。磁盘文件保留完整内容。编辑器中的行号跳转和诊断按原文件坐标处理。
- **Auto include** 在 UE 内编辑时跟踪新出现的类型。输入 `UUserWidget* Widget;` 时，唯一匹配会加入 `#include "Blueprint/UserWidget.h"`。头文件内的 `.generated.h` 保持最后。可以展开检查、手动调整或关闭自动补齐。
- 候选来自目标内的 UE 和项目公共反射类型、常用 C++ 模板、项目 `Scripts` 目录内已打开及未打开的头文件。只为确定的用法补齐。重名、宏环境、条件编译、显式前置声明、复杂文件头及未知类型需要手工处理。
- 编译阶段按已保存的源码执行。不会在编译前偷偷补写源文件。外部 IDE 的自动 include 由该 IDE 控制。

**只想试一条命令时**，可以在输出日志底部选择 **Cling**。输入 `UE_LOG(LogTemp, Display, TEXT("Cling type %s"), *UUserWidget::StaticClass()->GetName());`，建议列表会显示补齐的 `#include "Blueprint/UserWidget.h"`。按 Tab 可以展开，按 Enter 直接提交。输入 `.r` 可以重置会话。编辑器设置中的 **Console Auto Include** 只控制这个输入框。

命令使用工程导出的公开反射类型和部分常用 Core、Slate 类型。普通 C++ 类也有一组内置映射，例如输入 `FSlateApplication::IsInitialized();` 可补齐 `Framework/Application/SlateApplication.h`。控制台没有当前脚本的相对目录，不会猜测相邻脚本头的位置。遇到重名、未收录的普通类或宏控制的声明，仍需手写 include。控制台与 Notebook 分开保存变量和函数，采用已就绪的文件脚本环境时可以共享原生 PCM。

## 安装可选的增强编辑器

内置编辑器可以直接编辑、保存、编译、补 include 和跳转错误。点 **Get UECppEditor** 或下载 [UECppEditor 0.2.0 源码包](https://github.com/Evianaive/UECppEditor/releases/tag/v0.2.0-ue59)。关闭 Editor，把压缩包解压到工程 `Plugins`，在项目根目录运行以下命令，替换为实际引擎根目录。

```powershell
& .\Plugins\UECppEditor\Install-UECppEditor.ps1 -EngineRoot 'D:\Path\To\UE_5.9' -WithClice
```

公开包包含源码，首次需本地构建。已有同引擎兼容二进制的用户只需安装、启用并重启。UECling 在运行时发现增强编辑器。无需为此重编本版 UECling。显式禁用 UECppEditor 或传入 `-UEClingBasicEditor` 可使用内置视图。

不加 `-WithClice` 仍可用增强文本视图。语言功能依赖外部 clice 和首次成功构建生成的 `Saved/UECling/FileScripts/compile_commands.json`。可通过 `UECPPEDITOR_CLICE` 或 `-Clice="D:/Tools/clice/bin/clice.exe"` 指向已有程序。用 **F12** 跳转定义，**Alt+左/右** 往返，**Ctrl+Space** 请求补全。参考 [UECppEditor 安装与许可说明](https://github.com/Evianaive/UECppEditor/blob/v0.2.0-ue59/README.md)。

## 启动地图与上次可用版本

Win64 编辑器启动时，UECling 会先尝试把上次在正式脚本包里成功注册的类和结构体装回原来的路径。默认包名为 `/Script/<工程名>Scripts`。只有编译成功、实际注册通过且没有依赖蓝图错误的版本才会更新记录。会话内临时类型不会接管旧资产。

本机记录在 `Intermediate/UECling/FileScripts/LastInstalled.txt`，引用 `Saved/UECling/FileScripts/<作业 ID>` 下的编译结果和对应的脚本 DLL。插件检查工程、引擎、目标导出、构建配置、脚本头和产物。清理缓存后会重新构建。请勿跨工程复制这份记录。

只改实现文件时，编辑器可以先用旧版打开地图，再在后台验证和编译源文件。构建出错会保留可用版本。没有可用版本时，依赖脚本的地图会在加载前等待首次构建。失败或取消等待会跳过地图。修好脚本后重新打开即可。未引用脚本的地图无需等待。

普通资产的加载入口有时无法取消。未能解析脚本包时，插件在编辑器中禁止保存受影响的包。即使之后脚本编译成功，也需要从磁盘重新加载这些资产，确认属性正确再保存。这里的保护针对未烘焙的编辑器资产，不涵盖打包运行时。

## 头模块缓存

在项目设置中搜索 **Lazy Module Header Lookup**。自动管理的文件脚本默认勾选。工具在生成的模块清单里写入头文件字节数，Clang 可以推迟查找尚未用到的头。候选头仍按实际依赖选择，宏和内容校验继续生效。手写配置可在启用自动头模块后设置布尔值 `win64_ue_modules.header_sizes`，省略时保留原行为。

已开始构建的自动脚本在切换设置后会排队使用新模式。无需重启 Editor。第一次切到另一种模式可能需要创建一套 PCM，这段时间仍可使用当前已加载的脚本。切回后可以复用匹配的 PCM。缓存目录为 `Saved/UECling/TypedActions-<包名>/pcm/Win64_Editor-<配置摘要>/`。请勿将这份 Editor 缓存用于游戏打包。

自动配置下，新增或改名一个反射头会切换生成头目录，防止已经删除的 `.generated.h` 残留。原生依赖探测确认未读脚本生成头时，Worker 单独构建 UE 模块，这个编译单元没有脚本生成头搜索路径。脚本和注册代码仍保留完整的搜索顺序，只读导入已校验的 PCM。若新头引入了不同的原生模块、修改了宏或改变了原生搜索范围，仍可能需要新建 PCM。原生依赖读到了脚本生成头或无法统一导入时，使用包含脚本目录的独立模块缓存。

UE 5.9 的反射入口 `GeneratedCppIncludes.h` 已经包含 `UObject/Object.h`。自动生成的原生依赖探测文件固定这个入口的位置，避免从结构体切换到手写类作为注册主文件时打乱相同的模块表。若探测确认原生头没有使用脚本目录，构建原生 PCM 时也会省去插件为跨目录引用自动加入的脚本主头目录。脚本自身的搜索顺序不变。

编辑 Script Struct 的单行方法时，如果上一次完整的 Clang 扫描已经确认了宏和禁用标识符，简单语句的改动可复用依赖。修改的实现仍要编译和链接。修改 include、条件编译、使用宏或缺少证据时会重新检查依赖。生成文件和报错行列保持原样。

## 反射生成与热更新

- 单个简单的 UObject 头仍可走已有生成器，保留它支持的整数默认值更新和受限字段迁移。复杂反射签名、其他基类和多个反射头交由目标引擎的 UnrealHeaderTool（UHT）解析。手写配置的一个注册项可选择 `reflection` 为 `auto`、`uht` 或 `typed`。原生 UHT 路径需要匹配的 `win64_ue_modules` 目标导出和 UE 5.9 的 Params 生成格式。
- 自动配置支持只有 `USTRUCT` 的脚本包和完全在头文件里实现的类。项目中可以没有手写的 `.cpp`。缺少配对实现时，插件把内部编译单元写在 `Saved/UECling/HeaderUnits/`。每个反射头最后 include 自己的 `.generated.h`，各文件夹的反射头基本名必须唯一，各 .cpp 的基本名也要唯一。类之间写正常的 include。脚本仍属同一个包和 DLL。自动模式会重新发现这些文件，修改文件集合后在资产中重新加载。手写计划可在同一个 `typed_headers[0]` 里用 `additional_headers` 列出附加头文件，并声明对应对象和链接输入。
- UHT 在独立的 .NET 进程使用引擎的 `UhtSession.Run`。每次生成使用新的会话，复用已加载的 UHT 程序集、类型表和配置。宿主不可用时尝试引擎自带的 UBT UHT 模式。临时清单只允许脚本模块写出生成代码，原目标模块只读。目标依赖索引失配时使用完整目标。若需强制完整目标进行对照，在启动 Editor 前设置环境变量 `UECLING_UHT_FULL_TARGET=1`。
- 生成位置由临时清单的 `OutputDirectory` 和 `GeneratedCPPFilenameBase` 指定。按需在 `Saved/UECling/TypedActions-<包名>/generate-registration/<代次>/<core|indexed|target>/uht/` 生成每个头自己的 `.generated.h` 和 `.gen.cpp`、每个包的 `.init.gen.cpp` 等文件。稳定头文件搜索位置为同一缓存的 `typed-current/<指纹>/`。不要把生成文件复制到 Scripts，或提交构建缓存。
- 多个反射头共用一次 UHT 生成。同一编译服务内，首次解析选中的原生头后会写一套独立缓存。后续生成会检查目标、工具、原生头内容及缓存文件，脚本头每次都读本轮源码。原生输入或缓存变化时重新解析。启动编辑器前设置 `UECLING_UHT_INPUT_CACHE=off` 可关闭这项复用。
- 开启自动头模块的多头脚本包，会为每个反射头单独编译一份注册 OBJ。包入口保留类型检查、注册顺序和重载操作，所有文件仍链接为一个 DLL。稳定的注册源码位于 `typed-registration/<指纹>/`。修改头文件会检查对应的注册文件、包入口和所有直接或间接依赖它的代码。只改 .cpp 通常复用全部注册 OBJ 和已有的原生 PCM。若原来依赖合并编译时前一个文件带来的宏或声明，请补齐自己的 include，或在启动前设置 `UECLING_SPLIT_REGISTRATION=off` 进行对照。
- 在编辑器保存时，空闲且匹配的编译服务会直接接收任务。目录监听仍通知各个编辑窗口，只有正在构建的同一批文件且内容逐字节相符时才合并通知。外部编辑、删除或新的保存会触发后续构建。
- 首次安装由 UECling 在游戏线程登记类型。兼容的方法更新会维护现有类和实例，并更新反射函数入口。已构造对象的普通 C++ 虚表、构造默认值、未反射的状态等没有通用迁移保证。属性变化能否在线应用请看下文。UECling 不热更原生 UE 模块。
- 编译器、UHT 和链接器在进程外运行。通过检查的本机脚本代码最终在 UE 内执行。只运行可信脚本，避免在 DLL 静态初始化阶段创建 UObject 或做持久性操作。编译失败不会替换正在使用的上一版。插件没有为任意脚本运行错误提供隔离。

### 取得刚编译的类和结构体

Win64 Editor 在注册完成后发布一组类型。打开 **Script Build Status** 可分别查看资产正在用的类、最近成功注册的类型及实际包路径。

| 状态 | 本次结果 | 旧对象和资产 |
|---|---|---|
| `active` | 正式路径已安装新定义，或源码与现有版本一致 | 使用正式包。发生重实例化时需重新取得对象、类型和字段指针 |
| `migration_required` | 编译成功，新类型已在临时包注册 | 仍按原布局运行。处理提示中的迁移障碍后可以重试 |
| `build_failed`、`load_failed` | 本次没有发布新类型 | 先检查诊断。修正后重新保存 |

例如，项目名为 `PlainGame`，文件 `Scripts/Point.h` 可以单独存在。

```cpp
#pragma once
#include "CoreMinimal.h"
#include "Point.generated.h"

USTRUCT(BlueprintType)
struct FScriptPoint
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere, Category = "Point")
    float Radius = 6.25f;
};
```

在依赖 `ClingRuntime` 的宿主代码中，用声明时的路径查询。只在游戏线程调用这些接口。

```cpp
#include "ClingFileScriptWorkspace.h"
#include "UObject/StructOnScope.h"

void PreviewPoint()
{
    if (UScriptStruct* Type = ClingFileScripts::FindLatestStruct(
        TEXT("/Script/PlainGameScripts.ScriptPoint")))
    {
        FStructOnScope Point(Type);
        // 用 Type 读取 Point.GetStructMemory()。两者必须属于同一版本。
    }
}
```

类使用 `FindLatestClass`。反射名去掉 C++ 的 `F`、`U` 或 `A` 前缀。普通 C++ 管理器也能订阅 `OnReflectionChanged()`，通知后从 `GetLatestReflection()` 读取清单，按各自的生命周期注销监听。此通知只表示可查询新定义。存量模板、外部容器和业务缓存的转换由持有者决定。

如果不能安全重建旧对象，UECling 会将候选 DLL 的独立副本注册到 `/Script/UEClingSession_<ID>`。旧实例继续使用原来的类型和销毁代码。临时路径只在本次进程内有效，不能保存到资产，也不会自动切换蓝图父类、注册子系统或替换普通 C++ 指针。不要把临时类型的实例强转为旧布局。通过正式路径调用 `FindObject` 仍会取得原来的类型。

已注册的映像会驻留到进程结束。不同版本会占用额外内存，文件级状态、函数内 `static` 和 TLS 可能各有一份。持久业务状态应由版本之外的宿主管理。编译器与 UE 进程隔离，脚本自身的构造函数、静态初始化和业务代码依然在 UE 进程执行。

### 在同一次 Editor 会话更新属性

自动配置的 Win64 文件脚本有两条更新路径。下文介绍原有的单类属性更新。配套 Worker 已能额外提供 Clang 布局，在符合条件时支持多类一起重建、按值脚本结构体和已知的普通成员。详见[原生布局检查和对象迁移](NativeReload.zh-CN.md#实例迁移的边界)。两条路径都要求候选成功编译并通过预检。

使用自动配置的 Win64 Editor 脚本时，先让类成功加载。只改一个已有类的 `UPROPERTY` 声明，保持包名、类名、基类、其他声明、外部依赖和 ABI 不变。保存后等状态变为 `active`。可以同时改几项属性，也可以改普通 .cpp 实现。各反射头各放一个脚本类。即使属性使生成器自动从简单模式切换到 UHT，也可在通过检查后继续。

例如，给类加上这两行，保存后查看已有实例。再把默认值改成 39，使用默认值的对象应跟随更新。显式改过的值应保留。重建时，和旧默认值相等的值按继承处理，无法识别用户手工填入的相同数值。

```cpp
UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Example")
int32 Extra = 23;
```

- Editor 在游戏线程安全时使用 UE 的原生重实例化。PIE、事务或 GC 期间会等待。类与对象地址可能改变，使用受 UE 跟踪的引用，在更新后重新取得对象和属性。别缓存裸地址、成员偏移或旧的 `FProperty*`。
- 单类属性路径一次只更新一个类的属性。自定义构造函数、未反射成员、原生派生类、同头的多个类和不明确的声明会限制这条路径。其他类的布局需保持不变。手写配置仍走原来更窄的兼容性检查。
- 新增字段不能与已加载的蓝图子类成员同名。如果已加载的蓝图变量节点还在读写要删除或改类型的字段，先修改对应节点并编译蓝图。提示会列出冲突蓝图和成员，或直接列出引用节点。
- 删除字段、改名或改类型前先处理旧值。改名按删除和新增处理。`int32` 与 `float` 间可精确转换的已加载自定义值能保留。无法保留时会显示 `migration_required`，旧版仍可调用。在原有类上迁移或恢复受影响的值，再保存更正后的代码，或重新发起构建。检查仅覆盖当前加载的对象，无法替你迁移未打开的磁盘资产。
- `build_failed` 时修正源码即可。`blueprint_errors` 表示原生类已经换新，依赖蓝图需要修正，先别保存出错资产。`registration_incomplete` 表示 UE 已进入正式注册但结果未能确认。此时保留日志，后续构建仅尝试独立会话包。
- 加载新版脚本 DLL 可能重新初始化文件级变量和函数内 `static`。缓存命中相同的 OBJ 也会出现这种情况。需要跨版本保留的业务状态优先放在可迁移的属性或生命周期独立的对象中。

### 仅作列定义的结构体扩展（实验性）

对于仅提供字段名和默认值的表结构，可以从第一次加载时就在一个 USTRUCT 上声明 `UEClingSchemaOnly`。每个脚本包仅支持一个这样的目标。该声明承诺没有跨更新存活的按值实例，包括普通 C++ 内存、容器、外部存储和 `FInstancedStruct`。已加载的反射属性、容器元素、函数参数或派生结构体按值使用它时会阻止扩展。插件无法枚举所有非反射内存，不能对一般数据对象使用此标记。

```cpp
USTRUCT(BlueprintType, meta=(UEClingSchemaOnly))
struct FRowSchema
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere) double Width = 120.0;
    // 首次加载后可再添加 UPROPERTY(EditAnywhere) double Height = 80.0;
};
```

单独添加 `double`、`float`、`int32` 或 `bool` 字段，保留已有字段的声明和相对顺序。新结构体必须确实增大。需要把数据补入已有表时，可给同包脚本 Actor 的无参、无返回值原生方法加如下标记。引号里写反射名，去掉 C++ 的 `F` 前缀。

```cpp
UFUNCTION(CallInEditor, meta=(UEClingOnSchemaExtended="RowSchema"))
void RefreshColumns();
```

成功扩展后，当前 Editor 世界内该类的直接实例各执行一次。这个方法需要自行取得最新版 `FRowSchema::StaticStruct()`，保留现有行和列，只给新列填初始值。不要在回调中保存资产或发起嵌套重载。未声明回调时只更新定义。删除、重命名、修改列或与类布局一起变更需要另外的迁移逻辑。

### 同一个对象会调到哪一版

自动文件脚本在本次 Editor 进程首次成功后才有可用的原生类。重启时即使留有上次的 OBJ、PCM 和 DLL，也要等本次类型注册成功，再打开依赖该类型的资产。旧版目录式 ScriptCache 的 `current` 和 `previous` 回退只处理它自身的类型。若资产因缺类而读错，避免保存，待脚本激活后从磁盘重新加载相关资产和关卡。

用一个脚本 Actor 在同一 Editor 连续编译三个版本，令各版分别返回 1、2、3。在这个测试里，函数体可以更新，保存的地址有独立的生命周期。

| 调用方式 | 在三个版本中观测到的值 |
|---|---|
| 通过刷新后的 UFUNCTION 进入新版，调用普通函数或显式限定的成员 | 1 → 2 → 3 |
| 通过 Actor 旧虚表调用覆盖函数 | 1 → 1 → 1 |
| 热更后再生成 Actor，观察其构造初始化和虚调用 | 1 → 1 → 1 |
| 由新版代码创建临时 F 对象，调用它的虚函数 | 1 → 2 → 3 |
| 每一代先读取持久 F 对象的虚调用、委托和函数指针，随后显式重建对象、重新绑定 | 重建前 1 → 1 → 2，重建后 1 → 2 → 3 |

上表测试的是只更新函数体。类属性重建或列扩展成功后，UHT 路径会刷新同包脚本类的新实例构造入口，不改写已有对象的虚表。当注册入口仍绑定原始类构造器时，重新生成一个 Actor 也不保证切到新虚表。将常改的逻辑放到可刷新反射入口下的普通函数中。自己注册的委托、定制面板等要对称注销并重新建立，新对象可以用新版实现重新创建。普通虚函数、持久对象布局或构造规则的修改需单独规划迁移。即使类的大小没有变化，交换两个同类型字段也会改变原数据含义。

若需要保留已保存的函数指针和旧虚表中的调用入口，可在项目设置里开启 **Reload Script Functions (Experimental)**。首次编译时就必须具备入口，之后以日志中 `adoption=functions` 为准。仅限符合条件的函数。请参考[稳定入口、脚本服务和外部对象管理](NativeReload.zh-CN.md)。

## 脚本和 UE 之间的内存所有权

升级插件和配套工具后，关闭编辑器，重新构建项目的 **Win64 Development Editor** 目标，再启动编辑器。请保留 UBT 为 `ClingLoadModule` 生成的导入库。缺失或版本不匹配时，重新构建该目标。实验性的 `-UEClingExperimentalMemoryLink` 还需要配套的新版 `UEClingMemoryLink.dll`。

默认的 UE 5.9 Win64 编辑器中，文件脚本和 Notebook 使用 UE 全局 `new` 和 `delete`。普通 C++ 对象可以按接口约定交给另一侧销毁。`new T` 对应 `delete`，`new T[n]` 对应 `delete[]`。跨版本保存对象还要确保原来的类型布局、析构代码和回调仍然有效。

`malloc/free`、类自定义分配器和第三方库的释放函数仍按各自接口使用。`UObject` 通过 `NewObject` 等 UE 接口创建，交给引擎管理生命周期。不要对其手动 `delete`。

如果报告 `UFunction layout mismatch`，按引擎 `CoreUObject` 的构建设置重新构建项目。安装版引擎使用 `WITH_LIVE_CODING=1` 时，请从 UBT 构建命令中移除 `-NoLiveCoding`。这个宏决定 `UFunction` 内部字段的布局，编辑器里的 Live Coding 功能仍可保持关闭。

## 本机计时参考

在 UE 5.9 CL 61469031 的 Win64 样本中，基础类仅向 UHT 提供 72 个 CoreUObject 头和一个脚本头。常驻宿主预热后，单次 UHT 中位约 230 毫秒。给该类增加 `TObjectPtr<UUserWidget>` 后，依赖涉及 23 个原生模块，共读取 607 个头。预热 UHT 约 2 秒，全目标对照约 21.6 秒。五份 UHT 原始输出逐字节一致。这些时间单独计算反射生成，不包括编译、链接或启动 Editor。

早期 UMG 样本第一次创建 6 个原生 PCM 的完整脚本构建约 55 秒。加一个 FName 属性并重启时，复用了全部 6 个，脚本构建约 8.2 秒。接下来只改函数体，同一编辑器内四次构建约 1.06–1.08 秒，同一对象的输出从 15 依次变成 42、43、44、45。时间取自脚本构建服务，未计入编辑器轮询和调用。不同模块、缓存和机器会改变结果。

双头文件的 [ScriptBoard](examples/NativeReflection/Widgets/ScriptBoard.cpp) 例子中，UMG 只在子类出现。新工程需要分别准备父类、子类和注册代码的原生编译环境。本机首次创建 14 个 PCM 的脚本构建为 124.2 秒。随后修改父类方法体，子类对象通过正常 C++ 调用获得新的结果。四次热编辑服务用时中位 963 毫秒，从 UE 入队到状态变为 Active 的中位数为 1,014 毫秒。重新打开同一工程复测分别为 971 和 1,021 毫秒。首次准备、脚本构建和编辑器生效分别计时，无法保证所有项目都在一秒内。

关于脚本为什么沿用 MSVC 头和库、UE 的分配器和 DLL 自己的线程局部变量如何共存，见 [Win64 链接学习笔记](Win64Linking.zh-CN.md)。

更多用法见 [Win64 工作流](TypedProfile.md) 和 [生成器范围](AuthoringTypedScript.md)。
