# 在 Cling Script Blueprint 中写 C++ 方法

实验分支面向 UE 5.9 Win64 Editor。每个新建的 **Cling Script Blueprint** 都有自己的属性、方法体和蓝图生成类。已有的旧资产保留原来的整段源码及保存行为。这个实验不会读取或改写项目 `Scripts/` 中的脚本。

另见 [Script Struct 独立实验](examples/StructMirror/README.zh-CN.md)。它使用 Content 里的定义资产生成文件脚本和普通蓝图共用的原生结构体。下述固定签名的方法编辑器仍使用自己的字段白名单。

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

首次编译会创建一个公开的 Evaluate 函数图。蓝图 VM 执行这个图时会调用插件中的原生函数 InvokeClingMethod。UHT 为该函数生成的 execInvokeClingMethod 从 FFrame 取出接收对象和输入值，写回返回值。用户函数在外部 Worker 中编译为本机代码。执行时根据实际接收对象的反射属性构造临时 C++ 视图，字段通过引用读写实例。方法中的 Self 类型为 UObject*，this 指向临时视图，不要跨调用保存它或字段引用。

## 编辑期间保存调用入口

在同一 Editor 和同一插件加载周期内，只改方法体时，蓝图函数图保持不变。原生调用方可以保存插件的 `&UClingBlueprintFunctionLibrary::InvokeClingMethod`，每次传入有效接收对象。UE 委托也可以在有效实例上绑定 `Evaluate`。这两种调用都会重新选择所属资产当前的实现。Worker 导出的 `UEClingEvaluate` 是具体版本的函数体地址，供内部发布使用，不能作为长期回调交给调用方。

自动化测试从第一版起保留同一个函数指针和同一份委托，覆盖编译失败、同名资产和连续两次成功换版。它只验证方法体编辑。对象替换时需要重新解析接收对象，签名或字段不兼容时需要重新校验。插件重载和进程重启后都要重新取得入口。

将来若要让普通 C++ 脚本直接取方法地址，可以选择性地在 LLVM 优化之前把这些函数的公开符号、调用和取地址指向常驻入口。入口按类型、方法及签名区分，具体实现按代次发布。当前插件没有加载自定义 LLVM Pass。

## 限制

- 仅支持一个固定签名的同步方法、游戏线程执行和上述字段类型。结构体选择、数组、对象引用、多方法及参数编辑尚未完成。
- 编译按钮会等待独立 Worker 返回。执行原生 C++ 时仍在 Editor 进程内，只应编译和运行可信代码。
- 保存只持久化蓝图、字段和源码。重启后要重新点击 **Compile C++**。尚无可用实现时，调用会记录警告并返回 0。属性布局变化后应重新编译，旧实现会拒绝不匹配的字段。
- 当前没有打包支持。实验期间使用独立测试工程，不要在正式关卡中依赖这条路径。

## 复测

使用 `UnrealEditor-Cmd.exe` 打开测试项目，附加 `-Unattended -NullRHI -NoSound -ClingScriptMethodTest -ExecCmds="Automation RunTests UECling.ScriptBlueprint.NativeMethod" -TestExit="Automation Test Queue Empty"`。测试会通过 ProcessEvent 进入真实蓝图函数图。添加 `-ClingMethodSave` 可在测试项目的 Content 下保存唯一命名的演示资产。第二轮使用 `-ClingMethodReload=<第一轮日志中的对象路径>`。可额外指定 `-ClingMethodUI` 打开并关闭资产编辑器以检查面板初始化。
