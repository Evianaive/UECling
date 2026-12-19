# 在 Script Blueprint 中写 C++ 方法

适用于 UE 5.9 Win64 Editor。一个 **Cling Script Blueprint** 资产定义一套蓝图字段和同步方法。UE 负责实例、属性、默认值和蓝图函数图。方法体在独立 Worker 中编译，执行时运行在编辑器的游戏线程上。只运行可信 C++ 代码。

## 从空类开始

1. 在内容浏览器新建 **Cling Script Blueprint**。从 UE 父类选择器选择可创建普通蓝图的原生类，例如 `Actor`、`ActorComponent` 或 `Object`。需要专用蓝图编译器或专用生成类的父类不在这条路径内。
2. 在 **Members** 左侧 **Variables** 旁点加号。添加 `int32 Score`，在右侧把默认值设成 `8`。
3. 在 **Functions** 旁点加号。填函数名 `Scale`，返回类型 `double`。依次添加输入 `double Base` 和 `float Multiplier`，将第二个默认值设为 `1.5f`。可勾选 **Blueprint pure** 和 **Const**。预览无误后点 **Apply**。
4. 在右侧输入 `return (Base - Score) * Multiplier;`。成员视图只填写函数体。点 **Compile C++** 或按 **F7**，成功后保存资产。
5. 在普通蓝图中引用这个实例，调用 `Scale`。只接 `Base = 12` 时应得到 `6`。也可从这个脚本创建普通蓝图子类，覆盖子类默认值或修改实例属性。

切换到 **C++ Source** 可看到同一份声明。例如下面的 Actor 脚本包含一个纯函数和一个有两个输出参数的普通方法。

```cpp
#include "CoreMinimal.h"

UCLASS()
class AScript : public AActor
{
    GENERATED_BODY()

public:
    UPROPERTY(EditAnywhere, BlueprintReadWrite)
    int32 Score = 8;

    UFUNCTION(BlueprintPure, Category="Combat|Score")
    double Scale(double Base, float Multiplier = 1.5f) const
    {
        return (Base - Score) * Multiplier;
    }

    UFUNCTION(BlueprintCallable)
    bool BuildLabel(const FString& Prefix, FString& Label,
                    int64 Hits, uint8 Level, FName& Key)
    {
        Label = Prefix + FString::FromInt(Score);
        Key = FName(TEXT("Critical"));
        return Hits > 5000000000LL && Level == 7;
    }
};
```

`AScript` 或 `UScript` 是资产内部的逻辑类名。保留新建时生成的类头和父类。该声明保存在 `.uasset` 内，使用 UECling 的声明读取器和 K2 编译器，无需为每个方法写 `.generated.h`、`exec`、反射注册代码或 `Build.cs`。需要完整 UHT、原生继承、非反射数据或虚函数覆盖时，使用工程 `Scripts/` 下的文件脚本。

## 两种视图

- **Members** 使用 UE 的 `SGraphActionMenu`，能搜索并查看未编译的成员。选中函数后点 **Edit signature**，可以添加、删除、排序参数，更改参数方向、返回类型、默认值、分类、纯函数和只读标记。选择常用类型或直接输入完整类型名。**Apply** 只更新草稿。**Cancel** 或 **Esc** 放弃表单修改。签名夹有注释时会定位到全文编辑，避免覆盖注释。
- **C++ Source** 编辑整个文档。切换视图会映射光标和成员。声明未写完时保留全文，先修复提示位置。原生方法体由 Clang 编译，可以使用模板、局部类型和普通控制流。
- **Ctrl+F** 搜索，**F3** 找下一个。**Go to error** 定位到带行号的脚本诊断。**Ctrl+S** 可以保存未完成的草稿。**Discard draft** 恢复上次编译通过的源码。
- 两个视图共用 `SClingCodeEditor`。安装并启用带 `UECppEditor.Fragment.v1` 的 UECppEditor 后，重启 UE 即可使用其编辑控件和 clice。缺少该接口时自动使用内置编辑器，也可用 `-UEClingBasicEditor` 主动选择内置控件。两套控件共用同一个文档和编译流程。
- 在表单中选脚本类型会写入镜像头的 include。能从 UE 反射元数据确定公开头文件的原生类型会在应用表单时补齐 include。手写源码时请显式声明依赖，包括只在方法体中使用的类型。编译不会修改 include。

## 蓝图接口

| 声明 | 对应行为 |
| --- | --- |
| `void Reset()`、`float Weight() const` | 可无参数、无返回值，可同时有多个方法。新类不预置 `Evaluate` |
| `T Input`、`const T& Input` | 值输入、只读引用输入 |
| `T& Output` | 蓝图输出引脚，可与返回值及其他输出并存 |
| `UPARAM(ref) T& InOut` | 可写引用输入，例如 `int64 Increment(UPARAM(ref) int64& Counter, int32 Amount)` |
| `UFUNCTION(BlueprintCallable)` | 有执行引脚 |
| `UFUNCTION(BlueprintPure)` | 至少有一个返回值或输出，不接受可写输入。自身字段按只读方式提供 |
| `const` | 自身字段只读，不能直接调用同一实例的可写方法 |
| `Category="Combat\|Score"` | 使用竖线分级，见上面的 C++ 示例 |

默认参数必须放在尾部，使用类型匹配的字面量。支持数值、布尔、字符串、名字、`FText::FromString`、支持的向量与颜色构造式、可见原生枚举项和对象空指针。输出参数与可写引用没有默认值。蓝图中参数名大小写不区分，方法按名字唯一。禁止同名重载、冲突的父类成员、返回引用、随意的指针和不可反射的模板参数。参数数量及对齐后的总存储受 K2 自身的 `NumParms` 和 `ParmsSize` 限制。

| 可反射类型 | 规则 |
| --- | --- |
| `bool`、`uint8`、`int32`、`int64`、`float`、`double`、`FName`、`FString`、`FText` | 支持参数、返回值和字段 |
| `FVector2D`、`FVector`、`FRotator`、`FLinearColor`、`FColor`、`FTransform` 等 | 可解析已加载、名字唯一且有原生 C++ 操作的蓝图结构体 |
| 原生枚举 | 蓝图允许的 `enum class`，底层为 `uint8` |
| `UObject*`、`AActor*` 等 | 原生对象参数、返回值。字段用 `TObjectPtr<AActor>` 等由 UE 跟踪的引用 |
| `TSubclassOf<T>`、`TSoftObjectPtr<T>`、`TSoftClassPtr<T>` | 原生类及软引用，目标类需可用于蓝图 |
| `TArray<T>`、`TSet<T>`、`TMap<K, V>` | 单层容器。集合元素和映射键要可哈希。对象元素用 `TObjectPtr<T>`，如 `TArray<TObjectPtr<AActor>>` |
| 另一脚本类 | 作为带具体蓝图类型的指针输入，在当前同步调用中访问它的字段和方法 |

字段使用 `UPROPERTY(EditAnywhere, BlueprintReadWrite)`。上表第一行的九种类型和 `FVector2D`、`FVector`、`FRotator`、`FLinearColor`、`FColor` 共 14 种提供字面默认值与属性编辑控件。其他字段省略初值，由 UE 初始化，可在实例的 Details 面板或方法内赋值。文本字面量按字符串处理，不能用来声明本地化键。普通蓝图用户定义结构体没有对应的原生 C++ 布局。另见 [Script Struct 镜像和注册](examples/StructMirror/README.zh-CN.md)，文件脚本类型需单独确认其注册、头文件和 Worker 可见性。

## 玩家和武器互相调用

在 `/Game/Combat` 创建两个 Actor 脚本。先编译并保存 `BP_ScriptWeapon` 的字段和 `CalculateDamage`，再编译玩家，最后给武器添加 `DamageFor` 及玩家的 include。两份脚本使用上面相同的类头，以下只列出各自的 include 和放在 `public:` 下的成员。反向依赖只读取对方已接受的接口。

`BP_ScriptWeapon` 使用 `#include "ScriptBlueprint/Game/Combat/BP_ScriptPlayer.h"`。

```cpp
UPROPERTY(EditAnywhere, BlueprintReadWrite)
int32 Power = 20;

UFUNCTION(BlueprintPure, Category="Combat")
int32 CalculateDamage(int32 Bonus) const
{
    return Power + Bonus;
}

UFUNCTION(BlueprintCallable, Category="Combat")
int32 DamageFor(ABP_ScriptPlayer* Player)
{
    if (!Player) return 0;
    return CalculateDamage(Player->GetAttackBonus());
}
```

`BP_ScriptPlayer` 使用 `#include "ScriptBlueprint/Game/Combat/BP_ScriptWeapon.h"`。

```cpp
UPROPERTY(EditAnywhere, BlueprintReadWrite)
int32 Strength = 3;

UFUNCTION(BlueprintPure, Category="Combat")
int32 GetAttackBonus() const
{
    return Strength * 2;
}

UFUNCTION(BlueprintCallable, Category="Combat")
int32 Attack(ABP_ScriptWeapon* Weapon, int32 Bonus = 0)
{
    if (!Weapon) return 0;
    Weapon->Power += 1;
    return Weapon->CalculateDamage(GetAttackBonus() + Bonus);
}
```

普通蓝图给 `Attack` 的 Weapon 引脚连接武器实例。第一次默认返回 `27`。武器的 `Power` 已变为 `21`，它再调用 `DamageFor(Player)` 也得到 `27`。当武器已经发布 `DamageFor`，可以直接将玩家最后一行换成 `return Weapon->DamageFor(this) + Bonus;`，让一次攻击经过玩家、武器再回到玩家。

- 资产 `/Game/Combat/BP_ScriptWeapon` 对应 `ScriptBlueprint/Game/Combat/BP_ScriptWeapon.h`，类型名为父类前缀加资产名。请使用可作为 C++ 标识符的资产名。同一编译单元中不能导入两个同名脚本类型。移动或重命名资产后，更新引用方的显式 include 并重新编译。
- `Saved/UECling/EditorDocuments/ScriptBlueprint/` 下的镜像头供代码分析使用。Worker 根据引用资产的已接受声明构造接口。修改生成文件不会改变实际执行的代码。
- `Self` 为当前真实的 `UObject*`，只读方法中是 `const UObject*`。需要引擎父类方法时先包含对应头，再使用 `Cast<AActor>(Self)` 等原生写法。`this` 和脚本类型参数是此调用内的 C++ 视图，字段引用指向真实实例。传给另一个脚本时，接收方根据真实 UObject 重新核对接口。
- 不要把视图或字段引用保存到全局、异步任务、计时器、委托或下一帧。跨帧引用应由 UE 属性、弱引用或实际对象的生命周期机制管理。不要把视图强转为 UObject。不能通过视图返回或存储另一个脚本类指针。
- 普通蓝图可继承脚本并调用公开函数。脚本间的直接方法调用使用本机函数表，不经过蓝图事件派发。对普通蓝图覆写、事件和其他纯蓝图接口，请用 UE 自身的反射调用。跨脚本同步调用沿用引擎的 `bp.ScriptRecurseLimit`。同一方法体里的原生 C++ 代码仍由作者保证安全。

## 编辑、发布与恢复

1. **保存草稿**。源码和最后一次编译通过的声明分开保存。切换视图或保存草稿不会替换正在使用的实现。签名表单需要先 **Apply** 才会进入草稿。
2. **编译**。外部 Worker 按资产编译同步方法，编辑器核对参数、容器内层类型、大小及对齐后再发布。代码或链接失败会保留草稿和上次有效实现。只改函数体时保留现有图、UFunction 和实例。正在执行方法时禁止重入编译。
3. **变更接口**。可添加字段或方法、调整字段初值、重排源码。已发布成员的删除、改名和字段改型需要显式迁移。没有引用者的自有方法可改签名并保留图标识。已有引用、存在自定义图节点或资产扫描未完成时，编译可能拒绝改签名。先添加新方法并迁移使用方。变更字段或图的形状可能触发 UE 重建实例。不要在 PIE 中修改类布局。
4. **重启**。打开脚本资产或进入 PIE 前，UECling 根据项目 `Saved/UECling/ScriptBlueprint/Accepted` 下的本地记录重新编译并绑定已接受的源码，同时检查依赖。未完成的草稿保持原样。记录不包含 DLL、代码地址或跨进程指针。恢复仍需 Worker、编译环境及头文件，首次可能较慢。换机器、清空 Saved 或变更资产路径后，请先手动编译依赖和当前资产。使用 `-NoClingMethodRestore` 可关闭自动恢复。
5. **旧资产**。旧版 `int32 Evaluate(int32 Value)`、已有蓝图调用节点及兼容入口保留。旧整段源码资产仍沿用原来的编辑流程。未绑定或接口不兼容时，调用将记录诊断。先修复编译错误并重新编译相关资产。

这项功能覆盖 Win64 编辑器内的同步方法。未提供 RPC、潜伏节点、任意 UHT 宏、全局状态迁移、Cook 或 Shipping 运行支持。自动恢复仅覆盖打开资产和进入 PIE 时已加载的相关类，不承诺早期地图加载或任意运行时动态加载。编译在外部进程进行，已编译的 C++ 方法仍能影响 UE 进程。

## 复测

在隔离工程使用匹配版本的 UECling 和 Worker。运行 `UnrealEditor-Cmd.exe <项目.uproject> -Unattended -NullRHI -NoSound -CoreLimit=4 -ClingScriptMethodTest -ClingViewTestUndo -ExecCmds="Automation RunTests UECling.ScriptBlueprint." -TestExit="Automation Test Queue Empty"`。集成测试必须传 `-ClingScriptMethodTest`。

| 参数 | 验证内容 |
| --- | --- |
| `-ClingPairSave` | 新建并保存一对互相引用的玩家和武器。日志输出 `ClingPairFixture` 所在目录 |
| `-ClingPairReload=/Game/ClingCombat_…` | 新进程加载两份资产，验证循环依赖恢复、单方编译和传递 `this`。配合 `-NoClingMethodRestore` 验证手动编译 |
| `-ClingPlayFixture=/Game/ClingCombat_…` | 在新进程单独运行 `UECling.Play.ScriptBlueprint`。使用已保存示例，请求一次实际 PIE，检查两个方向的调用后自动结束 PIE |
| `-ClingSignaturesSave`、`-ClingSignaturesReload=<对象路径>` | 在专用测试工程保存带未完成草稿的多签名资产，再用新进程核实已接受版本和草稿各自保留 |
| `-ClingViewExample`、`-ClingViewSave`、`-ClingViewReload=<对象路径>` | 分别保存双视图示例、保存测试草稿、再打开。重开示例时同时使用 `-ClingViewExample` |
| `-ClingMethodSave`、`-ClingMethodReload=<对象路径>`、`-ClingMethodUI` | 原有单方法资产的保存、复开和面板检查 |
| `-ClingViewScreenshots=<绝对目录>` | 以 `-RenderOffscreen -d3d11` 替换 `-NullRHI`，采集真实 Slate 视图 |

测试断言见 [方法和签名](../../Source/ClingEditor/Private/Asset/ClingScriptSignatureTest.cpp)、[双视图](../../Source/ClingEditor/Private/Asset/ClingScriptViewsTest.cpp) 和 [声明读取](../../Source/ClingEditor/Private/Asset/ClingScriptDocumentTest.cpp)。
