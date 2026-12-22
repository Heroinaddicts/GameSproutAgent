# AgentApp 原生扩展能力评估

本评估对照主仓锁定的 GameSproutCodex `a9d09d97`，仅核对源码。以下优先级是后续接入建议，当前工作台没有因为这份评估新增写权限。方法名可在[协议注册表](../codex_source/codex-rs/app-server-protocol/src/protocol/common.rs)检索。内核声明方法只说明协议存在，使用前仍需核实当前线程、存储能力与授权。

| 建议次序 | 场景 | 优先采用的原生入口 | 接入前要解决的问题 |
|---|---|---|---|
| P1 | 解释哪些会话仍驻留内存 | `thread/loaded/list` | 全局 ID 必须与当前项目已核实线程取交集 |
| P1 | 大项目内按用途整理会话 | `threadSection/list`、`thread/list` 的 `sectionId` | 区分项目归属和跨项目分区，先做只读筛选 |
| P1 | 查看长期目标和消耗 | `thread/goal/get`、目标通知 | 检查功能开关与持久化条件，禁止查询时激活目标 |
| P2 | 将可核实的本地资料与线程关联 | `thread/attachment/list` | 限定类型、载荷、归属及隐私范围 |
| P2 | 降低闲置订阅开销 | `thread/unsubscribe` | 保证停止订阅后仍能核对授权、审批和未决输入 |
| P2 | 撤回会话某轮以后的上下文 | `thread/revert` | 明示历史丢失范围，处理替换线程及外部副作用 |

## 驻留线程和订阅

[加载列表实现](../codex_source/codex-rs/app-server/src/request_processors/thread_processor.rs#L3390)从当前内核的线程管理器收集 ID，排除采样线程，支持游标。可在已有会话上显示“已加载”，不得据此判断忙闲、工作目录、控制权或待发队列。项目过滤仍用 `projectId`、线程身份及受核实的父子关系。验收时同时准备另一个项目的活动线程、已加载空闲线程和冷线程，确保仅显示当前项目的匹配项。

[取消订阅](../codex_source/codex-rs/app-server/src/request_processors/thread_processor.rs#L1303)按连接和线程解除事件订阅，结果可为 `unsubscribed`、`notSubscribed` 或 `notLoaded`。它不能保证内核立即释放线程，也不表示回合已停止。切换页面本身不应触发取消。将来只考虑本连接已订阅、空闲、无审批、无待发和无恢复记录的线程。返回时重新核实归属、权限、队列和历史，防止漏掉离开期间的变化。测试要覆盖多连接和晚到事件。

## 分区和附件

[本地存储](../codex_source/codex-rs/thread-store/src/local/mod.rs#L824)的分区和附件都依赖状态库。无能力时应停用对应入口。分区目录的 `threadSection/list` 不接受项目范围。查询单个分区时要同时限定原生项目，省略 `sectionId` 表示全部，传空值表示未分区。后续若允许管理分区，使用 [threadSection/create、update、delete](../codex_source/codex-rs/app-server/src/request_processors/thread_sections.rs#L30)，移动会话用 [thread/section/move](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/thread.rs#L1252) 及 `beforeThreadId`，并处理 `thread/section/changed`。修改共享分区前需要明确告知影响范围，不能把分区 ID 当项目 ID。用同一分区下两个项目的线程测试隔离。

[附件协议](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/thread_attachment.rs#L13)存储 `attachmentType`、`identityKey` 和 JSON 载荷，新增有 `created`、`existing` 两种结果。[服务端](../codex_source/codex-rs/app-server/src/request_processors/thread_attachments.rs#L41)限制标识与载荷大小。它不会替客户端验证本机路径，也不能证明文件内容仍相同。优先考虑项目内只读资料引用，展示前复核项目归属和文件身份，禁止将凭据或任意本机路径写入载荷。若以后支持 `thread/attachment/add`、`remove` 和 `thread/attachmentOwner/list`，要验收同键复用、引用失效、归档和跨项目查询，拒绝通过反查暴露其他项目。

## 目标与回退

[目标服务](../codex_source/codex-rs/app-server/src/request_processors/thread_goal_processor.rs#L133)要求启用 Goals 并具备可用的持久线程和状态库。只读视图可结合 `thread/goal/get`、`thread/goal/updated`、`thread/goal/cleared` 展示目标、状态、已用量和预算。计划清单与长期目标各有含义。设置活动目标可能立即向会话注入目标或启动回合，带来费用。开放 `thread/goal/set`、`clear` 前必须明确用户操作来源、服务、预算、暂停和清除范围，不能从聊天内容推断授权。验证未启用、被阻塞、预算耗尽和重启，普通浏览不得发起推理。

[历史回退](../codex_source/codex-rs/app-server/src/request_processors/thread_processor.rs#L2476)要求已加载、可直接输入、持久且分页的线程。内核等待旧运行时停止并排空通知。按[回退契约](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/thread.rs#L1454)，`beforeTurnId` 指定的回合及其以后历史都被排除。返回的 `thread.turns` 为空，须按原生游标重新加载。文件、已发出的外部请求和费用不会随历史自动撤销。开放前应核对待发、审批、后台终端和恢复记录，显示受影响的轮次并单独确认。中断或断线后只读核对结果，禁止自动重放。希望保留原历史时可先使用工作台已有的创建分支。
