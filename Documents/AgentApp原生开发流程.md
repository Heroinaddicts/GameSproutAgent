# AgentApp 原生开发流程

## 如何使用

直接在会话中描述需求。宿主自动识别任务，用户和模型都不需要选择工作流。

- **只有项目主会话**。主会话在项目目录直接处理需求。会话页显示阶段、待办和验证结果。完成时由宿主复核，直接回复用户，全程不创建工单。
- **已配置职责会话**。主会话负责协调和验收。宿主用原始需求、分工标题和验收条件判断每个任务的规则。实现、调研和独立验证可以分开处理。也可以直接给职责会话发消息，该会话在分配的目录内处理。
- **手动发起协作**。选择接单会话，填写目标和验收条件即可。工单卡片显示阶段和证据。`collaboration_request` 没有指定工作流的参数。

| 自动识别的任务 | 内部状态 | 适用任务和完成条件 |
|---|---|---|
| 常规请求 | `standard` | 普通问答、资料交接、单独运行已有测试等。不要求提交源码改动。 |
| 只读调研 | `explore` | 查找、读取、搜索与分析。禁用写入、暂存、命令和构建，只交付文字结论。 |
| 构建验证 | `change` | 修改后用 `ticket_build` 实际构建。直接开发时复核实际改动，协作时另核对交付附件。 |
| 系统化调试 | `debug` | 能用构建或测试复现的故障。先复现并分析，再修改并复验同一目标。 |
| 规格驱动 | `spec` | 以提案、设计和稳定的验收项 ID 管理变更。逐项实施与验证，签收后可同步与归档。 |

例如，发送“只分析 Service 目录，不修改文件”会进入只读调研。“在 Service 里新增一个 Go 函数并构建”要求实际构建。“修复 Service 的编译失败”则要求先复现。明确要求只读时，子任务也不能扩大为修改。独立运行现有测试无需交付改动文件。

判断依据是本地中英文规则，不额外请求模型。含糊、省略目标或同时包含多项意图的描述可能误判。未识别的请求按常规会话处理。当前强制构建验证覆盖 Go 和 CMake，不能据此推断所有语言都已具备相同的验证能力。

## 规则如何执行

- **分工与权限**。直接任务绑定项目、会话、线程和独立的任务编号，复用结构化工具及其职责目录检查，不开放派单、交付或签收。协作任务另绑定工单和修订。只读调研不能通过依赖工单委派写入。
- **每轮上下文**。宿主向当前执行修订投递 `work_state.workflow`，列出阶段、待补的证据和允许的步骤。中继只发布对应工具。工具返回后，C++ 再按最新状态检查权限和证据。模型无需读取技能文件，也不能在参数中自填真实回执。
- **停下与恢复**。直接任务的最近状态保存在应用数据目录的 `session-work/`。同一线程发送“继续”可接续未完成的任务。新的开发任务获得独立编号，普通聊天清除当前提示。协作任务的步骤随工单保存，不改变派单修订。退回和重开后旧构建证明失效。
- **代码验收**。构建验证、系统化调试和规格驱动均要求实际执行。交付时检查工作区标识、修订、调用编号、候选版本、附件内容和可见源码清单。其他工单改了同一份可见源码时也要重新验证。归档期间若流程发生变化，宿主拒绝提交旧证据。
- **验收职责**。模型签收前须在本轮打开本次交付的每个附件。仅取清单、阅读其他版本或前一轮阅读都不能替代。无附件时仍需核对交付说明。强制流程签收时还需填写依据。程序核对打开记录，具体内容是否正确由验收者判断。

## 系统化调试

1. 用 `ticket_build` 获得真实失败回执。记录工具链、目录、模式和源文件版本。首轮通过不能证明复现。
2. 查阅正常案例，用 `ticket_workflow` 的 `compare` 提交参照和差异，再用 `hypothesize` 提交一个根因假设和最小验证方法。两步完成前不开放写入。
3. 用结构化文件工具修改。复验必须使用相同的工具链、目录和模式，且候选版本已发生变化。例如原来是 Go 测试失败，单独编译成功无法交付。
4. 修复后的同目标复验再次失败，回到对比步骤。三次失败后，宿主停止继续请求模型，保留失败假设与回执供复核。协作时由发起方填写理由并「解锁调试」。直接开发时在原会话发送“继续”并补充新的排查方向。

## 规格变更

| 开发规则 | 宿主中的实际行为 |
|---|---|
| OpenSpec 的探索与提案 | 探索单只读。规格单使用 `propose` 登记提案、设计和 1 至 16 个验收项，每项包含 ID、需求、具体任务、构建或测试要求。 |
| 更新与实施 | `update` 需要理由，保留原 ID，禁止把测试降为仅编译。未变化的项保留进度，变更项须补验证。用 `apply` 确认后才开放实施工具。 |
| 逐项验证 | `task` 记录实施结果，`verify` 引用当次有效调用并写明该项证据。修改源码会使验证失效。 |
| 同步与归档 | 签收后发起方用 `sync` 保存与该交付快照绑定的规格版本，随后可 `archive`。重复同步有幂等保护，返修保留已经发布的历史版本。 |

直接任务完成逐项验证后直接向用户说明结果。协作签收后的同步与归档保存在 AgentApp 的工单数据中，不写项目的 `openspec/` 目录，不调用 OpenSpec CLI。外部规格文件交换、跨工单规格合并和完整产品级 SDD 仍是独立范围。

## 验证边界

`ticket_build` 默认构建。Go 的 `mode=test` 在选定包运行用例，CMake 的 `mode=test` 先构建再运行 CTest。只有命令成功并且检测到实际通过的用例，才能作为测试通过的证据。空测试集或全部跳过不能通过。该规则不能自动判断测试覆盖是否充分，也不能证明某条根因假设一定正确。

源码复核在归档工作线程执行，比较可见文件清单与内容摘要。它不锁定整棵目录，不检查空目录或仅文件权限变化。项目自身的可执行测试仍由既有隔离环境运行。

## 代码和回归入口

- [任务识别](../AgentApp/Modules/Shared/TaskIntent.h)、[直接任务](../AgentApp/Modules/CollaborationModule/SessionWork.cpp) 和 [分类测试](../AgentApp/Tests/TaskIntentTests.cpp)
- [工作流规则](../AgentApp/Modules/Shared/WorkflowRules.h) 与 [工单持久化和发布](../AgentApp/Modules/CollaborationModule/Workflow.cpp)
- [真实构建输入复核](../AgentApp/Modules/Shared/TicketBuildEvidence.h) 与 [隔离执行](../AgentApp/Modules/ToolRunModule/isolated_exec.py)
- [工具定义与执行身份](../AgentApp/Modules/CodexAdapterModule/CollaborationTools.cpp) 与 [每轮工具菜单](../AgentApp/Modules/ContextBudgetModule/budget_guard.py)
- [工单卡片](../AgentApp/Views/CollaborationUI/WorkflowDetails.h) 与 [显示文字](../AgentApp/Views/Interface/WorkflowPresentation.h)
- [状态机测试](../AgentApp/Tests/WorkflowRulesTest.cpp)、[证明校验测试](../AgentApp/Tests/WorkflowProofTest.cpp)、[工单恢复测试](../AgentApp/Tests/CollaborationStateView.cpp) 和 [协议端到端测试](../AgentApp/Tests/ExecutionProtocolServer.py)

在已配置 Debug 构建的 AgentApp 目录，可运行 `ctest --test-dir build/ui-perf -C Debug -R "Workflow|Collaboration.State|TicketWorkState|DispatchToolScope|TicketNamespace" --output-on-failure`。涉及隔离执行的场景要求启用 `AGENTAPP_TEST_LINUX_ISOLATION` 并准备对应工具链。
