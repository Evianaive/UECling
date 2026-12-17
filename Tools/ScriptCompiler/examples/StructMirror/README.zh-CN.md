# 从 Content 生成原生脚本结构体

本实验面向 UE 5.9 Win64 Editor。需要配有 UECling 文件脚本和原生 UHT 注册功能的 C++ 工程。只含结构体、不含脚本类的工程需要同时使用支持纯头文件包的反射后端。本次验证基于 `20261218-uecling-reflection-b05e`。旧版文件脚本工具可能还要求提供一个入口类及对应的 CPP。

## 在内容浏览器中编辑

1. 选择 **Miscellaneous → Data Asset → Cling Script Struct**，在 Content 下新建下表中的三个定义。类型名留空时按文件夹和资产名生成，首次生成会把采用的名字记在资产中。也可以先填写项目中唯一的原生名，例如 `FCombatDamage`。
2. 在 **Fields** 里添加字段。引用另一份定义时选 **Script Struct** 并指定源资产。数组勾选 **Array**。
3. 打开 Packet，点击 **Compile Script Struct**，生成自身及依赖的头文件。保存所有变化过的定义资产。实际编译、链接和反射注册结果以 **Script Build Status** 为准。
4. 将本目录的 `Probe/` 和 `Rules/` 复制到项目 `Scripts/` 下。编译成功后可在 C++ 中调用 `UStructMirrorProbe::Evaluate()`。按下表的初始值，结果为 `(37 + 5) * 2 = 84`。示例类只用于验证两种调用方式。
5. 脚本类型在正式包注册后，普通蓝图可以使用对应的原生结构体变量。启动早于脚本注册的地图不在本次验证范围内。

| Content 资产 | 字段 | 脚本中使用的头 | C++ 类型 |
| --- | --- | --- | --- |
| `Combat/Damage` | Amount 为 Int32，初值 37。Label 为 String | `Game/Combat/Damage.h` | `FCombatDamage` |
| `UI/Damage` | Count 为 Int32，初值 5 | `Game/UI/Damage.h` | `FUIDamage` |
| `Shared/Packet` | Hit 引用 Combat 的 Damage，Items 是 UI 的 Damage 数组 | `Game/Shared/Packet.h` | `FSharedPacket` |

## 文件与类型

```cpp
#include "Game/Combat/Damage.h"
#include "Game/UI/Damage.h"

FCombatDamage Hit;
FUIDamage Display;
Hit.Amount += Display.Count;
```

以长包名为准，去掉开头的斜杠并加上 `.h`，得到相对于 `Scripts/` 的公开路径。例如 `/Game/Combat/Damage.Damage` 的包名为 `/Game/Combat/Damage`。文件脚本的自动配置将 `Scripts/` 加入引号搜索路径。手工配置使用等效的 `-iquote`。不参与镜像的工程无需修改。

- `Content/Combat/Damage.uasset` 保存可编辑定义、身份和已确定的原生类型名。
- `Scripts/Game/Combat/Damage.h` 是允许同名的公开入口。它包含 `UEClingStructs/Cling_FCombatDamage.h`，后者声明带 `BlueprintType` 的原生结构体。
- `Cling_FCombatDamage.generated.h` 和注册代码由当前引擎的 UHT 生成，属于编译缓存。所有参与 UHT 的头文件必须具有不同的基本文件名。
- 在示例工程中，正式反射路径为 `/Script/PlainGameScripts.CombatDamage`。C++ 参数、返回值、数组元素和蓝图变量使用同一个原生反射对象。
- 多个资产可以叫 Damage。若文件夹拼接后仍有重名，或名称不能构成 C++ 标识符，在首次生成前填写唯一英文类型名。移动后再点编译会生成新的公开入口，保留旧入口。复制资产会获得新的身份并清空派生名称。
- 定义资产和生成的两层头文件应一起提交。现阶段要显式点击编译。未保存定义时，磁盘上的头文件可能比资产更新。生成器拒绝覆盖手写文件、其他定义拥有的文件和内容被修改过的生成头。删除资产或清理旧入口前要确认所有调用方都已迁移。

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
- 编译期间仍由现有 Worker 和 UHT 处理。编译失败时请看构建诊断。定义的保存、头文件写出与类型注册是不同步骤。新增或修改结构体可能进入 `migration_required`，此时旧资产仍使用原类型，临时包不应用作持久引用。
- 不支持直接替换已加载蓝图的数据布局、自动迁移字段改名或删除、自动清理重定向头、打包和启动期资产加载保护。旧的 Cling Script Blueprint 方法面板仍保留原先的字段白名单。本实验对接文件脚本和普通 UE 蓝图。

自动化入口为 `UECling.ScriptStruct.Mirror`。仅在专用空白工程中传入 `-ClingStructMirrorTest`，测试会创建上述资产及 `/Game/Proof/BP_StructHolder`。第二次加 `-ClingStructReload` 复验持久化。放入示例源码后再加 `-ClingStructConsumer` 检查跨文件调用和反射调用。使用 `-ClingStructEditor` 还会打开和关闭资产编辑器并检查编译按钮。涉及改名和保存新布局的实验使用独立工程快照。
