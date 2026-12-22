# 用一套 C++ 脚本制作多份配置资产并打包

适用于 UE 5.9 Win64、C++ 工程和自动发现的 `Scripts/` 目录。首轮已验证 Development Game。请用可信的工程和源码，UBT 与编辑器会执行工程自己的代码。

## 同一把武器可以有不同的默认值

将 [NativeConfig](examples/NativeConfig) 下两对 `.h` 和 `.cpp` 放入工程根目录的 `Scripts/`。脚本使用普通 C++ 继承、`UCLASS`、`UPROPERTY` 和 `UFUNCTION`。`AScriptPlayer` 与 `AScriptWeapon` 通过前置声明相互引用，在各自的实现文件里包含对方的头文件。

1. 在启用 UECling 的创作工程中编译脚本。确认 **Script Build Status** 里已注册 `/Script/<工程名>Scripts.ScriptWeapon`。如果当前只有临时会话类型，请先处理编译和迁移诊断。
2. 在内容浏览器中新建 **Cling Script Blueprint**。从父类选择器里选刚注册的 `ScriptWeapon`。选择引擎的 `Actor` 会创建另一种[内嵌源码资产](ScriptBlueprint.zh-CN.md)。
3. 建立 `BP_ScriptWeapon` 和 `BP_StrongWeapon` 两份资产。打开后在 **Asset Defaults** 中将 `Power` 分别设为 20 和 25，并保存。直接生成 `AScriptWeapon` 时仍用代码中的 10。
4. 在任一资产的 **Shared C++** 中打开 `ScriptWeapon.cpp`。修改 `CalculateDamage`、保存并编译，共用这个父类的资产都会看到新实现。同一脚本也能用外部 IDE 编辑。头文件与实现文件保存在磁盘，资产仅记住相对头文件路径和自己的配置。若找不到原头文件，请先恢复文件再重新加载。
5. 普通蓝图或关卡需要某份配置时，引用该资产的生成类。只需要父类行为时用 C++ 类型本身。代码里已有的普通成员、辅助类和模板不需要逐个创建资产，未反射成员也不会自动出现在属性面板。

| 创建时选择的类 | PlainGame 示例中的类路径 | 初始 Power |
| --- | --- | ---: |
| `AScriptWeapon::StaticClass()` | `/Script/PlainGameScripts.ScriptWeapon` | 10 |
| 原武器配置 | `/Game/Combat/BP_ScriptWeapon.BP_ScriptWeapon_C` | 20 |
| 强力武器配置 | `/Game/Combat/BP_StrongWeapon.BP_StrongWeapon_C` | 25 |

`Combat` 是示例目录。子类路径由实际资产位置决定。C++ 调用方可用 `TSubclassOf<AScriptWeapon>` 持有要生成的配置类，再调用 `World->SpawnActor<AScriptWeapon>(WeaponClass, Transform, Params)`。文件父类名和项目名决定了原生类型的路径，改名时还需要处理既有引用。

## 在 Actor 配置资产里搭建组件

选择已注册的脚本 Actor 作为父类。例如将 [计分板示例](examples/ActorAndNative/README.zh-CN.md) 编译后，在内容浏览器新建 **Cling Script Blueprint**，父类选 `ScriptScoreBoard`。也可以直接打开上面的武器配置。

1. 在左侧**组件**中添加静态网格体，为它设置 Cube 网格。选中它，再添加一个球体碰撞组件。检查树中球体位于网格体下方。脚本在构造函数中创建的组件也会显示，例如计分板的 `Score`。
2. 在**视口**中选中球体并移动，或在**细节**中设置相对位置。可以用 Ctrl+Z 撤销和 Ctrl+Y 重做。顶栏的 **编译** 处理当前资产，Ctrl+S 保存。重新打开这份资产，组件和相对位置会保留。
3. **Asset Defaults** 编辑本配置的默认值。**Shared C++** 默认只打开父类的头文件和同名实现文件。自动模式下可从 **Files** 打开其他文件。这里的 **Build C++** 或 F7 会构建脚本，所有共享此父类的配置都可能受到影响。双击组件树中的组件可切回视口。

组件层级存放在配置资产的 Simple Construction Script（SCS）中。生成这份配置类的实例才会创建这些组件。直接生成 C++ 父类不会附带它们。这里不提供事件图、添加事件或修改父类的入口，行为写在 C++ 中。普通 UE 蓝图仍可以使用它自己的事件图。

只有具备 SCS 的脚本 Actor 配置资产打开组件编辑器。`UActorComponent` 本身可以挂到 Actor 上，它自己的配置资产与其他非 Actor 一样，打开源码和默认值面板。旧式内嵌源码资产继续使用已有编辑器。

## 在独立工程中生成 Win64 Development 游戏

在 PowerShell 里把前三个变量换成引擎、插件源目录和原工程文件的实际路径。输出指向原工程之外、尚不存在的目录。请先保存源码与资产，确认磁盘能放下独立工程、构建缓存和游戏包。

```powershell
$UE = 'D:\ClingResearch\UE_5.9'
$Plugin = 'D:\ClingResearch\worktrees\UECling-assets-integration'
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
