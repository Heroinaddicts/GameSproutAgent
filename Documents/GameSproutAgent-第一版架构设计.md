# GameSproutAgent 第一版架构设计

第一版的目标是 **Qt 个人开发客户端 + 共享 Qwen 推理服务**。每位开发者在自己的电脑创建项目、管理会话、编辑文件和执行测试，多个客户端共用模型服务器。一个人的会话可以由主 Agent 委派多个子 Agent。团队成员之间的自动派单、跨会话依赖、合并及 CI/CD 编排留给后续 AI 工作流分支。

截至 2026-12-03，仓库已实现 Qt 主窗体、停靠面板、插件宿主和本机 Strata 部署。项目与会话、Codex 客户端适配、个人 SDD 和多客户端模型网关属于后续交付项。本文使用的子模块基线为 Codex `8b95df2a1e` 和 Foundation `47eeb13`。构建步骤和验证记录见[插件开发规范](AgentApp插件开发规范.md)和[AgentApp 开发日志](AgentApp开发日志.md)。

## 1. 第一版目标部署与调用关系

```mermaid
flowchart LR
    subgraph A["开发者 A 的电脑"]
        HOST["AgentApp 主窗体<br/>Qt 停靠布局"] --- UI["业务 Views<br/>项目、会话、规格、审批"]
        UI <--> M["业务 Modules<br/>项目绑定、Codex 适配、个人 SDD"]
        M <--> CS["本地 Codex app-server<br/>会话、上下文、主 Agent 与子 Agent、工具调度"]
        CS <--> EX["本机工具<br/>文件、补丁、命令、可选 MCP 浏览器"]
        EX <--> W["个人工作区"]
        CS <--> H["Codex 会话存储"]
        M <--> S["本地任务与验收记录"]
    end
    B["开发者 B 的电脑<br/>同构客户端和独立工作区"]
    CS <-->|"Responses 请求和流式事件"| G["模型网关<br/>鉴权、排队、取消、计量"]
    B <-->|"各自的客户端凭据"| G
    G <--> Q["Strata / 常驻 Qwen"]
```

以“修复一项测试”为例，Qt 将用户操作交给本地 Module，Module 通过 app-server 开始一轮执行。Codex 组织上下文，经网关请求 Qwen；模型提出命令调用后，Codex 按本地权限运行测试，将结果加入下一次推理。需要审批时，Qt 显示请求并将决定传回。命令在开发者电脑执行，模型服务器接收推理所需的提示、代码片段和工具结果。

## 2. 哪些已有，哪些需要开发

| 部分 | 当前实现 | 后续工作与依据 |
|---|---|---|
| C++ 宿主与 Foundation | Launcher 创建 `QApplication` 和 `QMainWindow`，初始化 Foundation，装载插件，并在 Qt 主线程依次更新 Foundation、Module、View。Windows ARM64 的 Debug 和 Release 各自使用匹配的 Foundation SDK。 | 各业务组件通过 Launcher 的公开 API 接入宿主。见[工程入口](../AgentApp/CMakeLists.txt)、[启动顺序](../AgentApp/Launcher/main.cpp)和[插件 API](../AgentApp/Launcher/AgentLauncherApi.h)。 |
| Qt 主窗体及停靠 | 主窗体管理原生 `QDockWidget` 和“视图”菜单。View 提供内容控件和稳定的面板 ID，关闭面板后可从菜单重新打开。`HierarchyUI` 是当前随宿主构建的空面板。 | 项目、会话、审批和规格分别由业务 View 呈现。数据、命令和事件放入对应 Module。见[停靠管理](../AgentApp/Launcher/AgentMainWindow.cpp)和[HierarchyUI](../AgentApp/Views/HierarchyUI)。 |
| Codex 执行层 | 上游 Rust 源码以子模块固定版本。Qt 工程当前链接 Qt Widgets 和 Foundation，由 C++ 宿主驱动本地插件。 | 计划由每台开发机的适配 Module 管理本机 app-server 进程，用 `QProcess` 异步收发 stdio 消息。项目、会话、审批等协议集中适配。见[协议定义](../codex_source/codex-rs/app-server-protocol/src/protocol/common.rs)。 |
| 推理服务 | Strata 配置默认监听 `127.0.0.1:8081`，启动时加载模型，关闭空闲卸载。部署日志记录了回环地址上的 Chat Completions 和 Responses 验证。 | 计划在 Strata 前增加可鉴权、排队、取消和计量的网关，每台开发机通过自己的凭据连接。见[Strata 配置](../deps/strata-profile.json)和[部署记录](../deps/部署日志.md)。 |

Windows ARM64 的 Debug 和 Release 均通过四项 CTest，覆盖宿主更新、按钮触发 Module 命令并更新 View、停靠面板的关闭与重开、插件启动回滚及 ABI 不匹配。生成器另经过独立与聚合构建验证，覆盖源码在 Visual Studio 工程中的实际分组以及从 `Logic/Module`、`Logic/View` 加载 DLL。[生命周期检查](../AgentApp/Tests/CheckPlugins.cmake)

### Codex 源码复用层次

| 上游层次 | 在第一版中的作用 |
|---|---|
| app-server 与 app-server-protocol | 桌面端调用 `initialize`、`thread/start` 或 `thread/resume`、`turn/start` 等方法，并消费异步事件。协议的数据结构留在 Qt 适配层。[协议入口](../codex_source/codex-rs/app-server-protocol/src/protocol/common.rs) |
| core 与模型客户端 | 执行循环组装上下文、调用模型、处理返回的工具调用，并将执行结果送入后续推理。模型传输层处理 Responses 请求与流式事件。[回合执行](../codex_source/codex-rs/core/src/session/turn.rs) · [模型 API](../codex_source/codex-rs/codex-api/src) |
| tools、执行与 MCP | 根据工具类型调用本机命令、补丁或已配置的 MCP 服务。Qt 接收审批请求、展示结果，并把用户决定传回本机 Codex。[工具层](../codex_source/codex-rs/tools) · [补丁执行](../codex_source/codex-rs/apply-patch) · [MCP 客户端](../codex_source/codex-rs/rmcp-client) |
| thread-store 与 rollout | 对接会话历史、恢复和本机存储。产品层保存项目绑定、任务、规格和验收证据，通过会话标识关联两类记录。[会话存储](../codex_source/codex-rs/thread-store/src) · [执行记录](../codex_source/codex-rs/rollout) |

### 插件调用规则

Module 持有业务状态，公开命令、只读快照和事件。View 管理控件、交互和展示。规划中的会话页在释放时退订，用户通过独立的取消操作中断任务。当前宿主先检查插件 ABI 版本 `3`，加载并登记所有插件，再按阶段派发生命周期。启动和更新阶段均先 Module、后 View，同类按名称排序。

| 阶段 | 调用规则 |
|---|---|
| `BeforeInitialize`、`Initialize` | 前者查找公开接口、登记阶段回调；后者创建各自资源。一个接口可查到时，对应插件仍可能在等待初始化。 |
| `Launch`、`LaunchFinished` | 先订阅事件，再读取初始快照。完整首屏等所有插件完成 Launch 后建立。 |
| `Update`、`Release` | 每轮按 Foundation、Module、View 更新。退出时先逆序释放 View，再逆序释放 Module，最后释放 Foundation 并卸载 DLL。 |

## 3. 项目、会话、主 Agent 和执行 Agent

| 对象 | 谁负责 | 持久身份与行为 |
|---|---|---|
| 个人项目 | 项目 Module | 维护本地工作区与 Codex 项目的绑定。已锁定版本支持多根目录的 Project，`project/create` 和 `thread/start.projectId` 属实验协议，集中在适配层处理。项目归属和文件写入权限分别校验。 |
| 会话与回合 | Codex app-server | 一个用户会话关联一个可恢复的主 `threadId`。一次 `turn` 可以往返模型多次，也可包含本地工具操作。UI 关闭后重开，按 thread、turn、item 身份向 app-server 对账。 |
| 主 Agent | Codex 执行循环 + Qwen | 对当前会话结果负责。按需拆任务、选择上下文、判断依赖、验收或返工。简单任务直接执行。 |
| 子 Agent | Codex 的子 Agent 机制；任务 Module 保存业务关联 | 一次承接一个可独立验收的结果。每次委派关联任务 ID、父会话、子 Agent 标识和规格版本；确认所用 Codex 构建已启用所需能力。 |

**派单至少包含**目标、允许修改的范围、必要输入和完成条件。子 Agent 返回产物或变更位置、实际验证、未确认项。主 Agent 决定是否接受，程序持久化任务状态。并行写入按文件范围或独立 worktree 隔离。多个子 Agent 可同时检索和测试，等待推理的任务让出本机执行线程。

**上下文按次预算。** 首版提供子 Agent 的 8K、16K、32K、64K 档，主 Agent 按任务使用更大预算；当前服务配置的总窗口上限为 131072 token。每次请求都计算系统指令、工具描述、历史和输入，并预留输出空间。超预算时先裁剪无关工具输出或压缩历史，再提交请求；降档对下一次生成生效。主 Agent 保存决策、约束、证据索引，按需读取原文。256K 作为未来服务能力，启用前要验证整条链路的容量和长输入延迟。

## 4. 让个人 SDD 进入执行流程

规格及其验收条件随项目代码进入 Git。个人任务记录保存规格版本、条件 ID、关联会话、工作区版本、实现变更和测试证据。聊天历史由 Codex 管理，规格和验收记录在会话恢复后仍能独立读取。

1. 开发者在 Qt 中选择或创建一份规格，用可验证的行为描述验收条件。主 Agent 根据选中的规格拆分任务。
2. 主 Agent 或子 Agent 通过项目工具领取任务、提交变更和证据。可以用本地 MCP 暴露这些操作；同一套业务校验也供 Qt 使用。
3. SDD Module 核对规格版本和证据。自动测试记录命令、退出码、被测提交或工作区差异，以及日志位置；人工验收记录确认人和结论。缺少所需证据时，任务保持“待验收”。
4. 验收条件发生变更时，把依赖该条件的既有结果标成“需复验”。保留旧记录，便于说明哪次修改使先前结果失效。

例如规格要求“取消 A 的排队请求后，B 仍能生成”。只有 A 的取消结果和 B 正常结束的记录齐全，才能通过这一条件。模型的文字总结可以作为说明，验收状态由 SDD Module 更新。

## 5. 工具与浏览器边界

| 操作 | 执行位置 | 客户端职责 |
|---|---|---|
| 命令、编译、测试、应用补丁 | 本机 Codex 工具与沙箱 | 展示命令、差异、结果；按策略处理审批。 |
| 网页操作与验证 | 可选的本机浏览器 MCP，例如 Playwright MCP | Codex 调 MCP；Qt 展示进度和证据。两台开发机各自使用独立浏览器会话。 |
| 操作 Qt 当前页面 | Qt 客户端 | 只有应用专属动作才注册为客户端工具。需让用户和 Agent 共享同一个内嵌页面时，再配置 Qt WebEngine 和标签页桥接。 |

Codex 源码含[浏览器策略](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/browser_use_config.rs)和[工具回调协议](../codex_source/codex-rs/app-server-protocol/src/protocol/common.rs)。编译 app-server 后仍须为浏览器操作配置实际执行端。

## 6. 共享 Qwen 与可观察状态

首版网关建成后，客户端通过受鉴权的网关访问 Responses 接口。网关按开发者公平排队，转发流式结果，将取消绑定到原请求。Strata 沿用单推理槽和空闲常驻配置。排队取消应立即移除等待项，生成中取消需要验证上游释放推理槽。客户端断线后，以请求状态和明确的取消操作区分“停止显示”和“中断任务”。

Qt 分别显示模型排队、生成、工具执行、等待审批和等待验收。模型排队状态由网关提供请求 ID 和状态查询或事件通道；Codex 工具及回合状态由 app-server 提供。客户端不能只凭长时间没有 token 就判断请求正在排队。网关记录计量和时延，默认日志只保存请求元数据，项目、会话历史和源码的权威副本在开发者机器上。

## 7. 实施顺序与可重复验收

| 阶段 | 可交付结果 | 通过条件 |
|---|---|---|
| 1. 个人桌面闭环 | Qt 项目页、会话页、本机 app-server、可配置 provider | 新建项目、创建两个会话、从其中一个执行真实工作区命令，完成审批与一次补丁操作；重开客户端按原 threadId 恢复，无重复消息。先用现有本机 Strata 验证 Responses 流和工具往返。 |
| 2. 两台电脑共享推理 | 带鉴权和公平排队的网关 | A、B 在不同工作区同时提交；分别覆盖等待时取消和生成中取消，另一端继续；返回结果只进入发起会话，工具只修改本机文件。 |
| 3. 单会话内委派 | 主 Agent、单目标子任务、上下文预算和恢复 | 一个子 Agent 只读定位调用方，另一个运行指定测试。结果带证据回到主会话；超预算请求在发送前得到处理；中途重启后，已交付任务不会重复派发。 |
| 4. 个人规格验收 | 规格视图、任务工具、验收状态与证据 | 用两个明确的验收条件完成一次修改；缺一项证据不能整体通过。变更其中一项条件，仅关联结果进入复验。 |

独立浏览器 MCP 可用一个本地测试页面单独验收：打开页面、点击按钮、读取结果并回传证据。它可随后接入上述流程。多个开发者之间的自动需求投递、团队共享项目状态、跨仓集成和 CI/CD 属后续分支。
