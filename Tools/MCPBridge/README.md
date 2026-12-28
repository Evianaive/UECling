# UECling MCP

## 操作 Script Blueprint

在使用新版 UECling 的 Win64 编辑器中打开项目。在 Output Log 的 UE 控制台输入 `UECling.MCP read` 开启只读访问。要允许本机受信任的 Agent 操作脚本源码、编译和保存，改用 `UECling.MCP write`。命令行启动可分别加 `-UEClingMCP` 或 `-UEClingMCPWrite`。默认关闭。模式切换或重开项目都会生成新的实例 ID。`UECling.MCP off` 关闭本次会话。

MCP 客户端用 Node.js 18 或更高版本启动 `bridge.mjs`。只用 Node 内置模块，无需 npm 安装或研究工作区。把下面两个绝对路径换成本项目实际位置。如果 Node 不在 PATH 上，把 `command` 改为 `node.exe` 的绝对路径。

```toml
[mcp_servers.uecling_sbp]
command = "node"
args = ['D:\MyProject\Plugins\UECling\Tools\MCPBridge\bridge.mjs', '--project', 'D:\MyProject\MyProject.uproject', '--write']
```

去掉 `--write` 后，客户端只会列出前四个工具。写入需要 Editor 和客户端都明确启用。仅在受信任的机器和工程中开启写权限。客户端通过 stdio 接收 MCP 消息，桥接程序通过当前 Windows 用户的本地目录与指定 Editor 交换请求。这个目录不能隔离同一 Windows 账户的其他进程。编译会把原生 C++ 接入真实的编辑器会话，应像审阅插件源码那样审阅修改。

| 工具 | 用法 |
| --- | --- |
| `sbp_instances` | 只显示指定工程启用的 Editor 实例、PID、版本、时间线会话和有效权限。从这里选择 `instance_id`，其余每个工具都需要它 |
| `sbp_list` | 从资产注册表分页列举脚本包。可传 `folder`，每页最多 100 个，有 `next_after` 时将它作为下一页的 `after`。若 `discovering` 为真，初始扫描未结束 |
| `sbp_read` | 按 `asset` 读取类路径、父类和版本。`format=native` 返回 `source`（头）、`implementation`（实现）、文件位置和 `file_edits_supported`。内嵌脚本返回单份源码和已发布接口 |
| `sbp_job` | 用 `job_id` 查询异步编译。ID 与 Compile Timeline 一致。每个实例保留最近 32 个完成结果 |
| `sbp_create` | 指定新包名和 `parent`。选 `/Script/Engine.Actor` 等引擎类会立即写入并编译一对项目源码，再创建配置子类。选已有原生脚本类复用其源码。以 `sbp_read` 返回的 `parent_class` 作 `parent`，给出 `derive_native=true` 可从受管类派生独立 C++ 子类。资产需要另行保存。旧内嵌文档可用 `legacy_inline=true`，选内嵌父资产时沿用其格式 |
| `sbp_write_draft` | 原生脚本传完整的 `source`，省略 `implementation` 会保留当前实现。草稿只留在当前 MCP 会话。头文件引用要写全。旧内嵌文档可用 `auto_include=true` 补入无歧义的头 |
| `sbp_compile` | 原生草稿须显式给 `publish_files=true`，先写共享源码，再等待编译。编译失败后文件仍保留，查看 `files_written` 和 `diagnostics`。内嵌文档若返回 `running`，用 `sbp_job` 轮询 |
| `sbp_discard_draft` | 放弃未提交的草稿。已经落盘的源码不会回滚 |
| `sbp_save` | 显式保存这一个已经编译的包，包含包内的其他待保存编辑。不保存未发布的草稿，不自动签出源代码管理文件 |

资产参数使用 `/Game/Combat/BP_Weapon` 这样的包名。不要附加 `.uasset`、对象名或 `_C`。可编辑 `/Game` 下 Script Blueprint 的受管原生父类和旧内嵌文档。原生文件写入仅适用于自动发现的脚本根目录中 `ScriptBlueprints` 下已有的同名 `.h` 和 `.cpp`。同一父类的所有配置子类都将使用修改后的代码。普通蓝图和 Script Struct 不走此接口。读取会加载明确指定的资产及其正常依赖。列举不逐个加载资产。桥接不提供任意控制台命令、文件访问或函数调用工具。

### 一次实际修改

1. 调用 `sbp_instances`，核对工程、PID 和 `writable`。用 `sbp_read` 读取目标。如果 `has_draft` 为真，保留用户已经写入的修改。
2. 调用 `sbp_write_draft`，带上 `asset`、`instance_id`、完整 `source` 和上次读取的 `revision` 作为 `expected_revision`。修改 `.cpp` 时同时传完整 `implementation`。
3. 用草稿的新 `revision` 调 `sbp_compile`。原生模式先对照 `disk_source`、`disk_implementation` 确认差异，确认写盘后带 `publish_files=true`。遇到 `disk_conflict` 时先保留并合并两份修改，再丢弃过期草稿、重新读取并建草稿。编译失败后从磁盘版本继续修正，上一版可用实现仍保留。
4. 编译成功后从 `document.revision` 取得新版本。需要保存时，将它传给 `sbp_save` 的 `expected_revision`。

修改、放弃、编译和保存都检查版本。出现 `stale_revision` 或 `superseded` 必须重新读取并核对差异。超时后先重新读取，避免重复提交。存在未应用的成员表单、正在运行的编译或 PIE 时，请先解决 `busy`。视口中的对象行为仍受现有 Script Blueprint 热更新边界约束。

## 研究工作区只读诊断

不传命令行参数时，`bridge.mjs` 保持原有的研究诊断模式。服务从脚本目录向上查找同时包含 `projects`、`runs` 和 `artifacts` 的研究工作区。Codex 可使用以下配置。若 Codex 的 PATH 没有 Node，将 `command` 填为 `node.exe` 的绝对路径。

```toml
[mcp_servers.uecling_diagnostics]
command = "node"
args = ['D:\ClingResearch\worktrees\UECling-assets-integration\Tools\MCPBridge\bridge.mjs']
```

| 工具 | 参数 | 返回 |
| --- | --- | --- |
| `list_projects` | 无 | 登记工程、引擎 CL 和工程配置指定的代次 |
| `list_editor_instances` | `project_id`，可选 `instance_id` | 命令行明确指向该工程的 Editor 实例和已关联的运行 |
| `get_run` | `project_id`、`run_id` | 历史编译、进程退出、作业 ID、产物代次和证据路径 |
| `get_job` | `project_id`、`run_id`、`job_id` | Worker 阶段、退出码、超时、DLL 和错误行 |
| `get_build` | `project_id`、`run_id`、`build_id` | 该运行引用的产物清单和实际存在的归档 PDB |

已归档的校验案例是 `pch-lab` 的 `20261124-123913-pch-lab-worker-isolation`。先查询运行可获得九个作业 ID。查询 `syntax-error` 可看到退出码 11 和实际语法诊断，再查询 `20261124-123024-uecling-worker-lab-win64` 可核对 Worker 产物。历史作业没有显式 ID 时，在同一运行内使用阶段名。

实时实例以 PID 和 Windows 创建时间标识，每次查询重新读取进程状态。进程命令行无法明确绑定到绝对 `.uproject` 时，实例列表状态为 `partial`。在线实例的 `run_id` 需要命令行日志路径和运行清单中的 PID、进程创建时间同时匹配。缺少创建时间的记录仍可按历史运行查询。归档 PDB 和静态标识文件可定位到磁盘证据，实际符号加载和断点状态为 `unobserved`。

传输和工具格式见 [MCP stdio 规范](https://modelcontextprotocol.io/specification/2025-11-25/basic/transports) 和 [MCP 工具规范](https://modelcontextprotocol.io/specification/2025-11-25/server/tools)。
