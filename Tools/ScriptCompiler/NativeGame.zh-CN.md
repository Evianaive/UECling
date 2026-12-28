# 用一套 C++ 脚本制作多份配置资产并打包

适用于 UE 5.9 Win64、C++ 工程和自动发现的 `Scripts/` 目录。首轮已验证 Development Game。请用可信的工程和源码，UBT 与编辑器会执行工程自己的代码。

## 从空工程创建第一个脚本

在内容浏览器中新建 **Cling Script Blueprint**，选择原生类 `Object`，命名为 `BP_Counter`。编辑器会写入项目脚本目录下的 `ScriptBlueprints/BP_Counter.h` 和 `BP_Counter.cpp`，等待独立编译服务注册 `UBP_Counter`，再用它生成配置子类。首次可能要编译引擎 PCM。资产名称需在项目脚本文件中唯一。非 ASCII 名称会生成合法的 C++ 文件名。手动配置的脚本工程请先在对应配置中构建父类，再直接选择已经注册的类。

右键受管脚本资产选择 **Derive C++ Script Class** 会创建新的 C++ 子类和它自己的配置资产。新类通过 C++ 继承父类的属性和方法，能在实现里直接调用 `Super::Score()`。父资产单独覆盖的默认值和组件树仍归父资产所有。若只想换一套默认值，新建时直接选择已注册的脚本类即可，几份配置会共用那两个源文件。

在头文件的 `public:` 下添加

```cpp
UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Counter")
int32 Seed = 37;

UFUNCTION(BlueprintCallable, Category="Counter")
int32 Score() const;
```

在实现文件的已有 include 下添加

```cpp
int32 UBP_Counter::Score() const
{
    return Seed + 4;
}
```

用 **Save and Build C++** 编译。资产实例的 `Score()` 返回 41。把 4 改为 9 并再次编译，当前实例通过反射调用可得到 46。直接的 C++ 调用仍按实际编译和链接的代码执行。

在编辑器中新增单个独立脚本类时，插件核对旧声明、实现、编译参数、依赖与已注册类，仅注册新类。新增普通非虚的 `BlueprintCallable` 或 `BlueprintPure` 方法可随同一个类的属性重建。改变已有函数签名、虚函数或继承关系等需要另外验证可迁移性。某个版本只注册到临时包时，配置资产继续使用正式包，创建流程不会将临时类写入资产。创建被取消或构建失败时请检查留下的文件，修复后直接选择已编译的脚本父类。

在版本库中同时保存源码和配置资产。移动或复制配置不会重命名或复制共享代码，修改文件会影响使用它的所有配置。旧内嵌资产保留原格式。下面的打包示例沿用独立的 NativeConfig 工程。

## 同一把武器可以有不同的默认值

将 [NativeConfig](examples/NativeConfig) 下两对 `.h` 和 `.cpp` 放入工程根目录的 `Scripts/`。脚本使用普通 C++ 继承、`UCLASS`、`UPROPERTY` 和 `UFUNCTION`。`AScriptPlayer` 与 `AScriptWeapon` 通过前置声明相互引用，在各自的实现文件里包含对方的头文件。

1. 在启用 UECling 的创作工程中编译脚本。确认 **Script Build Status** 里已注册 `/Script/<工程名>Scripts.ScriptWeapon`。如果当前只有临时会话类型，请先处理编译和迁移诊断。
2. 在内容浏览器中新建 **Cling Script Blueprint**。从父类选择器里选刚注册的 `ScriptWeapon`。直接选择引擎的 `Actor` 则会另外创建一对源码文件。
3. 建立 `BP_ScriptWeapon` 和 `BP_StrongWeapon` 两份资产。打开后在 **Asset Defaults** 中将 `Power` 分别设为 20 和 25，并保存。直接生成 `AScriptWeapon` 时仍用代码中的 10。
4. 在任一资产的 **Shared C++** 中打开 `ScriptWeapon.cpp`。修改 `CalculateDamage`、保存并编译，共用这个父类的资产都会看到新实现。同一脚本也能用外部 IDE 编辑。头文件与实现文件保存在磁盘，资产仅记住相对头文件路径和自己的配置。若找不到原头文件，请先恢复文件再重新加载。
5. 普通蓝图或关卡需要某份配置时，引用该资产的生成类。只需要父类行为时用 C++ 类型本身。代码里已有的普通成员、辅助类和模板不需要逐个创建资产，未反射成员也不会自动出现在属性面板。

| 创建时选择的类 | PlainGame 示例中的类路径 | 初始 Power |
| --- | --- | ---: |
| `AScriptWeapon::StaticClass()` | `/Script/PlainGameScripts.ScriptWeapon` | 10 |
| 原武器配置 | `/Game/Combat/BP_ScriptWeapon.BP_ScriptWeapon_C` | 20 |
| 强力武器配置 | `/Game/Combat/BP_StrongWeapon.BP_StrongWeapon_C` | 25 |

`Combat` 是示例目录。子类路径由实际资产位置决定。C++ 调用方可用 `TSubclassOf<AScriptWeapon>` 持有要生成的配置类，再调用 `World->SpawnActor<AScriptWeapon>(WeaponClass, Transform, Params)`。文件父类名和项目名决定了原生类型的路径，改名时还需要处理既有引用。

## 更换配置资产的脚本父类

先保存共享源码并完成文件脚本编译。打开配置资产，在 **Shared C++** 页点 **Parent**，选另一个已编译且能定位项目头文件的兼容脚本类。确认后 UE 立即重编译当前子类，源码页切换到新父类的头文件和实现。原来的共享文件和使用它的其他配置资产保留原样。

切换前先检查原父类独有的属性和组件，脱离原继承链时它们的覆盖值可能丢失。正在运行 PIE 或共享文件有未保存改动时无法切换。需要改变共享 C++ 类自身的继承关系时，请编辑那个类的声明。此操作不会在配置资产与内嵌源码资产之间转换。

## 在 Actor 配置资产里搭建组件

选择已注册的脚本 Actor 作为父类。例如将 [计分板示例](examples/ActorAndNative/README.zh-CN.md) 编译后，在内容浏览器新建 **Cling Script Blueprint**，父类选 `ScriptScoreBoard`。也可以直接打开上面的武器配置。

1. 在左侧**组件**中添加静态网格体，为它设置 Cube 网格。选中它，再添加一个球体碰撞组件。检查树中球体位于网格体下方。脚本在构造函数中创建的组件也会显示，例如计分板的 `Score`。
2. 在**视口**中选中球体并移动，或在**细节**中设置相对位置。可以用 Ctrl+Z 撤销和 Ctrl+Y 重做。顶栏的 **编译** 处理当前资产，Ctrl+S 保存。重新打开这份资产，组件和相对位置会保留。
3. **Asset Defaults** 编辑本配置的默认值。**Shared C++** 默认只打开父类的头文件和同名实现文件。自动模式下可从 **Files** 打开其他文件。这里的 **Build C++** 或 F7 会构建脚本，所有共享此父类的配置都可能受到影响。双击组件树中的组件可切回视口。

组件层级存放在配置资产的 Simple Construction Script（SCS）中。生成这份配置类的实例才会创建这些组件。直接生成 C++ 父类不会附带它们。这里不提供事件图、添加事件或修改父类的入口，行为写在 C++ 中。普通 UE 蓝图仍可以使用它自己的事件图。

只有具备 SCS 的脚本 Actor 配置资产打开组件编辑器。`UActorComponent` 本身可以挂到 Actor 上，它自己的配置资产与其他非 Actor 一样，打开源码、字段和默认值面板。旧式内嵌源码资产继续使用已有编辑器。

## 从面板编辑父类的 UPROPERTY

打开一份以文件脚本为父类的配置资产。Actor 的 **C++ Fields** 与组件树在左侧，其他类的 **C++ Fields** 与 **Asset Defaults** 并列。

1. 选 **C++ Fields → + Add**，输入 `Bonus`，类型选 `int32`，Details 选 `EditDefaultsOnly`，Blueprint 选 `BlueprintReadOnly`，Category 填 `Combat`，C++ default 填 `7`。单击 **Add to header**，即可在共享的 `.h` 草稿中看到声明。
2. 直接在 **Shared C++** 中改 `7`，字段面板会重新读取当前草稿。反向修改时选择字段，更改数值或标记，再点 **Update header**。**Go to C++** 定位到源文件。**Undo** 撤回最近一次尚未保存、且之后没有继续修改的面板改动。**Reset form** 只从当前头文件草稿重新读取表单。
3. 检查源文件后点 **Save and Build C++**。新类型成功安装后，**Asset Defaults** 会显示当前配置的属性值。若 `Power` 的 C++ 初始值由 10 改为 12，使用父类默认值的子类会跟随到 12，独立设置为 75 的子类仍保留 75。只改当前资产的值不会改写父类文件。

面板可创建常见标量、字符串、名称、文本、向量、旋转、颜色以及 Actor 的组件引用。已有字段的名称和类型直接在 C++ 中修改，并同步更新使用点。面板支持普通公开字段和简单字面量，例如 `TEXT("Scout")`、`FName(TEXT("Head"))`、`FVector(0, 0, 30)`。复杂表达式、容器、非公开字段和带特殊语义的声明保留在源码中。条件编译、未完成的声明和外部冲突可能暂停面板改写。表单尚未应用时如果头文件又发生变化，先检查最新源码，再用 **Reset form**。

在原生 UHT 文件脚本中，只改一个类的 `int32 Power = 10;` 等独立十进制初始值时，先按正常流程编译。UECling 会核对其余源码、依赖、类和实际旧默认值。条件满足时，它更新类默认对象、仍沿原型链继承旧值的实例，以及新对象的构造入口，已有对象和类继续使用原地址。父类默认值为 10 时，子类设成 75、实例设成 91，改成 13 后分别仍为 75 和 91。UE 按原型链上的值判断继承，手动写回与原值相同的数字通常也会跟随变化。

新增字段、改类型、依赖其他成员的初始值或原生子类需要走单独的迁移检查。没有足够证据时，插件会走正常的结构更新或保留旧对象，不能保证任意布局变更后裸指针仍有效。可以通过启动参数 `-UEClingReinstanceDefaults` 禁用这条原地更新路径做对照。

生成的内容是标准 C++。字段面板只协助编辑，UHT、编译器和现有重载检查仍决定能否发布。单次修改一个简单脚本类的反射字段适合直接验证热重载。新增依赖、多个类布局同时变化、自定义构造或未反射存储可能需要进一步迁移，请查看 **Script Build Status**。不要根据面板中的草稿推断运行中的类已替换。

## 在 C++ 父类里访问子类添加的组件

将 [ScriptPanelActor.h](examples/ComponentBinding/ScriptPanelActor.h) 和 [ScriptPanelActor.cpp](examples/ComponentBinding/ScriptPanelActor.cpp) 放入 `Scripts/`。编译后，以 `ScriptPanelActor` 为父类建立两份配置。父类只声明一个引用槽，组件由各自的资产创建。

```cpp
// .h 中包含 Engine/EngineTypes.h，放在 .generated.h 之前
UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category="Components")
FComponentReference HitZone;
```

1. 在每份资产的组件树中添加一个 Sphere Collision。分别命名为 `ScoutZone`、`BossZone`，球体半径分别设为 37、83。为验证标签查找，在两个组件各自的 **Component Tags** 中加入 `HitZone`。
2. 编译资产后，在 **Asset Defaults → Components → Hit Zone** 选择该资产的组件，保存资产。只需要组件引用时，可以省略标签。选择器适用于脚本父类直接声明的普通可编辑 `FComponentReference`，无需增加元数据。特殊筛选元数据、数组或嵌套结构仍采用原来的 UE 属性编辑方式。
3. 生成对应的子类实例。在 `BeginPlay` 或之后调用示例中的方法。两个实例的 `ReadHitZone()` 分别返回 37 和 83。组件树不参与父类 C++ 构造过程，直接生成父类不会带上这些组件。

```cpp
// .cpp 中包含 Components/SphereComponent.h
if (!HitZone.ComponentProperty.IsNone())
{
    if (auto* Zone = Cast<USphereComponent>(HitZone.GetComponent(this)))
    {
        Zone->SetSphereRadius(120.f);
    }
}
```

这里保存组件变量名。`GetComponent(this)` 从实际子类的反射属性取出当前实例的组件。没有名称及其他路径时 UE 默认返回根组件，上面的判断可避免误改根组件。删除或重命名组件后请重新检查选择器中的名称。若类型不匹配，`Cast` 会返回空指针。

若偏好按用途约定，可以在父类直接用 `FindComponentByTag<USphereComponent>(TEXT("HitZone"))`，不需要额外的引用字段。这个方法返回首个匹配项，多个球体时请让同一 Actor 内的目标标签唯一。

## 在独立工程中生成 Win64 Development 游戏

在 PowerShell 里把前三个变量换成引擎、插件源目录和原工程文件的实际路径。输出指向原工程之外、尚不存在的目录。请先保存源码与资产，确认磁盘能放下独立工程、构建缓存和游戏包。

```powershell
$UE = 'D:\UE_5.9'
$Plugin = 'D:\Games\PlainGame\Plugins\UECling'
$Project = 'D:\Games\PlainGame\PlainGame.uproject'
$Out = 'G:\NativeBuilds\PlainGame-01'

& "$UE\Engine\Binaries\ThirdParty\Python3\3.13\Win64\python.exe" -B `
  "$Plugin\Tools\ScriptCompiler\ExportNativeScripts.py" $Project $Out `
  --script-blueprints --build-with $UE
```

- 只想检查生成的 C++ 工程时省略 `--build-with $UE`。之后每次重新导出都选一个新目录。
- 只有文件脚本及普通 UE 资产时可省略 `--script-blueprints`。使用上面的配置资产时保留该参数。它在副本中增加精简的 `ClingRuntime`，保留 `/Script/ClingRuntime.ClingScriptBlueprintGeneratedClass` 的序列化身份。游戏不启动 UECling 编译服务、编辑器或 Worker。
- 默认按工程配置 Cook。可用 `--map /Game/Maps/Entry` 指定地图。只通过动态字符串访问的资产请在项目的打包设置里明确加入 Cook。`--isolated-ddc` 可在工程副本使用单独的本地派生数据缓存，UE 5.9 会提示此缓存后端已弃用。
- 工具将脚本复制到 `Source/<工程名>Scripts/Private/Scripts`，生成模块规则，保留工程自己的源码、配置、内容和其他项目插件。UBT 按 Editor 和 Game 各自的目标运行 UHT、编译和链接。随后 Cook，再由 UAT 生成 Pak 和 IoStore 文件。
- 默认依赖 Core、CoreUObject 和 Engine。工具还会尝试从最后一次成功安装的编辑器构建记录中提取运行时模块名，并用 UHT 清单过滤。Game 不沿用编辑器的宏、导入库、PCM 或脚本 DLL。缺少模块时可临时添加 `--dependency UMG` 等选项，工程仍需启用相应插件。
- 日志位于副本的 `Saved/NativeBuild/`。成功后启动 `Saved/StagedBuilds/Windows/<工程名>.exe`。复制游戏时保留整个 `Windows` 目录。创作继续使用原工程，避免在同一进程中同时注册两份同名脚本包。

## 本次支持范围

- 已在 UE 5.9 CL 61469031 的 Win64 Development Game 验证原地图中的 Actor、组件、结构体、普通 C++ 状态，以及两份共享原生父类的武器配置。仅在编辑器验证了同布局方法热更新和错误回退。
- 编辑器已验证添加组件、视口变换、撤销和重做、保存后重开。打包游戏中按资产路径生成计分板配置，继承的计分组件、静态网格体、子碰撞体及其相对位置均保留。
- 旧式内嵌源码资产需先将实现迁到真实 C++ 父类、明确继承关系和默认值，再验证外部引用。示例测试只转换专门准备的副本。工具不会批量改写旧资产。Cook 遇到仍需内嵌方法的资产会报错。
- 首版采用同名 C++ 项目目标和自动脚本包。自定义 `Config/UEClingTypedScripts.json`、外部插件目录和输入中的目录链接需要单独处理。依赖自定义 Target、特殊插件或外部文件时，请先检查导出副本的工程配置。
- 从面板向 C++ 增加新字段、任意结构变更时的对象迁移、Shipping 和发布后运行时热更新均需单独验收。
