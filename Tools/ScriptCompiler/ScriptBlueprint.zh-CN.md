# 在 Script Blueprint 中写 C++ 方法

本文介绍将源码保存在资产内的用法。选择 `Scripts/` 中已注册的类作为父类时，编辑器会打开共享源码和资产默认值，使用[原生脚本与配置资产](NativeGame.zh-CN.md)的流程。

内置编辑器已在 UE 5.8.4 和 5.9.0 Win64 Editor 验证。一个 **Cling Script Blueprint** 资产可以同时定义蓝图字段、供蓝图调用的函数和只供 C++ 调用的方法。UE 负责实例、属性、默认值和蓝图函数图。方法体在独立 Worker 中编译，执行时运行在编辑器的游戏线程上。只运行可信 C++ 代码。

## 从空类开始

1. 在内容浏览器新建 **Cling Script Blueprint**。选择另一个内嵌脚本蓝图，或兼容的原生类，例如 `Actor`、`ActorComponent`、`Object` 或 `DataAsset`。原生类可以没有 `Blueprintable`，也可以显式标记为 `NotBlueprintable`。
2. 如果选了 `Actor`，先打开视口旁的 **C++ Script**。在 **Members** 左侧 **Variables** 旁点加号。添加 `int32 Score`，在右侧把 **C++ Initializer** 设成 `8`。
3. 在 **Blueprint functions** 旁点加号，填函数名 `Scale`。在 **Signature** 的**输入**栏添加 `double Base` 和 `float Multiplier`，展开第二项将默认值设为 `1.5`。点 **+ Return value**，在**输出**栏将 `ReturnValue` 改为双精度。勾选**纯函数**。
4. 进入第四页 **C++ body**。顶部显示当前签名和左花括号，底部显示右花括号。只把中间的默认实现换成 `return (Base - Score) * Multiplier;`，点 **Apply**。再点 **Compile C++** 或按 **F7**，成功后保存资产。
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

默认类名用父类的 C++ 前缀加资产名。例如 Actor 脚本资产 `BP_Light` 默认写成 `class ABP_Light : public AActor`，生成类路径仍为 `/Game/…/BP_Light.BP_Light_C`。本资产内也可以写符合前缀的其他类名，例如 `ALightRig`。编译器将它作为同一个类型的别名。跨资产 include 和类型名跟随资产。请避免与原生类型重名。

声明保存在 `.uasset` 内。UECling 读取支持的声明，Kismet 创建属性和函数，独立 Worker 让 Clang 编译继承自真实父类的 C++ 类，同时导出大小、对齐、成员偏移和构造入口。UE 用这份布局链接生成类，在实例本体上构造 C++ 对象。`this`、`Super` 和传入的脚本参数遵循 C++ 继承关系。`Self` 是 `this` 的便捷名称。脚本编译不运行 UHT，不需要维护 `.generated.h`、`.gen.cpp` 或 `Build.cs`。构建插件自身仍按 UE 正常流程进行。

### 父类需要哪些信息

Clang 需要父类声明和可链接的构造函数。UE 在安装构造入口时核对大小、对齐、字段位置和类型。内嵌脚本的原生组件引用会进入生成的 C++ 声明。子类直接继承父类的这些成员。Kismet 还可能追加无法表示成 C++ 成员的属性，子类声明会为这些剩余字节保留空间。

即使没有组件，编译器也可能复用父类末尾的对齐填充。实测 Win64 UE 5.8.4 的 `ACharacter` 大小为 2144 字节，普通派生类的首个 `int32` 可以出现在偏移 2136 处。脚本生成器会让首个字段从 2144 开始，保留 UE 记录的整段父类空间。在 UE 5.9 上对应的起点为 2160。发布前还会对照每个反射字段的类型和最终偏移。

成员列表用 `C++` 标出普通实例字段。点 **Edit in C++ Source** 可以修改初值。运行中的值不会写进蓝图默认值，也不会随实例保存。脚本依赖的另一个类若改变已有字段的布局，旧调用方会拒绝按过期偏移读写，请重新编译调用方。

普通蓝图能继承脚本类。反过来，作为脚本的直接父类，只有蓝图反射数据仍缺少对应的 C++ 声明。依赖专用编译器或生成类的资产也不能直接作为父类。编译或布局验证失败时，应解决诊断后再使用新版本。

### 原生父类的范围

新建和 **Parent** 换父只在 Script Blueprint 内放开原生父类的蓝图派生资格。比如 `UDataAsset` 没有声明 `Blueprintable`，`AInfo` 显式声明了 `NotBlueprintable`。两者都可以编译成脚本子类。还可以从这个脚本子类派生普通蓝图，原生类本身的元数据保持不变。`BlueprintType` 管的是蓝图变量类型，父类能否被选择与该类型能否直接用作蓝图变量是两项检查。

父类仍要能从 C++ 派生。需要可用的头文件、构造函数、符号导出和兼容的对象布局。C++ 的 `final`、不可访问的构造函数、未实现的纯虚函数或缺失的导出仍可能让编译、链接失败。类选择器不会预编译所有候选类。带有专用编译器的 `UUserWidget`、接口、反射元类型、隐藏或已废弃的类仍会被过滤。继承特定引擎系统的基类时，仍需满足该系统的实例化和注册条件。

若需要完整的 UHT 语法、模块注册或游戏打包，使用 [文件脚本和配置资产](NativeGame.zh-CN.md)。资产内的 C++ 方法也能[覆写原生虚函数](#查看基类并覆写原生虚函数)。

## 继承另一个 Script Blueprint

以名为 `BP_ClingBase` 的 Actor 脚本为例。在它的 `public:` 下添加以下成员，按 **F7** 编译并保存。

```cpp
UPROPERTY(EditAnywhere, BlueprintReadWrite)
int32 Armor = 10;

UFUNCTION(BlueprintCallable)
int32 AddArmor(int32 Amount) { Armor += Amount; return Armor; }

UFUNCTION(BlueprintPure)
int32 ReadArmor() const { return Armor; }
```

右键该资产，选 **Create Child Script Blueprint**。也可以在新建脚本的父类选择器中搜索 `BP_ClingBase`。子类会生成类似 `class ABP_ClingChild : public ABP_ClingBase` 的声明。保留类头，在子类的 `public:` 下添加以下成员。

```cpp
UPROPERTY(EditAnywhere, BlueprintReadWrite)
int32 Boost = 2;

UFUNCTION(BlueprintCallable)
int32 Strike(int32 Amount)
{
    Armor += Boost;
    int32 Total = Super::AddArmor(Amount);
    return Total + ReadArmor();
}
```

在新实例上调用 `Strike(3)` 后，`Armor` 从 10 增至 15，返回值为 30。父子方法操作同一个实例。子类无需再声明 `Armor` 或手工 include 父类。继承可以继续向下扩展。以 `const` 声明的方法只能读取继承的字段、调用只读的父类方法。

- 父类只改函数体时，编译父类即可让旧实例调用新实现。父类接口不兼容时，运行时会拒绝旧的调用，需要调整并重新编译子类。
- 改初始值或新增字段时，已加载子类中仍与上一级旧默认值相同的字段跟随更新。遇到不同的默认值，更新就停在这一支。现有实例的运行状态不会被这一步重置。
- 子类可覆写允许 K2 重写的父脚本 UFunction，也可覆写 C++ 虚函数。字段和非虚 C++ 辅助方法不能同名遮蔽。父类新增成员时也会检查已加载子类及资产注册表中的子类声明。
- 在新机器上首次使用这些资产时，先检查并编译父类，再编译子类。当前工程只自动恢复本机已编译过的版本。重命名父资产后请核对派生脚本的基类名和其他脚本中的显式 include。

### 让父类型的调用执行子类方法

在父脚本中写函数，调用方照常使用 `Score`。

```cpp
UFUNCTION(BlueprintCallable)
int32 Score(int32 Value = 3) { return Value + 1; }

UFUNCTION(BlueprintCallable)
int32 FromBase() { return Score(); }
```

在子脚本的 **Members → Functions → Override** 中选 `Score`，或直接在 **C++ Source** 写下面的方法。菜单生成的草稿会调用父实现，可以修改或删掉这次调用。

```cpp
int32 Score(int32 Value) override
{
    return Super::Score(Value) + 10;
}
```

当第三方脚本的 `Target` 参数声明为父脚本指针、实际指向子类实例时，`Target->Score(3)` 和 `Target->FromBase()` 都应返回 14。普通调用通过实例查找 UFunction，由 `ProcessEvent` 进入实际实现。只有显式的 `Super::Score(Value)` 固定调用父脚本实现。在当前覆写中写 `Score(Value)` 会再次进入当前覆写。

保留父函数的名称、返回类型、参数顺序、名称、类型、引用方向和 `const`。默认值、纯函数标志和元数据由父声明提供。省略子类的 `UFUNCTION` 即可。修改签名须先解决子类依赖。**Expanded** 中的 `_Implementation` 用来解释覆写关系。内嵌资产在 K2 中建立父子函数关系，Worker 的实际入口见 **Worker C++**。

## 类设置

内嵌脚本直接在 **C++ Source** 修改类头的 `UCLASS(...)`，保留生成的类名。更换兼容父类请使用 **Parent**。只改标记也要编译。编译失败时，已有实例和普通蓝图子类继续使用上次发布的声明，错误的文本仍可作为草稿保存。

```cpp
UCLASS(Abstract, Blueprintable, BlueprintType, meta=(DisplayName="Weapon Base", ToolTip="Shared weapon behavior"))
class AScript : public AActor
{
    GENERATED_BODY()
public:
};
```

| 写法 | 在 UE 中的效果 |
|---|---|
| `Abstract` | 生成抽象类。可派生具体的普通蓝图子类供实例化。 |
| `Blueprintable` | 显式标记可作为蓝图基类。普通蓝图本来就允许派生，删掉该标记不会禁止派生。 |
| `BlueprintType` | 允许该类型作为蓝图变量。普通 Kismet 蓝图默认已有这个能力。 |
| `NotPlaceable` 或 `Placeable` | 仅 Actor 可选其一，控制编辑器放置标志。省略时继承父类的设置。抽象类仍不可直接放置。 |
| `meta=(DisplayName="...", ToolTip="...")` | 设置类的显示名和说明，保留资产名称、路径和逻辑类名。 |

空的 `UCLASS()` 仍然可用。重复、冲突和未支持的标记会给出源码位置。例如 `NotBlueprintable` 不能可靠地禁止普通蓝图派生，当前会报错。

当 UE 允许编辑组件时，内嵌 Actor 脚本和文件脚本的 Actor 配置资产都使用原生组件树与预览视口。内嵌 Actor 的 **C++ Script** 只编辑该资产，文件父类的 **Shared C++** 会影响共用它的配置资产。内嵌脚本用 **Class Defaults**，文件脚本配置资产用 **Asset Defaults** 编辑当前类的默认值。两种 Actor 编辑器都不提供事件图。`ActorComponent` 和普通 `Object` 保留源码编辑界面。需要 UMG Designer 时，用 `UUserWidget` 文件脚本作为标准 Widget Blueprint 的父类。

### 类默认值与变量详情

在内嵌脚本的顶部工具栏点 **Class Defaults**。也可以从 **Window** 菜单或 **Base Class** 旁的同名按钮打开。这个面板编辑当前生成类的默认对象（CDO），包含继承来的可编辑属性。新变量要先按 **F7** 编译成功才会出现在这里。只改类默认值时，直接保存资产即可。

| 想改的内容 | 入口 | 生效方式 |
|---|---|---|
| 类默认值，例如组件的 **Auto Activate** | **Class Defaults**，或选中变量后的 **Class Default** | 两处读写同一个 CDO，新实例取得该值。保存后重开仍保留可序列化的值。 |
| 可选的 C++ 初值 | **Members → Variables → C++ Initializer**，或 **C++ Source** | 支持字面量的字段有一个复选框。勾选可写入初值，取消勾选会从声明中移除初值。按 **F7** 编译草稿。 |
| 反射声明 | **Members → Variables → Variable** 和 **Metadata** | 修改写入 `UPROPERTY(...)` 草稿。编译成功后更新生成类和骨架类。 |
| 蓝图函数的输入默认值 | 选中函数，点 **Edit signature → Signature** 并展开对应输入 | 点 **Apply** 后按 **F7**。默认值保存在调用接口上。 |

**C++ Initializer 可以留空。** 用 **+ Variable** 新建反射变量时，默认省略初值。例如 `UPROPERTY(EditDefaultsOnly, BlueprintReadOnly) int32 Score;` 首次编译后为 0。想在资产中调数值，可以保持 **Not set**，在 **Class Defaults** 里把它改成 31 并保存。

| 操作 | 编译后的结果 |
|---|---|
| 源码有 `int32 Score = 9;`，类默认值已调成 31。只改方法或元数据 | 保留 31 |
| 对同一可编辑字段取消勾选，或在源码中删掉 `= 9` | 源码变为 `int32 Score;`，类默认值仍为 31 |
| 再次勾选 | 从当前可读的类默认值 31 开始编辑。还没编译的新字段从类型初值开始 |
| 在未设置初值的字段上明确写 `int32 Score = 0;` 或 `int32 Score{};` | 类默认值改为 0。单独留下等号的 `int32 Score = ;` 无法编译 |

这里的留空只表示脚本声明没有指定初值。普通 C++ 局部变量仍需在读取前赋值。

在 **Members → Variables** 选中 `Score`，点 **+ Metadata**，搜索 `ClampMin`，输入 `0` 并点 **Add** 或按 Enter。切换到 **C++ Source** 可看到 `meta = (ClampMin = "0")`。已有键可以直接编辑或点 **Remove**。下拉选项随类型变化，项目自定义键用 **Custom key…**，无值标记勾选 **Flag**。元数据实际效果由读取该键的 UE 控件或工具决定。

**Edit Access** 控制详情面板中的编辑范围。`EditDefaultsOnly` 允许修改类默认值，`EditInstanceOnly` 允许修改实例，`EditAnywhere` 两处都允许，`Visible*` 只读。**Blueprint Access** 控制蓝图图表读写权限。`BlueprintReadOnly` 仍可以配合 `EditDefaultsOnly` 调整默认值。普通 C++ 字段和事件分发器各自保留原有编辑入口。

#### 选择变量元数据

**+ Metadata** 根据变量的 UE 类型、容器的键和值、访问权限、父类和已有元数据列出候选项。已经添加的键直接在下方修改。把鼠标悬停在候选项上查看用途，值框右侧的箭头列出可用的值。选好值后点 **Add**，切换到 **C++ Source** 检查结果，按 **F7** 应用。

| 想做什么 | 如何设置 |
|---|---|
| 用一个开关控制数值属性的显示 | 选中数值属性，添加 `EditCondition`。可选同一份草稿或父类上的布尔属性，也可以填写表达式。再添加 `EditConditionHides`，条件为假时会隐藏该行。 |
| 限制数值、步长和单位 | `ClampMin`、`ClampMax` 限制编辑器可输入的范围。`UIMin`、`UIMax` 设定滑条两端。用 `WheelStep` 设置滚轮步长，用 `Units` 挑选当前 UE 支持的单位。 |
| 显示数组条目的名称 | 结构体数组的 `TitleProperty` 可从元素的反射字段里选。普通整数数组无此选项。`NoElementDuplicate` 隐藏复制操作，仍允许两个元素的值相等。 |
| 让字符串显示为选项 | `FName` 或 `FString` 用 `GetOptions`。可选当前类已编译的无参函数，返回类型为 `TArray<FString>` 或 `TArray<FName>`。对 `TMap<FName, int32>`，仅键能用 `GetKeyOptions`。 |
| 限制资源或类型选择 | 对象引用用 `AllowedClasses` 等筛选。类引用可设置 `AllowAbstract` 和 `MustImplement`。`FInstancedStruct` 选好 `BaseStruct` 后，可添加 `ExcludeBaseStruct`。 |
| 修改 UMG 设计器中的行为 | Widget 子类的字段可添加 `DesignerRebuild`。单播委托还可添加 `IsBindableEvent`，用于 UMG 的事件绑定入口。 |

有些键只要存在就会生效。要取消 `ExposeOnSpawn` 等选项，请点 **Remove**。项目扩展仍可从 **Custom key…** 添加。涉及回调的键需要匹配的函数，菜单不会为了生成推荐列表执行脚本。源码中的已有自定义键会保留。

菜单按引擎实际可用类型工作。例如原版 UE 5.8.4 不允许将 `FInstancedPropertyBag` 作为蓝图变量，UE 5.9.0 支持该类型时可选 `AllowContainers`、`DefaultType` 和 `ChildRowFeatures`。完整的元数据语义还取决于具体的 UE 编辑器控件、编译器或项目插件。

更多例子可查阅大钊的 [UnrealSpecifiers 元数据索引](https://github.com/fjz13/UnrealSpecifiers/tree/main/Doc/zh/Meta) 和 [Epic 的元数据说明符文档](https://dev.epicgames.com/documentation/zh-cn/unreal-engine/metadata-specifiers-in-unreal-engine)。其中也涵盖类、函数和枚举等其他作用域。

### 在 Actor 方法里直接使用组件

在内嵌脚本蓝图的组件树中添加一个 **Static Mesh** 组件，命名为 `WeaponMesh`，在它下面添加一个 **Sphere Collision**，命名为 `HitSphere`。在该 Actor 类的公开区域写入以下方法，按 F7 编译。

```cpp
UFUNCTION(BlueprintCallable)
void ConfigureWeapon(float Radius)
{
    if (!WeaponMesh || !HitSphere) return;
    WeaponMesh->SetVisibility(true);
    HitSphere->SetSphereRadius(Radius);
}
```

在 **Members** 或 **Source** 中展开 **Component members**，可以复制本类由组件树生成的只读声明。**Expanded** 在类内展示同一组声明。

```cpp
UPROPERTY() TObjectPtr<USphereComponent> HitSphere;
UPROPERTY() TObjectPtr<UStaticMeshComponent> WeaponMesh;
```

这里的 `UPROPERTY()` 表示 UE 已为该组件生成反射属性。请在 **Components** 树中增删和改名，不要把声明再写进源码。编辑器会刷新显示，保留手写代码和行号。脚本无需另加组件头文件，也无需运行脚本 UHT。切换到 **Worker C++** 可以查看真正交给 Clang 的字段声明。

Kismet 创建属性，SCS 在执行构造脚本时把实际组件引用填进去。Clang 使用同一位置，实例中只占一份引用。在类默认对象和组件尚未创建的阶段，这个引用可能为空。

- 可以使用本类和脚本父类的组件。父类代码看不到只在子类中新增的组件。`DefaultSceneRoot` 仅在树中存在同名节点时可用。如果只关心当前根组件，用 `GetRootComponent()`。
- 直接访问要求组件类型是具有可用头文件的原生 C++ 类，变量名是脚本支持的 C++ 标识符。采用英文字母开头的名字，避免关键字和保留名称。没有可用声明的节点仍由 UE 管理。
- 移动组件、调整半径等操作不会改变成员声明。新增、删除、改名或换类型后，检查引用它的代码并重新编译所属脚本。改名不会自动改写方法体。已加载的脚本子类会尝试重新编译，独立引用方遇到不兼容的旧布局时需要重新编译。只改方法体时可复用原对象和已有组件。

## 两种视图

在 **C++ Source** 中用第二行切换代码层级。**Source** 编辑资产中唯一的源文档。**Expanded** 只读展示公开声明和虚 `_Implementation` 的等价写法。**Worker C++** 用 F7 的同一生成器根据当前草稿生成编译输入，包含 C++ 继承关系、成员、构造和方法入口。切换不会发布、编译或执行草稿。内嵌资产通过 K2 建图，没有单独的 UHT `.gen.cpp`。

将光标放在预览的方法体内，按 **F12** 或 **Go to source** 回到对应位置。选择 **Source** 可回到原来的编辑器和光标。预览支持 Ctrl+F 和已有的高亮服务。**F7** 编译可编辑的原始文档。

- **Members** 的左侧分为变量、蓝图函数和 C++ 方法。点函数名，右侧显示函数体。选择蓝图函数的 **Edit signature** 打开 UE 的蓝图函数详情面板，选择 C++ 方法的 **Edit in C++ Source** 定位到完整声明。
- **函数标签** 在当前编辑器里保留打开的函数和各自的光标位置。再点同名函数会回到原标签。查看变量、基类或完整源码后，回到 **Members** 仍可切换。悬停查看完整签名，点击右侧下拉箭头可选择任意已打开的函数、关闭其他标签或关闭全部标签。
- **Ctrl+Page Up / Page Down** 循环切换函数。点 **×**、中键点标签或按 **Ctrl+F4** 关闭当前标签。关闭只收起编辑页，会保留函数及修改。要移除函数请用签名旁的 **Delete**。
- 所有标签共用同一份资产草稿。函数体的大括号暂未配对时，仍可切换到其他函数编辑。**F7** 一次编译整份草稿，需先修复语法错误。直接在 **C++ Source** 改过的函数会按新源码重新打开，旧编辑框不会覆盖新内容。
- **Signature** 在独立的临时蓝图图表中编辑输入、输出、名称、类型、顺序、默认值和函数标记。`ReturnValue` 对应 C++ 返回值，其他输出转成 `T&`。按 **Apply** 才写入草稿。按 **Cancel** 或 **Esc** 放弃表单修改。带有行内注释的签名会直接打开源码，避免重排时丢失注释。
- **C++ Source** 编辑整个文档。切换视图会映射光标和成员。声明未写完时保留全文，先修复提示位置。原生方法体由 Clang 编译，可以使用模板、局部类型和普通控制流。
- **Ctrl+F** 搜索，**F3** 找下一个。**Go to error** 定位到带行号的脚本诊断。**Ctrl+S** 可以保存未完成的草稿。**Discard draft** 恢复上次编译通过的源码。
- 两个视图共用 `SClingCodeEditor`。安装并启用带 `UECppEditor.Fragment.v1` 的 UECppEditor 后，重启 UE 即可使用其编辑控件和 clice。缺少该接口时自动使用内置编辑器，也可用 `-UEClingBasicEditor` 主动选择内置控件。两套控件共用同一个文档和编译流程。
- 在表单里选择脚本类型会写入镜像头的 include。能从 UE 反射元数据确定公开头文件的原生类型会在应用表单时补齐 include。

## 编译结果

在内嵌源码的 Script Blueprint 里按 **F7**。编译失败时，下方会打开 **编译结果 / Compiler Results**。关闭后可从源码页顶部重新打开。每个资产显示自己的结果。

- 点击带位置的消息，会跳到相关函数体。声明有误时会定位到完整源码。列表中的行列从 1 开始，对应整份源码，函数体编辑器的行号从函数体开头重新算起。
- 在源码编辑器里按 **F8** 跳到下一处错误，**Shift+F8** 跳到上一处。错误、警告和提示可以分别筛选。点 **复制** 可取得完整的编译输出，包括没有源位置的链接错误。
- 改过草稿后，请重新编译以更新位置。旧 Worker 可能只返回行号和消息。新版 Worker 能返回列号与级别，编译成功时也能显示警告。

## 查找引用

在 **Members** 左侧右击变量、蓝图函数或普通 C++ 方法，选择 **查找类内引用** 或 **查找全局引用**。也可以在函数体或完整源码中选中标识符或把光标放到名字上，用下列快捷键。顶部 **查找引用 / Find References** 可重新打开面板。

| 操作 | 范围 |
| --- | --- |
| **Alt+Shift+F** | 当前 SBP 的草稿，包括其他函数 |
| **Shift+F12** | 当前项目的 SBP、配置的文件脚本目录，以及已发布的反射成员对应的普通蓝图节点 |
| **Ctrl+F** | 当前文本视图，适合查注释和字符串 |

例如查询 `Score` 时，`return Score(Value) + Score(Power);` 会列出两个位置。点击脚本结果可打开对应资产并定位到调用处。文件脚本通过外部源码编辑器打开，普通蓝图节点由 UE 定位。

脚本结果先显示。勾选 **含蓝图** 时，UE 会继续查询蓝图索引，首次可能需要较长时间。如果只查 C++，可以取消勾选。全局查询优先使用已加载的草稿，未加载的 SBP 使用保存时写入的索引。旧资产没有索引时，面板会显示未索引数量。按需点 **载入未索引脚本** 可在本次编辑器会话中补查，不会自动保存。下次正常保存资产时会写入索引。

源码匹配区分大小写，跳过注释与字符串，并识别常见的局部变量和参数遮蔽。**含候选** 控制是否显示接收者类型不确定的调用、文件脚本匹配等结果。宏展开、模板、重载和复杂表达式仍可能漏报或误报。索引不完整时，零条结果不能证明没有引用。

## 查看编译耗时

在内嵌源码的 SBP 中，点击 **Compile C++** 左侧的 **编译时间线 / Compile Timeline**。关闭标签后点同一按钮即可重新打开。可以把它拖到源码下方，按 **F7** 后观察每个阶段的进度。切到时间线查看结果时可以继续后台编译。

默认只跟随当前资产。取消 **仅当前脚本 / This script only** 可以查看整个项目，包括 Notebook、文件脚本和编辑器 PCM 任务。**Shared C++** 对应的配置资产共用文件脚本构建，请从主编辑器 **工具 / Tools** 菜单的 **UECling** 分组打开[项目编译时间线](CompileTimeline.zh-CN.md)。

## 从内容浏览器引用资产

在 **C++ Script** 的 **Source** 或单个函数体里，把一个已保存的资产拖到表达式的位置。也可以先放好光标，打开 **Assets**，用顶部的资产选择器插入。开启自动包含时，编辑器会把需要的头文件加入草稿。签名表单中的编辑在 **Apply** 时生效。

例如，先写 `auto Curve = ;`，把名为 `Pulse` 的浮点曲线放在分号前。把名为 `BP_Beacon` 的普通 Actor 蓝图放到另一条语句里。两次拖放会得到这样的代码。

```cpp
auto Curve = ScriptAsset<UCurveFloat>(TEXT("Pulse"));
auto Beacon = ScriptClass<AActor>(TEXT("BP_Beacon"));
if (const UCurveFloat* Loaded = Curve.Get())
{
    return int32(Loaded->GetFloatValue(0.f));
}
return -1;
```

- 默认得到 `TSoftObjectPtr<T>` 或 `TSoftClassPtr<T>`。普通蓝图引用指向生成类。类型取自可用的原生基类，找不到合适的公开头文件时会退到更通用的类型。拖动引用不会要求把目标加载进来。
- `.Get()` 只取已加载的对象。清空选择、目标尚未加载或引用失效时，要能处理空值。需要立刻加载时可按 **Shift** 拖放，插入的表达式会多出 `.LoadSynchronous()`。这可能阻塞游戏线程。
- **Assets** 列出当前脚本共用的引用。选择同类型的另一份资产或清空后，下一次方法调用会读到新值。**Insert** 复用这个键，**Find** 在完整源码中查找下一处带引号的键。不同目录的同名资产会得到不同的键。
- 首次插入改变了代码，需要编译。之后只换目标或在内容浏览器内移动、改名，键可以不变。保存脚本资产后，在引用查看器里打开软引用和编辑器依赖，查看脚本包与目标包的关系。未加载的引用方可能需要修复重定向器并重新保存。
- 脚本资产用反射字段保存实际软路径。引用查看器可跟踪包之间的关系，函数和行号由 **Find** 在本地查找。单写路径字符串不会建立同等的引用。删除最后一个带引号的键并成功编译后再保存，可清理该绑定。保留键字面量，避免动态拼接键名。
- 此功能用于编辑器内嵌源码的 Script Blueprint。每个实例需要不同的值时，用可编辑的软引用属性。独立文件和配置子类沿用各自的工作流。这里的脚本引用表存放于编辑器数据中，不提供 Cook 收集或打包运行保证。

### 移动资产时会重新编译吗

在 Win64 UE 5.8.4 和 5.9.0 上，用内容浏览器的资产工具移动一份曲线时，已加载的脚本蓝图沿用原来的类和方法。尚未加载的蓝图可能先被 UE 加载，以便更新并保存引用。这时可发生一次蓝图的加载重建。两种情况都没有因移动而重新编译脚本的 C++。新开的编辑器会话在首次使用脚本时仍须准备并恢复方法。

如果经常整理一批共享资源，又希望减少加载大量引用方，可以把引用集中保存在独立的原生数据资产中。脚本引用这份数据资产，使用时再读取其中的字段。例如 `BP_Effects → DA_EffectSet → Curve_Fade`。移动曲线时 UE 可以只更新 `DA_EffectSet`。代价是多管理一份资产，引用查看器也会显示两条依赖。工具默认直接引用你选择的目标，不会额外创建数据资产。

## 脚本提示与头文件

整类源码、函数体和签名表单的 **Body** 都按当前编辑框选择一套补全。悬停在底栏右侧的编辑器名称上，可以查看当前来源。

| 底栏 | 输入时的候选和 Ctrl+Space |
| --- | --- |
| **UECppEditor + language service** | 仅请求 UECppEditor 提供的 C++ 语义补全。能看到哪些函数取决于当前文档的声明和头文件。即使没有候选，也不会弹出第二套列表。 |
| **UECppEditor** | 编辑控件已加载，当前文档的 clice 还未就绪或已断开。此时使用 UECling 内置提示。 |
| **Basic editor** | 没有可用的增强控件或已指定内置编辑器，使用 UECling 内置提示。 |

clice 接管时，未完成的内置请求和旧列表失效。失去连接后，获得焦点的编辑框可恢复内置提示。**Script API** 是独立的手动搜索入口，适合查找尚未引入的脚本。返回代码就结束搜索。

### 在代码中选择候选

候选悬浮在当前单词附近，下方空间不足时会移到上方。函数行显示参数和返回类型，鼠标停在行上可以看完整声明。补全方法名时会保留同一行已有的括号和实参。新插入有参调用时，光标会留在括号内。支持签名提示时，当前参数会高亮。

| 想做的事 | 操作 |
| --- | --- |
| 接受当前项 | **Tab** 或单击候选 |
| 写下一行 | 列表自动出现后直接按 **Enter** |
| 主动选择 | **↑ / ↓** 移动，**Page Up / Page Down** 翻页，随后 **Enter** 或 **Tab** 确认 |
| 主动请求补全 | **Ctrl+Space**，随后可用 **Enter** 确认 |
| 关闭候选或参数提示 | **Esc** |
| 输完参数 | 在补全插入的同一行括号里按 `)`，光标越过已有的右括号。嵌套表达式仍可正常输入。 |
| 查找其他脚本已发布的符号 | **Ctrl+Shift+Space** 或 **Script API** |

以上按键适用于内置编辑器和配套的 UECppEditor。clice 根据当前 C++ 文档提供签名。内置提示根据索引中的简单调用和逗号位置推断参数，复杂模板和重载请使用 clice。

### 编写 Slate 控件

在 **Members** 的方法体或 **C++ Source** 中输入 `SNe` 或 `SNEW`，按 **Tab** 补成 `SNew()`。光标留在括号内，继续输入 `SBu` 并按 **Tab** 选中 `SButton`。输入 `)` 会越过补全插入的右括号。需要把结果同时赋给变量时，输入 `SAss` 可选 `SAssignNew`。

```cpp
SNew(SButton)
[
    SNew(STextBlock).Text(FText::FromString(TEXT("Apply")))
];
```

**Auto include** 开启时，编辑器会把宏和常用控件的公开头文件加入草稿。关闭后可以手工添加或使用 **Script API → Add missing includes**。内置索引只覆盖一组常用控件，`.Text`、`.OnClicked` 等成员及重载由 clice 从实际包含的头文件中解析。配套的 UECppEditor 会把已有的宏和控件提示放在同一个候选框中。

在 `[]`、`()` 或 `{}` 中间按 **Enter** 可展开为三行，光标进入缩进一层的新行。已有制表符缩进的代码沿用制表符，空格缩进默认每层四个空格。选中多行后用 **Tab** 和 **Shift+Tab** 整体增减缩进。

### 跨脚本调用示例

1. 先在武器脚本 `/Game/Combat/BP_Weapon` 发布 `int32 CalculateDamage(int32 Bonus)`。在玩家脚本点 **Script API** 或按 **Ctrl+Shift+Space**，可按类名、函数名、声明、文件名搜索，例如 `Weapon Damage`。列表区分 UFunction、普通 C++ 方法、字段和类型。未提供实例时，列表会说明需要的对象类型。
2. 在玩家方法签名里加 `ABP_Weapon* Weapon`。写 `Weapon->` 后可以直接看到成员，继续写 `Calc` 会缩小范围。点候选行，或按 **Ctrl+Space**、方向键、**Tab**，补成 `Weapon->CalculateDamage()`。有参数时，光标会留在括号中，提示显示完整签名。填上 `Bonus` 即可。请先判断指针是否有效。
3. **Auto include** 默认开启。整类源码、单个函数体和签名表单 **Body** 都会查找新增类型。上例会写入 `#include "ScriptBlueprint/Game/Combat/BP_Weapon.h"`。函数视图隐藏文件头，在 **C++ Source** 可直接编辑。表单中的修改等到 **Apply** 才进入草稿。**Cancel** 会连同表单新补的头一起放弃。
4. 手动删除一条 include 后，后续普通编辑会保留你的决定。旧文档可用 **Script API → Add missing includes** 手动检查。自动补齐只处理可唯一确定的头。多处同名、宏、注释、字符串或条件编译中的文本不会触发擅自选头。**F7** 只编译当前草稿。

提示读取其他脚本最后一次编译通过的接口，包含允许跨脚本调用的普通 C++ 方法。编译并保存后，UE 的资产注册表能在资产未加载时提供声明。旧资产缺少索引时，点 **Read older assets** 可按需读取这些包。重新编译并保存后可以直接查索引。手动修改其他脚本里的未发布草稿不会改变调用方的提示。

内置提示能识别简单的显式参数和局部变量。文件脚本的公开反射成员来自当前已注册的一代。Script Struct 请先点 **Compile Script Struct**，等文件编译服务注册完成。普通文件脚本如 `FScoreLedger Ledger;`，在输入 `Ledger.` 时按需读取唯一匹配的项目头，提示简单 class 或 struct 中直接声明的公开方法和字段。输入 `FScoreLedger::` 只显示静态成员。此功能读取已保存的头文件，改动后可打开 **Script API** 刷新索引。

公开 UE 类型来自本机生成的 `UEClingTypeHeaders.tsv` 和常用基础类型表。例如写出 `UUserWidget* Panel` 后，若 UMG 已加载，输入 `Panel->` 可查到公开的反射函数和属性，包括继承成员。补全时不会为此加载新模块。引擎内部未反射的方法、宏、条件编译、模板实例和复杂表达式请使用 clice。能查到声明不保证外部 DLL 导出了所需的实现。

## 两种函数如何配合

| 成员区 | C++ 声明 | 可以在哪里调用 |
| --- | --- | --- |
| **Blueprint functions** | 带 `UFUNCTION(BlueprintCallable)` 或 `UFUNCTION(BlueprintPure)` | UE 生成真正的 `UFunction`，可由普通蓝图节点或脚本 C++ 调用 |
| **C++ methods** | 不带 `UFUNCTION` 的普通成员函数 | 可在同一脚本中直接调用。能生成跨脚本接口的方法也可由引用方直接调用，不生成蓝图图表或引脚 |

是否生成蓝图函数由声明决定。即使所有参数都可以反射，也可以保留一个只给 C++ 调用的方法。`BlueprintPure` 只控制蓝图节点的纯函数语义。带 `UFUNCTION` 的签名如果无法映射到引脚，编辑器报告具体错误，避免改写已经对蓝图公开的接口。

在 **C++ methods** 旁点加号，命名后编辑器会插入 `void 名称()` 并打开整类源码。下面的两个辅助方法和一个蓝图函数可一起放在 Actor 脚本的 `public:` 下。普通蓝图传入 `Base = 4` 时得到 `16.5`。

```cpp
template<typename T>
T Twice(const T& Input) const
{
    return Input + Input;
}

double Factor(const TOptional<double>& N, int32 Extra = (1 + 2)) const noexcept
{
    return N.IsSet() ? Twice(N.GetValue()) + Extra : -1;
}

UFUNCTION(BlueprintPure, Category="Combat|Score",
    meta=(DisplayName="Score", ToolTip="计算分数", Keywords="score reward",
          CompactNodeTitle="PTS", AdvancedDisplay="Multiplier", MyFlag, MyValue="1,2=3"))
double Scale(double Base, float Multiplier = 1.5f) const
{
    return Factor(TOptional<double>(Base)) * Multiplier;
}
```

在 **C++ Source** 直接改方法声明、模板、默认值或函数体，切回 **Members** 即可看到新分组。反方向在表单修改一项后点 **Apply**，整类源码只更新相关部分。单纯打开和应用未变更的签名会保留原来的字面量、缩进和参数顺序。首次发布前可通过增删 `UFUNCTION` 改变分组。发布后移除原有蓝图函数的标记会被阻止，避免破坏已有引用。

### 删除函数和更换父类

在 **Members** 选中一个蓝图函数或 C++ 方法。点签名旁的 **Delete**，在左侧列表右键选 **Delete function**，或让列表取得键盘焦点再按 Delete。输入代码和搜索文字时，Delete 仍由文本框处理。确认后只改草稿，可以撤销，也可以直接在 **C++ Source** 中删除完整声明。保留声明却仅去掉已发布的 `UFUNCTION` 会被拒绝。

按 **F7** 后，仍引用已删方法的 C++ 代码会得到编译错误。蓝图调用者、其他引用包、未完成的资产扫描或被手动修改的函数图也可能阻止删除。检查提示列出的引用，先迁移调用者。包级引用检查较保守，引用资产不一定意味着调用了该函数。编译失败会保留草稿和上次发布版本。

点顶部 **Parent**，选择兼容的原生类或内嵌脚本蓝图，例如从 **Actor** 改为 **Pawn** 或 `BP_ClingBase`。UE 立即重编译蓝图，已发布源码和草稿各自更新基类名，未发布的函数体仍需点 **Compile C++**。不能选择自己或自己的子孙类。声明无法解析、名称冲突、已发布方法依赖旧父类独有的成员或正在运行 PIE 时不能切换。若提示先在本机编译，检查源码并按 **F7**。离开原继承链时，原父类独有的默认值、组件或依赖可能丢失，请先保存并检查派生资产。

这个操作沿用建资产时的类别限制。Actor 仍选 Actor 派生类，组件仍选组件派生类。普通蓝图生成类、Widget 等专用蓝图父类不在列表里。绑定项目脚本的配置资产请看[共享源码](NativeGame.zh-CN.md)。

父脚本新增蓝图可见字段或函数时，编译器会检查子脚本是否已声明同名成员。比如根类新增 `Health`，未打开的孙类已经发布了 `Health`，这次修改会被拒绝并指出冲突资产。仅修改函数体会跳过这项检查。

已经打开的类以当前继承关系为准，包括还没保存的改父类操作。对于未加载的类，检查读取资产注册表中 Script Blueprint 的继承关系和已发布的接口，不会为核对名称而打开资产。请先保存子脚本并完成资产发现，未发布的草稿不在磁盘接口中。

### 如何看编译与编辑环境

编译前悬停 **Compile C++** 可预览当前方法将使用的环境。如果还没生成 PCH，提示中会说明首次需要等待。**底栏左侧**显示草稿、发布或失败信息。**右侧**显示当前编辑器及最近一次成功编译的环境，悬停可看详情。失败后右侧仍对应当前可运行版本。排查失败的尝试时，在 Output Log 搜索 `UECling compiler [Script Blueprint]`。

| 读数 | 含义 |
| --- | --- |
| Basic editor | 内置编辑区。鼠标悬停可区分未启用、强制基础模式、仅支持文件和接口冲突。 |
| UECppEditor | 当前编辑区已由插件接管。clice 就绪后显示 **UECppEditor + language service**。0.2 仅支持共享文件编辑，资产内的函数体、签名表单正文和整类源码需要提供 Fragment.v1 的版本。 |
| PCM × N | 使用当前文件脚本发布的兼容环境，N 是这套环境可用的 PCM 数量。单个方法不一定导入了全部 N 份。 |
| PCM · Editor | Win64 外部 Worker 按项目的 Editor 目标准备 UE 原生模块。首次编译负责生成，后续请求使用只读绑定。预览不会启动编译。 |
| PCH · Default | 工程没有 Editor 目标导出，或通过 `-UEClingLegacyPCH` 关闭了独立 PCM 路径。查看日志中的 PCH [Default] 可区分生成和跳过。 |
| Text includes | 选用的配置禁用了 PCH，使用文本头文件。 |
| Data only | 没有需要编译的方法，不为这个资产启动方法 Worker。 |

默认配置优先使用 UE 已接收且兼容的文件脚本环境。没有文件脚本，或已发布环境缺少交互编译所需的公开目录或导入宏时，ScriptBlueprint 和外部 Notebook 可以按需生成独立环境。工程须已构建 Win64 Development Editor 目标，并保留 UBT、UHT 导出、编译响应文件和配套 Worker。没有目标导出的工程仍可使用 PCH。显式指定的其他配置保持原行为。

当项目的文件脚本覆盖大量引擎头，而交互代码只依赖通用 UE 接口时，可以给 Editor 加 `-UEClingPreferNativePCM`。它让默认配置的外部 Notebook 和 Script Blueprint 优先请求独立的 Editor 环境。预览、实际编译、等待时文件包刚刚发布，这三处遵守同一选择。交互编译只使用一套完整的模块图和导入库，保留当前已生效脚本包的生成头入口。依赖文件包独有的头路径、导入宏或库时，请移除此开关。启用后第一次使用可能需要另建缓存。没有目标导出，或同时传入 `-UEClingLegacyPCH` 时，仍走原来的兼容文件环境或既有配置。独立构建已经开始后，失败会显示错误，便于修复并重试。

自动生成的 TypedScript 配置和独立环境将原生模块图和 PCM 放在项目的 `Saved/UECling/NativeEditor/Win64_Editor/cache`。编译参数、模块图、搜索路径或依赖不兼容时，各自生成不同版本。文件脚本的 UHT 头、OBJ 和 DLL 仍由自己的编译任务管理。已注册结构体通过本代生成头目录和模块宏暴露，脚本只需引用普通头文件。

重开 UE 后，首次请求重新校验磁盘缓存。已打开的 Notebook 保持原会话，重建会话后重新选择。新建会话发现已发布的 PCM 缺失或绑定不完整时，优先重新准备独立环境。文件脚本自己的缓存由文件编译修复。独立 PCM 准备失败时查看 Output Log 中的 `UECling native Editor PCM`，检查构建输入并重试。排查时可以加 `-UEClingLegacyPCH`，该开关只关闭独立构建，不禁用兼容的已发布文件环境。

### 监听脚本编译结果

编辑器工具可以在游戏线程订阅 `ClingScriptCompileEvents::OnFinished()`。包含 `ClingScriptCompileEvents.h`，原生编辑器模块需要依赖 `ClingEditor`。成功时新方法已发布，失败时应保留已有显示。只改方法体也会收到通知。示例中的 `Script` 是目标资产的弱引用，`Handle` 由工具持有。

```cpp
TWeakObjectPtr<UObject> Script = GetClass()->ClassGeneratedBy;
Handle = ClingScriptCompileEvents::OnFinished().AddLambda(
    [Script](UObject* Asset, bool bSuccess, const FString& JobId)
    {
        if (Asset != Script.Get() || !bSuccess) return;
        // 在这里请求重读数据。JobId 可关联 Compile Timeline。
    });
```

在工具关闭时调用 `ClingScriptCompileEvents::OnFinished().Remove(Handle)`。需要稍后使用任务编号时请复制字符串。回调内不要再发起编译。该接口针对脚本文档编译，异步提交时不触发，最终提交或编译失败时通知一次。取消、被新草稿取代、加载已保存方法和撤销不触发此事件。普通蓝图编译和文件脚本不在范围内。

### 连续修改同一份 Script Blueprint

Win64 Editor 默认在首次成功编译后记录可复用的方法。再次点击 **Compile C++** 时，插件比较类定义、方法签名、编译环境和每个方法体，再让 Worker 复查保留实现用到的头文件与链接输入。

- 只改一个反射方法时，编译器保留类声明、调用入口和布局检查，只生成这个方法的新实现。其余方法沿用已加载的 DLL。调用同类其它方法仍经过当前绑定。
- 每个方法最多索引当前和上一份实现。切回可用的旧实现时可以跳过 Worker 的代码生成和链接。这个索引仅在当前 UE 进程内有效。单方法 DLL 不会作为完整脚本资产写入恢复缓存。
- 新增两个及以上未缓存的方法体、声明或依赖变化、混合普通 C++ 方法和虚函数、方法体含预处理指令或局部静态存储等情况会走完整编译。源码行号变化也可能使后续方法失效。输入证明缺失或涉及超过 8 份不同的旧产物时同样完整编译。
- **Compile Timeline** 中的 `Compile changed script method` 表示只编一个方法，`Reuse verified method images` 表示全部复用。日志 `compiled=1 reused=2` 表示有三个方法，其中两个复用。是否成功还要看最终编译结果。编译失败时保留上次可用绑定。

独立原生 Editor 环境命中补充模块后，可以后台生成额外的 `ContainerTemplates` 模块。插件只传递有限的引擎容器类型提示，例如 `TMap<FIntPoint, TArray<int32>>` 和 `TSet<FName>`。服务在同一份 `UECore` 环境里生成模板 PCM 和配套 OBJ，再用脚本的实际头文件校验。两份产物都通过输入验证才会一起使用。这里不保存脚本方法体、用户模板或编译器进程的内存镜像。编译设置和输入一致时，生成的模板缓存可跨 Editor 重启复用。检测到新依赖、缺少定义或链接失败时，插件可以退回原生模块。

首次编译默认可以在额外 PCM 准备期间使用文本头文件。录制演示时可加 `-UEClingWaitForScriptPCM` 等待当前后台任务，时间线中会单列等待。后台准备失败或超时仍会尝试可用的编译路径。`-UEClingNoScriptMethodReuse` 和 `-UEClingNoTemplatePCM` 分别关闭方法和模板复用，适合做同输入对照。`-UEClingNoScriptPCM` 会关闭补充模块，因而也没有这层模板缓存。

磁盘命中后，第一次解析当前脚本仍需要加载模块中的声明。连续修改方法体时，可按[缓存分层说明](CacheLayers.zh-CN.md)单独试用后台预读和输入并行复核，并在日志中区分已就绪与本次实际使用。

### 参数精度和元数据

在 **Signature** 里增加输入、输出和返回值，设置引用与只读选项。切到 **Parameters & precision** 可以为每个实数引脚选 **float (32-bit)** 或 **double (64-bit)**。数组和集合可选元素精度，映射分别选择键和值。已有的 C++ 声明保留原精度。修改精度会改变公开签名，已有调用方时需要先迁移调用方。

在参数旁用 **+ UPARAM** 添加显示名、提示或自定义键。可写输入引用使用 `UPARAM(ref)`，其他可写引用是输出。返回值的显示名在 **Metadata** 页选 `ReturnDisplayName`。

```cpp
UFUNCTION(BlueprintCallable, meta=(ReturnDisplayName="Total"))
double AddScore(
    UPARAM(ref, meta=(DisplayName="Current score")) double& Score,
    UPARAM(DisplayName="Bonus") float Extra = 1.5f)
{
    Score += Extra;
    return Score;
}
```

普通蓝图调用节点会显示参数标签。参数元数据写入生成类和骨架类中各自的 `FProperty`，只有实际读取该键的 UE 工具才会改变显示或行为。

**数组按引用传入时，请先核对元素精度。** 在 UE 5.9 中，如果普通蓝图把 `double` 数组传给 `const TArray<float>&`，函数读到单精度值，原数组不变。传给 `UPARAM(ref) TArray<float>&` 时，蓝图在调用后把整组结果转回双精度并写回。实测只改了首项，第二项仍从 `16777217` 变成了 `16777216`。参数页会提示这类可写单精度数组的风险。需要保留双精度时，使用 `UPARAM(ref) TArray<double>&`，或者明确复制、转换后只将需要的结果赋回。

### 函数元数据

- 在 **Signature** 编辑 UE 原有的类别、描述、关键字、紧凑标题和弃用信息。在 **Metadata** 可设置 `BlueprintAuthorityOnly`、`BlueprintCosmetic`，从 **+ Metadata** 选择常用键或 **Custom key**，用右侧 × 删除。
- `Flag` 表示只写键名，例如 `MyFlag`。不勾选时写键值，例如 `MyValue="1,2=3"`。空字符串与标志分开处理。值中的引号、反斜杠及换行会在声明中转义。
- `AdvancedDisplay` 可用参数名列表或数目。`DefaultToSelf`、`WorldContext`、`AutoCreateRefTerm` 等需要匹配的参数名和类型。`CallInEditor` 只接受没有参数和返回值的函数。自定义键会写进生成的 `UFunction`，具体行为取决于读取该键的 UE 模块或插件。
- 重复键、与 K2 输入默认值重名的键、无效引脚名和冲突的标记会提示修正。`Latent`、`CustomThunk`、`BlueprintThreadSafe` 等会改变调用约定或执行线程，不能通过填写元数据开启。
- **C++ body** 显示准备写入的宏、完整签名和函数体。切换到其他页调整参数再回来，已输入的正文保留。**Apply** 把签名和正文一起写入草稿，**Cancel** 放弃这次表单中的修改。已有代码里的参数名要自行更新。**Compile C++** 通过后才更新反射信息。
- 直接在 **Members** 选择已有函数，就能在只读首尾之间修改正文。这里沿用即时草稿，不需要再次点 **Apply**。行号从正文第一行开始。需要完整修改声明、注释或普通 C++ 方法时用 **C++ Source**。旧预览包 `2026.12.24.1` 的第四页仍叫 **C++ preview**，只能预览声明。

### 查看基类并覆写原生虚函数

打开内嵌源码的脚本蓝图。Actor 的入口在 **C++ Script** 页。

1. 点 **Base Class**。左侧从直接父类列到 `UObject`。选中一层，右侧显示该层已发布的脚本源码或本机原生头文件。父脚本中尚未发布的草稿不会出现在这里。点 **Open asset** 打开父资产，点 **Open in IDE** 进入原生文件。父类在别处改变后用 **Refresh** 更新。缺少头文件时只能看到反射成员。
2. 在左边输入方法名筛选当前类声明的 C++ 虚函数。点名称定位声明，按 **Ctrl+F** 搜索整份源码。用 **Esc** 返回之前的编辑区，未完成的草稿和光标都会保留。
3. 选中方法后，点右侧签名旁的 **Override**，在当前子类草稿中生成覆写，按需修改 `Super::` 调用，再按 **F7**。也可从 **Members → C++ Methods → Override** 进入同一页。候选来自源码，条件编译、宏、重载和导出情况仍需实际编译确认。父函数没有导出且没有内联定义时，显式调用它可能出现链接错误。

创建一个以 `AActor` 为父类的脚本蓝图，在类的 `public:` 下加入下面两个方法。也可以用 **C++ Methods → + → Virtual** 创建一个空的虚方法，再在 **C++ Source** 中编辑签名。

```cpp
virtual float ComputeRadius(float BaseRadius) const
{
    return BaseRadius + 10.0f;
}

void GetSimpleCollisionCylinder(float& Radius, float& HalfHeight) const override
{
    Radius = ComputeRadius(20.0f);
    HalfHeight = 80.0f;
}
```

编译后新建它的脚本子类。选 **Base Class → ComputeRadius → Override**，将生成的实现改为下面的代码。

```cpp
float ComputeRadius(float BaseRadius) const override
{
    return Super::ComputeRadius(BaseRadius) * 2.0f;
}
```

通过 `AActor*` 调用 `GetSimpleCollisionCylinder`，父类实例的半径是 30，子类实例的半径是 60。这里的两个方法都没有 `UFUNCTION`，不会增加蓝图节点。**Blueprint Functions → Override** 仍然处理父脚本的蓝图函数。

- 首次构造时，C++ 虚表指向声明类的稳定入口。只改实现并编译成功后，原实例通过同一入口调用新版。签名不正确或编译失败时保留上一版。新增、移除、重排虚函数或改变声明，即使类的字节数未变，也可能触发 UE 重建实例。不要依赖旧实例的裸指针保持有效。
- 使用显式 `virtual` 声明新虚函数，覆写时写 `override`。支持具名参数、值、指针、常量引用和可变引用。返回 `void` 或可移动、可析构的值。引用返回、同名重载、纯虚声明和虚函数模板不在这个调用接口内。C++ 要求覆写的参数类型及成员函数的 `const` 与父类一致。
- 对于有返回值的 `override`，稳定入口没有收到脚本结果时会调用 `Super::方法名(...)`。父类实现必须可访问、可链接。正常调用由脚本决定是否调用父类。脚本自己新增的有返回值的 `virtual` 没有父类实现，需要允许用 `{}` 构造返回值。
- 适用于 Win64 编辑器游戏线程上已绑定的实例。对象初始化、序列化、垃圾回收和异步物理等入口可能早于绑定或运行在其他线程。将这类逻辑保留在原生父类，页面会过滤已知不安全的入口。自定义方法也应只从游戏线程调用。Actor 的 `OnConstruction` 在生成实例后运行，可用于读取 SCS 组件。构造回调可能重复执行，请避免重复创建组件。

### 覆写 NativeWidgetHost

以 `UNativeWidgetHost` 为父类，从 **Base Class** 页选择 `RebuildWidget` 并覆写。先保留生成的 `return Super::RebuildWidget();` 即可编译。要显示 Slate 文本，在类声明前加 `#include "Widgets/Text/STextBlock.h"`，再编辑这个方法。

```cpp
TSharedRef<SWidget> RebuildWidget() override
{
    SetContent(SNew(STextBlock).Text(FText::FromString(TEXT("SBP"))));
    return Super::RebuildWidget();
}
```

这种写法保留了父类的 `SBox`，以后可以继续调用 `SetContent()`。如果直接返回自定义的根控件，避免再对它调用继承的 `SetContent()`，UE 5.8 和 5.9 的这个方法会把缓存的根控件当作 `SBox`。方法更新后，已有 Slate 树要等下一次重建才会执行新的 `RebuildWidget()`。

### 从 Widget Blueprint 绑定脚本里的 Slate 控件

在 **Cling Script Blueprint** 里选 `UNativeWidgetHost` 为父类。以名为 `SBP_ScoreLabel` 的控件为例，保留上面的 `STextBlock.h`，在类的 `public:` 中写入以下字段和方法。

```cpp
UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Data")
int32 Score = 7;

UPROPERTY()
FGetInt32 ScoreDelegate;

TSharedRef<SWidget> RebuildWidget() override
{
    SetContent(SNew(STextBlock).Text_Lambda([Weak = MakeWeakObjectPtr(this)]()
    {
        auto* Host = Weak.Get();
        if (!Host) return FText::GetEmpty();
        const int32 Value = Host->CanSafelyRouteEvent() && Host->ScoreDelegate.IsBound()
            ? Host->ScoreDelegate.Execute() : Host->Score;
        return FText::FromString(FString::FromInt(Value));
    }));
    return Super::RebuildWidget();
}
```

1. 编译并保存脚本。打开一个普通 Widget Blueprint，在 **Palette** 搜索 `Score`，将 **SBP Score Label** 放入控件树。
2. 在外层 Widget Blueprint 新建 Integer 变量 `SourceScore`，设置初值并编译。
3. 在 Designer 选中脚本控件，在 **Details → Data → Score** 右侧点击链形按钮。选择 **Source Score** 可以直连变量。选择 **Create Binding** 会创建返回整数的蓝图纯函数，将计算结果接到 **Return Value** 即可。编译并保存外层蓝图。
4. 运行时，把外层控件加到视口。修改这个实例的 `SourceScore`，Slate 下一次读取文本属性时就能得到新值。设计预览和未绑定时使用 `Score` 的本地值。

UMG 用可编辑的属性名加 `Delegate` 查找取值委托，返回类型必须匹配。这里的 `FGetInt32` 是继承自 `UWidget` 的动态单播委托，也可以写成 `UWidget::FGetInt32`。绑定记录保存在外层 Widget Blueprint，脚本需要把取值逻辑接到 Slate 属性上。只把当前值传给 `.Text(...)` 会得到创建时的文本。

这个入口支持已加载的原生类声明的无参、有返回值的动态单播委托。另有 `FGetText`、`FGetBool`、`FGetFloat` 和 `FGetLinearColor` 的属性绑定用例。请让取值函数保持轻量、无副作用。项目若禁用了 UMG 属性绑定，设计器会按项目设置隐藏新建绑定入口。普通点击事件和多监听者通知请使用 [事件分发器](#让普通蓝图监听脚本事件)。

### 使用基础 PCM 之外的模块

Win64 Development Editor 下，原生父类的 `/Script/模块.类名` 和源码开头的普通 `#include` 都能引入依赖。比如继承 Enhanced Input 的 `UInputModifier`，再使用 `#include "InputAction.h"`。项目模块和项目插件也可以使用公开头文件。无需在 SBP 里配置 Build.cs 或指定导入库。

插件先选一套兼容的只读基础 PCM，从当前 Editor 目标的 UBT 导出和 UHT 清单中补齐公开目录、生成头目录、模块宏和导入库。编译日志中的 `SBP public modules=` 列出额外识别的直接依赖。

模块范围由当前工程的 **Editor 目标** 决定。UECling 的 UHT 导出器调用 UBT 的 JsonExport，写出 `ModuleBuildInfos.json`。安装在磁盘上、但未进入当前目标的插件不会因此自动启用。新启用插件或修改 Build.cs 后，请先构建该 Editor 目标并更新导出。引擎插件、项目模块和项目插件使用同一套解析规则。普通 C++ 公开头也可以参与，模块仍须提供必要的导入库和导出符号。

**第一次引用新模块时可以继续编辑**。首次准备基础环境仍可能需要等待。基础环境就绪后，缺少对应 PCM 的模块先按文本头编译。UECling 默认在后台为这次实际用到的公开头生成附加 PCM，编辑器会提示正在处理的模块。期间再次编译仍可使用文本头。只有通过只读导入、宏可见性和输入校验的产物才能供下次编译使用。

**已有模块也能补头。** 例如基础环境有 Slate 和 UMG 的 PCM，仍可能缺少 `SButton.h` 和 `NativeWidgetHost.h`。服务核对当前这代基础 PCM 的实际输入及模块映射，跳过已经覆盖的头，将其余可独立编译的公开头按所属模块分组，保留脚本中的包含顺序。在生成附加 PCM 时，只会主动恢复原始文本编译在这组头之前已经导入的同名基础模块，并核对它的实际文件。无法核实已有模块覆盖范围时，未映射的头继续按文本处理。工具菜单的预构建只准备常用基础环境。

| 编辑器底栏提示或输出日志 | 本次编译如何使用额外模块 |
| --- | --- |
| `SBP PCM queued` 或 `pending` | 已排队或正在生成，本次按文本处理 |
| `SBP PCM hit` | 复用校验通过的附加 PCM，计入 `PCM × N` |
| `SBP PCM cooldown` | 后台生成失败，短时间内继续使用文本头 |
| `Retried optional module headers as text` 或 `SBP PCM rejected` | 真实脚本使用附加 PCM 失败，文本重试成功，本次编辑器会话避开这一代 |

附加缓存保存在 `Saved/UECling/NativeEditor/Win64_Editor/Imports`。重开编辑器会重新校验。基础 PCM 代次、目标、编译参数、头文件组合或搜索路径变化时，可能需要重新生成。已经绑定的基础模块不会被拆开改写。条件宏、依赖预处理顺序的头和不适合模块化的文件仍可走文本路径。附加缓存只用于资产内的脚本蓝图，保持 Notebook 和文件脚本原来的模块图。

排查时用 `-UEClingNoScriptPCM` 启动编辑器，只禁用附加 PCM 的构建和复用，保留基础 PCM 和模块查找。普通 Worker 编译或 DLL 链接失败时，使用附加 PCM 的请求可以在代码加载前重试一次文本编译。重试仍失败时显示编译诊断，保留上次成功的实现。

新启用插件或新增原生模块后，先构建项目的 Editor 目标并更新 UECling 的模块导出。目标配置变化可能触发基础 PCM 重建。使用的符号必须能从当前目标链接，缺失的 DLL、导入库和未导出的函数无法通过补头文件解决。两个模块有同名头文件时，优先使用能唯一定位的包含路径。显式选择旧 PCH 配置时沿用该配置的搜索路径。

### C++ 方法的范围

同一资产内可使用方法模板、`auto`、`TOptional` 和普通 C++ 类型，声明与实现写在类中。当前一个成员名对应一个声明，不支持同名重载。函数体可直接访问本类字段。`const` 和蓝图纯函数按只读方式编译。

普通成员可以使用 `bool`、`uint8`、`int32`、`int64`、`uint32`、`uint64`、`float`、`double`、`FString`、`FName`、`FVector`、`FVector2D`、`FColor`、`FRotator`、`FTransform` 和这些类型的一层 `TArray`。可省略初值或使用声明读取器支持的字面量。它们由 C++ 构造和析构，不能通过 Details 面板编辑，不写入资产实例的序列化数据。需要 GC 追踪的引用请声明成受支持的 `UPROPERTY`。

只改方法体时，现有实例与其普通字段保留。脚本结构编译替换实例时，UE 迁移反射属性，UECling 按声明所在类、名字、类型和布局校验复制普通值。新字段或改型字段由新构造函数初始化。外部保存的实例地址、成员地址和任意自定义 C++ 类型没有迁移保证。

跨资产调用使用具名的普通方法和显式类型。可传值、`const T&`、可写 `T&` 或另一脚本的对象指针。返回值支持 `void` 和能从右值构造、能析构的值类型，包括 `TSharedRef<T>` 和 `TUniquePtr<T>`。调用方提供对齐的存储，被调用方直接构造结果，取回后由调用方销毁临时值。跨脚本原生值返回依赖脚本编译器的 C++ 异常支持，未启用时请用输出引用。不能把它们声明为蓝图参数或非反射数据成员。

例如 `Weapon->DamageFor(this, 21).GetValue()`。方法模板、静态方法、推导返回值、引用返回和无法安全表达的复杂声明仅供本类调用。只改实现时调用方可继续运行。修改被调用方的声明或类型后重新编译引用方。双方的原生类型及头文件必须一致，接口检查无法证明任意 C++ 类型的内部布局相同。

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

蓝图函数的默认参数必须放在尾部，使用类型匹配的字面量。支持数值、布尔、字符串、名字、`FText::FromString`、支持的向量与颜色构造式、可见原生枚举项和对象空指针。输出参数与可写引用没有默认值。蓝图中参数名大小写不区分，方法按名字唯一。禁止同名重载、冲突的父类成员、返回引用、随意的指针和不可反射的模板参数。参数数量及对齐后的总存储受 K2 自身的 `NumParms` 和 `ParmsSize` 限制。

| 可反射类型 | 规则 |
| --- | --- |
| `bool`、`uint8`、`int32`、`int64`、`float`、`double`、`FName`、`FString`、`FText` | 支持参数、返回值和字段 |
| `FVector2D`、`FVector`、`FRotator`、`FLinearColor`、`FColor`、`FTransform` 等 | 可解析已加载、名字唯一且有原生 C++ 操作的蓝图结构体 |
| 原生枚举 | 蓝图允许的 `enum class`，底层为 `uint8` |
| `UObject*`、`AActor*` 等 | 原生对象参数、返回值。字段用 `TObjectPtr<AActor>` 等由 UE 跟踪的引用 |
| `TSubclassOf<T>` | 蓝图的类引用。原生类和内嵌脚本类都可约束 `UPROPERTY` 字段、`UFUNCTION` 参数与返回值，包括对应的单层容器 |
| `TSoftObjectPtr<T>`、`TSoftClassPtr<T>` | 软引用，目标类型使用可用于蓝图的原生类 |
| `TArray<T>`、`TSet<T>`、`TMap<K, V>` | 单层容器。集合元素和映射键要可哈希。对象元素用 `TObjectPtr<T>`，如 `TArray<TObjectPtr<AActor>>` |
| 另一脚本类 | 作为带具体蓝图类型的指针输入，在当前同步调用中访问它的字段和方法 |

### 选择类引用

如果允许任意 Actor 子类，用 `TSubclassOf<AActor>` 或 `TSubclassOf<class AActor>`。在 **Class Defaults** 里可以选择符合约束的脚本类或普通蓝图。字段存的是类，选择它不会在世界中创建实例。

如果只允许某一类道具，先编译并保存继承自 `UObject` 的内嵌脚本 `/Game/Items/BP_Item`，再创建它的子类 `BP_Potion`。在背包脚本开头引入道具类型。

```cpp
#include "Templates/SubclassOf.h"
#include "ScriptBlueprint/Game/Items/BP_Item.h"
```

在背包脚本的 `public:` 下声明字段和方法。

```cpp
UPROPERTY(EditDefaultsOnly, BlueprintReadWrite, Category = "Items")
TSubclassOf<UBP_Item> ItemClass;

UFUNCTION(BlueprintPure)
bool HasItemClass() const
{
    return ItemClass.Get() != nullptr;
}
```

按 **F7**，在 **Class Defaults → Items** 中把 **Item Class** 设为 `BP_Potion`。未选择时 `Get()` 返回空指针。需要查看类默认值时，用 `ItemClass.GetDefaultObject()` 并检查返回值。对默认对象的修改会影响共享默认值。

也可以在 **Members → Variables → +** 打开类型菜单，从 **Script Blueprint Class References** 选 `TSubclassOf<UBP_Item>`，或直接输入类型。开启自动 include 且资产名唯一时，编辑器会补齐逻辑头。关闭自动 include 后，这个子菜单只列出已导入的脚本类。没有候选项时子菜单会隐藏。

遇到同名资产时，在 **C++ Source** 手动指定路径。类型名使用资产名和对应的 `U` 或 `A` 前缀，例如 Actor 脚本 `BP_Weapon` 对应 `ABP_Weapon`。不要加生成类的 `_C` 后缀，也不要包含 `Saved/UECling/EditorDocuments` 下的文件。

字段的初值可以省略，也可以写成 `nullptr` 或 `{}`。需要指定某个具体类时使用 **Class Defaults**，声明解析器不会执行 `SomeClass::StaticClass()` 作为初值。

### 用脚本类筛选软路径

在 **Members → Variables** 选中一个 `FSoftObjectPath` 或 `FSoftClassPath` 变量，点击 **+ Metadata**。选择 `AllowedClasses`、`DisallowedClasses` 或 `MetaClass`，用值框旁的下拉菜单搜索脚本类，再点击 **Add**。已有的条目也能从值框旁继续选。前两项可以追加多个类，用逗号分隔。`MetaClass` 只指定一个基类。

假设工程 Content 根目录下的 `BP_Item` 是继承 `UPrimaryDataAsset` 的 Script Blueprint，`DA_Sword` 是用这个类创建的数据资产。

```cpp
// 在 Class Defaults 里挑选 DA_Sword 这样的资产实例。
UPROPERTY(EditAnywhere, meta=(AllowedClasses="/Game/BP_Item.BP_Item"))
FSoftObjectPath ItemAsset;

// 在 Class Defaults 里挑选 BP_Item 的生成类或其子类。
UPROPERTY(EditAnywhere, meta=(MetaClass="/Game/BP_Item.BP_Item"))
FSoftClassPath ItemType;
```

从菜单选择后，源码保存资产对象路径。点左边是包名，右边是包内对象名。编译时根据资产查出生成类，把真正的类路径（例如 `/Game/BP_Item.BP_Item_C`）写进蓝图的筛选元数据。面板显示可读名称，悬停可查看原路径。仅查看或切换变量不会修改源码。

| 资产位置 | 源码里的筛选值 |
| --- | --- |
| 工程 `Content/BP_Item.uasset` | `/Game/BP_Item.BP_Item` |
| 工程 `Content/Items/BP_Item.uasset` | `/Game/Items/BP_Item.BP_Item` |
| 工程 `Content/UBP_Item.uasset` | `/Game/UBP_Item.UBP_Item` |

不要使用磁盘相对路径 `../`。资产本身若叫 `UBP_Item`，点两边都写 `UBP_Item`。不要额外添加 C++ 的 U 或 A 前缀。

- 只做筛选不需要 include。保留原有短类名 `UBP_Item`、完整生成类路径和原生路径写法。可混用 `AllowedClasses="/Game/BP_Item.BP_Item,/Script/Engine.Texture2D"`。
- 短名优先使用已导入的脚本类。重名时建议从菜单选择具体资产。
- 筛选只约束编辑器选择器。它不会设置默认值或创建运行时检查。源码中的字符串不会随资产移动自动改写，移动或重命名后请重新选择目标。

### 在函数中传递类引用

沿用背包示例，在同一个类中添加这个方法。

```cpp
UFUNCTION(BlueprintPure)
TSubclassOf<UBP_Item> ChooseItem(TSubclassOf<UBP_Item> Candidate = nullptr) const
{
    return Candidate.Get() ? Candidate : ItemClass;
}
```

普通蓝图上的 **Candidate** 和 **Return Value** 都是以 `BP_Item` 为基类的类引用引脚。传入 `BP_Potion` 就返回该类。留空时输入为 `None`，示例会返回背包的 `ItemClass`。用签名编辑器更改类引用时，源码会保留脚本类的约束并添加所需的逻辑头。

在另一个 SBP 中调用这个方法时，导入背包的逻辑头即可使用它公开的类引用签名。如果调用方也要在自己的字段或函数签名里声明 `TSubclassOf<UBP_Item>`，需要显式引入道具的逻辑头或启用自动 include。传递已有实例的 `UBP_Item*` 仍只支持作为同步调用的借用输入。

### UPROPERTY 与默认值

在 `public:` 下写字段。新建字段默认使用 `EditAnywhere, BlueprintReadWrite`，也可以留空、调换顺序、跨行书写或穿插注释。

```cpp
UPROPERTY(BlueprintReadOnly, Category = "Combat|Stats", EditDefaultsOnly,
          meta = (DisplayName = "Player score", ClampMin = "0", UIMax = 50))
int32 Score{7};

UPROPERTY(VisibleAnywhere, Transient)
int32 LastTick = 0;

UPROPERTY()
TObjectPtr<UObject> Focus = nullptr;
```

- `Score` 可在类默认值中修改，蓝图节点只读，本类的 C++ 方法仍能写入。`LastTick` 在详情面板可见且只读，不向蓝图节点开放。`Focus` 保留 UE 反射及引用追踪，不自动开放编辑或蓝图读写。
- 编辑范围最多选一项。可用 `EditAnywhere`、`EditDefaultsOnly`、`EditInstanceOnly`，或把前缀换成 `Visible` 以显示只读值。蓝图权限独立选择 `BlueprintReadOnly` 或 `BlueprintReadWrite`。引用关卡 Actor 时仍保留 UE 的模板编辑限制。
- 还支持 `SaveGame`、`Transient`、`DuplicateTransient`、`NonPIEDuplicateTransient`、`TextExportTransient`、`SkipSerialization`、`NonTransactional`、`AssetRegistrySearchable`、`NoClear`、`EditFixedSize`、`Interp`、`SimpleDisplay` 和 `AdvancedDisplay`。`Interp` 同时开启编辑和蓝图可见性。
- `Category`、`DisplayName` 和 `meta=(...)` 会写入生成的属性。裸键、带引号的字符串和数值均可使用。脚本的单字段初值控件读取数值范围等提示，依赖同一实例其他字段的 `EditCondition` 由 UE 实例详情面板解释。自定义元数据需要有相应的使用方。
- 修改说明符保留已有字段的名称、类型和 GUID。冲突、拼写错误及需要额外生成代码的 `ReplicatedUsing`、`BlueprintGetter`、`FieldNotify` 等会报告行号，并保留上次成功的版本。脚本资产编译不启动 UHT。

上表第一行的九种类型和 `FVector2D`、`FVector`、`FRotator`、`FLinearColor`、`FColor` 共 14 种提供字面默认值与属性编辑控件。可使用 `= 7`、`{7}` 或 `= {7}` 这样的单值写法，以及 `NAME_None`、`FVector::ZeroVector` 等已识别的常量。对象和类的硬引用可显式设为 `nullptr`。其他类型可省略初值，由 UE 初始化。编辑器不执行任意初始化表达式。文本字面量按字符串处理，不能用来声明本地化键。普通蓝图用户定义结构体没有对应的原生 C++ 布局。另见 [Script Struct 镜像和注册](examples/StructMirror/README.zh-CN.md)，文件脚本类型需单独确认其注册、头文件和 Worker 可见性。

### 让普通蓝图监听脚本事件

在 **Members → My Blueprint → Event Dispatchers** 点 **+**，输入 `OnScoreChanged`。点 **+ Input**，把参数命名为 `Score`，类型选 Integer。新分发器默认和普通蓝图一样允许绑定和调用。如果只想让 C++ 广播，就取消勾选 **BlueprintCallable**。点 **Apply** 后，**C++ Source** 里会出现一个动态多播委托声明和对应的 `UPROPERTY`。在脚本方法里用 `OnScoreChanged.Broadcast(Score);` 广播。

也可以先写 C++。把委托类型声明放在最后一条 `#include` 和 `UCLASS` 之间，再在类内声明属性。返回 **Members** 就能看到分发器，无需先编译。只有宏声明时还没有事件实例，新建分发器时可以从签名下拉菜单选用已声明的类型。

面板为新签名生成的 C++ 类型名包含脚本类名。例如 `ABP_ScoreEmitter` 的 `OnScoreChanged` 会使用 `FBP_ScoreEmitter_OnScoreChanged`。这样两个脚本都能使用同名事件，即使参数不同。手写的 `FOnScoreChanged` 会保留原名，互相包含的脚本需自行避免同名类型冲突。

选中分发器，点 **Edit dispatcher** 修改分类、权限和输入。**Apply** 更新同一份源码草稿，**Cancel** 放弃本次编辑，**Compile** 才会发布到蓝图。多个属性共用一个委托类型时，单独调整某个草稿的参数会为它生成独立类型。若要一起改变这些草稿的签名，可直接编辑共享的 C++ 宏。已发布的签名和原生头文件里的签名受保护，使用 **Duplicate** 创建独立副本后可以调整参数。复制分发器不会迁移已有绑定。

尚未编译的分发器可以用 **Delete** 删除。删除会移除类内属性，保留可以复用的委托类型。改名或删除后，用 **Find References** 检查原来的 C++ 调用位置。在宏参数中写了注释时，请在 **C++ Source** 改动参数，避免改写注释。

以下 Actor 示例只允许蓝图绑定和解绑，广播由 C++ 执行。实际编辑时沿用当前脚本的类名和父类。

```cpp
#include "CoreMinimal.h"

DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnScoreChanged, int32, Score);

UCLASS(Blueprintable)
class AScoreBoard : public AActor
{
    GENERATED_BODY()

public:
    UPROPERTY(BlueprintAssignable, Category="Score|Events")
    FOnScoreChanged OnScoreChanged;

    UFUNCTION(BlueprintCallable)
    void UpdateScore(int32 Score)
    {
        OnScoreChanged.Broadcast(Score);
    }
};
```

1. 编译并保存脚本。在普通蓝图里从该脚本实例的引用拉线，选择 **Bind Event to On Score Changed**。
2. 给 Event 引脚接一个带 `int32 Score` 输入的自定义事件。让绑定节点在第一次调用 `UpdateScore` 之前执行，例如放在 BeginPlay。
3. 在同一实例调用 `UpdateScore(37)`，监听事件会收到 `37`。只改函数体后，现有实例的绑定继续有效。资产保存的是节点和连线，新实例要再次执行绑定逻辑。

`BlueprintAssignable` 允许蓝图绑定和解绑。需要蓝图也能直接广播时再给该属性加 `BlueprintCallable`。`BlueprintAuthorityOnly` 使用 UE 的委托权限标记。C++ 可以直接调用 `Broadcast`，或用 `AddUniqueDynamic` 和 `RemoveDynamic` 绑定及解绑签名匹配的 `UFUNCTION`。

支持无参 `DECLARE_DYNAMIC_MULTICAST_DELEGATE` 和 `_OneParam` 至 `_NineParams`。参数使用脚本能解析为蓝图输入的原生类型，按值或 `const T&` 传递。可以复用已加载且名称唯一的 UE 动态多播类型，例如包含 `Components/AudioComponent.h` 后使用 `FOnAudioFinished`。事件分发器不支持单播、非动态委托、稀疏委托和可写引用输出。UMG 单播取值委托使用上文的属性绑定方式，无需 `BlueprintAssignable`。已发布的事件需要保持字段名、类型和参数签名一致，参数变化时请新建事件并迁移绑定。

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
- `Saved/UECling/EditorDocuments/ScriptBlueprint/` 下的镜像头供代码分析使用。Worker 根据引用资产的已接受声明构造接口。修改生成文件不会改变实际执行的代码。自动 include 只写逻辑路径。继承声明已有父类上下文，不需要为这一行再加入头文件。
- 编译内嵌方法时总会提供类查询接口。外部头文件里的模板可以直接调用 `T::StaticClass()`，即使脚本正文没有写出该调用。类查询使用当前同步调用的上下文。请勿把查询上下文保留到异步回调中。
- 在脚本同步方法中，`StaticClass()`、`当前脚本类名::StaticClass()`返回声明该方法的生成类，`Super::StaticClass()` 返回它的直接父类，`this->GetClass()` 返回实例实际类型。通过脚本类型名可以直接取另一个 SBP 当前的生成类，无需创建实例。例如在上面玩家的头部保留 `#include "ScriptBlueprint/Game/Combat/BP_ScriptWeapon.h"`，在类内加入下面的方法。普通蓝图可以从它的返回引脚获得类引用。

```cpp
UFUNCTION(BlueprintPure)
TSubclassOf<AActor> WeaponClass() const
{
    UClass* Weapon = ABP_ScriptWeapon::StaticClass();
    return Weapon;
}
```

在同步脚本方法里，可以直接用 `NewObject<UCounter>()` 创建一个可构造的 UObject 脚本类型，或用 `Cast<UCounter>(Object)` 检查类型。Actor 需通过世界的 `SpawnActor` 创建。类查询依赖同步调用上下文，离开方法之后的异步回调应重新获取有效的类引用。
- 脚本成员函数中的 `this` 指向真实对象。可直接调用可访问的父类方法。只读方法里的 `this` 指向 const 对象。
- 结构编译可能替换实例。跨帧引用应由 UE 属性、弱引用或实际对象的生命周期机制管理。不要保存跨代的字段引用或缓存某个版本的方法地址。
- 普通蓝图可继承脚本并调用公开函数。可覆写的脚本蓝图函数按实际实例查询 UFunction。显式调用 `Super` 时指定父实现。跨脚本 C++ 辅助函数用方法绑定表路由。跨脚本同步调用沿用引擎的 `bp.ScriptRecurseLimit`。原生 C++ 代码仍由作者保证安全。

## 编辑、发布与恢复

1. **保存草稿**。源码和最后一次编译通过的声明分开保存。切换视图或保存草稿不会替换正在使用的实现。签名表单需要先 **Apply** 才会进入草稿。
2. **编译**。外部 Worker 按资产编译同步方法，编辑器核对参数、容器内层类型、大小及对齐后再发布。代码或链接失败会保留草稿和上次有效实现。只改函数体时保留现有图、UFunction 和实例。正在执行方法时禁止重入编译。
3. **变更接口**。可添加字段或方法、调整字段初值、重排源码。已发布字段的删除、改名和改型需要显式迁移。没有引用者的自有方法可删除，或改签名并保留图标识。改函数名相当于删除旧函数后创建新函数，先添加新方法并迁移使用方。变更字段或图的形状可能触发 UE 重建实例。不要在 PIE 中修改类布局。
4. **在原工程重启**。打开脚本资产或进入 PIE 前，UECling 只自动恢复本机已编译通过的版本，保留未完成的草稿。`Saved/UECling/ScriptBlueprint/Accepted` 记录哪些版本已在本机接受。使用 Win64 外部 Worker、PCM 和普通 DLL 链接时，恢复会先核对本地 DLL、生成的 C++、编译环境、头文件及库等输入。命中后直接加载 DLL，在新进程中重新校验布局并绑定方法，省去该脚本的 C++ 编译和链接。未命中时会重新编译，仍需配套的 Worker、工具链及头文件。正常编辑后按 **F7** 仍会编译草稿。
5. **首次检出或接收同事的资产**。先核对源码及依赖，确认可信后先在父类和依赖脚本中按 **F7**，再编译当前脚本。换机器、清空 Saved 或移动资产导致本地接受记录失效时，也按此顺序操作。项目根目录参与 DLL 校验，复制其他工作区的 `Saved` 和 `Intermediate` 不能替代本机首次编译。
6. **旧资产**。旧版 `int32 Evaluate(int32 Value)`、已有蓝图调用节点及兼容入口保留。旧整段源码资产仍沿用原来的编辑流程。未绑定或接口不兼容时，调用将记录诊断。先修复编译错误并重新编译相关资产。

排查重启时的耗时，可在 Output Log 搜索 `UECling SBP DLL`，查看 `hit`、`miss` 或 `skip`。用 `-UEClingNoScriptDLLCache` 可单独关闭 DLL 复用，仍允许自动恢复。用 `-NoClingMethodRestore` 可关闭自动恢复。各层缓存的位置、失效条件和可选的 PIE 分组见[缓存说明](CacheLayers.zh-CN.md)。

这项功能覆盖 Win64 编辑器内的同步方法。未提供 RPC、潜伏节点、任意 UHT 宏、全局状态迁移、Cook 或 Shipping 运行支持。自动恢复仅覆盖打开资产和进入 PIE 时已加载的相关类，不承诺早期地图加载或任意运行时动态加载。编译在外部进程进行，已编译的 C++ 方法仍能影响 UE 进程。

## 让 Agent 编辑脚本

[Script Blueprint MCP 配置和工具说明](../MCPBridge/README.md) 给出了只读和写入配置。可指定已打开的 Editor 和资产包，让 Agent 读取当前草稿，编辑并编译后再显式保存。编译过程中如果本地用户继续输入，旧任务的结果会被丢弃。

## 复测

在隔离工程使用匹配版本的 UECling 和 Worker。运行 `UnrealEditor-Cmd.exe <项目.uproject> -Unattended -NullRHI -NoSound -CoreLimit=4 -ClingScriptMethodTest -ClingViewTestUndo -ExecCmds="Automation RunTests UECling.ScriptBlueprint." -TestExit="Automation Test Queue Empty"`。集成测试必须传 `-ClingScriptMethodTest`。

| 参数 | 验证内容 |
| --- | --- |
| `-ClingKindsSave`、`-ClingKindsReload=<对象路径>` | 保存混合函数示例。在新 Editor 中复开并用普通蓝图调用，核对元数据和模板方法的结果 |
| `-ClingPairSave` | 新建并保存一对互相引用的玩家和武器。日志输出 `ClingPairFixture` 所在目录 |
| `-ClingPairReload=/Game/ClingCombat_…` | 新进程加载两份资产，验证循环依赖恢复、单方编译和传递 `this`。配合 `-NoClingMethodRestore` 验证手动编译 |
| `-ClingPlayFixture=/Game/ClingCombat_…` | 在新进程单独运行 `UECling.Play.ScriptBlueprint`。使用已保存示例，请求一次实际 PIE，检查两个方向的调用后自动结束 PIE |
| `-ClingSignaturesSave`、`-ClingSignaturesReload=<对象路径>` | 在专用测试工程保存带未完成草稿的多签名资产，再用新进程核实已接受版本和草稿各自保留 |
| `-ClingViewExample`、`-ClingViewSave`、`-ClingViewReload=<对象路径>` | 分别保存双视图示例、保存测试草稿、再打开。重开示例时同时使用 `-ClingViewExample` |
| `-ClingMethodSave`、`-ClingMethodReload=<对象路径>`、`-ClingMethodUI` | 原有单方法资产的保存、复开和面板检查 |
| `-ClingViewScreenshots=<绝对目录>` | 以 `-RenderOffscreen -d3d11` 替换 `-NullRHI`，采集真实 Slate 视图 |
| `-ClingAPIRead=<武器资产路径>` | 在 `UECling.ScriptBlueprint.SlateCompletion` 使用 ScriptAPI 保存的测试资产。加 `-UEClingBasicEditor` 验证内置输入，或使用带 clice 的 Fragment.v1 和 `-ClingTestSemanticCompletion` 验证接管、一次插入和恢复。另加 `-ClingTestFragmentIncludes` 时需示例文件 `Scripts/ScoreLedger.h`。 |

测试断言见 [方法和签名](../../Source/ClingEditor/Private/Asset/ClingScriptSignatureTest.cpp)、[双视图](../../Source/ClingEditor/Private/Asset/ClingScriptViewsTest.cpp) 和 [声明读取](../../Source/ClingEditor/Private/Asset/ClingScriptDocumentTest.cpp)。

## 方法体修改与缓存

一个资产有多个可独立绑定的反射方法时，首次成功编译会建立方法索引。之后只改一个方法体，插件会检查签名、布局、编译参数、行号、依赖及已有产物。通过检查后只生成变动方法。日志 `compiled=1 reused=2` 表示本次编译一个、复用两个。用 **Compile Timeline** 确认最终结果。工具可以在游戏线程监听 `ClingScriptCompileEvents::OnFinished`，只在目标资产编译成功后刷新自己的数据。

- 同一编辑器内，每个方法可切回最近两份通过验证的实现。`compiled=0 reused=3` 表示三个方法都已命中。编译失败会保留上一份有效实现。
- 方法混有不受支持的普通 C++ 或虚函数、局部静态对象、方法内部预处理、同时出现多份未知实现、声明或依赖发生变化时，可能重新编译整个资产。后台补齐模块后，首次切到新的编译环境也会重新建立索引。
- 部分来自引擎的 `TMap`、`TSet` 组合可以生成 `ContainerTemplates` PCM 和配套 OBJ。输入校验通过时，重开编辑器也能复用。日志中可见 `SBP template PCM hit`。自定义模板参数和任意脚本中的模板实例没有这个保证。
- 默认在后台准备补充模块。首次演示可用 `-UEClingWaitForScriptPCM` 等待模块就绪。排查时可分别加 `-UEClingNoScriptMethodReuse` 或 `-UEClingNoTemplatePCM` 关闭对应优化。
