# UECling 只读诊断 MCP

客户端用 Node.js 18 或以上版本启动 `bridge.mjs`，通过 stdio 交换 MCP 消息。服务从脚本目录向上查找同时包含 `projects`、`runs` 和 `artifacts` 的研究工作区。Codex 可使用以下配置。若 Codex 的 PATH 没有 Node，将 `command` 填为 `node.exe` 的绝对路径。

```toml
[mcp_servers.uecling_diagnostics]
command = "node"
args = ['D:\ClingResearch\worktrees\UECling-integration\Tools\MCPBridge\bridge.mjs']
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
