# 从 Content 生成原生脚本结构体

面向 UE 5.9 Win64 Editor。需要配有 UECling 文件脚本和原生 UHT 注册功能的 C++ 工程。仅使用结构体时，插件在 Saved 下生成编译用的入口文件，用户只需创建结构体资产。请一起更新插件的 Runtime、Editor 和 Tools 目录。

## 在内容浏览器中编辑

1. 在内容浏览器选择 **Add → Miscellaneous → Cling Script Struct**。旧版本可用 **Miscellaneous → Data Asset → Cling Script Struct**，在 Content 下新建下表中的三个定义。类型名留空时按文件夹和资产名生成，首次生成会把采用的名字记在资产中。也可以先填写项目中唯一的原生名，例如 `FCombatDamage`。
2. 在 **Fields** 里添加字段。引用另一份定义时选 **Script Struct** 并指定源资产。数组勾选 **Array**。
3. 打开 Packet，在 **Fields** 或 **C++ Source** 的右上角点击 **Compile Script Struct**，生成自身及依赖的头文件。保存所有变化过的定义资产。右下角显示文件脚本的构建进度。看到 **Type registered** 后，悬停可核对当前结构体的正式路径。点击状态按钮可查看项目的 **Script Build Status**。看到 **Migration required** 时不要将临时类型保存为资产引用。
4. 将本目录的 `Probe/` 和 `Rules/` 复制到项目 `Scripts/` 下。编译成功后可在 C++ 中调用 `UStructMirrorProbe::Evaluate()`。按下表的初始值，结果为 `(37 + 5) * 2 = 84`。示例类只用于验证两种调用方式。
5. 脚本类型在正式包注册后，普通蓝图可以使用对应的原生结构体变量。启动早于脚本注册的地图不在本次验证范围内。

### 字段面板与 C++ 声明

双击现有的 **Cling Script Struct**，可以在 **Fields** 和 **C++ Source** 之间切换。前者沿用 UE 的 Details 面板，后者显示资产的 `USTRUCT` 声明和实际使用的编辑器。普通 UE Structure 资产仍由引擎原来的编辑器处理。

- 从 **Fields** 进入源码时，编辑器将字段投影为可编辑的声明，保留此前写在资产里的注释和格式。已有定义保持原来的字段、类型名与依赖引用。
- 字段可使用 `UPROPERTY()` 或 [属性说明符和元数据](../../ScriptBlueprint.zh-CN.md#uproperty-与默认值)。调整顺序或在原位置改名时，已应用的说明符会随字段导出到 UHT 头文件。类型和默认值仍由字段模型校验。`DuplicateTransient`、`NonPIEDuplicateTransient`、`TextExportTransient` 只适用于类成员。
- 从源码回到 **Fields** 时应用有效的声明。未结束的注释、未知嵌套类型、重复字段和无法映射的成员会留在源码视图。可以保存草稿，也可以点 **Discard draft** 返回已有字段。
- 只切换视图不会生成磁盘文件。点 **Compile Script Struct** 才会走原来的项目查重、镜像头导出、UHT 和 Worker 流程。自身或依赖资产存在待应用的草稿时会停止导出，并标明具体资产。
- 头文件路径、依赖 include 和 `generated.h` 由导出器管理。源码视图只编辑结构体定义，资产中的注释无需写进生成文件。不要手动编辑 `Scripts/Game` 下由插件生成的头。
- 在源码里按 **Ctrl+F** 查找，**F3** 或 **Shift+F3** 跳转，**Esc** 清空查找，**F7** 编译。编译请求发出后保留当前文本和光标，构建结果见 **Script Build Status**。
- 已经保存的类型和字段有保护。直接修改类型名、删除或重命名原字段、更改数组元素类型等操作会在应用文本时失败，原始输入保留在草稿里。字段改名需要已有的重定向规则。

例如一个含命中数组的定义可以写成下面这样。项目中需先存在对应的 `FCombatHit` 定义。编辑器据此找回软引用，类型不唯一时拒绝猜测。

```cpp
USTRUCT(BlueprintType)
struct FCombatDamage
{
    GENERATED_BODY()

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    int32 Amount = 23;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    TArray<FCombatHit> Hits;
};
```

结构体视图接受字段面板能表达的单值和一层 `TArray`，已保存且生成过的字段继续执行原有迁移检查。[Script Blueprint](../../ScriptBlueprint.zh-CN.md) 有独立的类和方法编辑器。

可以在详情面板或 C++ 文本内设置整数、布尔、两种精度的浮点数、字符串、名称、文本、向量、旋转和线性颜色的初值。`float` 保留 32 位，`double` 保留 64 位，数组元素也分别保留精度。`FText` 仅支持字符串字面量构造。数组与嵌套结构体沿用原生默认值。表达式不会在编辑器里求值。

### 继承和方法

可以在详情面板设置一个公有反射基类，或直接编辑源码。基类可以是另一份 Script Struct 资产，也可以是当前已加载、能定位到公共头并具有原生结构体操作的引擎或项目类型。以下例子可用作数据表行。

```cpp
USTRUCT(BlueprintType)
struct FAbilityBase : public FTableRowBase
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere, BlueprintReadWrite)
    int32 Points = 6;

    int32 Read() const { return Points; }
};
```

另一份资产声明 `struct FAbilityStats : public FAbilityBase`，即可直接调用继承的 `Read()`。编译时按依赖顺序导出两份头，自动写入基类的 include。方法里可以使用普通 C++ 局部变量和模板。数据字段均须声明为可编辑的反射属性。系统拒绝循环、多个基类、遮蔽父字段及直接加入未反射的成员变量。

首次发布后基类身份和类型名固定。移动同一基类资产会更新头文件路径。变更已注册的纯结构体包后，若状态为 `restart_required`，请重启编辑器。现有对象继续使用旧代的原生结构体操作。

### 在 C++ 和普通蓝图中调用同一个方法

在 **Methods** 菜单中可以跳到已有方法，也可以选择 **Blueprint action**、**Blueprint pure function** 或 **C++ helper**。新增方法会先写入 C++ 草稿。编辑完成后按 F7。以下声明使用上面的 `FAbilityBase`。

```cpp
USTRUCT(BlueprintType)
struct FAbilityStats : public FAbilityBase
{
    GENERATED_BODY()

    UPROPERTY(EditAnywhere, BlueprintReadWrite)
    int32 Bonus = 3;

    int32 Adjusted() const { return Read() + Bonus; }

    UFUNCTION(BlueprintPure, Category="Combat")
    int32 Score(UPARAM(meta=(DisplayName="Multiplier")) int32 Scale = 2) const
    {
        return Adjusted() * Scale;
    }

    UFUNCTION(BlueprintCallable, Category="Combat")
    void Add(int32 Delta) { Bonus += Delta; }
};
```

在 C++ 中直接写 `Stats.Add(5)` 和 `Stats.Score()`。在普通蓝图中，把结构体**变量**接到 Add 的 Target 引脚，再调用 Score，默认值下依次可读到 18 和 28。传入临时值时，不能指望对临时值的修改写回原变量。

- `Adjusted` 只供 C++ 调用。标了 `UFUNCTION` 的方法会额外生成蓝图节点。纯函数须为 `const`，且有返回值或输出参数。修改自身的方法使用接收可写引用的蓝图节点。不能给同一个蓝图方法名定义重载。
- 这里的 `UFUNCTION` 由资产导出器读取。它把普通 C++ 声明写入结构体头，把节点包装放进项目共用的 `UClingScriptStructLibrary`。UHT 只在这个函数库上生成 `UFunction`。数据和实例仍是 `UScriptStruct` 对应的值类型。只包含字段和 C++ 辅助方法的项目不需要该函数库。
- 有蓝图方法时，可独立编译的方法体位于 `Scripts/UEClingGenerated/ClingMethods_FAbilityStats.cpp`。仅改变方法体通常可以复用原注册信息。模板、需要可见定义的辅助方法和只有普通 C++ 方法的结构体保留头内定义，改动可能触发依赖方重编。类型布局、继承或反射签名改变时，以构建状态给出的重启提示为准。
- 请在资产里修改定义。Typed Script 编辑器可以打开带生成标记的文件供查阅和自动 include，保存时会保护它们。镜像头和 `Scripts/UEClingGenerated` 中的文件带有所有权及内容校验。检测到手工改动时导出器会停止。编译失败时，已激活的上一版仍可用。请修正草稿后重新编译。

### 两个类型互相调用

先在 Content 创建两份定义，分别把类型名设为 `FClingLeft` 和 `FClingRight`，再编写方法。两边都应用草稿后，选择其中一份编译。只在参数或返回值中引用另一份 Script Struct 时，导出器会生成前置声明和实现文件所需的 include。新类型可以返回自己，可以作为 `TArray` 的元素或 `TMap` 的值。映射键仍须满足蓝图的哈希要求。

```cpp
// FClingLeft 中，Score 是初值为 5 的 int32 反射属性。
int32 Read() const { return Score; }

UFUNCTION(BlueprintPure)
FClingLeft Combine(const FClingRight& Other) const
{
    auto Copy = *this;
    Copy.Score += Other.Offset(*this);
    return Copy;
}
```

```cpp
// FClingRight 中，Value 是初值为 7 的 int32 反射属性。
UFUNCTION(BlueprintPure)
int32 Offset(const FClingLeft& Input) const
{
    return Value + Input.Read();
}
```

`Left.Combine(Right)` 返回的新值中 `Score` 为 17，原值保持 5。这里的依赖来自方法签名。两个结构体直接互相包含对方的值字段，或互相作为基类，仍会被拒绝。仅在普通 C++ 辅助代码里出现的类型需要按 C++ 规则提供相应声明或头文件。

### 文件镜像示例

| Content 资产 | 字段 | 脚本中使用的头 | C++ 类型 |
| --- | --- | --- | --- |
| `Combat/Damage` | Amount 为 Int32，初值 37。Label 为 String | `Game/Combat/Damage.h` | `FCombatDamage` |
| `UI/DamageView` | Count 为 Int32，初值 5 | `Game/UI/DamageView.h` | `FUIDamageView` |
| `Shared/Packet` | Hit 引用 Combat 的 Damage，Items 是 UI 的 DamageView 数组 | `Game/Shared/Packet.h` | `FSharedPacket` |

## 文件与类型

```cpp
#include "Game/Combat/Damage.h"
#include "Game/UI/DamageView.h"

FCombatDamage Hit;
FUIDamageView Display;
Hit.Amount += Display.Count;
```

以长包名为准，去掉开头的斜杠并加上 `.h`，得到相对于 `Scripts/` 的公开路径。例如 `/Game/Combat/Damage.Damage` 的包名为 `/Game/Combat/Damage`。文件脚本的自动配置将 `Scripts/` 加入引号搜索路径。手工配置使用等效的 `-iquote`。脚本编辑器为这些生成头补全同一条 `Game/...` 路径，保留已经存在的相对包含。

- `Content/Combat/Damage.uasset` 是编辑器里的 `UClingScriptStruct` 数据资产，保存成员、身份和固定的原生类型名。编辑界面复用 UE 的 Data Asset 详情面板。
- `Scripts/Game/Combat/Damage.h` 直接声明 `USTRUCT(BlueprintType) struct FCombatDamage`。脚本引用的头文件也是 UHT 的输入。嵌套字段通过 `#include "Game/Combat/Damage.h"` 引用依赖。
- 该头最后包含的 `Damage.generated.h` 以及注册代码由当前引擎的 UHT 生成，放在编译缓存。定义资产和镜像头一起提交，编译缓存不用提交。
- 在示例工程中，正式反射路径为 `/Script/PlainGameScripts.CombatDamage`。C++ 参数、返回值、数组元素和蓝图变量使用同一个原生反射对象。

## 项目命名和移动

- 项目内 Script Struct 的资产名必须唯一，比较时忽略大小写。即使位于不同目录，`Combat/Damage` 和 `UI/damage` 也会冲突。给其中一个改名，例如 `UI/DamageView`。仅仅修改 `CppType` 仍会产生两个名为 `Damage.generated.h` 的输出。
- 同名限制还覆盖 Scripts 中手写的反射头和当前 Editor 目标里已启用的原生 UHT 头，包括引擎、项目及插件。例如 `Actor.h` 已由 Engine 使用。普通蓝图结构体、材质以及其他目录中的非反射头不占这个名字。已有人维护的同路径文件不能被覆盖。
- 可以在内容浏览器中执行资产校验。点击编译会再次检查所选定义及其依赖，发现冲突会在写文件之前报告两个路径。通用 Data Asset 创建窗口仍允许先建立有冲突的草稿。直接从磁盘同步的反射头也会在脚本发现和原生 UHT 清单生成时检查。
- 类型名也必须唯一。自动推导名发生冲突时，在第一次编译前填写明确的 C++ 名。复制资产会清空派生名并分配新身份。移动后再点编译，类型名保持不变，旧位置保留仅转发的头。先迁移所有引用，再清理旧入口。
- 早期实验的 `UEClingStructs/Cling_F*.h` 只在现有定义通过身份和内容校验后才会改成转发头。新项目不生成这一层。旧工程中的同名定义需先消除冲突。建议等启动编译结束再升级。若旧类型已在正式包注册，即使只换声明头路径，也可能提示 `migration_required`。新类型可通过 [FindLatestStruct](../../ScriptClasses.zh-CN.md) 在当前会话中查询。已加载的蓝图仍引用原类型。若要让旧蓝图使用新布局，需要单独迁移数据。在新的编辑器会话中，等正式类型注册完成后再打开依赖的蓝图。若生成文件被手工改过，请先备份和对比修改。定义保存、镜像写出与编译是不同步骤，多个文件遇到磁盘写入错误时不保证整体回滚。

## 追加字段与改名

生成器记录上一次保存的字段名和原生类型。调整字段顺序、追加字段或撤回未保存的新增字段可以重新生成。旧成员消失、类型改变或者两个旧名字指向同一成员时，会在写文件前报告风险。这个检查只覆盖由面板发起的生成。它不能迁移已加载对象，也不能阻止外部工具手工更改源码。

改动 C++ 字段名时还要处理 UE 存储的旧属性名。例如示例工程将 `FCombatDamage::Label` 改为 `Description`，两个版本都是 24 字节。无重定向时，旧蓝图保存的字符串在加载时回落为新默认值。使用下面的项目级规则后，实测保留了旧值。

```ini
[CoreRedirects]
+PropertyRedirects=(OldName="/Script/PlainGameScripts.CombatDamage.Label",NewName="/Script/PlainGameScripts.CombatDamage.Description")
```

规则需要在编译改名、加载旧蓝图之前生效。此处使用默认的 `<项目名>Scripts` 模块。插件读取引擎已经加载的规则，不会自动修改项目配置。仍需更新访问旧字段的 C++ 调用方。旧资产完成迁移前保留重定向。另见 [Epic 的 Core Redirects 文档](https://dev.epicgames.com/documentation/unreal-engine/core-redirects-in-unreal-engine)。

## 当前边界

- 定义继承自编辑器的 `UDataAsset`。现有蓝图结构体 `UUserDefinedStruct` 不会被转换。已有资产要继续使用原来的类型，除非有明确的迁移方案。
- 字段支持 int32、int64、float、double、bool、FName、FString、FText、FVector、FRotator、FLinearColor、其他脚本结构体与一层数组。面板提供 int32 和 FString 自定义初值。循环依赖会在写出前报告。当前只处理项目 `/Game`。
- **新增独立数据结构体**。项目已通过自动文件脚本和 UHT 注册类型时，UECling 会检查现有声明、生成头、实现、编译选项和依赖。检查一致、只有受管数据镜像新增且名称空闲时，可以在同一编辑器中把新结构体注册到原来的 `/Script/<项目名>Scripts`。新类型可以相互嵌套。日志中可见 `adoption=struct_append`。旧类型及类默认对象保持原地址。工具从一开始就把配置的脚本根目录加入双引号 include 的搜索路径，避免第一份镜像改变查找顺序。
- **已有布局改变**。新增结构体时一起修改其他声明、实现、引入方法库或改变外部编译环境，仍可能进入 `migration_required`。旧资产继续使用原类型。新定义如已注册到临时包，仅供当前会话检查，不应用作持久引用。定义的保存、头文件写出与类型注册是不同步骤。编译失败时请看构建诊断。
- 不支持直接替换已加载蓝图的数据布局、自动迁移字段改名或删除、自动清理重定向头、打包和启动期资产加载保护。[Script Blueprint](../../ScriptBlueprint.zh-CN.md) 现在可解析已加载、具备 C++ 类型信息且允许用于蓝图的原生结构体。这里的文件脚本镜像另有头文件、注册和迁移流程，使用前还须确认类型在脚本 Worker 中可见。

## 复测

在独立测试工程中使用 `-Unattended -NullRHI -NoSound -ClingScriptMethodTest -ExecCmds="Automation RunTests UECling.ScriptStruct.Views" -TestExit="Automation Test Queue Empty"`。默认只验证编辑、字段与文本的往返、草稿保护和头文件预览。不要用已有的业务资产作为测试输入。

| 附加参数 | 用途 |
| --- | --- |
| `-ClingViewTestUndo` | 在临时定义上验证跨视图撤销与重做 |
| `-ClingStructViewExample` | 在项目的 `/Game/Combat` 保存两份有依赖关系的示例，日志输出主资产路径 |
| `-ClingStructViewReload=<主资产对象路径>` | 在新进程打开上一步生成的示例并核对软引用和注释 |
| 再加 `-ClingStructViewCompile` | 在源码编辑器内用 F7 生成真实头文件，检查 UHT 注册的类型、数组及默认值 |
| 再加 `-ClingStructViewSaveCompiled` | 注册成功后保存两份已编译示例。下次重新打开时自动验证已发布字段保护 |
| `-ClingViewScreenshots=<目录>` | 将 `-NullRHI` 替换为 `-RenderOffscreen -d3d11`，保存两个 Slate 视图 |

运行 `UECling.ScriptStruct.FieldDefaults` 和 `UECling.ScriptStruct.InheritanceAndMethods` 可以检查初值、单继承、方法和草稿保护。继承用例加 `-ClingStructMethodsSave` 首次发布，在新进程改用 `-ClingStructMethodsReload` 验证注册。

运行 `UECling.ScriptStruct.BlueprintMethods` 时，首次加 `-ClingStructLibrarySave` 生成两份测试资产和共享函数库。新进程用 `-ClingStructLibraryReload -ClingStructLibraryHot` 验证同一个蓝图 Actor 在修改和恢复函数体后仍保留值。加 `-ClingStructBrokenBody` 可在中间故意写入一个错误，验证上一代可继续调用。测试需要独立工程。

`-ClingStructHotPairs=3` 在同一个 Actor 上重复三轮修改与恢复。`ScriptStructEditToActor` 从修改资产文本计到执行完成，包括预览校验、生成、编译、链接和切换。`UECling.ScriptStruct.SignatureTypes` 配合 `-ClingStructSignatureSave` 和下一次进程的 `-ClingStructSignatureReload` 验证上例及第三种数据类型在数组和映射中使用的场景。

原有镜像自动化入口为 `UECling.ScriptStruct.Mirror`。仅在专用空白工程中传入 `-ClingStructMirrorTest`，测试会创建上述资产及 `/Game/Proof/BP_StructHolder`。第二次加 `-ClingStructReload` 复验持久化。放入示例源码后再加 `-ClingStructConsumer` 检查跨文件调用和反射调用。使用 `-ClingStructEditor` 还会打开和关闭资产编辑器并检查编译按钮。涉及改名和保存新布局的实验使用独立工程快照。

已有脚本的专用测试工程可运行 `UECling.ScriptStruct.Append` 并传入 `-ClingAppendStruct`。它会创建两份资产，验证新结构体的嵌套默认值和旧类型、类默认对象的身份。追加 `-ClingAppendGuard` 会再新增一个类型并改变上一轮创建的字段布局，验证正式类型仍然有效。请勿在业务工程中运行这些写入测试。
