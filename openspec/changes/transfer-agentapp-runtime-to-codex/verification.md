# AgentApp 原生能力移交与离线验收

2026-12-16 · Windows ARM64 · AgentApp Debug · GameSproutCodex dev-small

## 范围与基线

对比上一阶段已验收、尚未提交的工作区。主仓的 Git HEAD 还包含更早的改动，不能用它计算本轮净变化。比较范围为 AgentApp 的 Modules、Views、Tests。只核对现行数据格式。构建、进程数据、探针、模型配置和临时数据均不写入产品源码目录。

## 运行边界

| 事项 | GameSproutCodex 负责 | AgentApp 保留与实际删除 |
| --- | --- | --- |
| 历史与回放 | 持久化线程，按页返回回合与条目 | 按原生身份归并到内存。删除 AgentHistoryJournal、正文快照、追加日志和写入队列。保存任务、费用、业务回执及验收证据 |
| 模型与上下文 | models-manager 解析能力、应用窗口，内核处理压缩 | 删除宿主模型目录、资源和 Qwen 描述副本。移除通用的历史裁剪、工具预览、二次推理。保留路由、协议转换、计费及工单证据选择 |
| 工具纠正 | 产生结构化的未执行回执，原生回合继续 | 整批未执行、身份有效且有额度才能取得一次纠正资格，重复回执与重启不增加资格。技能和工具输入都受宿主授权约束 |
| 临时代理 | 隔离的短期线程、动态工具、原生中断与退订 | 父子归属、工作区、执行位、费用及证据由宿主核对。临时线程不继承父线程历史和 MCP 凭据。项目已冻结的规格、授权事实和指定材料可按任务传入。重启只保留有据可查的任务结果 |
| 排队 | 线程队列保存待发正文，显式认领并启动一次 | 宿主保留项目串并行、审批和业务准入。启动前核对手动模式与身份。首次入列先落线程头，断线不自动重发。工单回执继续以原生工具结果提交 |
| 技能与审阅 | skills/list 发现，显式 skill 引用由内核加载。受限审阅使用 isolatedDynamicTools | 输入框支持 $ 补全，发送前复核会话、目录和启用状态。临时读取或测试只能使用本角色获准的动态工具 |
| 经验 | thread/memory/observe 与 thread/memory/read 使用原生分区存储 | 删除 recovery_memory.py、recovery_policy.py、verified_lessons.py。由宿主按真实执行回执提取候选。独立回合交叉复验后才提示，同一有效参数、过期、反证及不同授权范围均不得直接复用。关闭共享记忆和背景推理 |

## 重点验收

- 真实内核的队列实验先复现首条消息仅入队就退出后遗留一条记录。修复后重启可查、可取消，队列剩余 0 条，全程没有模型请求。另测首次无历史直接启动、冷热恢复、重复提交、模拟上游失败和中断。两次超过 11 秒的空闲观察均无自动重发。
- 真实内核的技能与审阅实验在两个工作根分别发现技能，选中的正文出现一次。3 个隔离线程只有指定的读取工具。两次完成、一次在工具等待中取消，退订后重启没有遗留历史。6 次回环固定应答，无额外请求。
- 真实内核的记忆实验核对 14 组条件。47 次读取、41 次观察，只使用 7 次显式发起的前台回环请求，后台作业和额外 HTTP 请求均为 0。宿主联调用两轮不同的真实工具回执取得证据，第三轮检查实际输入，再切换项目、服务、模型并重启。
- 记忆用于已经复验的受控参数调整。候选来自真实读取的控制值变化，不证明任意错误之间存在因果关系。不会自动取得额外工具权限、修改源代码或代替工单验收。
- 对实验协议重新生成受版本控制的预计算接口定义，稳定的 JSON 和 TypeScript 接口不包含分区内部类型。协议测试 376 通过、0 失败，另 1 项手动生成入口已单独执行。

## 可复核入口

1. 在 ARM64 目标上构建 GameSproutCodex CLI 和四个配套程序，使用 AgentApp/Tools/Codex/deploy.py 部署到 Debug 的 codex-runtime，再以 --verify 核对清单、源码树与各个文件的散列。工作区尚未提交，清单使用私有索引计算的源码树对象 ID。正式归档应重新按最终提交标识打包。
2. 构建 AgentApp/build/arm64 的 Debug 配置。将 QT_QPA_PLATFORM 设为 offscreen，AGENTAPP_CODEX_EXE 指向同目录的 codex-runtime/codex.exe。执行 `ctest --test-dir AgentApp/build/arm64 -C Debug -LE "local-qwen|live-qwen" --output-on-failure` 可复查离线集合。串行组和并行组使用相同的排除标签。
3. 关键用例为 Agent.Execution.NativeSkillsQueue、Agent.Execution.NativeReview、Agent.Execution.NativeHistoryPages、Agent.Execution.MissingRolloutRecovery、Agent.Context.NativeMemoryIsolation、Agent.Context.NativeToolRecovery、Agent.Context.NativeOverflow 和 Agent.Desktop.TraceRoundsProtocol。
4. 在 codex-rs 下使用 `cargo test -p codex-app-server-protocol --lib` 及 `cargo test -p codex-app-server --test all -- suite::v2::thread_queue::` 重跑协议与队列测试。另行指定 memory_read_version_selects_only_its_own_context 和 isolated_dynamic_tools_skip_home_instructions_on_fresh_threads。此环境采用离线依赖、ARM64 MSVC 目标及 dev-small 配置。
5. 离线服务仅返回本机固定响应。未启动本地模型，未使用真实 DeepSeek，未读取用户项目或验证在线计费。协议、队列和回放测试无法证明特定在线模型的生成质量。

## 本轮结果

| 检查项 | 结果 |
| --- | --- |
| AgentApp 离线 | CTest 共登记 136 项。串行 6 项通过，并行 114 项首次通过 113 项。余下的 NativeSkillsQueue 在模拟服务补齐目标回合的消息查询后，独立重复三次并通过 CTest 复跑。核对 JUnit 与登记清单，120 个离线用例最终全部通过，无遗漏、无跳过。另有 16 个需真实模型的用例不在离线范围内 |
| 内核 | 协议 376 项、App Server 队列 13 项、记忆读取与隔离工具 2 项通过。仅覆盖本轮相关 Rust 测试 |
| 部署 | Debug 运行包通过部署工具复核。私有内核源码树 `e7bbdcf48ab1c7d4e5ad15f8fc6927f721af39a6`。主程序 codex.exe 的 SHA-256 为 `e7d9569e48774b031a7bf53531439d66086e8f1864fb1f1f88cb8f6a5e719ccb`，与队列、技能和记忆探针运行的程序一致 |
| 代码量 | 与上阶段对比，Modules 新增 1,963 行、删除 2,049 行，Views 新增 207 行、删除 3 行，二者净增 118 行。删除 8 个旧文件。Tests 新增 1,678 行、删除 1,146 行。业务重复功能减少，新增的队列确认、隔离、技能与错误恢复接线抵消了行数降幅 |
| 交付状态 | 主仓和 GameSproutCodex 保留工作区变更。Foundation 未改动。当前部署仅用于本机 Debug 验收 |

本机日志在 `build-tools/nc6-lab`，包括 `acceptance.json`、`serial6.xml`、`full6.xml`、`retry6.xml`、`protocol4run.log`、`appqueue.log`、`appmemory.log` 和 `appisolated.log`。首次全量记录保留了纠正前的失败，最终结果按用例名与复测记录核对。这些日志、临时索引和二进制不属于提交内容。
