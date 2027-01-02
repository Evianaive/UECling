# UECling

在 UE Editor 中编写、编译和调试 C++ 脚本。这个集成分支的源码已在 **UE 5.8.4（CL 58902052）和 5.9.0（CL 61469031）Win64 Development Editor** 构建并验证了内置编辑器和 Script Blueprint。可从脚本资产、增量 Notebook 或输出日志的 Cling 输入框运行 C++。只热更新项目的脚本，保留引擎和项目原生模块的构建流程。

## 代码保存在什么地方

| 使用方式 | 编辑和保存的位置 | 编译后由谁管理类型 |
| --- | --- | --- |
| 文件脚本 | 工程的脚本目录，默认 `Scripts/`，可用外部 IDE 或 UECling Typed Script 编辑 | 文件编译服务调用 UHT 和独立 Worker，向 UE 注册原生脚本类型 |
| [原生脚本与配置资产](Tools/ScriptCompiler/NativeGame.zh-CN.md) | 共享 C++ 放在 `Scripts/`，每份资产独立保存默认值 | 选择已注册的脚本父类，UE 生成资产子类。支持导出独立的 Win64 Development 游戏工程 |
| [Script Struct](Tools/ScriptCompiler/examples/StructMirror/README.zh-CN.md) | Content 下的定义资产，点击 **Compile Script Struct** 生成供 C++ 使用的文件 | 与手写文件共用编译服务，注册 `UScriptStruct` |
| [内嵌源码的 Script Blueprint](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md) | Content 下的蓝图资产，保存字段、签名、C++ 方法和草稿 | Kismet 生成蓝图类，Clang 提供对象布局并编译方法。资产编辑不跑 UHT，限 Editor 和 PIE |

**UECling Typed Script** 资产只记住一个头文件路径和一组实现文件路径。脚本目录中有可发现的反射头时，自动模式会直接编译文件，无需创建这个资产。复制资产不会复制 C++ 源码。普通模板、辅助函数及非反射类可跟随脚本一起编译。

下文示例沿用默认的 `Scripts/`。在 **Project Settings → Plugins → Cling → Script Files → Script Source Directory** 可以指定项目内的其他目录。已有文件和资产路径需要单独迁移，详见[设置与迁移步骤](Tools/ScriptCompiler/Settings.zh-CN.md)。

在内容浏览器选择 **Add → Miscellaneous → Cling Script Struct**。以前的 **Data Asset → Cling Script Struct** 仍然可用，两个入口创建同一种定义资产。

在内嵌源码的 Script Blueprint 中，输入 `Weapon->` 或按 **Ctrl+Space** 补全成员。当前编辑框的 clice 就绪后由它独立补全，启动中、断开或未安装时自动使用内置提示。两套结果不会混排。**Script API** 或 **Ctrl+Shift+Space** 可手动搜索未引入的项目脚本。**Auto include** 默认打开，头文件写入草稿。详见[编辑时的提示与头文件](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#脚本提示与头文件)。

例如在 Content 的 `Combat/Damage` 里编辑 Script Struct，手写脚本可以直接 `#include "Game/Combat/Damage.h"`。Typed Script 可以打开这个生成头并从中推导 include。带有 Script Struct 生成标记的文件只读，请回到定义资产修改。手写类与生成的蓝图函数库共存时，自动发现优先选择手写类。

## 下载和安装

开发当前分支可以用 `git clone --single-branch --no-tags --branch integration/uecling-script-assets https://github.com/Evianaive/UECling.git UECling`，跳过早期 DLL 所在的历史。已有仓库可以先用[本地分支检查和工作树迁移指南](Tools/GitHistory/README.zh-CN.md)判断是否需要操作。

**[2027.01.01 R2 预览版](https://github.com/Evianaive/UECling/releases/tag/ue59-llvm22-script-assets-20270101-r2)** 保留 Win64 Clang 成员指针修复，并加快 Script Blueprint 连续编辑时的[依赖校验](Tools/ScriptCompiler/CacheLayers.zh-CN.md#重新打开已保存的-script-blueprint)。R2 更新了 `UEClingScriptCompiler.exe` 和 Python 工具。关闭编辑器后一起更新插件源码和配套 SDK。首次使用可能需要重新准备 PCM。

Script Blueprint 增加了类默认值、变量元数据和脚本类筛选。软路径的 `AllowedClasses` 可写成 `"/Game/UBP_Item.UBP_Item"`。修改符合条件的单个反射方法时，编译器可复用其他方法以及引擎容器模板。详见[增量编译与缓存](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#方法体修改与缓存)。

可以从 `UDataAsset`、`AInfo` 等[没有 Blueprintable 的兼容原生类](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#原生父类的范围)创建 Script Blueprint 或换父。已有脚本与可用 PCM 的工程会在后台预读目录索引，加快[重开地图时的脚本恢复](Tools/ScriptCompiler/CacheLayers.zh-CN.md#重新打开已保存的-script-blueprint)。可用 `-NoClingIndexWarmup` 关闭预读。

在 [UMG 设计器中绑定脚本控件](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#从-widget-blueprint-绑定脚本里的-slate-控件)时，可以继承 `UNativeWidgetHost` 编写 Slate，用 `Score` 和 `FGetInt32 ScoreDelegate` 暴露属性。外层 Widget Blueprint 可以直接选变量，也可以用 **Create Binding** 创建取值函数。需要向蓝图广播事件时，用[事件分发器](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#让普通蓝图监听脚本事件)。

**UE 5.8.4 用户**请用本标签的源码和配套脚本工具，在项目所用引擎上重新构建 Editor 目标。完整安装包面向 5.9。不要在两个版本间复制插件模块 DLL、项目编译信息或 PCM。5.8.4 验证使用内置编辑器。5.9 组合包提供 [UECppEditor](https://github.com/Evianaive/UECppEditor/commit/c53bfcc7a209618fb371ce1d4392764d4f725097) 和 clice 1.0.0。两种编辑器都支持 `SNew` 和 `SAssignNew` 补全。

用 `Weapon->GetAm` 补全时，若 clice 同时返回 `GetAmmo()` 和 `GetAmmo_Implementation()`，组合包优先选择能触发蓝图覆写的 `GetAmmo()`。仍可输入 `GetAmmo_I` 明确选择实现。`Super::` 的候选次序保持不变。

在 [GitHub Releases](https://github.com/Evianaive/UECling/releases) 下载时，请核对版本。UE 5.9 Win64 的两种完整安装包任选一种即可，都需要在本机编译项目的 Editor 目标。

升级时先保存脚本并备份项目。请同时更新插件源码、Python 工具和 SDK。本次更新的 `UEClingScriptCompiler.exe` 支持用 NTFS 变更记录加快 PCM 和导入库的核验。升级后第一次使用可能重建缓存。只拉取 Git 源码时，把本标签的 `clangCppInterOp.zip` 解压到 `UECling.uplugin` 所在目录。两个完整包已包含对应 SDK。12 月 25 日或更早的版本还需用资产里的源码重新生成适配 V3 接口的方法模块。

升级原工程时保留本机的 `Saved/UECling/ScriptBlueprint/Accepted`。编辑器只会自动恢复曾在本机编译通过且内容仍然匹配的方法。新检出、仅复制资产或清空 Saved 后，请先核对来源和草稿，再按 F7 编译可信源码。不要把本机编译记录提交到版本库或分发给其他用户。

| 文件 | 解压位置 | 用途 |
| --- | --- | --- |
| `UECling-UE5.9-Win64.zip` | 项目的 `Plugins` 目录 | 内置编辑器和脚本工具 |
| `UECling-UECppEditor-clice-UE5.9-Win64.zip` | 项目根目录 | 同一版 UECling，加上 UECppEditor 和 clice |
| `clangCppInterOp.zip` | 已检出本标签的 `UECling` 插件根目录 | 仅为源码用户补齐 SDK。上面两个包已包含它 |

升级前关闭项目并备份自己的修改，把旧插件移出插件扫描目录。保留项目的 `Scripts` 和内容资产。解压后确认存在 `Plugins/UECling/UECling.uplugin`。在本机用 Visual Studio 2022 C++ 工具链、Windows SDK 和 UE 5.9 构建 Win64 Development Editor 后启动项目。本分支的脚本工具需要 Python 3.11 或更新版本。默认优先使用引擎自带的解释器，通常无需另装 Python。请只运行信任的脚本。

### 找不到 Python 或服务启动超时

先看输出日志里的 `UECling Python`。插件会查找引擎的 `Binaries/ThirdParty/Python3/<版本>/Win64/python.exe` 和 `Binaries/ThirdParty/Python3/Win64/python.exe`，再尝试 PATH 中的解释器。Windows 商店的应用执行别名会被跳过。需要手动指定时，将启动编辑器的进程环境变量 `UECLING_PYTHON` 设为真实 `python.exe` 的完整路径，重新打开编辑器。已有自定义文件脚本或独立 Notebook 配置时，先检查其中的 `python` 字段，该路径优先。

首次启动服务时每个候选等待接单最多约 5 秒，自动查找合计约 10 秒。已接单的 PCM 和 C++ 编译可继续运行。缺少解释器时会显示提示，修复后可从 **工具 → UECling** 再次预构建或重新保存脚本。

## 先运行一个脚本

- 新建 **Cling Script Blueprint** 并选择 **Actor**，可在同一个资产窗口使用 **Components**、**Viewport** 和 **C++ Script**。类设置支持 `UCLASS(Abstract, Blueprintable)`。
- 函数编辑时可在光标旁选择候选。按 **Tab** 插入，直接按 **Enter** 换行，主动选择候选后也可按 **Enter** 接受。
- 文件脚本只改一个 CPP 时可以复用已校验的提前编译结果。新版 Worker 支持传回超过 8 MiB 的 OBJ 或超过 1 MiB 的依赖清单。仅替换 Worker 无法升级编辑器功能。

自行构建工具请参阅[构建说明](#从源码准备编译工具)。

1. 将插件放在工程的 `Plugins/UECling`。增强编辑器可随时另装，见[可选的 UECppEditor](#可选的-uecppeditor)。
2. 启用插件并构建工程的 Editor 目标。UBT 和 UHT 扩展会导出当前工程的编译环境。请让每个项目使用自己的插件目录和缓存。
3. 在内容浏览器的 **Miscellaneous** 中创建 **UECling Typed Script**，双击打开。若尚无脚本，选 **Create UObject Draft** 或 **Create Actor Draft**，检查头文件和实现文件，再点 **Save and Build**。草稿保存时才会写入项目的 `Scripts` 目录。
4. 状态变为 **Active** 后，修改示例的 `Compute` 函数体，按 Ctrl+S 或 F7。用蓝图或反射调用同一对象，观察返回值。编译出错时可点诊断跳回源码，已有成功版本继续工作。

### 什么时候需要等编译

- **安装插件**。源码包需要先构建一次工程的 Editor 目标，生成 UE 可以加载的插件模块，并导出本项目的头文件、宏和模块信息。安装包已带编译工具，无需自行构建 LLVM。
- **还没有脚本**。默认启动不会创建 `Scripts/`，也不会预先生成脚本 PCM 或控制台 PCH。可先编辑关卡、创建草稿。打开一个空的 Notebook 也无需执行单元格。
- **想把首次等待提前**。Win64 编辑器在缺少可用的常用 UE 头模块时，会提示一次。选择 **立即预构建** 可在后台准备 Notebook 和 Script Blueprint 共用的 PCM，也可以选择 **稍后**，本次会话不再提醒。随时可从 **工具 → UECling → 预构建编辑器 PCM**（**Prebuild Editor PCM**）启动。无需先创建脚本。
- **正在生成 PCM**。通知会显示检查、构建和校验进度。首次构建可能需要几十秒。计数表示已写入的模块，不能用它推算剩余时间。点通知中的 **编译时间线** 查看阶段。项目增加了新依赖或改变了编译配置，仍可能触发另一组 PCM 构建。自动命中已有缓存时通常不弹窗。
- **保存第一个脚本**。在 UE 中点 **Save and Build**，或直接用 IDE 在 `Scripts/` 里添加反射头。例如 `Health.h` 需要包含 `#include "Health.generated.h"`。自动模式会发现刚创建的目录。编译服务在后台按需准备 UE 头模块，期间可以继续编辑和保存。旧任务会收尾，只应用最新一次构建成功的结果。查看 **Script Build Status**，等 **Active** 再引用新类型。单独添加普通辅助头和实现文件不会启动第一个反射包。
- **再次打开已有项目**。有有效的脚本快照时优先恢复类型，随后在后台检查并准备下次编译。只切换 `DefaultEngine.ini` 中的 `EditorStartupMap` 或 `GameDefaultMap` 不会使快照失效。如果启动地图等资产依赖脚本类且没有有效快照，加载该资产要等类型注册完成。

如果首次构建 Editor 目标时，UBT 日志中的 `[Adaptive Build]` 列出了几乎所有插件源码，且项目支持 Unity Build，可以在该次构建命令上试用 `-DisableAdaptiveUnity`。它允许 UBT 合并原本因工作集判定而单独编译的源文件，会影响整个目标。无需修改引擎或全局配置。脚本保存时由独立 Worker 编译，和此开关无关。

脚本使用普通 C++ 头文件、实现文件和模板。引入 `#include "Blueprint/UserWidget.h"` 等原生头时，插件根据工程目标导出和实际包含关系查找可见模块、头文件与导入库。自动发现模式下无需单独编写脚本 Build.cs、模块列表或逐函数绑定。已有 `Config/UEClingTypedScripts.json` 的项目优先使用手写配置。

[从一行 C++ 到脚本 DLL](Tools/ScriptCompiler/Win64Linking.zh-CN.md) 解释了 Clang、MSVC 工具链、UE 导入库、全局分配器和 TLS 的关系。从上一版升级时请关闭 UE，同步更新插件源码和配套工具，再重建工程的 Editor 目标并重启，以刷新 `ClingLoadModule.lib`。默认文件脚本使用 DLL，实验性 Notebook 内存链接器单独提供。

## 在输出日志里快速试一行 C++

在 **Output Log → Cling** 输入 `FPaths::ProjectD`，按 **Tab** 或点击候选。默认会同时补成 `FPaths::ProjectDir()` 并插入 `#include "Misc/Paths.h"`。输入 `FPaths::FileExists(` 能看到签名和当前参数。候选的说明也可悬停查看。补全按整个输入框的末尾计算，选中候选不会执行命令。

安装提供 `UECppEditor.LanguageService.v1` 的 UECppEditor 后，控制台可使用它的语义补全。当前命令和同一会话最近成功提交的代码作为未保存的文档提供给本地语言服务，最多保留 96 条、合计 64 Ki 个字符。超出 32 Ki 个字符的单条输入会跳过。语言服务会单独索引已保存的项目脚本头。新增头文件后可用 `.r` 重建会话。

未安装、未就绪、断开或没有匹配时会使用内置提示。内置提示支持公开 UE 类型、已加载的反射成员、常用方法、简单的项目头文件声明和本次会话的显式变量与函数。需要推导 `auto`、复杂表达式或模板时建议配置语言服务。关闭 **Console Auto Include** 会保留补全与参数提示。

打开 **Output Log**，将输入框左侧的命令执行器切换为 **Cling**。输入下面一行，按 Enter 查看日志。

```cpp
UE_LOG(LogTemp, Display, TEXT("Cling type %s"), *UUserWidget::StaticClass()->GetName());
```

插件从工程生成的公共类型索引中找到 `Blueprint/UserWidget.h`。按 Tab 可以先展开 `#include`。按 Enter 后命令按提交顺序在后台编译，依次回到 UE 游戏线程执行。可以继续输入，执行耗时的 C++ 仍会占用游戏线程。用 `.r` 重置会话、取消排队和还没开始执行的命令。已开始的编译可能需要收尾，已经执行的操作不会撤销。Notebook 有自己的变量和函数。该功能无需 UECppEditor。

首次执行时，默认控制台和外部 Worker Notebook 优先尝试复用已就绪的文件脚本环境。如果它没有覆盖所需的编辑器模块，或者项目还没有脚本，则单独准备默认 PCH。再次打开工程时，若生成的头文件、宏和编译参数内容未变，且工具与 PCH 的记录仍匹配，可以跳过重复生成。

编辑器设置中的 **Console Auto Include** 默认开启。它识别公开的 UHT 类型和部分常用的 Core、Slate 类型，例如 `FPaths` 和 `FSlateApplication`。没有唯一匹配、没有索引或涉及条件编译时，请手动指定头文件。头文件可见与当前会话能够链接对应模块是两个条件。使用当前脚本环境或默认 PCH 时，可用的模块可能不同。

## 脚本类与头文件

[脚本类指南](Tools/ScriptCompiler/ScriptClasses.zh-CN.md) · [完整示例头](Tools/ScriptCompiler/examples/NativeReflection/ScriptRich.h) · [实现](Tools/ScriptCompiler/examples/NativeReflection/ScriptRich.cpp)

[Actor 与普通 C++ 的计分板示例](Tools/ScriptCompiler/examples/ActorAndNative/README.zh-CN.md) 组合了 Actor、组件、`USTRUCT`、普通 `F` 类和模板。通过 **Files** 打开自动模式 `Scripts/` 下的辅助文件。

资产内外都编辑工程 `Scripts` 里的同一批源码。**Show includes** 展开原文，**Fold includes** 折叠文件开头的 include。**Auto include** 在编辑时为唯一可定位的 UE、项目反射类型和脚本类型补全头文件。保存时写出完整源码，编译不补写用户文件。

[跨文件继承示例](Tools/ScriptCompiler/examples/NativeReflection/Widgets/ScriptBoard.h) 演示了子类如何复用另一个脚本文件的类型并单独引入 UMG。脚本包含多个反射头或用到复杂反射声明时，编译服务会调用项目所用引擎自带的 UHT。生成文件留在工程的 `Saved/UECling` 内。只改方法实现可以复用反射数据和原生 PCM。修改布局后，打开 **Script Build Status** 可分别查看最新注册的类型和旧资产正在使用的类型。

## Script Blueprint

**把资产拖进方法体**。内嵌源码的脚本可以从内容浏览器拖入资产，也可以用 **Assets** 选择、替换并定位引用。软引用保存在脚本资产中，移动目标时可保留代码里的键。[用曲线和 Actor 蓝图试一遍](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#从内容浏览器引用资产)。

**准备打包游戏时**，先在 `Scripts/` 里编写并编译 C++ 类。新建 **Cling Script Blueprint** 时选这个已注册的脚本类作为父类。**Shared C++** 修改父类文件，**Asset Defaults** 只修改当前子类的默认值。多份武器资产可以共用一份实现。详见[示例与原生打包命令](Tools/ScriptCompiler/NativeGame.zh-CN.md)。

**C++ Fields** 从父类头文件读取 `UPROPERTY`。用 **+ Add** 新增字段，或选择已有字段修改默认值、分组及可编辑性。先更新头文件草稿，再用 **Save and Build C++** 编译。改共享的声明会影响所有子类。每个资产自己的配置留在 **Asset Defaults**。

继承 `AActor` 的配置资产还会打开 UE 原生**组件树、视口和细节**。双击组件可以从源码页回到视口。组件属于当前资产。父类可声明 `FComponentReference`，各个子类在 **Asset Defaults** 里指定不同组件。[可运行的父类示例](Tools/ScriptCompiler/examples/ComponentBinding) 也演示了按标签查找。普通 `UObject` 和 `UActorComponent` 的配置资产只提供源码、字段和默认值。配置资产编辑器不提供事件图。

**使用内嵌源码时**，可选能提供 C++ 声明的原生类，如 `Actor`，或已编译的脚本蓝图。源码保存在资产内，创建时不生成文件脚本。Worker 编译真实 C++ 子类并提供构造入口、大小、对齐和字段偏移。方法中的 `this` 就是 UE 实例。可混用反射属性和[受支持的普通成员](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#c-方法的范围)。Actor 脚本可以[直接按组件树变量名访问原生组件](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#在-actor-方法里直接使用组件)，例如 `WeaponMesh->SetVisibility(true);`。这种资产依赖编辑器的脚本编译服务，不能直接用上述命令打包。

直接选 `Actor` 也能使用 UE 的 **Components**、**Viewport** 和 **Details**。点视口旁的 **C++ Script** 编辑当前资产的代码。可在 **C++ Source** 中用 `UCLASS(Abstract, Blueprintable)` 声明抽象基类，再派生普通蓝图。可用的[类标记与编辑操作](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#类设置)见使用指南。

在内嵌脚本的工具栏点 **Class Defaults**，可以一起编辑当前类和父类允许设置的默认值。选中 **Members → Variables** 里的变量，可调整编辑权限和蓝图访问权限。**+ Metadata** 按类型推荐可用键，支持为 `EditCondition` 选布尔字段、为 `TitleProperty` 选数组元素的成员。声明修改先写入 C++ 草稿，按 **F7** 生效。详见[类默认值与变量详情](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#类默认值与变量详情)和[选择变量元数据](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#选择变量元数据)。

在内容浏览器中新建 **Cling Script Blueprint**，选择原生类或另一个内嵌脚本蓝图作为父类。也可以右键已编译的脚本资产，选择 **Create Child Script Blueprint**。子类直接使用继承的属性和方法，例如 `Armor += Boost;` 或 `Super::AddArmor(3)`。普通蓝图仍可继承脚本。无继承关系的脚本之间可以通过显式 include 互相读写字段、调用方法。

用 **Members** 编辑变量、函数签名和 C++ 函数体，或在 **C++ Source** 中编辑整份声明。按 **F7** 发布到当前编辑器会话，保存资产可保留源码和草稿。

用 [`TSubclassOf` 声明类引用](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#选择类引用)，在 **Class Defaults** 中选择具体的类。例如，`TSubclassOf<AActor>` 允许选择 Actor 子类，`TSubclassOf<ABP_Weapon>` 将选择范围限定在内嵌脚本 `BP_Weapon` 及其子类。[函数参数和返回值](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#在函数中传递类引用)也可以使用同样的约束，普通蓝图会得到相应的类引用引脚。

编译失败会自动打开 **编译结果**。点击消息或按 **F8 / Shift+F8** 定位错误。在成员列表里右击变量或函数，可[查找类内引用和全局引用](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#查找引用)。在代码里也能把光标放在名字上，按 **Alt+Shift+F** 查当前类，按 **Shift+F12** 查项目。

查看一次编译用了多久，可以点 **Compile C++** 左侧的 **编译时间线 / Compile Timeline**。在 SBP 内拖动这个标签到源码下方，就能边编辑边看各阶段的耗时。查看全项目时，打开主编辑器顶部的 **工具 / Tools** 菜单，在 **UECling** 分组点[编译时间线](Tools/ScriptCompiler/CompileTimeline.zh-CN.md)。

在 **Members** 左侧依次点选多个函数，右侧会为每个函数打开一个标签。**Ctrl+Page Up / Page Down** 切换函数，**Ctrl+F4** 关闭当前标签。各标签记住自己的光标位置，共用一份资产草稿。关闭标签会保留函数及其修改。

**Base Class** 可沿继承链浏览父脚本已发布的源码和原生头文件。**C++ Methods → Override** 在当前草稿生成覆写及 `Super::` 调用，例如 `void Tick(float DeltaSeconds) override`。也可点 **+** 勾选 **Virtual** 定义新的 C++ 虚函数。[查看基类并覆写原生虚函数](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#查看基类并覆写原生虚函数)。

在 **C++ Source** 里选择 **Source** 编辑草稿，选择 **Expanded** 查看等价声明，选择 **Worker C++** 查看当前草稿生成的编译输入。后两个视图只读。在预览的方法体内按 **F12** 回到源码对应位置。

子脚本可用 `override` 覆写允许 K2 重写的父脚本函数。调用 `Target->Score(3)` 时按实际接收对象分派，调用 `Super::Score(3)` 时执行父实现。参见[父脚本、子脚本和第三方调用示例](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md#让父类型的调用执行子类方法)。升级后请让编辑器从已保存的脚本源码重新生成方法模块。旧版方法 DLL 的调用接口与本版不兼容。

在 **Members** 中选中函数，点签名右侧的 **Delete**，也可以右键该函数或在成员树聚焦时按 Delete。删除先进入草稿，按 **F7** 才生效。点顶部 **Parent** 可换兼容的原生类或内嵌脚本父类。文件脚本配置资产从 **Shared C++** 页的 **Parent** 换另一个已编译的脚本父类。

底栏显示当前代码编辑器和最近一次成功编译的环境。悬停可查看基础编辑器的选择原因、clice 状态、可用的 PCM 数量，或 PCH 的选择与复用情况。没有文件脚本时也可以直接编译资产内的方法。

详见 [Script Blueprint 使用指南](Tools/ScriptCompiler/ScriptBlueprint.zh-CN.md)，包括类型范围、默认参数、玩家与武器互调、编译失败恢复和测试方法。这条路径面向 Win64 Editor 和 PIE。需要可打包的逻辑时请先核对目标构建支持。

在同步脚本方法中，`StaticClass()` 返回声明类，`Super::StaticClass()` 返回直接父类，`Self->GetClass()` 返回实例类型。导入脚本资产后可直接用 `ABP_ScriptWeapon::StaticClass()` 获得它当前的生成类。`Saved` 下的镜像供代码提示使用，脚本源码只需要逻辑导入路径。

可通过 [Script Blueprint MCP](Tools/MCPBridge/README.md) 让本地 Agent 查找脚本、读取源码、建立派生脚本、修改草稿、编译和保存。默认关闭，在 UE 控制台输入 `UECling.MCP read` 或 `UECling.MCP write` 开启，客户端按 `.uproject` 与实例 ID 选择目标。

## 可选的 UECppEditor

UECling 通过 [SClingCodeEditor](Source/ClingEditor/Private/SlateWidgets/ClingCodeEditor.cpp) 统一创建 C++ 编辑区。文件脚本沿用已发布的文件接口。双视图中的函数体和全文、旧版脚本类、结构体源码、Notebook 行内与详情、蓝图执行节点的头文件和代码都通过片段接口接入。左侧成员列表、属性表和编译按钮仍归 UECling 管理。

| 启用的插件 | 文件脚本 | 资产内的 C++ 代码 |
| --- | --- | --- |
| 仅 UECling 或加 `-UEClingBasicEditor` | 内置编辑器 | 内置编辑器 |
| UECppEditor 0.2.0，仅提供 `Hosted.v1` | SCppEditor | 内置编辑器 |
| [UECppEditor 0.3.1-dev](https://github.com/Evianaive/UECppEditor/tree/experiment/uecling-code-view)，提供 `Hosted.v1` 和 `Fragment.v1` | SCppEditor | SCppEditor |
| UECppEditor 0.3.2-rc.2，另提供命令栏使用的 `LanguageService.v1` | SCppEditor | SCppEditor |

增强编辑器里的补全交互由 UECppEditor 提供。已经装了 0.3.0-dev 的工程也要更新该插件才能获得新版参数提示和按键行为。只装 UECling 也可以使用内置的光标旁提示。

命令栏继续使用 UE 自带的输入框。它通过[独立语言服务接口](Source/ClingEditor/Private/Asset/CppLanguageService.h)请求候选和参数提示，与文件和片段编辑器分别检测。即使资产编辑区已使用 SCppEditor，命令栏仍可能使用内置提示。搭配源码时请检查 UECppEditor 是否注册了 `UECppEditor.LanguageService.v1`，仅看 `0.3.1-dev` 版本号无法确定。

嵌入编辑时只将可见文本写回资产。`Ctrl+S` 仍由资产工具包处理。函数前后的内容只供语言服务分析。跨出可见范围的补全修改会整次拒绝。Notebook 中已锁定的 Cell 保持只读，独立执行的 Cell 不继承前序代码。UE 的 Output Log 命令栏使用引擎提供的单行输入控件。

[下载 UECppEditor 0.2.0](https://github.com/Evianaive/UECppEditor/releases/tag/v0.2.0-ue59) 或从资产编辑器点击 **Get UECppEditor** 可取得文件编辑功能。要体验所有嵌入编辑区，可直接使用本版[组合包](#下载和安装)，也可以单独构建支持 `UECppEditor.Fragment.v1` 的配套源码。将源码包解压到工程的 `Plugins`，关闭 Editor，在工程根目录执行一次本地构建。按实际安装位置修改引擎路径。

```powershell
& .\Plugins\UECppEditor\Install-UECppEditor.ps1 -EngineRoot 'D:\Path\To\UE_5.9' -WithClice
```

安装并启用兼容版本后，重启即可切换，无需为此重编本版 UECling。没有 clice 时仍可使用行号和增强高亮。装好 clice 后，按 `Ctrl+Space` 请求补全、`F12` 跳转定义。显式禁用插件或使用 `-UEClingBasicEditor` 可回到内置编辑器。

[独立插件](https://github.com/Evianaive/UECppEditor)、[共享接口](Source/ClingEditor/Private/Asset/ClingCppEditorHost.h) 和[补全浮窗组件](Source/ClingEditor/Private/Asset/ClingCompletionPopup.h) 采用 [Apache-2.0](Licenses/UECppEditor/LICENSE)，[版权声明](Licenses/UECppEditor/NOTICE) 随附。浮窗头文件与 UECppEditor 的 `CppCompletionPopup.h` 保持一致，两边都可以单独构建。

文件脚本继续使用 `Saved/UECling/FileScripts/compile_commands.json` 和自己的多文件草稿。文件编译后会更新这份数据库。资产代码在首次获得焦点或查询时使用项目的 UECling 模块导出、全局宏和头文件目录，不必先编译文件脚本。生成的分析配置在 `Saved/UECling/EditorDocuments`，其中的 `UEClingEnvironment.h` 仅包含公共编译环境。虚拟文档的正文通过 LSP 发送，不生成供编译的脚本文件。更换 UE 或更新原生模块导出后重启编辑器，便可重建分析配置。

同一工程的片段共用一个 clice 客户端。切换焦点会关闭上一个片段的文档。首次打开较大的 UE 头时，分析需要预热。C++ 函数体中跳到同类的其他方法会打开全文。单行 Cell 和节点使用浮动补全列表。片段诊断只覆盖当前可见代码，最终编译结果仍以 UECling 为准。

## 调整文件脚本的编译选项

**开发分支的 Win64 Script Blueprint** 默认按需预读、复用已核验的构造入口并在 PIE 前批量恢复。请使用这一版的插件源码、脚本工具与 Worker。已发布的 R2 包仍按原有行为运行。在 **Project Settings → Plugins → Cling → Script Blueprints** 可逐项关闭。用 `-UEClingSafeScriptCompile` 可在一次启动中恢复保守策略。见[设置与兼容范围](Tools/ScriptCompiler/Settings.zh-CN.md#script-blueprints)和[复测方法](Tools/ScriptCompiler/ExperimentalFeatures.zh-CN.md)。下表的文件脚本设置单独生效。

打开 **Project Settings → Plugins → Cling → Script Files**。以下选项面向插件自动管理的 Win64 Editor 文件脚本。除延迟查询外，修改后重启 Editor。另见[脚本目录、设置默认值与异机工具链排查](Tools/ScriptCompiler/Settings.zh-CN.md)。

| 设置 | 默认 | 使用条件 |
| --- | --- | --- |
| Script Source Directory | `Scripts` | 相对于 `.uproject` 的目录。自动发现、新文件、结构体镜像和原生导出使用该目录。已有手写编译计划仍优先。 |
| Fast Script Debug Info | 开 | 使用模块调试信息。需要独立 PDB 中的更多 UE 类型细节时可以关闭。 |
| Lazy Module Header Lookup | 开 | 允许 Clang 延迟查询部分头文件。切换后会更新相关缓存。 |
| Reuse Verified UHT Session | 开 | 只在匹配的 UE 5.9 UHT 上保留原生类型。先用原版 UHT 对照生成文件，条件不符时使用原版流程。 |
| Reuse Verified Script Dependencies | 开 | 修改简单的反射字段时，当前编译看到的包含关系、模块及输入均通过检查，才复用上次扫描结果。新增头或信息不足会重新扫描。 |
| Reuse PCM Debug Types | 开 | 开启 Fast Script Debug Info 时，在兼容的编译环境里共享已核验的 CodeView 类型记录。 |
| Reuse PCM Math Methods (Experimental) | 关 | 仅尝试复用三个已比对机器码与重定位的 UE 数学方法。首次建立验证数据有开销。 |
| Reload Script Functions (Experimental) | 关 | 为可替换的函数保留稳定入口。调用时有额外分派与读者计数开销。 |
| Reload Script Struct Methods Only (Experimental) | 关 | 仅为已核验的 Script Struct 独立方法保留稳定入口。试用时保持上一项关闭。 |
| Prewarm Script Definitions (Experimental) | 关 | 编辑间隙为一个 CPP 预热已解析的定义。源文件前缀和依赖都一致时才复用。 |

再次打开项目时，若能恢复最近一次有效脚本，已有资产可以先使用该版本。后台会核对当前源码和构建输入。启用常驻 UHT 时，服务可以在这段时间内准备并比对本次会话的反射环境。更换工具或引擎后可能需要等到编译完成，才能加载硬引用脚本类型的地图。

UE 5.8 没有 5.9 的脚本包导入回调。对地图以外的资产，5.8 在游戏线程同步加载时检查当前包已入库的直接硬依赖。只有需要项目脚本类型且类型尚未就绪时，才会尝试等待构建。若资产还未被索引或走异步加载，请先等脚本编译成功再打开它。加载时已经缺失类型的资产需要重新打开。

## 怎样判断模块缓存是否正常

第一次使用一组 UE 头文件和编译选项时，状态栏可能显示 **Preparing UE header modules**。插件把适合模块化的原生头编译成 PCM，保存在该工程的 `Saved/UECling/TypedActions-*/pcm` 下。日常编辑保留这个目录，重启 Editor 后仍可使用。普通脚本头按文本编译。同目录脚本头使用 `#include "Helper.h"`，子目录用相对路径。

- **PCM … cached, … new** 统计本次编译实际检查的缓存中已有和新建的文件数。多个编译步骤用到同一份 PCM 只计一次。缓存中的模块未必都被脚本引用。
- **Up to date** 表示已有产物可直接使用，本次没有生成、编译或链接动作。
- 只改方法体、加普通辅助文件，通常无需重建原有的 UE 模块。第一次引入 UMG 等额外依赖时，编译器可能需要另一套模块。同名模块在不同宏、头文件搜索顺序或模块映射下可以有多个版本。
- 修改目标、工具链、原生头、编译宏或调试模式后，允许重新准备模块。若多次只改同一方法体仍看到新建 PCM，请保留相邻任务的 **Build Log** 和 `Saved/UECling/FileScripts/<任务 ID>/result.json`。其中的 `pcm_cache` 可用于核对具体路径。

**Build Log** 中的 `native search` 还会分别显示目录清单命中数 `inventory_hits`、重新枚举数 `scanned`、缓存查询命中次数 `directory_hits` 以及去重目录数 `unique_directories`。同一次构建中，搜索顺序一致且目录均有有效 NTFS 日志覆盖的编译单元可以共享路径展开结果。`expansion_hits` 记录这种共享的次数。无法证明日志连续、路径存在别名或卷不支持时，会回到实际文件检查。

评估保存速度时，分别记录首次准备、重启后使用现有缓存和连续修改到原对象执行新版的耗时。

## 从源码准备编译工具

预览包的克隆 Worker 使用带本地 `FileManager` 修正的 Clang 22.1.1，并启用 PCM 调试信息复用。该 LLVM 修正尚未发布。以下步骤用于自行构建工具，无法逐字节复现预览包。要使用经过本版验证的工具，请选择同一标签的二进制附件。配置可选的 PCM 功能时请参阅[编译器构建条件](Tools/ScriptCompiler/README.md)。

- 准备 Visual Studio 2022 C++ 工具链、Windows SDK、CMake 3.24 以上、Python 3.12 以上和匹配的 LLVM、Clang、LLD 22.1.1。测试使用了引擎自带的 Python 3.13。初始化 [CppInterOp 子模块](.gitmodules)，对照[版本记录](Source/ThirdParty/ClingLibrary/CppInterOp.lock.json)准备同一代 Win64 RelWithDebInfo SDK。
- 对 Clang 22.1.1 应用[错误清理修正](Tools/ScriptCompiler/patches/llvm22-using-directive-cleanup.patch)和[跨模块继承属性修正](Tools/ScriptCompiler/patches/llvm22-ms-inheritance-redecl.patch)，重新构建 clangSema、clangInterpreter 及其依赖，再用同一套库构建 CppInterOp 和下列工具。下面的 PowerShell 示例从插件根目录运行。将 `$Llvm` 指向有三个 CMake 包的构建或安装根目录，`$Sdk` 指向已准备的 CppInterOp SDK。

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

## 编译缓存与脚本调用

默认情况下，连续使用相同原生编译环境的 Script Blueprint 可以复用已经验证的 PCM 准备结果。可安全分派的脚本内部和跨实例方法会复用当前接收类的方法槽位。普通蓝图覆写保留 UE 的事件分派。用控制台命令 `UECling.SBP.UseSlots 0` 可关闭槽位优化，`UECling.SBP.UseSlots 1` 重新启用。

文件脚本可以选择一个 CPP 试用类作用域热父、后台模板预热和方法 OBJ 复用，默认关闭。详见[缓存分层与适用范围](Tools/ScriptCompiler/CacheLayers.zh-CN.md)和[配套工具构建与试用](Tools/ScriptCompiler/MethodIncremental/README.md)。

## 文件脚本热更新

[更新已有实例与注册服务](Tools/ScriptCompiler/NativeReload.zh-CN.md)说明了普通成员、按值结构体和独立脚本模块的处理范围。项目设置中的 **Reload Script Functions** 和 **Prewarm Script Definitions** 可以分别试用稳定函数入口和后台预热。两项默认关闭，需配套的 Win64 文件编译器。

## 使用边界

- 自动发现支持多个反射头、纯 `USTRUCT` 和只有头文件的实现。反射头的文件基本名须各不相同，多个 .cpp 的文件基本名也须各不相同。反射生成器支持的字段与方法签名见[脚本示例](Tools/ScriptCompiler/AuthoringTypedScript.md)。非反射代码仍可使用原生 C++。
- 独立 Worker 负责脚本编译。文件脚本按依赖重建对象文件并生成一代 DLL/PDB。Notebook 使用独立的增量会话。两者可以共享经过验证的原生头模块。脚本原生代码在 UE 中执行，只运行可信源码。
- 修改方法体通常可以保留已有实例。若布局变更无法安全迁移，`migration_required` 表示新定义已在当前进程的临时包注册。宿主可用 [FindLatestClass 和 FindLatestStruct](Tools/ScriptCompiler/ScriptClasses.zh-CN.md) 查询新类型。旧资产和实例继续使用原类型。已验证的普通值成员可以随宿主迁移。外部资源及回调仍由持有者管理，临时包路径不能保存到资产。
- 自动配置默认开启快速调试信息。如需更完整的 UE 类型，启动时指定 `-UEClingFullDebug`。Notebook 内存链接由 `-UEClingExperimentalMemoryLink` 单独开启，默认用普通 DLL。

更多细节见[编辑器和调试](Tools/ScriptCompiler/TypedProfile.md)、[编译器与缓存](Tools/ScriptCompiler/README.md)及[驱动测试](Tools/ScriptCompiler/tests)。

## 准备发布说明

维护者可用[双语变更日志模板](Tools/Release/README.md)生成 GitHub Release 草稿。标题只写版本号，正文按类别列出变化，中文折叠。工具可在本地核对安装包、SDK、校验文件和可选的 UECppEditor 组合包。

## 授权范围

本版 UECling 的原创部分按 [MIT-0](LICENSE) 授权，可商用、修改、闭源集成及再分发。MIT-0 本身没有强制署名条款。使用整套插件时请同时查看 [NOTICE](NOTICE)，保留随包分发的第三方声明。

- LLVM、Clang、LLD、CppInterOp 及对应的上游补丁保留 [Apache-2.0 WITH LLVM-exception](Licenses/Toolchain/LLVM.txt) 和各自附带的声明，详见 [Licenses/Toolchain](Licenses/Toolchain)。分发完整编译器或 SDK 时请保留它们的授权文件。
- 独立的 UECppEditor、clice 和标有 `Apache-2.0` 的共享编辑器代码沿用 [Apache-2.0](Licenses/UECppEditor/LICENSE)。组合包包含各自的许可文件。
- Unreal Engine 由使用者另行取得。MIT-0 不授予 Epic 的引擎、代码、资源或商标权利。使用引擎相关内容时遵循[适用版本的 Unreal Engine 协议](https://www.unrealengine.com/eula/unrealengine)。
