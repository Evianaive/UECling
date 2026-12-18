# 在 Cling Script Blueprint 中写 C++ 方法

实验分支面向 UE 5.9 Win64 Editor。每个新建的 **Cling Script Blueprint** 都有自己的属性、方法体和蓝图生成类。已有的旧资产保留原来的整段源码及保存行为。这个实验不会读取或改写项目 `Scripts/` 中的脚本。

另见 [Script Struct 独立实验](examples/StructMirror/README.zh-CN.md)。它使用 Content 里的定义资产生成文件脚本和普通蓝图共用的原生结构体。下述固定签名的方法编辑器仍使用自己的字段白名单。

## 两种编辑视图

同一个资产可以在 **Members** 和 **C++ Source** 之间切换。它们编辑同一份声明文本。单纯切换不会启动 Worker，不会重新生成函数图，也不会重建属性。

- **Members** 左侧复用「我的蓝图」底层的 `SGraphActionMenu` 搜索、分组和选择，旁边的加号用来新建变量和函数。选变量可在右侧改默认值，选函数可直接编辑 C++ 函数体。列表能显示尚未编译的草稿成员。完整蓝图编辑器的事件图、宏和组件面板没有嵌入。
- **C++ Source** 显示完整的脚本声明。回到成员视图时，编辑器读取声明、定位函数体范围，保留注释、空白和显式 include。如果声明不完整，会停留在源码视图并指出出错行。表达式和函数体由编译器检查。
- **Save** 可以保存未完成的草稿。**Compile C++** 会先编译同一资产内的所有方法，在新模块的入口均可用时更新蓝图。**Discard draft** 恢复上次接受的文本。编译成功后记得再次保存资产。

在成员视图选择变量后，可以直接使用 UE 属性编辑器的数值框、布尔开关或向量分量控件。未编译的值只写入草稿。选择方法后，右边显示方法体。切回源码视图会定位到正在编辑的那一行。在源码中把光标移到另一个方法再切回成员视图，即可选中它。按 **Ctrl+F** 查找、**F3** 查找下一个、**Esc** 退出查找、**F7** 编译。编译器返回脚本文件名和行号时，**Go to error** 可以跳回源码。

例如在成员视图里增加 `Score` 和 `ApplyBonus`。切换到源码视图后可以直接编辑整份声明。

```cpp
UCLASS()
class AScript : public AActor
{
    GENERATED_BODY()

public:
    UPROPERTY(EditAnywhere, BlueprintReadWrite)
    int32 Score = 7;

    UFUNCTION(BlueprintCallable)
    int32 Evaluate(int32 Value)
    {
        return ApplyBonus(Value) + Score;
    }

    UFUNCTION(BlueprintCallable)
    int32 ApplyBonus(int32 Value)
    {
        return Value * 2;
    }
};
```

`AScript` 是这份文档中的逻辑类名。实际类型由蓝图资产生成。这里的声明格式只描述脚本支持的成员，不会作为新的原生类头文件交给 UHT。写在文件开头的显式 `#include` 会进入 Worker 编译输入。同一资产内部可以直接用 C++ 调用其他方法，例如上面的 `ApplyBonus(Value)`。普通蓝图可以分别调用这两个方法。

## 创建和调用

1. 在内容浏览器的 **Miscellaneous → Cling Script Blueprint** 新建资产。默认父类为 Actor。
2. 左侧添加 `Score`，类型选择 `int32`。再添加 `Offset`，选择 `FVector`。变量可以在已放置 Actor 的 Details 面板中赋值。
3. 右侧是 `int32 Evaluate(int32 Value)` 的函数体。输入下面三行，不需要写函数头、花括号或蓝图栈操作。

```cpp
Score += FMath::Max<int32>(Value, 0);
Offset.X += Value;
return Score + static_cast<int32>(Offset.X);
```

4. 点击 **Compile C++**，成功后保存资产。通过该类的对象引用在蓝图里调用 **Evaluate**。如果初始 Score 为 10，Offset 为零，输入 3，返回值应为 16，Score 变为 13，Offset.X 变为 3。
5. 例如将函数体改成 `return Score * Value;`，重新编译后对原实例输入 3，结果应为 39。方法体编译失败时仍可使用上一次与当前属性兼容的实现。

## 执行方式

属性面板使用蓝图变量描述和 K2 引脚类型。结构体需要通过 UE 的蓝图可用性检查，并且有已实现的 C++ 类型映射。当前选择范围是 int32、float、double、bool、FString、FName、FVector、FRotator 和 FLinearColor。

首次编译会为每个方法创建一个公开的函数图。Evaluate 的图使用原有的 InvokeClingMethod，新方法使用 InvokeClingNamedMethod 并传入方法名。UHT 为这两个插件入口生成的 exec 包装从 FFrame 取出接收对象和输入值，写回返回值。用户函数在外部 Worker 中编译为本机代码。执行时根据实际接收对象的反射属性构造临时 C++ 视图，字段通过引用读写实例。方法中的 Self 类型为 UObject*，this 指向临时视图，不要跨调用保存它或字段引用。

## 编辑期间保存调用入口

在同一 Editor 和同一插件加载周期内，只改方法体时，蓝图函数图保持不变。原生调用方可以保存插件的 `&UClingBlueprintFunctionLibrary::InvokeClingMethod`，每次传入有效接收对象。UE 委托也可以在有效实例上绑定 `Evaluate`。这两种调用都会重新选择所属资产当前的实现。Worker 导出的 `UEClingEvaluate` 是具体版本的函数体地址，供内部发布使用，不能作为长期回调交给调用方。

编辑器在切换视图后保留整段编辑的撤销记录。撤销刚才成功发布的方法体会恢复上一级可用入口，重做会再次启用新版。这只覆盖当前会话中最近的两版。撤销到更早的版本时若入口不匹配，需要重新编译。资产只保存源码、草稿、修订标识和蓝图数据。

自动化测试从第一版起保留同一个函数指针和同一份委托，覆盖编译失败、同名资产和连续两次成功换版。它只验证方法体编辑。对象替换时需要重新解析接收对象，签名或字段不兼容时需要重新校验。插件重载和进程重启后都要重新取得入口。

将来若要让普通 C++ 脚本直接取方法地址，可以选择性地在 LLVM 优化之前把这些函数的公开符号、调用和取地址指向常驻入口。入口按类型、方法及签名区分，具体实现按代次发布。当前插件没有加载自定义 LLVM Pass。

## 限制

- 可添加多个同步方法，当前统一使用 `int32 方法名(int32 Value)` 并保留 `Evaluate`。运行在游戏线程。暂未接入任意签名、用户结构体、数组、对象引用或跨脚本直接调用。
- 可以添加变量、修改初值、重排声明和修改方法体。已发布的成员不允许直接删除、改名或更改类型，避免误删已有引用或实例数据。不能在类外增加全局状态。初值只接受支持的字面量和结构体构造形式。
- 编译按钮会等待独立 Worker 返回。执行原生 C++ 时仍在 Editor 进程内，只应编译和运行可信代码。
- 保存只持久化蓝图、字段和源码。重启后要重新点击 **Compile C++**。尚无可用实现时，调用会记录警告并返回 0。属性布局变化后应重新编译，旧实现会拒绝不匹配的字段。
- 当前没有打包支持。实验期间使用独立测试工程，不要在正式关卡中依赖这条路径。

## 复测

使用隔离测试工程和 `-ClingScriptMethodTest -ExecCmds="Automation RunTests UECling.ScriptBlueprint." -TestExit="Automation Test Queue Empty"` 一起跑 Document、Defaults、NativeMethod、TwoViews。加上 `-Unattended -ClingViewTestUndo` 可在新建的临时资产上验证跨视图撤销和发布后撤销。以下参数供 TwoViews 使用。

| 参数 | 用处 |
| --- | --- |
| `-ClingViewExample` | 保存可直接编辑的 CombatRules 演示资产 |
| `-ClingViewSave` | 保存带未完成草稿的测试资产 |
| `-ClingViewReload=<对象路径>` | 用新进程打开已保存的草稿并恢复。如果是演示资产，同时传 `-ClingViewExample` |
| `-ClingViewScreenshots=<绝对目录>` | 用 `-RenderOffscreen -d3d11` 替换 `-NullRHI`，采集实际 Slate 视图 |

### 原有单方法资产

使用 `UnrealEditor-Cmd.exe` 打开测试项目，附加 `-Unattended -NullRHI -NoSound -ClingScriptMethodTest -ExecCmds="Automation RunTests UECling.ScriptBlueprint.NativeMethod" -TestExit="Automation Test Queue Empty"`。测试会通过 ProcessEvent 进入真实蓝图函数图。添加 `-ClingMethodSave` 可在测试项目的 Content 下保存唯一命名的演示资产。第二轮使用 `-ClingMethodReload=<第一轮日志中的对象路径>`。可额外指定 `-ClingMethodUI` 打开并关闭资产编辑器以检查面板初始化。
