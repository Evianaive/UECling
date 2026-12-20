# 用一个脚本包写 Actor、组件、普通类和模板

把本目录的 8 个 C++ 文件复制到一个测试工程的 `Scripts/`，保留文件名。工程需要启用 UECling，使用 Win64 Development Editor 自动脚本配置。请先检查同名文件、类和脚本包是否已存在。

## 在编辑器中运行

1. 打开或创建 **UECling Typed Script** 资产。把头文件设为 `Scripts/ScoreBoard.h`，实现文件选 `Scripts/ScoreBoard.cpp`。编译器会收集 `Scripts/` 里的其余 `.cpp`。可以用 **Files** 打开 `ScoreLedger.h`、`ScoreRules.hpp` 和 `ScoreRules.inl`。
2. 按 **F7** 保存并编译。等状态变成 **Active**。`AScriptScoreBoard` 派生自 `AActor`，可在蓝图中以 **Script Score Board** 为父类，或通过 **Spawn Actor from Class** 生成实例。构造函数用 `CreateDefaultSubobject` 建好组件 `Score`。
3. 对同一个实例调用 `Preview(2)`，应得到 5。再调用 `Award(2)` 和 `Award(3)`，应依次得到 5 和 12。`Preview` 只计算本次分数，`Award` 会更新组件的 `Summary.Total`。这组数值假定尚未改过示例。

## 每个名字对应什么

| 标识符 | 在 UE 里的含义 | 对应代码 |
| --- | --- | --- |
| `UClingTypedScriptAsset` | 资产编辑器保存的源码入口和文件路径 | 不必给每个 C++ 类型创建资产 |
| `AScriptScoreBoard` | 带 `UCLASS` 的 Actor，可生成到世界里 | [ScoreBoard.h](ScoreBoard.h) 和 [ScoreBoard.cpp](ScoreBoard.cpp) |
| `UScriptScoreComponent` | Actor 拥有的组件，也注册成 `UClass` | [ScoreBoard.h](ScoreBoard.h) |
| `FScriptScoreSummary` | 带 `USTRUCT` 的值类型，注册成 `UScriptStruct`，其中 `Total` 对蓝图可见 | [ScoreBoard.h](ScoreBoard.h) |
| `FScoreLedger` | 组件按值持有的普通 C++ 类。内部 `TArray<int32>` 记录每次得分 | [ScoreLedger.h](ScoreLedger.h)、[ScoreLedger.cpp](ScoreLedger.cpp)、[ScorePreview.cpp](ScorePreview.cpp) |

普通成员的状态由 C++ 管理。修改方法体并在同一对象上切换实现时，已有历史可以继续使用。不要依赖 UE 自动序列化、复制或迁移这个数组。普通成员里保存 UObject 引用时需要单独考虑 GC 的引用跟踪。修改布局后若出现 `migration_required`，可在同一个 Editor 中[查询新类型](../../ScriptClasses.zh-CN.md)。原计分板仍使用旧布局，已有得分历史需要由业务代码迁移。

## 怎样缩小模板改动的范围

两个调用文件都包含 [ScoreRules.hpp](ScoreRules.hpp)。里面故意并列放了两种模板。

| 使用场景 | 写法 | 修改函数体时的影响 |
| --- | --- | --- |
| 调用方可以传入新类型 | 像 `Bonus<T>` 那样把定义放在头文件里，或在头文件末尾包含 `.inl` | 所有直接或间接包含定义的实现文件都可能重编 |
| 支持类型有限，算法经常改 | 像 `Scale<int32>` 那样在头里声明并写 `extern template`。只有 [ScoreRules.cpp](ScoreRules.cpp) 包含 [ScoreRules.inl](ScoreRules.inl) 并显式实例化 | 改私有函数体只影响 `ScoreRules.cpp`，之后重新链接脚本包 |

可以只改 `ScoreRules.inl` 中的 `T(2)`，查看 **Build Log** 里哪些 `obj-` 被构建。再把 `#include "ScoreRules.inl"` 从 `ScoreRules.cpp` 移到 `ScoreRules.hpp` 末尾，保存后再次修改相同的函数体。第二种放置方式会让两个调用文件也看到定义。真正决定重编范围的是包含关系。

`.inl` 有时在类或命名空间内部展开。编辑器会暂停该文件的自动补头，避免把依赖声明插入错误的作用域。请在包含它的 `.cpp`、`.h` 或 `.hpp` 顶层引入依赖。

如果还要支持 `double`，在 `ScoreRules.hpp` 的 `ScoreRules` 命名空间中增加 `extern template double Scale<double>(double);`，并在 `ScoreRules.cpp` 增加 `template double ScoreRules::Scale<double>(double);`。只写调用而没有提供对应实例时，编译声明可能成功，链接仍会失败。

对外的反射函数保留具体签名。模板放进普通 C++ 实现即可。尽量让经常变化的实现远离反射头的传递包含链。
