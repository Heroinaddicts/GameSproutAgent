# AgentApp 原生队列转引导评估

**当前选择**　普通发送统一使用原生自动队列。用户明确选择「立即引导」时直接调用 `turn/steer`。把已排队的消息转为引导仍需复查、撤回、引导和核对。当前内核无法保证撤回和引导同时成功或同时失败。工作台不另建本地队列或自动重发流程。

核对基线为主仓锁定的 GameSproutCodex `a9d09d97b3cd5f1f72a30a3e215f71fad579f4ba`。上游对照取本次内核已合入的 OpenAI Codex `751c474bc9`，结论仅适用于这两个本地源码版本。

## 发送、启动与引导的区别

| 用户意图 | 原生操作 | 可以确认的事实 |
|---|---|---|
| 草稿补充给当前回合 | 直接调用一次 `turn/steer` | 返回原 `turnId` 表示该回合受理。用户消息记录另行核实 |
| 发送普通消息 | 空闲和忙碌时均调用 `thread/queue/add`，用 `thread/queue/list` 查看 | 内核可在客户端读取队列前已自动消费该项。核对入队回执及原生消息身份 |
| 把一条待发消息改为补充 | 复读队列后 `thread/queue/delete`，确认撤回且原回合仍有效才调用 `turn/steer` | 每一步有各自的回执，可能已撤回但未送达 |
| 中断后继续处理待发消息 | 空闲时点击「启动待发」，用 `thread/queue/start` 指定当前线程与队首 ID | 开启新回合，余项由内核继续消费。活动期间该接口不能用来引导 |

立即引导不需要先排队。两种引导都能携带技能字段。内核在[回合开始时加载技能](../codex_source/codex-rs/core/src/session/turn.rs#L506)，中途接收输入不会重新加载这些技能说明。需要新技能正文时应保留下一轮执行。

## 源码依据

### 上游已有能力

- [App Server 方法表](../codex_source/codex-rs/app-server-protocol/src/protocol/common.rs#L696)分别声明队列的增、查、改、删、重排、启动及 [`turn/steer`](../codex_source/codex-rs/app-server-protocol/src/protocol/common.rs#L1217)。这些请求按线程串行处理。两次调用之间仍可发生回合结束、队列自动消费、其他请求或连接丢失。
- [队列参数](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/thread.rs#L1119)中删除只收线程与队列项 ID，返回 `deleted`。[引导参数](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/turn.rs#L339)要求 `expectedTurnId` 和输入，可携带 `clientUserMessageId`，没有“从队列取出并消费”的参数。消息 ID 用于关联，不能据此假定服务端自动去重。
- [原生队列服务](../codex_source/codex-rs/ext/queue/src/service.rs#L449)的更新保留用户消息 ID，因此同一项的正文或技能可以变化。[存储层](../codex_source/codex-rs/state/src/runtime/queued_items.rs#L131)更新载荷后仍沿用原 ID，删除条件只有线程和条目 ID。客户端最后一次读到的内容和删除的内容之间没有版本条件。
- [启动和自动消费](../codex_source/codex-rs/ext/queue/src/service.rs#L566)调用 `start_turn_if_idle`。正常入队、更新、删除、启动与[空闲调度](../codex_source/codex-rs/ext/queue/src/service.rs#L770)使用服务实例内的每线程互斥。中断触发的空闲通知跳过消费，后续恢复仍须读取实际队列。这个锁不覆盖两次客户端请求，也不能跨进程保证原子性。
- [引导处理器](../codex_source/codex-rs/app-server/src/request_processors/turn_processor.rs#L1363)核对直接输入资格、服务、大小和回合身份。[Core](../codex_source/codex-rs/core/src/session/turn_input.rs#L546)拒绝错位回合、审查、压缩和空输入，并在[提交时复核活动任务](../codex_source/codex-rs/core/src/session/turn_input.rs#L1141)。`commit_steer` 把输入放进活动任务的 [`pending_input`](../codex_source/codex-rs/core/src/session/turn_input.rs#L1245)。此时没有队列删除和持久化用户消息的共同事务。
- [原生 TUI 的输入策略](../codex_source/codex-rs/tui/src/app_server_session/user_message_submission.rs#L218)可在特定竞争下改投新的活动回合。AgentApp 用户明确选定原回合，不能照搬这项客户端策略。

### GameSproutCodex 扩展与 AgentApp 接入

[队列启动处理器](../codex_source/codex-rs/app-server/src/request_processors/thread_queue_processor.rs#L218)区分自动模式和手动准入。AgentApp 使用自动模式。中断后的「启动待发」只传 `threadId` 与 `queuedSubmissionId`。客户端核对已选线程、空闲状态与当前队首，不传 `turn`，不重建用户输入或覆盖线程权限。若队首或会话发生变化，应重新核对。该操作只启动新回合。

**中断后的冷恢复**　内核可能把缺少终态的历史回合标成 `interrupted`。仅凭该状态不足以恢复带待发项的完全访问会话。工作台要求本机曾请求中断并收到对应活动回合的中断终态，保存的原授权仍有效。未加载的根线程还须通过 `thread/turns/list` 核对最新回合 ID、状态和有效的 `completedAt`，并确认待发队列未变。核对失败时保留待发项，提示先撤回再重新打开。中断凭据不能用于启动另一回合或证明任意消息已经送达。

内核另外提供手动准入模式。[claim_manual](../codex_source/codex-rs/ext/queue/src/service.rs#L543)要求唯一手动项及匹配的客户端消息 ID，先删除再调用 Core，目标仍是空闲启动。该机制不能把自动队列项原子转成引导。

[协议适配器](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp)复查项目、服务指纹和待核权限。断线时退回在途请求，不补发。[会话输入](../AgentApp/Modules/SessionModule/SessionInput.cpp)负责核实当前项目和目录、可直接输入的根线程及权限。普通发送和直接引导各自分配新用户消息 ID，转引导保留原消息 ID。只有引导要求原活动回合的 `expectedTurnId`。

## 不确定结果如何处理

[恢复记录](../AgentApp/Modules/SessionModule/SteerRecovery.cpp)按项目、路径与映射身份、线程隔离。提交前保存，写入失败停止操作。它只能用于查证和取回，不能驱动自动派发。

能归属到线程的坏记录按原值保留，只暂停该线程的发送和引导，不允许将损坏的输入再送入编辑器。若文件整体或记录归属无法核对，则暂停所有会话的发送和引导。

| 时序 | 当前判断和处理 |
|---|---|
| 普通发送后尚未收到确切答复 | `submission` 保管原输入。按线程、`clientUserMessageId`、正文和技能核对原生队列或用户消息。不同 ID 的相同正文不能消除未决记录 |
| 入队后立即被内核消费 | 队列中可能查不到该项。核实返回的 `queuedSubmission` 或原生 `userMessage.clientId`，不重发。消息已受理不能证明工作完成 |
| 中断后队列非空 | 保留待发顺序。用户可撤回或启动队首。删除和归档会话前，必须核对未加载根线程和后代的队列，有待发或无法查证时不操作 |
| 最后复查发现目标变化、重复、缺失或无法完整还原 | 不删除、不引导。复查后又发生同 ID 编辑时，现有删除接口仍可能撤出更新后的版本 |
| 自动消费或另一方先移除，返回 `deleted=false` | 未取得该项，不发引导。不能据此推断已执行 |
| 删除结果未知 | `unknown`。重读队列，原生条目、消息 ID 与输入均相符时可消除撤回疑问。单凭条目消失无法判断去向 |
| 删除成功，但回合变化、权限失效或引导未确认 | `withdrawn` 只证明撤回。保留原输入供核对，不转交其他回合 |
| 直接引导明确被拒 | 保留原稿与技能，不覆盖后来编辑的草稿 |
| 直接引导断线，结果未知 | `direct` 没有队列项。匹配本次提交的持久记录保管原稿，可在原会话取回。只核对原回合，不能从空队列推断成功 |
| 受理先到或用户消息先到 | `steerConfirming` 期间等待原生用户消息。按线程、回合、`clientId`、正文和技能匹配，忽略迟到或同文不同身份的回执。用户消息可证明输入已记录，不能证明任务已完成 |

## 后续决策选项

| 方案 | 能保证什么 | 成本与局限 |
|---|---|---|
| **本轮采用现有原生接口** | 新输入绕开撤回路径。选中待发项使用原生回执及恢复记录 | 无内核发布成本。保留两步之间的时间窗口，极端情况下用户需手动核对 |
| 由内核在单次操作内复查并提交 | 可复用每线程互斥、原生队列及 Core 的回合检查，减少同进程内的竞争 | 中等。须改内核与协议、更新生成物和配套包。仅加锁或合并调用仍不能覆盖崩溃 |
| 由内核保证跨重启的唯一归属 | 目标是在原队列与指定回合之间保留唯一、可查询的处理决定 | 高。涉及队列存储、活动任务接收、历史记录、重启对账和多客户端协调，需单独设计与发布 |

若将来要求跨重启保证，建议先确定保证终点是“内核持久接收”还是“模型已见”。前者可在原生存储中对同一队列项及其内容版本做条件认领，使自动消费和转引导最多一方取得处理权。还须在原回合接收端按同一原生身份去重，保存可查询结果，区分明确未接收和结果未知。明确未接收时才允许保留原队列顺序。未知时不得同时恢复排队和补发引导。后者还需要推理侧的可核验证据，仅凭用户消息或队列记录无法承诺。

先删后交会遇到输入丢失，先交后删会遇到再次自动执行。客户端锁、定时复读、重试或复制一套队列都不能解决这两类崩溃窗口。本轮不新增这类机制。

## 可复核证据

- 原生测试见[活动回合、队列及中断](../codex_source/codex-rs/app-server/tests/suite/v2/thread_queue.rs#L839)和[引导](../codex_source/codex-rs/app-server/tests/suite/v2/turn_steer.rs)。客户端入口见[配套内核回环测试](../AgentApp/Tests/NativeAppServerTests.py)、[会话恢复测试](../AgentApp/Tests/CheckSession.py)及[离屏交互](../AgentApp/Tests/UiReplayView.cpp)。
- 若将来改内核，至少应验证同 ID 改写、同文不同项、自动消费抢先、两个客户端同时选择、回合切换、受理后未记录即退出、删除与受理的回执分别丢失、重启后迟到通知。对每项核对原生队列、原回合历史及实际提交次数，不能只检查 UI 或 RPC 成功。
