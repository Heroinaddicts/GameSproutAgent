# GameSproutAgent 第一版架构设计

> **历史设计**　本文保留第一版的部署假设、阶段计划及当时的验证记录。维护当前版本请先读[AgentApp 当前架构](AgentApp当前架构.md)。下文的共享 Qwen 部署、按角色设置窗口、12 个 View 和 17 个 Module 属于当时的设计范围。当前模型配置、会话职责和签收条件以[原生开发流程](AgentApp原生开发流程.md)为准。

第一版的目标是 **Qt 个人开发客户端 + 共享 Qwen 推理服务**。新建项目时，客户端自动建立一个主会话。开发者在其下配置长期负责具体目录的子会话。每个会话的主 Agent 可以调度自己的子 Agent。Editor 会话可以向 Runtime 会话提接口需求。不同开发者只共享模型服务器，各自在自己的电脑保存项目、执行工具和验收。跨人的派单、合并和 CI/CD 编排留给后续 AI 工作流分支。

阶段 A 实现 Qt 主窗体、项目和多会话对话。阶段 B 接入项目分析、命令审批和主子 Agent 委派。阶段 C1 支持同一项目内的请求交接、持久收件和交付附件快照。阶段 C2 将主会话派单、自动接单、执行和验收接入项目级调度，并按 Agent 身份分别配置上下文。现有 7 个业务 View 和 11 个业务 Module，其中 `ProjectExecutionModule` 统一管理项目执行位。计入后续阶段，第 7 至 9 节规划 12 个 View 和 17 个 Module。本文使用的子模块基线为 Codex `8b95df2a1e` 和 Foundation `47eeb13`。[插件开发规范](AgentApp插件开发规范.md) · [AgentApp 开发日志](AgentApp开发日志.md)

## 1. 第一版目标部署与调用关系

```mermaid
flowchart LR
    subgraph A["开发者 A 的电脑"]
        HOST["AgentApp 主窗体<br/>Qt 停靠布局"] --- UI["业务 Views<br/>会话树、协作详情、规格、审批"]
        UI <--> M["业务 Modules<br/>任务、跨会话请求、预算、个人 SDD"]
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
| Qt 主窗体及停靠 | 主窗体管理原生 `QDockWidget` 和“视图”菜单。View 提供内容控件和稳定的面板 ID，关闭面板后可从菜单重新打开。`ProjectUI` 和 `HierarchyUI` 提供左侧停靠面板，`SessionUI` 挂载唯一的中央对话页。 | 项目、会话、审批和规格分别由业务 View 呈现。数据、命令和事件放入对应 Module。见[停靠管理](../AgentApp/Launcher/AgentMainWindow.cpp)和[HierarchyUI](../AgentApp/Views/HierarchyUI)。 |
| Codex 执行层 | Qt 通过 stdio 连接本机 Codex app-server。子模块固定 [GameSproutCodex](../codex_source/GAMESPROUT.md) 的提交。可执行文件按显式覆盖、[应用配套版本](../AgentApp/Tools/Codex/README.md)、系统安装的顺序解析。仅当配套目录不存在时查找系统版本。 | 项目 MCP 提供结构化文件读取和子任务委派。主 Agent 和测试子 Agent 可调用 Codex 原生终端。Qwen 根据项目文件选择工具链，Codex 处理命令执行和审批，Qt 展示原始命令、实际输出和退出码。见[适配器](../AgentApp/Modules/CodexAdapterModule)和[协议定义](../codex_source/codex-rs/app-server-protocol/src/protocol/common.rs)。 |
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

Module 持有业务状态，公开命令、只读快照和事件。View 管理控件、交互和展示。会话页在释放时退订，用户通过独立的取消操作中断任务。当前宿主先检查插件 ABI 版本 `15`，加载并登记所有插件，再按阶段派发生命周期。启动和更新阶段均先 Module、后 View，同类按名称排序。

| 阶段 | 调用规则 |
|---|---|
| `BeforeInitialize`、`Initialize` | 前者查找公开接口、登记阶段回调；后者创建各自资源。一个接口可查到时，对应插件仍可能在等待初始化。 |
| `Launch`、`LaunchFinished` | 先订阅事件，再读取初始快照。完整首屏等所有插件完成 Launch 后建立。 |
| `Update`、`Release` | 每轮按 Foundation、Module、View 更新。退出时先逆序释放 View，再逆序释放 Module，最后释放 Foundation 并卸载 DLL。 |

## 3. 项目、会话、主 Agent 和执行 Agent

| 对象 | 谁负责 | 持久身份与行为 |
|---|---|---|
| 个人项目 | 项目 Module | 维护本地工作区与 Codex 项目的绑定。已锁定版本支持多根目录的 Project，`project/create` 和 `thread/start.projectId` 属实验协议，集中在适配层处理。项目归属和文件写入权限分别校验。 |
| 项目主会话与职责子会话 | SessionModule 保存父会话、职责和目录 | 新建项目自动选中唯一的项目主会话，工作目录为项目根。子会话由用户命名并绑定一个或多个项目内目录，空闲时可编辑。宿主把本项目可调用的会话、职责和目录随每次模型请求提供给会话主 Agent，并将对端 ID 填入派单函数的参数定义。 |
| 会话与回合 | SessionModule 管产品会话，Codex app-server 管执行历史 | 一个产品会话关联一个可恢复的主 `threadId`。一次 `turn` 可以往返模型多次，也可包含本地工具操作。UI 关闭后重开，按 thread、turn、item 身份向 app-server 对账。 |
| 主 Agent | Codex 执行循环 + Qwen | 对当前会话结果负责。按需拆任务、选择上下文、判断依赖、验收或返工。简单任务直接执行。 |
| 子 Agent | 主 Agent 调用项目 MCP 的 `delegate_tasks`。适配器为每项任务启动独立 Codex thread 和 turn | B3 每批 1 至 4 项，分别携带目标、范围、输入、完成条件、类型及预算。任务 Module 保存父会话、父 thread、父 turn 和工具调用，运行 Module 保存子 thread、子 turn、执行状态和结果。规格版本关联在阶段 D 接入。 |

以本机 GameSprout 为例，子会话可以按下表配置。

| 会话名称 | 长期职责示例 | 项目相对目录 |
|---|---|---|
| Runtime | 维护运行时资源接口与生命周期 | `GameSproutRuntime/` |
| GRHI | 维护图形硬件抽象与后端 | `GRHI/` |
| Editor | 开发编辑器窗口和工具 | `GameSproutEditor/` |
| Foundation（GoEngine-Services 示例） | 维护基础库实现、公开接口和测试 | 默认 `GFoundation/`，另负责 `GFoundationApi/`、`GFoundationTests/` |

各会话保存自己的对话、职责目录和审批模式。主会话通过协作工具查询分工和处理请求。子会话保存有序的项目相对目录列表，首项是命令的默认工作目录。临时子 Agent 继承所属会话的目录集合。项目文件工具默认在首项目录查找，传入 `root` 可指定其他已绑定目录。同名文件由所选目录区分。协作交付也可选择职责目录，或显式以项目根为基准指定项目相对路径。Qt 表单和双方看到的历史清单统一使用项目根相对路径，方便引用同一个文件。主会话给职责会话派单后由 SessionModule 自动唤醒。并行写入隔离仍在后续计划内。

**派单至少包含**目标、允许修改的范围、必要输入和完成条件。子 Agent 返回产物或变更位置、实际验证、未确认项。主 Agent 决定是否接受，程序持久化任务状态。并行模式下多个子 Agent 可同时检索和测试。现阶段由项目负责人分配职责目录，后续计划增加写入范围冲突检查和独立 worktree。

每个 Agent 单独保存上下文预算。主 Agent 保持连续对话，临时子 Agent 从任务书开始工作，再把结果和工具证据交回父 Agent。当前本地 Strata 提供 128K 总窗口，256K 留待服务和执行链验证。各角色的默认值、设置入口及超限处理见[第 8.2 节](#agent-context-budget)。

## 4. 让个人 SDD 进入执行流程

规格及其验收条件随项目代码进入 Git。个人任务记录保存规格版本、条件 ID、关联会话、工作区版本、实现变更和测试证据。聊天历史由 Codex 管理，规格和验收记录在会话恢复后仍能独立读取。

1. 开发者在 Qt 中选择或创建一份规格，用可验证的行为描述验收条件。主 Agent 根据选中的规格拆分任务。
2. 主 Agent 或子 Agent 通过项目工具领取任务、提交变更和证据。可以用本地 MCP 暴露这些操作；同一套业务校验也供 Qt 使用。
3. SpecModule 提供规格版本和验收条件，VerificationModule 核对证据。自动测试记录命令、退出码、被测提交或工作区差异，以及日志位置；人工验收记录确认人和结论。缺少所需证据时，任务保持“待验收”。
4. 验收条件发生变更时，把依赖该条件的既有结果标成“需复验”。保留旧记录，便于说明哪次修改使先前结果失效。

例如规格要求“取消 A 的排队请求后，B 仍能生成”。只有 A 的取消结果和 B 正常结束的记录齐全，才能通过这一条件。模型的文字总结可以作为说明，条件的验收结论由 VerificationModule 更新。

## 5. 工具与浏览器边界

| 操作 | 执行位置 | 客户端职责 |
|---|---|---|
| 命令、编译、测试、应用补丁 | 本机 Codex 工具与沙箱 | 展示命令、差异、结果；按策略处理审批。 |
| 网页操作与验证 | 可选的本机浏览器 MCP，例如 Playwright MCP | Codex 调 MCP；Qt 展示进度和证据。两台开发机各自使用独立浏览器会话。 |
| 操作 Qt 当前页面 | Qt 客户端 | 只有应用专属动作才注册为客户端工具。需让用户和 Agent 共享同一个内嵌页面时，再配置 Qt WebEngine 和标签页桥接。 |

Codex 源码含[浏览器策略](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/browser_use_config.rs)和[工具回调协议](../codex_source/codex-rs/app-server-protocol/src/protocol/common.rs)。编译 app-server 后仍须为浏览器操作配置实际执行端。

### 本机终端与工具链

1. Qwen 根据当前项目的清单、用户目标及工具返回选择下一步。构建 Rust 使用本机 Cargo，构建 CMake 项目使用本机 CMake 和编译器。各语言共用一个终端入口。项目读取类子 Agent 只取得项目读取工具，测试类子 Agent 的终端命令归到其父会话。
2. Codex 发起命令审批时，适配器核对连接、thread、turn 和 item。ApprovalUI 显示申请者、实际命令和工作目录，用户的决定送回原请求。ConsoleUI 从同一份执行记录显示输出及退出码。一次命令的多次审批可以区分，客户端重启后历史决定可以查阅。
3. 每个会话单独保存审批模式，默认为“请求批准”。普通项目内命令可以直接运行，工作区外写入或网络访问按策略申请。“帮我批准”将需审核的操作交给 Codex 的自动审批审查器，使用本机 Qwen；有风险时可询问用户或阻止执行。“完全访问权限”使用当前系统账户可用的文件与网络。用户在空闲时切换模式，适配器核对 Codex 返回的实际策略再发送下一条消息。读取子任务固定只读，测试子任务沿用派单回合的模式。
4. 使用额外工具链时，可在客户端数据目录的 `toolchain-paths.txt` 逐行填写现有工具的绝对目录，下次启动客户端后生效。这些目录追加到 Codex 子进程的 PATH。能够运行具体工程还取决于编译器、SDK、依赖和该工程的构建说明。

## 6. 共享 Qwen 与可观察状态

首版网关建成后，客户端通过受鉴权的网关访问 Responses 接口。网关按开发者公平排队，转发流式结果，将取消绑定到原请求。Strata 沿用单推理槽和空闲常驻配置。排队取消应立即移除等待项，生成中取消需要验证上游释放推理槽。客户端断线后，以请求状态和明确的取消操作区分“停止显示”和“中断任务”。

Qt 分别显示模型排队、生成、工具执行、等待审批和等待验收。模型排队状态由网关提供请求 ID 和状态查询或事件通道；Codex 工具及回合状态由 app-server 提供。客户端不能只凭长时间没有 token 就判断请求正在排队。网关记录计量和时延，默认日志只保存请求元数据，项目、会话历史和源码的权威副本在开发者机器上。

## 7. 桌面端的 12 个业务 View

以下名称是建议的工程名。一个 View 可以贡献多个控件或面板，同一位置也可以切换多个 View。阶段 A 至 E 的验收见第 9 节。

| View | 位置与用户操作 | 读取的数据、命令去向 | 首次交付 |
|---|---|---|---|
| `ProjectUI` | 启动页。新建或打开项目、选择工作区、进入已有项目。 | ProjectModule 管项目，WorkspaceModule 校验目录和绑定。打开项目后由会话树接手导航。 | A |
| `HierarchyUI` | 左侧常驻。展示项目、项目主会话、职责子会话，以及各会话去执行任务的主 Agent 和子 Agent。可连续添加子会话和编辑分工。会话折叠后仍显示当前工作及发出、收到的依赖编号。 | 读 SessionModule 的活动快照。选择会话定位中间对话，选择 Agent 定位检查器，选择请求编号打开协作详情。 | A 显示会话，B 加 Agent，C 加依赖 |
| `SessionUI` | 中央会话页。输入、流式回答、恢复会话、中断当前回合，查看本轮上下文预算。 | SessionModule 路由对话操作，AgentRunModule 提供执行状态，ContextBudgetModule 提供预算；原始历史来自 Codex。 | A，B 补预算 |
| `AgentInspectorUI` | 右侧。点选任一主、子 Agent，查看目标、允许修改的范围、当前步骤、关联文件、阻塞原因和证据。 | 按任务及执行尝试关联 AgentTaskModule、AgentRunModule、ContextBudgetModule；从工具调用、差异和验收项跳转到对应 View。 | B，C/D 补交付与证据 |
| `CollaborationUI` | 右侧看一张请求的双方、条件、版本和签收；底部按时间查看往来。在此接单、退回或签收。两个位置共享请求编号。 | CollaborationModule 提供请求详情和时间线，AgentTaskModule 提供双方关联任务。左树可以直接打开指定请求。 | C |
| `ChangesUI` | 变更页。按任务或执行尝试查看文件和 diff，对比交付版本与当前工作区。 | ChangeSetModule 提供固定版本的差异，WorkspaceModule 提供当前基线。归属不明的手工变更单独标示。 | C |
| `ConsoleUI` | 底部控制台。按 Agent 和调用筛选命令、工作目录、输出、退出码，定位失败步骤。 | B2 命令的审批、输出与退出状态共用 ApprovalModule 的一份记录，控制台按当前会话展示。ToolRunModule 保留只读文件工具记录。后续按 Agent 筛选。 | B |
| `SpecUI` | 规格页。编辑或选择规格版本、验收条件，并将任务绑定到具体条件。 | SpecModule 保存版本与条件，AgentTaskModule 保存任务关联。 | D |
| `VerificationUI` | 验收页。逐项显示缺失、通过、失败或需复验的证据。可发起指定测试、提交人工结论。 | VerificationModule 判定条件，ToolRunModule 提供执行记录，ChangeSetModule 提供被测版本。 | D |
| `ApprovalUI` | 审批面板。列出哪个项目、会话、Agent 正在申请哪项权限，允许或拒绝指定请求。 | ApprovalModule 校验范围并提交决定，Codex 确认结果。关闭面板后请求继续待处理。 | B |
| `SettingsUI` | 设置页。配置模型服务、预算默认值、工具与审批策略，查看实际生效的设置和连接结果。 | SettingsModule 保存配置，ContextBudgetModule 计算有效预算，CodexAdapterModule 与 ModelServiceModule 报告各自连接状态。 | A，按阶段增加设置 |
| `StatusBarUI` | 主窗体状态栏。显示当前工作区和分支、服务连接状态、关联请求的排队或生成状态。 | WorkspaceModule 与 ModelServiceModule 提供状态；无法关联请求时显示“等待模型，阶段未知”。 | E |

### 左树怎样表达协作和当前工作

以下是阶段 C2 的目标示例。每行活动取自最近可核实的事件。主 Agent 的计划摘要和实际运行的命令分别标明来源。

~~~text
GameSprout
└─ 项目主会话    项目根目录 · 统筹项目
   ├─ 主 Agent   查询项目分工
   ├─ Editor     GameSproutEditor · 等 Runtime 交付 #17
   │  └─ 主 Agent   已派发面板适配
   │     ├─ 调用点检查   已完成 · 找到 3 处调用
   │     └─ 面板适配     等待依赖 #17
   ├─ Runtime    GameSproutRuntime · 处理来自 Editor 的 #17
   │  └─ 主 Agent   修改资源查询接口
   │     └─ 接口测试     运行 RuntimeTests
   ├─ Foundation  Foundation
   └─ GRHI        GRHI
~~~

点击会话名，左侧展开该会话并在中央打开对话。只点展开箭头可对照多个会话，中央位置保持原状。点击 Agent，左树保留父子路径，右侧切换到该 Agent。点击任一端的 `#17` 都打开同一张请求，可跳到对方会话或具体任务。请求很多时行内显示数量和当前阻塞项，全部请求在协作详情查看。树的展开、筛选和当前选中项属于 UI 状态。

## 8. 17 个业务 Module 与状态归属

Module 通过公开接口接受命令、发布有版本的只读快照和事件。表中“维护”表示该 Module 有权改变这项产品记录。来自 Codex、Git 或网关的事实保留来源标识，应用可以重建本地索引。

| Module | 维护的对象与规则 | 命令、事件或消费方 | 首次交付 |
|---|---|---|---|
| `ProjectModule` | 个人项目身份、项目名、工作区绑定关系及串并行选项。项目内的主会话与子会话分工由 SessionModule 维护。 | 创建、打开项目，保存模式并通知项目调度器。 | A，C2 加模式选择 |
| `ProjectExecutionModule` | 各项目独立的 Agent 等待队列、在途执行位和断线核对状态。 | 普通对话、工单执行、验收和临时子 Agent 均经此模块排队、取得和释放执行位。父 Agent 在委派期间让位并排队恢复。 | C2 |
| `WorkspaceModule` | 工作目录、仓库、分支、worktree、任务可写范围和基线。并行写同一范围时排队或选择独立 worktree。 | 校验路径、分配写入范围、报告当前工作区版本。对未提交修改，基线需包含提交 ID 及工作树差异的内容标识。 | A 绑定，B/C 加写入隔离 |
| `SessionModule` | 产品会话与项目、主 thread 的绑定，会话名称、归档、恢复。提供会话活动查询，供左树与详情共用。 | 新建、打开、恢复会话。将领域事件汇成可重建的只读快照，保留阻塞任务和请求编号；原始对话向 Codex 读取。 | A |
| `AgentTaskModule` | 任务目标、父子任务、负责人、前置条件、派单、暂停和完成。维护每个会话的收件记录和可执行任务。 | 主 Agent 借助 Qwen 决定拆分和下一步；本模块校验、保存并调度。仅向可运行的目标 thread 送达工作；忙时入队，手动暂停时保留待办。 | B，C 加跨会话唤醒 |
| `AgentRunModule` | 实际运行的主子 Agent 关系、每次执行尝试，以及关联的 thread、turn 和可观测活动。 | 从适配器对账开始、运行、中断、结束和失败。重试同一任务创建新尝试。给左树与检查器提供“谁在做什么”。 | A 主回合，B 子 Agent |
| `ContextBudgetModule` | 按 Agent 身份保存目标窗口、线程绑定、使用量和最近一次预算检查结果。 | 为新 Agent 选择角色默认值或委派指定值。预算中继在请求发送前核算输入和输出预留，向会话页和检查器报告结果。 | B，C2 加按 Agent 配置 |
| `CollaborationModule` | 同一项目内的跨会话请求，含双方、关联任务、验收条件、交付版本、收件确认、签收或退回记录。 | 发起、接单、交付、签收、退回、撤回。保存需投递的事件，按编号和版本去重；将可解除的依赖通知 AgentTaskModule。 | C |
| `ToolRunModule` | 一次工具调用的身份、所属 Agent 和执行尝试、输入摘要、工作目录、输出引用、退出状态。 | 按调用 ID 合并 Codex 的流式事件，记录已有执行，避免重复启动命令。控制台和验证模块复用同一记录。 | B |
| `ChangeSetModule` | 某次任务交付的文件清单、基线和差异快照，以及可证实的任务归属。 | 从 WorkspaceModule 取基线，按版本保存并比较交付物，给协作和验收模块稳定引用。 | C |
| `ApprovalModule` | 待批请求的会话、回合、工具项、权限范围和最终处置。 | 接收用户决定并经适配器回传，重连时核对请求是否有效，避免重复批准。实际沙箱由 Codex 执行。 | B |
| `SpecModule` | 入 Git 的规格、规格版本、稳定的验收条件编号。 | 创建、修订和绑定条件，发布受影响的条件，供任务与验证模块使用。 | D |
| `VerificationModule` | 每个条件对应的规格版本、代码快照、证据、人工结论和复验状态。 | 核对相应版本的证据。所需条件通过后通知 AgentTaskModule；缺少证据或版本变化时保留未通过原因。 | D |
| `CodexAdapterModule` | 本机 app-server 进程、stdio 协议连接、能力协商、协议标识映射、断线恢复。 | 唯一封装启动或恢复 thread、开始或中断 turn、审批响应及协议事件的入口；向业务模块发布规范化事件。 | A |
| `ProjectToolsModule` | 供模型调用的项目工具定义、调用身份和结果映射。 | 将领取任务、提需求、交付变更、提交证据等工具交给对应 Module；Qt 与模型走同一套权限和状态校验。 | B 任务，C/D 加协作与验收 |
| `ModelServiceModule` | 桌面端所见的共享服务连接、可用窗口、按请求关联的队列和生成状态、取消结果与计量。 | 读取服务能力和网关事件，通知状态栏与预算模块。推理请求仍由 Codex 模型客户端发送，公平排队由服务端执行。 | A 连接，E 加请求状态 |
| `SettingsModule` | 用户设置、项目级覆盖、默认预算及工具策略的配置来源。敏感凭据交给系统凭据库，配置中只保存引用。 | 发布配置变更，列出有效值及来源。由各领域模块执行新设置及其生效时机。 | A |

### 8.1 谁负责每一类状态

| 界面希望回答的问题 | 事实来源 | 更新规则 |
|---|---|---|
| 哪个会话属于哪个项目？Agent 是谁派生的？ | SessionModule 管会话绑定。AgentTaskModule 从已认证的派单调用取父 thread。AgentRunModule 将它和 app-server 新建的子 thread 绑定。 | 一个项目会话有独立的根 thread。B3 的父子关系由本机派单记录确认，子任务名称相同也能区分。 |
| 这个任务在等谁？收到了什么？ | AgentTaskModule 管任务阻塞；CollaborationModule 管双方请求与交付版本。 | 一条依赖关联具体任务，可以阻塞 Editor 的面板适配，同时允许 Editor 的其他任务和 Runtime 的其他工作继续。 |
| 正在推理、运行测试，还是等用户批准？ | 模型阶段来自 ModelServiceModule，命令来自 ToolRunModule，审批来自 ApprovalModule，实际回合来自 AgentRunModule。 | 多个子任务可以同时处于不同状态。会话行显示活跃任务和阻塞数；无来源时显示未知或最后确认时间。 |
| 打开另一个面板或重启后，为什么两处状态一致？ | SessionModule 汇总只读活动快照，领域 Module 保有各自记录。 | UI 先订阅，后读带序号的快照，只应用更新的事件。重连先补快照，核对未完成执行、请求和审批，再恢复调度。 |
| 谁决定任务完成？ | VerificationModule 给出条件结论，AgentTaskModule 校验所需结论和交付确认。 | 中断 turn 由 AgentRunModule 跟踪；取消任务由 AgentTaskModule 处理；关闭 View 只解除显示或订阅。一次运行成功不能代替整项验收。 |

Codex 的本地消息板把访问者限定在同一棵 Agent 树。Editor 和 Runtime 各有独立根，应用层需要保存协作请求并向目标会话投递。执行历史可按 thread、turn、item 对账，完整对话继续使用 Codex 的存储。[线程关系字段](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/thread_data.rs) · [消息板的访问校验](../codex_source/codex-rs/agent-message-board-host/src/lib.rs)

<a id="agent-context-budget"></a>

### 8.2 Agent 上下文配置与恢复

**线程指令与项目身份**

| 信息 | 由谁提供、何时生效 |
|---|---|
| 基础指令 `baseInstructions` | 新建主 Agent 和子 Agent 时，Qt 省略这个字段。Codex 根据有效配置和模型选择基础指令。恢复旧线程时，Codex 也会考虑历史中保存的基础指令，升级前创建的线程可能继续沿用旧文本。 |
| 开发者指令 `developerInstructions` | Qt 按线程工作目录调用 `config/read`，保留有效配置中的 `developer_instructions`，再追加当前角色的工作规则。新线程使用合并后的规则。实测关闭并重启 app-server 后，恢复已有回合的旧线程仍可能复用历史中的开发者指令。 |
| 本轮项目资料 `additionalContext.gamesprout_session` | 每次开始回合时，Qt 从所属项目和会话读取项目 ID、项目名、职责、目录标签及实际工作根目录。项目主会话也可看到本项目的职责会话。子 Agent 使用所属会话的项目身份和本次绑定的工作目录。 |
| 命令执行环境 | Codex 提供实际工作目录和所选 Shell。Qt 从本地工具宿主取得系统显示名 `host_os` 和内核类型 `host_kernel`，在 Windows、macOS、Linux 都使用相同的绑定和转发流程。模型服务可以部署在另一台机器上。 |
| 每次推理请求的固定资料 | 打开、恢复线程及提交回合时，适配器向 ContextBudgetModule 绑定宿主系统、Codex 报告的 Shell、当前目录、授权工作根、项目及会话身份、Agent 身份和职责、沙箱和审批策略。职责会话采用配置的分工，委派子 Agent 采用本次任务的目标。自动审批 Agent 使用独立身份。预算中继按实际请求的线程重新取对应资料，在分词前附加到本次输入。工具续问和本地文本摘要后的请求使用同一入口。 |
| 本地模型的编辑能力 | 默认本机 Strata 上的 `qwen3.8-flash-next` 通过模型目录向会话主 Agent 声明原生 `apply_patch`。Codex 执行补丁并处理沙箱与审批。显式配置的模型目录优先。 |

例如，在 AgentApp 中打开 `GoEngine-Services`，给 `GFoundation` 会话分配两个目录，该会话及其子 Agent 的本轮资料就会带上 `GoEngine-Services` 和对应目录。字段名中的 `gamesprout` 是客户端的协议命名。核实某个源文件是否存在，仍要以该工作目录中的工具结果为依据。[线程启动与恢复](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp) · [项目资料组装](../AgentApp/Modules/CodexAdapterModule/CollaborationTools.cpp) · [Codex 的基础指令选择](../codex_source/codex-rs/core/src/session/mod.rs)

| Agent | 本机默认窗口 | 允许选择 | 身份和输入来源 |
|---|---:|---|---|
| 项目主会话的主 Agent | 64K | 服务默认、8K、16K、32K、64K、128K | 以项目主会话 ID 标识主 Agent，在自己的 Codex 线程内持续编排和验收 |
| 职责会话的主 Agent | 32K | 同上 | 以职责会话 ID 标识主 Agent，在独立线程中处理该会话对话和工单 |
| 临时只读子 Agent | 8K | 8K、16K、32K、64K | 以子任务 ID 标识，在新线程里按目标、范围、输入和验收条件读取项目 |
| 临时测试子 Agent | 16K | 8K、16K、32K、64K | 每项任务有自己的线程，可在职责目录内按执行策略调用项目终端 |
| 自动审批 Agent | 32K | 服务默认、8K、16K、32K、64K、128K | 按 `guardian/<父 Agent ID>` 单独计量。每次审批请求核对父线程、审核模型和本回合授权 |

在中央对话页的“主 Agent 窗口”调整该会话的主 Agent。点选左树中的主 Agent 或子 Agent 后，右侧检查器的“Agent 窗口”作用于当前选中的 Agent。启用自动审批或已有审批用量时，可在检查器单独查看“审批 Agent 窗口”。主 Agent 也可以在 `delegate_tasks` 的每个子任务中给出 `budget`，省略时按读或测试职责取值。设置变更从下一次模型请求生效，旧版按会话保存的窗口和已记录的用量会迁入对应主 Agent。[中央对话页](../AgentApp/Views/SessionUI/SessionUI.cpp) · [Agent 检查器](../AgentApp/Views/AgentInspectorUI/AgentInspectorUI.cpp) · [委派参数](../AgentApp/Modules/CodexAdapterModule/Delegation.cpp)

1K 为 1,024 token。选择固定档位时，本机中继读取 Strata 当前上限，与目标档位取较小值作为有效窗口。输出预留为有效窗口的四分之一，最多 4,096 token。输入包括指令、工具定义、历史和本轮材料。接近上限时先缩短较旧的工具输出并重新计数，连同输出预留和 8 token 余量仍超出窗口时，向该 Agent 返回明确错误。选择“服务默认”时由服务端决定窗口与输出限额。配置其他模型服务地址时，主 Agent 和审批 Agent 初始采用“服务默认”，临时子 Agent 仍使用委派任务的明确档位。[角色默认值与数据迁移](../AgentApp/Modules/ContextBudgetModule/ContextBudgetModule.cpp) · [逐次计量](../AgentApp/Modules/ContextBudgetModule/budget_guard.py) · [本地服务配置](../deps/strata-profile.json)

自动工单的每次推理分三部分组织输入。

| 区域 | 内容与更新时机 |
|---|---|
| 执行环境和职责 | 宿主每次提供 Agent 身份、平台、执行环境、职责目录、当前角色可用的工具。工作区路径由宿主绑定。 |
| 工单与进度 | 按项目、Agent、线程、工单号和修订核对宿主事件。当前工单提供标题和验收条件，原始需求作为背景。同一派工回合的兄弟工单提供负责人、职责目录和状态。执行者另收到私有工作区标识、读写版本、近期查阅涉及的职责范围、构建模式和退出码、未决调用及最近错误。验收者收到指定版本的交付快照。恢复时从落盘记录重建。 |
| 对话、工具调用和证据 | 保留角色与调用顺序。一次编辑成功后，较早的同文件读取可折叠为该次编辑的引用。一次结构化构建成功后，可折叠先前的读取并引用构建回执。Agent 仍可按路径重读、获取当前版本。原始工具记录保留在本机。 |

这些折叠在相应工具事件后即可用于下一次请求。接近窗口上限时再执行预算裁剪。后续编辑、导入候选或运行可能写源文件的隔离命令，都会影响先前构建结果的有效性。[工单上下文](../AgentApp/Modules/ContextBudgetModule/ticket_context.py) · [中继注入与折叠](../AgentApp/Modules/ContextBudgetModule/budget_guard.py)

**任务调度与恢复**

- 主 Agent 借助 Qwen 选择任务目标、输入、负责人和验收条件。AgentTaskModule 记录委派，SessionModule 为职责会话登记工单执行或验收，ProjectExecutionModule 决定哪个 Agent 可以开始。基于版本依赖自动唤醒任务属于后续阶段。
- CollaborationModule 保存工单历史，SessionModule 另存待执行的工单、修订与回合。发起方查看具体交付版本并签收后，工单进入已签收状态。重启时按记录核对原线程和回合，已提交而结果待确认的工作保留执行位，避免重复启动。[工单调度和恢复](../AgentApp/Modules/SessionModule/CollaborationDispatch.cpp) · [项目执行位恢复](../AgentApp/Modules/ProjectExecutionModule/ProjectExecutionModule.cpp)

### C1 的交付与收件

- 请求编号在本机配置目录内稳定。发起会话选择同一项目内的另一会话并填写验收条件，可关联本会话已有任务。收件方接单、交付，发起方退回、签收或撤回。R1、R2 表示交付版本；每次业务操作还要核对请求修订号。看过通知与同意交付各自记录。
- 两端共用一条原子保存的历史。启动时从历史重建双方的收件状态和操作索引。左树的协作列在会话折叠时也保留编号和方向，点击后可在右侧处理，底部查看时间线。第三个会话无法领取双方请求。
- 每次交付可附上若干项目相对路径的文件。ChangeSetModule 保存交付时的文件字节，按内容计算快照标识。选择旧版本时，从该项目的快照读取内容，即使工作目录后来修改或删除了文件也可查阅。此处的快照仅覆盖提交者指定的文件，不表示整个仓库或自动推断的任务改动。
- 两个独立主 thread 通过 `collaboration_inbox` 和 `collaboration_request` 读写同一条记录。客户端根据已认证的调用确定当前会话。目标会话正在工作时，请求留在收件记录中；下次开始主回合时，可以看到未收请求的编号，并通过工具取得详情。子 Agent 沿用自己的角色工具。
- 阶段 C 后续涉及任务级等待与唤醒、写入范围或 worktree 分配，以及交付相对基线的差异。当前流程允许在同一目录中提出和处理请求，签收只确认指定交付版本。

### 8.3 一次 Editor → Runtime 的完整交接

1. Editor 主 Agent 为“面板适配”建立任务，向 Runtime 发出 `#17`，指定需要的接口和可验收条件。CollaborationModule 保存并投递。Editor 树行显示“等 Runtime 交付 #17”，只有依赖接口的任务进入等待。
2. Runtime 接单，AgentTaskModule 为它关联本会话的任务。Runtime 主 Agent 派子 Agent 跑接口测试。左树显示子 Agent 的真实活动，右侧能定位到控制台的命令和结果。
3. Runtime 交付接口签名、变更快照 R1 和测试记录。Editor 即使正在忙也能收到持久通知。Editor 签收 R1 后，仅依赖接口的任务变为可执行；Runtime 继续其他工作。若双方使用独立 worktree，Editor 在自己的工作区显式引入 R1，记录实际测试基线。
4. 双方完成后，在包含两端变更的快照上运行联调。VerificationModule 将证据绑定到该快照与规格版本，AgentTaskModule 据此结项。若 Runtime 随后提交 R2，受影响条件标记为需复验，原 R1 的签收和测试记录仍可查阅。

<a id="c2-session-dispatch"></a>

### 8.4 会话派单、交付与原发单方验收

同一项目内的两个已配置会话可以互相派单。用户只需提出业务目标。会话主 Agent 根据当前项目的职责表选择对端，通过 `collaboration_request(action=create)` 提交目标和验收条件。宿主从正在调用的会话确定发单方、分配工单号并保存请求。临时子 Agent 只执行本会话交给它的任务。

项目一旦配置职责子会话，项目主 Agent 就通过派单和收件两个函数协调工作。新用户回合的首次推理需要调用协作工具，普通咨询可以先读取收件箱。开发需求按职责建单，独立测试需求交给测试职责会话。建单成功时，宿主先持久化工单，再把编号和修订返回给主会话。主会话可继续派发其他部分；执行工作交给各收单会话。验收方能读取指定版本的交付说明和存档文件。没有职责子会话的项目仍可由主 Agent 直接执行。

工具权限在 Qt 接受调用时按当前会话配置核对。预算中继对每次协调推理过滤可用工具；模型即便从旧历史输出终端或补丁调用，也会在响应交给本地执行器前被拦截。这些限制独立于用户选择的审批模式。

一个用户回合向同一职责会话派发的工作归入一张工单。宿主保存来源线程、来源回合和该次用户需求的原文，接单方查阅工单详情时可同时核对整项目标与自己的验收条件。模型换措辞或换工具调用编号重试时，程序返回已保存的工单号、状态、修订和验收条件。不同接单方和不同用户回合独立计单。撤回、交付和签收均以持久化事件为准。

宿主用 Codex 的 `turn/start.toolOutput` 投递 `gamesprout_collaboration_event`。执行事件携带工单号、修订、双方 ID 和执行类型。接单方通过 `collaboration_inbox` 取得验收条件，完成工作后调用 `deliver`。交付事件唤醒原发单会话，该会话读取对应版本的交付证据，通过 `sign` 签收或用 `return` 退回。聊天历史中的用户身份保留给普通用户输入。

在本机 Strata 上处理原生工单事件时，接单方第一项工具操作读取自己的工单；验收方第一项操作读取待验收的交付版本。中继核对所返回的函数名及目标。收到模型调用对应的工具回执后，该 Agent 继续使用其职责允许的工具。项目主会话的对话页另行显示宿主保存的实际派单数量、单号和接收会话。数据按发单人、线程和回合绑定；聊天文字不能新增工单或推进状态。

每次投递有独立的 `event_id`。在已绑定的执行或验收回合中，宿主可为交付、签收和退回补全省略的工单号与修订。显式传入其他编号、过期修订或无效值时，操作会失败。验收方必须先读取对应版本的交付记录才能签收。窗口关闭后，恢复逻辑根据持久化记录与原线程中的宿主事件核对投递状态。

执行工单期间再向其他会话提需求时，宿主会将新单关联到当前工单及其修订。依赖尚在处理时，已结束模型回合的会话释放执行位置。依赖签收或撤回后，宿主带着各依赖的实际状态接续原单。项目串行模式在整个过程中共用一个执行位置。[会话调度](../AgentApp/Modules/SessionModule/CollaborationDispatch.cpp) · [协作函数](../AgentApp/Modules/CodexAdapterModule/CollaborationTools.cpp)

#### 自动工单的执行环境

工单按项目、接单人、单号和修订绑定。新单使用项目面板打开的真实目录。接单会话通过结构化文件工具修改自己负责的目录，修改立即出现在项目工作树中。AgentApp 数据目录保存工单身份、首次编辑的原文、失败的写入草稿和交付记录。交付时按指定路径归档当时的文件内容，主会话按交付版本验收。旧版本已经建立私有副本的工单继续从原位置恢复。[工单工作区](../AgentApp/Modules/CollaborationModule/DispatchWorkspace.cpp)

下表列出自动执行回合的结构化工单工具。新工单的文件路径相对于真实项目根目录，Qt 根据实际发起调用的身份选择工作区并校验职责目录。上下文治理会按当前动作筛选可调用的工具。[文件工具](../AgentApp/Modules/ToolRunModule/TicketFileTools.cpp) · [构建工具](../AgentApp/Modules/ToolRunModule/TicketBuildTool.h)

| 工具 | 操作与结果 |
|---|---|
| `ticket_list_directory` | 分页列出目录条目。 |
| `ticket_find_files` | 按文件名或通配符查找，返回实际存在的项目相对路径。 |
| `ticket_search_text` | 按文字搜索文件内容，返回匹配位置。 |
| `ticket_read_file` | 按行读取文本，同时返回整份文件原始字节的 SHA-256。 |
| `ticket_create_file` | 传入 `path` 和全文 `content`，在职责目录内原子创建 UTF-8 文件。已有路径或并发创建失败会返回错误，保留先创建者的数据。成功回执记录新增路径及内容 SHA-256。 |
| `ticket_read_draft` | 按路径和 `draft_id` 分页读取本工单当前修订中写入失败的原文。创建文件时可用完整文件草稿代替 `content`。 |
| `ticket_apply_patch` | 校验当前文件 SHA-256，再按已经读过的起止行或唯一匹配的原文执行原子修改。可用 `draft_id` 复用失败的写入内容。完整草稿覆盖已有文件时，宿主仍校验已读范围及版本。 |
| `ticket_get_changes` | 相对本单基线和已导入版本列举自己的改动及前后版本。可按文件请求有长度限制的文本差异。 |
| `ticket_checkpoint` | 记录下一步要查阅、修改、验证或汇报的具体原因。宿主将下一次推理绑定到所选动作及其工具范围。 |
| `ticket_build` | 指定构建系统 `go` 或 `cmake` 以及构建目录 `cwd`。Go 默认普通构建，`mode=plugin` 执行 Go 插件构建，成功时 `artifact_path` 给出本单 `/tmp` 中可供 Go 宿主加载的 `.so` 路径。CMake 调用省略 `mode`。回执包含构建模式、退出码和候选 SHA-256。监护进程按候选、工具环境、工单修订和模式复用成功证据，命中时返回 `reused=true` 及原调用号；产物路径只随实际编译成功的插件返回。 |

执行方还可调用协作收件、派单及交付函数，通过 `run_isolated_command` 运行项目自定义验证。新工单的命令从 `/workspace` 读取当前工作树的只读视图，在本单专属的 `/tmp` 写入并保留编译产物。命令以非特权用户运行，网络和进程空间独立，Windows 磁盘及 WSL 互操作接口在执行环境内不可见。工具目录、系统和操作系统调用还受挂载权限及 seccomp 约束。原生宿主终端、原生补丁和能启动宿主工具的临时代理在自动工单内关闭。协调方和验收方通过协作函数派单、读取交付或退回。普通交互回合仍按该会话权限运行。[Qt 执行入口](../AgentApp/Modules/ToolRunModule/IsolatedCommand.cpp) · [Linux 隔离后端](../AgentApp/Modules/ToolRunModule/isolated_exec.py)

Windows 通过已安装的 WSL2 调用受信任启动器；Linux 后端需要具备创建命名空间和挂载的权限以及 libseccomp。无法建立隔离时工具返回错误。需要离线 Go 依赖的项目，可以将可信的公开模块归档按 GOPROXY 文件布局放入 AgentApp 数据目录的 `public-go-proxy`。本单只读取与工作区 `go.sum` 匹配的归档。编译缓存位于工单临时目录。取消会终止命令进程树，已成功的文件修改保存在项目目录，未成功的写入草稿随工单记录恢复。[隔离验证](../AgentApp/Tests/CheckTicketNamespace.py)

下表记录 ParcelLab 对执行、快照和验收的验证方式。

| 环节 | 谁负责 | 独立项目 ParcelLab 的验收方式 |
|---|---|---|
| 选择负责人并派单 | 项目主 Agent 根据会话名称、职责和绑定目录选择负责人，明确各自的验收条件。CollaborationModule 保存请求、发起方、收件方及修订号。 | 测试从主会话调用建单接口，分别把两个规则的实现派给 Packing 和 Shipping。两端可以按编号找到各自的工单。 |
| 让收件会话开工 | SessionModule 登记接单并保存工单。ProjectExecutionModule 分配项目执行位，CodexAdapterModule 启动收件方主 Agent 的回合并应用该 Agent 的上下文预算。权限和职责目录来自所属会话。 | 两个新建会话各自读取本目录的规范并更新代码。串行时二者轮流执行，手动聊天也参与排队。断线恢复另用受控回归核对原回合身份。 |
| 按事件展示进展 | CollaborationModule 提供派单、接单和交付记录，AgentRunModule、ToolRunModule 提供实际回合和工具活动。HierarchyUI 汇总双方状态，SessionUI 展示所选回合的执行过程。 | 请求保存后显示“已派单”；目标回合启动后可定位实际 Agent；等待审批、运行测试和交付都能追到对应事件。主 Agent 的答复结束后，左树仍显示两张单各自的进展。 |
| 联调并验收交付 | 职责会话用协作工具提交说明和实际文件快照。交付事件为项目主会话排入独立验收回合。验收方读取对应版本、核对证据后签收，或写明原因退回，退回会再次派给原职责会话。 | 记录测试使用的实现版本、命令和结果。R1 被退回后仍可查看其快照。只有文字回复且没有交付或验收回执时，调度器安排一次回执核对，仍缺回执则保留阻塞原因。 |

在“项目 → 协作方式”选择模式。选择保存在该项目自己的记录中，新项目及缺少这个字段的旧项目默认串行。每个项目的普通聊天、工单执行、主会话验收和子 Agent 都共用本项目的队列。其他项目独立调度。[项目面板](../AgentApp/Views/ProjectUI/ProjectUI.cpp) · [项目调度器](../AgentApp/Modules/ProjectExecutionModule/ProjectExecutionModule.cpp)

| 选择或操作 | 同一项目内的执行规则 | 界面上会看到什么 |
|---|---|---|
| 串行 | 整个项目同时最多一个 Agent 工作。已排队的会话和子 Agent 依次取得执行位。工单交付后，当前回合先收尾，再放行下一位。 | 在另一个会话发送普通消息会显示排队，轮到时自动继续。 |
| 并行 | 同一项目可放行多个独立 Agent。同一 Agent 的当前回合结束后才处理其下一回合。 | 不同会话可以同时执行工单，多个子 Agent 可以同时工作。实际模型吞吐仍受共享 Qwen 推理槽位限制。 |
| 运行中切换 | 切到并行后，等待中的独立 Agent 可立即获准。切回串行时保留已启动回合，等它们释放现有执行位后按串行规则放行。 | 仍有多个 Agent 在途时，面板显示“正在切换到串行”、在途和排队数量。 |

父 Agent 执行委派时，会等本回合已经启动的工具及审批结束，再让出项目执行位。左树显示“等待子 Agent 返回”。子任务结束后父 Agent 重新排队，取得执行位才接收回执并继续。断线时调度器先核对已提交的原线程和回合，核对期间保留执行位。用户可以取消仍在排队的工作。[子任务与父回合交接](../AgentApp/Modules/CodexAdapterModule/ChildAgents.cpp) · [队列和恢复接口](../AgentApp/Modules/Interface/IProjectExecutionModule.h)

自动调度只切换后台执行会话，保留用户选中的页面。左树可从会话展开到主 Agent 和具体工单，查看排队、执行、审批、交付版本和验收进度。同一项目共享工作区，项目配置应将写入职责分开。跨工单版本依赖的自动判定、并行写入隔离和独立 worktree 仍在后续 C2 计划内。

中央对话页另有两项可独立验收的改进。切换回合后，工具列表默认只显示该回合的活动，历史读取应带回合标记；助手回复中的标题、表格和代码块应能正确排版并支持复制。对长输入，目标窗口（如 128K）、实际输入 token、缓存复用量、输入处理时间和生成速度应分别标示。尚未取得服务端指标时显示最近可确认的步骤。[中央页实现](../AgentApp/Views/SessionUI/SessionUI.cpp)

上下文优化用同一任务做对照。项目主会话优先携带分工、未完成请求、交付版本与验收条件；执行会话按需读取相关文件和历史。保留完整会话记录以便追溯。分别比较缓存命中和未命中的首个输出延迟，同时核对负责人、目录与交付版本是否选对。

## 9. 开发顺序与验收

| 阶段 | 工程交付顺序 | 完成时应能演示 |
|---|---|---|
| A · 打通个人桌面 | Launcher 为中央页面补挂载与卸载。实现项目、工作区、会话、配置、适配器、基础执行和服务连接，再接项目页、左树与中央对话。 | 使用现有 Strata，新建 GameSprout，分别创建 Editor、Runtime，发送消息。重开客户端后仍回到各自的 thread，消息无串线、无重复。 |
| B · 会话内主子 Agent | 接入任务、项目工具、工具记录、审批和预算，完善运行状态，接左树、检查器与控制台。 | 一位主 Agent 委派一个只读子任务和一个测试子任务。可看到各自目标、当前操作和结果。对其中一次工具请求拒绝审批，另外任务继续。分别检查小预算和大预算请求，覆盖工具返回后的下一轮。 |
| C1 · 同人跨会话交接（已验收） | 保存请求、收件状态和交付文件快照。两端共用同一编号，Qt 和 Qwen 均可处理。 | Editor 发起、Runtime 接单并交付 R1、Editor 退回、Runtime 再交 R2、Editor 签收。会话折叠仍可查看双方状态，重启后可核对原编号与两份交付。 |
| C2 · 任务唤醒与并行写入 | 为关联任务记录依赖和就绪条件。繁忙时排队，恢复时核对派发结果。分配写入范围或独立 worktree，保存任务基线和交付差异。 | 签收后只唤醒依赖约定版本的任务，其他任务继续；在派发期间重启可避免重复执行。双方能识别文件冲突，并在明确的基线上联调。 |
| D · 规格驱动验收 | 实现 SpecModule 与 VerificationModule，接入规格、验收页和项目工具，贯通任务与协作。 | 绑定两条验收条件，先只提交一条证据，任务保持待验收。补齐后通过，再更改接口版本，只有受影响条件需要复验。 |
| E · 多客户端共享 Qwen | 服务端增加鉴权和公平排队。客户端关联请求、消费队列事件，Launcher 为状态栏补挂载接口，接入 StatusBarUI。 | 两台开发机同时请求，同一槽上可区分等待与生成。分别取消排队中和生成中的请求，另一端能继续。两台机器的会话和工具输出各自保存。 |

阶段 A 的宿主公开 API 已支持停靠面板与唯一中央页。后续状态栏扩展沿用控件归属、注册失败与释放顺序的约定，修改虚接口时递增插件 ABI、重编插件并复测不匹配拒载。源码仍按 `AgentApp/Views/<名称>`、`AgentApp/Modules/<名称>` 组织，各自的公开接口放对应的 `Interface` 目录。同类插件按名称进入各生命周期阶段，跨模块协作经接口、快照与事件接线。Qt 主线程消费更新，协议 I/O 异步处理。[Launcher API](../AgentApp/Launcher/AgentLauncherApi.h) · [插件开发规范](AgentApp插件开发规范.md)

浏览器工具可用本机 MCP 独立验证打开测试页、点击控件并取回证据。多人共享项目状态、跨人会话协作、团队合并及 CI/CD 属后续分支。
