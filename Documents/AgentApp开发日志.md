# AgentApp 开发日志

## 2026-12-03 · Qt 宿主与插件工程首次入库

这次交付可以启动、加载插件并运行测试的 Windows ARM64 桌面宿主。正式构建随附一个 `HierarchyUI` 停靠面板，当前内容是空白 Qt 表单。项目管理、会话、Codex 接入、个人 SDD 和共享模型网关的交付范围及验收条件见[第一版架构设计](GameSproutAgent-第一版架构设计.md)。[AgentApp 开发原始提纲](AgentApp开发.txt)保留了讨论时的接口草案，开发时以[插件规范](AgentApp插件开发规范.md)和[公开头文件](../AgentApp/Launcher/AgentLauncherApi.h)为准。

### 工程与插件运行

| 改动 | 原因和结果 |
|---|---|
| 接入 Foundation SDK | 主仓记录 Foundation 子模块提交 `47eeb131`。AgentApp 的宿主和插件使用 Foundation 的公开接口及对应配置的本机库。客户端 CMake 可以独立配置，构建这条路径无需 GameSproutEditor、游戏 Runtime 或 Player。 |
| 建立 Qt 主窗口 | Launcher 创建 `QApplication` 和 `AgentMainWindow`，在 Foundation 启动、插件完成 `LaunchFinished` 后显示主窗口。关闭主窗口会退出事件循环，随后释放插件和 Foundation。零插件环境也能打开窗口，曾通过实际打开窗口、发送系统关闭消息并检查退出码验证。 |
| 接入原生停靠面板 | 参考 GameSproutEditor 中主窗体管理 Docker、业务 View 提交控件的分工。View 用稳定 ID 和初始停靠区域注册自己的控件，主窗体负责持有 Dock、处理浮动和登记“视图”菜单。点击关闭后可重新显示原面板；退出或启动失败时，View 先退订，再移除 Dock 并释放内容。 |
| 建立 Module 与 View 的调用契约 | Module 提供业务命令、快照和事件，View 将输入转换为命令并订阅结果。宿主先登记全部可用插件，再对每个阶段依次调用 Module 和 View，同类按名称排序。阶段回调在目标组件完成相应阶段后执行。失败时对已进入生命周期的组件逆序回滚，插件库保留到 Foundation 释放之后。 |
| 更新插件 ABI | 新增 View 停靠接口，把 Module 可用的公共查询接口与 View 的 UI 接口分开，插件 ABI 升至 `3`。宿主在请求插件实例前检查导出的版本号；以前编译的插件需要按新头文件重新构建。 |

### CMake、生成器与开发环境

| 改动或问题 | 处理与验证 |
|---|---|
| Visual Studio 出现额外工程 | 将运行库复制规则并入 `AgentApp` 构建。用测试 Module 的版本握手覆盖旧 ABI 的拒载场景，移除独立的旧版本测试工程。启用四项 CTest 并收起 `ALL_BUILD`、`RUN_TESTS`、`ZERO_CHECK`，解决方案不再生成四个 CDash 仪表盘工程。 |
| Debug 报 `LNK1104` | 初期只验了 Release。切到 Debug 后，宿主和两个测试插件都找不到 `FoundationUtils.lib`。为 Debug 单独构建整套 ARM64 SDK，放在 `Foundation/Bin/Debug`，Release 使用 `Foundation/Bin`。静态库、导入库、运行时 DLL 和 Qt 均按配置选择和部署。分别运行两种配置，覆盖实际跨 DLL 调用。 |
| 生成业务组件 | `CreateComponent.py` 按 Module 或 View 模板生成组件实现、导出入口、私有 `Header.h`、CMake 入口和同类 `Interface/` 下的公共头。View 另有 Designer 表单。名称检查覆盖已有组件、保留目标及 `Header.h` 的文件名冲突。正式 DLL 部署到宿主同级 `Logic/Module` 和 `Logic/View`。 |
| 区分解决方案分组与工程文件树 | 先用目标属性 `FOLDER` 将工程归入 `Module`、`View`。随后对照参考工程 `Console.vcxproj.filters`，确认根级实现文件、实现头、导出入口和 `Header.h` 都没有筛选器。模板和已有 `HierarchyUI` 通过公共 CMake 规则按实际相对目录设置 `source_group(TREE ...)`。View 的表单、样式、资源按所在目录显示，组件内的 CMake 构建树和 Qt 自动生成目录从源码收集范围排除。 |
| 支持独立构建 | 从真实模板生成临时 Module 和 View，同时检查主解决方案和各自的独立工程。首次配置后新增深层源码和表单，常规构建自动收集、编译；独立构建目录中的测试文件未进入目标。独立工程可浏览同类公共接口。 |
| 安装生成器所需的 Python | 本机为所有用户安装了 ARM64 Python 3.15.2，系统 PATH 可解析 `python`、`python3`、`pip`。已用仅含系统 PATH 的进程运行解释器和 pip，并检查普通用户的读取执行权限。此项是本机开发环境操作。 |

### 提交前复验

在 Visual Studio 2026、Qt 6.12.1、Windows ARM64 环境重新配置并构建同一个 AgentApp 解决方案。Debug、Release 各自运行以下四项测试，均为 **4/4 通过**。随后分别从两套正式部署目录运行 `AgentApp.exe --smoke-test`，均加载 **0 个 Module、1 个 View**，完成一次更新并正常释放 Foundation。

| 测试 | 实际检查 |
|---|---|
| `Agent.FoundationLifecycle` | 从默认部署目录启动，完成 Foundation 与插件的一轮更新后退出。 |
| `Agent.Plugins.Lifecycle` | 在隔离目录加载测试 Module 和 View，检查阶段调用与回调顺序；实际点击 Qt 按钮，经 Module 更新计数后刷新 View。检查 Dock 的登记、浮动、重新停靠、关闭及从菜单入口重开。 |
| `Agent.Plugins.Rollback` | 让测试 View 在已挂载面板、已订阅事件后报告启动失败，检查 View 退订和面板销毁，以及随后 Module 的释放顺序。 |
| `Agent.Plugins.ApiMismatch` | 测试插件报告不兼容版本，检查宿主在调用实例入口之前拒绝加载并报告对应插件。 |

另外从 Git 暂存快照导出整份 `AgentApp/` 到空目录，复用本机已构建的 Foundation SDK 和 Qt，重新生成 ARM64 Debug 工程。独立构建成功，四项测试全部通过，部署目录冒烟测试再次加载了 `HierarchyUI`。

提交清单包含 47 份文本文件及 1 个 Foundation 子模块指针。逐项检查了暂存对象的文件类型、大小和文档相对链接，并用 `git check-ignore` 验证模型权重、专家包、Strata 运行目录、Foundation SDK 二进制、主工程和独立组件的构建目录均受忽略规则保护。Qwen 历次服务配置、常驻策略和实测速率另见[部署日志](../deps/部署日志.md)。

## 2026-12-04 阶段 A · 项目、会话树与中央对话

| 部分 | 实现及可观察行为 |
|---|---|
| 项目 | `ProjectModule` 用本机工作区目录建立项目，按规范化路径复用已有项目。项目列表、上次打开的项目、会话名称和每个项目上次选中的会话分别写入本地索引，使用原子替换与单写入进程锁。 |
| 会话 | `SessionModule` 给每个新会话分配独立 ID，首次发送时创建 Codex thread 并保存绑定。之后按 thread、turn、item 路由与合并消息。重新打开项目时恢复选中项，按原 thread 向 Codex 读取对话。 |
| 对话 | `CodexAdapterModule` 启动本机 Codex app-server，通过 stdio 收发事件，模型 provider 指向 `http://127.0.0.1:8081/v1`。Codex 使用客户端独立的数据目录。新建和恢复 thread 均使用阶段 A 文本对话配置，使用简短基础指令、关闭未接入的工具与默认思考，保留只读权限边界。中央页支持流式显示和中断当前回合。未经 Codex 确认就发送失败的原文可以在对应会话取回。 |
| Qt 宿主 | 插件 ABI 从 3 升到 4。启动后左侧是 `ProjectUI`、`HierarchyUI`，中央是 `SessionUI`。宿主接管成功注册的唯一中央页。切换树节点会保留该会话的输入草稿，并切换至新会话的历史；关闭应用后恢复已落盘的对话。 |
| 自动验证 | `Agent.Desktop.LiveQwen` 使用正式宿主和业务插件，在独立测试目录打开项目，通过真实 Qt 控件建立 Editor、Runtime。两边发送不同随机口令，在回合仍运行时切换。第一个进程退出后，第二个进程核对项目与 thread 标识、历史和最后选择，再分别追问口令，检查中央页与执行记录。此测试需显式启用。 |

**本机运行**。先启动本地 Strata，再打开 Release 版 AgentApp。左侧选择工作区目录并打开，输入会话名称并点“新建会话”。中央输入框可以点“发送”或按 Ctrl+Enter。默认个人记录放在 Qt 应用本地数据目录。`AGENTAPP_DATA_DIR` 可切换到独立配置目录，`AGENTAPP_CODEX_EXE` 可指定本机 Codex 程序。模型连接还支持 `AGENTAPP_QWEN_BASE_URL` 和 `AGENTAPP_QWEN_MODEL` 覆盖。

**复验命令**。在已经配置 Qt 和 Foundation 的 ARM64 构建目录中开启实联测试，保持本地模型服务就绪后运行。普通 CTest 配置默认关闭该实联项。

```powershell
cmake -S AgentApp -B AgentApp/build/arm64 -DAGENTAPP_TEST_LIVE_QWEN=ON
cmake --build AgentApp/build/arm64 --config Release
ctest --test-dir AgentApp/build/arm64 -C Release -R Agent.Desktop.LiveQwen --output-on-failure
```

**本机实测结果**（Windows ARM64，Qt 6.12.1，Codex CLI 0.173.0-alpha.4.1）。

- Debug 和 Release 各自通过 4 项常规 CTest。中央页的唯一性、释放及不匹配插件拒载纳入宿主测试。
- 用默认编码代理配置发送单句时，Strata 收到 9160 个输入 token。读取到 2048 个时主动中断该验收进程。阶段 A 改为文本配置后，同类首问实际为 67 token，恢复后追问为 110 token。
- Release 实联测试用同一个本机 Qwen 完成两次程序启动和四次问答，用时 129.98 秒。第一次分别传入 `PINE-9LYUQD63`、`TIDE-9LYUQD63`。客户端在活跃回合中切换，逐项检查 UI 文本、发言角色和消息数。第二次启动恢复上次选中的 Runtime，并逐个打开原 thread。追问没有包含口令，两边均答回自己的口令，其他会话的口令出现次数为零。
- 本轮服务器使用阶段 A 的临时缓存设置，实际专家缓存 41.01 GiB，Q4、DFlash2、128K 窗口与空闲常驻均启用。上述四次短回答各生成 11 token，引擎记录的生成速度依次为 0.9、1.3、1.7、2.6 token/s。功能验收使用单槽，两条请求可同时提交，模型依次生成。冷启动情况和可复用命令见[部署日志](../deps/部署日志.md)。
- 验收使用独立的本地数据目录。可在 `AgentApp/build/arm64/Tests/live-qwen/Release/<运行编号>/` 查看两个进程的日志、thread 身份和对话截图，设置 `AGENTAPP_DATA_DIR` 指向其中的 `profile` 后，普通 AgentApp 可以继续这两段对话。

Windows 原生 Qt 窗口复验使用独立样例 `GHBRMEYA`，两次进程启动和四次问答用时 56.94 秒。Editor 在重启后的追问中答回 `PINE-GHBRMEYA`，Runtime 答回 `TIDE-GHBRMEYA`。两边身份、已保存历史、实际控件中的可见文本都通过校验。测试目录保存 `Editor.png` 和 `Runtime.png`，原生渲染可显示中英文。复验后 8081 健康接口报告 `loaded=true`。

## 2026-12-04 阶段 B1 · 在会话中分析本地项目

阶段 A 的基线提交为 `4e864c0`。原 Test 会话发出“全量分析当前项目”后，模型生成了“让我开始扫描”，随即结束该轮，期间没有文件工具调用。B1 在开发者机器上增加三个只读项目工具，沿用已有项目、左侧会话树和中央对话页。

| 组件 | 本次接入的行为 |
| --- | --- |
| `CodexAdapterModule` | 随客户端启动本机回环 MCP 服务，为每个会话分配临时凭据。在 Codex 新建和恢复 thread 时传入同一工具集，以会话绑定确定项目根目录。核对 thread、turn 和调用 ID 后接受请求。中断回合时停止后续调用并取消正在执行的读取。 |
| `ToolRunModule` | 在线程池执行列目录、搜索文本、按行读取。在本地数据目录的 `project-tool-runs` 中按会话、thread、turn、调用 ID 保存参数、状态和有界输出。重复投递复用原调用，重启后将遗留的执行中记录标为已停止。Codex 接收工具结果并继续同一回合的推理。 |
| `SessionUI` 与 `HierarchyUI` | 左树根据真实工具事件显示动作和目标。中央页显示当前会话的工具调用与状态，悬停显示结果摘要。无记录、仅列目录、仅搜索、执行失败和中断的回合分别显示对应状态。 |

读取工具使用项目内相对路径。列目录支持分页，搜索按字面量匹配，文本读取返回实际路径和行号。每个文本文件最多 8 MiB，每次搜索最多检查 30,000 个条目或读取 64 MiB。单次输出约为 16,000 个 UTF-16 码元以内加截断提示。递归搜索跳过链接及 `.git`、`node_modules`、`__pycache__`。项目外路径、特殊设备、替代数据流、目录联接和被联接替换的项目根均有拒绝用例。

### 构建与实测

- ARM64 的 Debug 与 Release 各通过 5 项常规 CTest。其中 4 项覆盖宿主与插件，第 5 项验证文件内容、行号、分页、取消和路径边界。宿主冒烟测试使用独立数据目录，可以与个人桌面同时运行。对外的会话快照布局已更新，插件 ABI 升至 5。
- 在隔离的原生 Qt 客户端中通过按钮发起分析。测试项目的 `package.json` 含本次随机生成的名字，提问不含答案。验证模型确实列目录、搜索字段、读取文件，回答的名字和行号与磁盘相符。Editor 执行时切换到 Runtime，核验中央页的消息及工具记录隔离。下一轮在第一次读取后点击停止，确认调用数不再增加。重启后核对原 thread、工具记录和回复，并继续读取另一文件。
- 在 `D:\Github\codex` 的阶段 A 会话副本重复该测试。模型返回 `codex-monorepo` 和 `package.json:2`。第二次启动后保持同一 thread，成功读取 `SECURITY.md:1`。实联程序仅复制项目/会话索引和原始 rollout 到独立构建目录。
- 对真实项目只发“全量分析当前项目”，没有指定工具或文件名。完成一轮用时 226.28 秒，共执行 40 次工具调用，其中列目录 15 次、搜索 5 次、按行读取 20 次。报告中的 `README.md:1`、`codex-rs/rust-toolchain.toml:2` 和 `codex-rs/Cargo.toml:188` 已与磁盘比对。报告是基于本轮取样的分析。调用明细、回答和界面截图位于本机 `AgentApp/build/arm64/Tests/live-project-read/Release/93U9HEX9/`。
- 最终 Release 另外使用用户原 Test 会话的只读副本，核验原 thread `01a23e2a-760d-7791-9964-0fdb4fb10e89`、会话树实时读取提示、停止提示和重启后的续读。该轮 CTest 用时 37.25 秒。原 rollout 在验收前后均为 50,522 字节，SHA-256 一致。结果保存在同一测试根下的 `SDSNHKR8/`。阶段 A 的四次记忆问答另行复跑，用时 12.09 秒，两会话的口令仍独立，未使用工具的回合显示“无项目文件读取记录”。

实联测试默认生成临时项目。选用已有项目时，设置 `AGENT_TEST_READ_WORKSPACE` 指向含 `package.json` 和 `SECURITY.md` 的项目根。设置 `AGENT_TEST_A_PROFILE` 可以测试与该项目匹配的阶段 A 会话副本，设置 `AGENT_TEST_READ_ANALYZE=1` 可额外发送“全量分析当前项目”。

```powershell
cmake -S AgentApp -B AgentApp/build/arm64 -DAGENTAPP_TEST_LIVE_QWEN=ON
cmake --build AgentApp/build/arm64 --config Release
ctest --test-dir AgentApp/build/arm64 -C Release -R Agent.Desktop.LiveProjectRead --output-on-failure
```

## 2026-12-04 阶段 B2 · 命令审批、控制台与会话预算

### 命令从申请到结束

1. Qwen 通过本机项目 MCP 请求执行构建或测试，提交有序的参数数组和用途。适配器核对项目、会话、回合和工具调用身份，解析 CMake 或 CTest 的实际程序路径。原有的目录、搜索和读取工具仍走 B1 流程。
2. `ApprovalModule` 将一次命令的审批与执行状态写入同一条本地记录。待批时左树标出会话，当前会话的审批面板显示工作目录、程序与完整参数、申请原因。关闭面板不会批准。切换会话后，按钮只对应当前看到的那条请求。拒绝决定经 Codex 工具结果回到模型。
3. 用户选择“允许这一次”后，适配器重新校验回合和目标，向本机 Codex app-server 提交 `command/exec`。控制台显示标准输出、标准错误、退出码和输出截断提示。Windows 版本使用当前用户权限，项目构建和测试脚本可产生文件变更。工作区和参数检查约束命令入口，脚本内容由用户审批的项目提供。
4. 等待审批时点击停止会撤销申请。命令运行期间点击停止会请求执行端终止进程。进程正常结束、返回非零退出码、用户拒绝、已取消和连接中断分别呈现。重开客户端后，已结束的记录可查阅，失去连接的执行保留“结果未确认”。
5. `ApprovalUI` 在右侧处理个人会话的待批请求，`ConsoleUI` 在底部按会话展示命令及其输出。两个面板都可以通过“视图”菜单重开。会话消息仍由 Codex 维护，命令记录放在客户端数据目录的 `project-commands`。

### 每次模型请求的窗口

- 中央对话页按会话选择 8K、16K、32K、64K、128K 或“服务默认”。本机 Strata 默认 128K，档位从下一次模型请求生效，包括同一回合收到工具结果后的请求。设置保存到当前客户端的数据目录。
- `ContextBudgetModule` 通过本机私有回环端口接收 Codex 的 Responses 请求。按 thread 查找所属会话及档位。本机按 Strata 的实际服务窗口、原聊天模板和分词器计量完整输入，计入历史、指令和工具描述。计数服务按需启动并复用，同一份模型权重继续由 8081 提供推理。
- 数值档位预留窗口的四分之一用于输出，最多 4,096 token，另留 8 token 余量。实际请求中的最大输出也相应受限。超限时只缩短已返回的工具文本并重新计算，保留工具调用 ID、用户原文和完整本地执行记录。仍超限时在转发前返回具体输入量和原因。
- “服务默认”把请求交由原模型服务决定窗口。外部服务默认选择该模式。对外部服务启用数值档位，需要该服务支持 Responses 输入计数接口。界面显示最近一次输入、输出及截断或拒绝原因。Windows 使用 Python 3 启动本机转发程序；可用 `AGENTAPP_PYTHON` 指定解释器，用 `AGENTAPP_STRATA_PROFILE` 指定部署配置。

### 验收证据

- 原生 Qt、本机 Codex 和 8081 Qwen 的第一次完整 B2 实联用时 55.27 秒，包含两次客户端启动。Editor 选择 8K，Runtime 选择 128K，两边先发起命令请求，再回传工具结果。每个会话各经过两次预算检查，回传后的实际输入分别为 1,508 和 1,501 token，预留输出分别为 2,048 和 4,096。向 8K 会话提交 74,871-token 输入时在转发前被拒绝。
- 在独立测试项目中，批准的 CMake 脚本只写入一次标记，Qwen 返回脚本生成的随机值。拒绝或在审批前点击停止均无文件写入。已启动的测试在停止后没有写入尾部标记。另一个故意失败的测试在控制台显示标准错误和退出码 1。重启后再次核对五条命令记录和会话身份。首次实测数据和两个面板的截图保存在 `AgentApp/build/arm64/Tests/live-command-budget/Release/G8J6UZME/`。
- 本机文件工具、构建工具和预算组件各有离线测试。命令测试覆盖新项目配置、重复请求只执行一次、跨会话误审批、失效请求和未确认的退出。预算 HTTP 测试核对超限请求不转发、只截断工具输出、流式首段及时送达和断开传播。另在阶段 A 历史副本中专门结束测试用预算进程，客户端报告错误后重新建立连接，原 thread 与 11 条历史消息恢复。
- 最终一轮用时 45.57 秒。Editor 在 8K 档拦下 9,155 个输入 token，保留同一会话，直接切到 16K 并追问。Qwen 实际收到 9,184 个输入 token，返回了包含测试口令的 13-token 回复。测试确认无需重新发送原长文。把 Editor 调回 8K 并重启后，再次核对该设置、Runtime 的 128K 设置和五条命令记录。两次成功请求的预分词结果分别为 1,723 和 9,184，与 Qwen 上报的实际输入量逐项一致。数据、审批截图和控制台截图见 `AgentApp/build/arm64/Tests/live-command-budget/Release/ALJLU3ZM/`。
- 在同一台机器另行回归 Release 版的阶段 A 双会话对话与恢复（25.30 秒）、B1 项目只读工具（21.32 秒）。这两轮以及 B2 均使用本机 8081 的 Qwen。128K 用例验证按会话执行预算，最长的成功输入为 9,184 token。
- ARM64 Debug 和 Release 均完成构建，分别通过全部 7 项离线 CTest，耗时 58.39 秒与 10.89 秒。Windows ARM64 的测试配置同时支持用 `py -3` 找到已安装的 Python，预算转发测试已纳入这两组结果。

## 2026-12-04 阶段 B3 · 同一会话内的主 Agent 与子 Agent

### 派单、推理和结果交接

1. 主 Agent 可以把有独立完成条件的项目工作交给本机 `delegate_tasks`，每批 1 至 4 项。每项指定目标、工作范围、必要输入、完成条件、工具类型和预算。普通对话及简单读取可在主回合内直接完成。
2. `AgentTaskModule` 把任务书保存到个人数据目录的 `agent-tasks`。接收端用根会话、父 thread、父 turn、工具调用及批内位置确定任务身份。相同请求复用原记录，改动已有派单内容会返回错误。
3. `CodexAdapterModule` 为每个子任务单独调用 app-server 的 `thread/start` 和 `turn/start`，传入该任务的材料。父回合异步等待同批结果，其余子任务在兄弟等待审批期间仍可运行。所有 thread 继续使用同一个本地 Qwen 服务，每项任务独立选择 8K、16K、32K 或 64K，首轮与工具回传各自经过 B2 的预算检查。
4. `read` 子 Agent 可以列目录、搜索和读文件。`test` 子 Agent 还可以申请执行 CMake/CTest，沿用单次人工审批。MCP 凭据、可见工具和实际调度分别校验归属。派单中的文字范围供模型遵循，具体文件访问边界仍由项目工具约束。B3 的子 Agent 承接单项任务，派单权属于主 Agent。
5. `AgentRunModule` 在 `agent-runs` 保存子 thread、turn、状态、可观察到的当前操作及最终结果。退出时仍未确认的运行在下次启动时标为中断。等待审批时停止单项只撤销该项，停止整个父回合会连带处理其子任务。执行端拒绝停止时，检查器显示原因并恢复可操作状态。
6. 开发中用每轮随机生成的 `proof.txt` 检查父子交接。一次实测里项目工具返回了正确的文件和行号，子模型却只回复“proof。”。当时交接信息只列出调用成功和 ID，主模型拿不到实际文件内容。为此，在子 Agent 答复之外，单独交付本机工具的来源、状态和有界原文摘录；命令记录同时包含审批决定、可用的退出码和输出。检查器展示可读文本，执行账本保存原始结构化回执，重放与重启可复用同一份证据。

### 桌面入口

- 左侧从项目展开到会话、主 Agent、各个子任务。子项显示实际活动或终态，点选后中央对话仍属于根会话。右侧“Agent 详情”展示目标、派单范围、材料、完成条件、窗口、模型用量、工具和命令记录。进行中的子任务可以在详情内单独停止。
- 主 Agent 详情显示本轮目标及所属子任务。切换项目或会话会更新检查器、审批和控制台。审批详情及命令输出标注申请者，重开客户端仍能从树中查阅已结束的任务。
- `ICodexAdapterModule` 新增按会话和任务 ID 停止子任务的虚接口，插件 ABI 从 5 升至 6。宿主、生产插件及测试插件配套重建，生产目录为 8 个 Module、6 个 View。

### 本机 Qwen 验收

- 在独立的 Editor 和 Runtime 测试会话中，仅向 Editor 发起工作。一批派出 8K 的只读子 Agent 和 16K 的 CTest 子 Agent。等 CTest 的审批仍悬而未决时，检查另一个子 Agent 已实际读取文件并交回口令；切入 Runtime，核对中央历史、任务、审批与检查器的会话归属，再回到 Editor 拒绝测试。
- 修正证据交接后，本轮 `GJ95GHQJ` 的只读子 Agent 返回了 `proof.txt:1: B3-U8WTPTWWGXX3`。父 thread 没有调用 `read_file`，最终准确引用口令和测试拒绝结果。两个子 thread 各经过两次预算检查，工具返回后的实际输入和输出分别为 1,232 / 36 和 1,517 / 53 token。重开客户端后比对了任务身份、命令审批与结果。JSON 和 Qt 截图位于 `AgentApp/build/arm64/Tests/live-delegation/Release/GJ95GHQJ/`。
- 离线回归固定复现“子模型答错、工具读对”的输入，确认父回执保留两个独立字段及真实来源，其他 thread 的记录不会混入。另用长 Unicode 错误输出验证裁剪后仍保留命令退出码，序列化后的回执遵守字节上限。
- ARM64 Debug、Release 的 9 项离线测试全部通过。Release 的 4 项本机 Qwen 桌面测试全部通过。阶段 A 的双会话对话耗时 15.43 秒，B1 的项目只读分析耗时 21.50 秒，B2 的命令审批、预算和调档恢复耗时 43.58 秒。B3 的双子任务、重启和定向停止共耗时 73.44 秒。首轮和恢复后的 JSON 报告 SHA-256 相同。
- 在恢复后的 Editor 会话里再发普通中文请求，让一个 16K 测试子 Agent 到 `checks` 目录运行名为 `proof` 的 CTest 并等待审批。请求未指定工具或参数格式。子 Agent 实际申请了 `ctest --test-dir checks -R proof --output-on-failure`，在检查器单独停止后，审批撤销、脚本没有执行，主 Agent 回答了取消结果。先前两条任务记录均保留。该轮耗时 18.47 秒，证据见同目录的 `natural-cancel.json`。

## 2026-12-04 · 接入 Codex 原生终端

### 从项目问题到本地执行

1. 旧版本把会话设置为只读，停用模型的 shell 工具，并通过项目 MCP 仅接受 CMake/CTest 命令。对 Cargo 工程，Qwen 能读清单并解释构建步骤，却没有工具可以发起 Cargo。现在主 Agent 和测试子 Agent 使用同一个 Codex 原生终端，模型根据清单选择本机工具。只读子任务继续按其角色启动。
2. 适配器为每个新建及恢复的 thread 设置角色、工作目录、审批与沙箱，检查 app-server 的回显后再启动回合。原生终端发出的命令由 Codex 运行。Qt 对需要人工决定的请求显示命令、原因、工作目录及发起人，回复一次性允许或拒绝；控制台从 Codex 事件读取实际输出、退出码和结束状态。
3. 审批账本分别标识命令和审批。命令属于指定会话、thread、turn、item；同一条命令可能收到不同的审批请求。切换会话、重复点击、服务端撤销审批及连接中断均依据具体请求处理。旧版落盘记录仍可查看。扩展公开接口后，插件 ABI 升到 7。
4. Windows 上使用独立 CLI 的非提权沙箱。普通命令获批后，底层可能在遇到权限错误时按当前用户权限重试。本机对照实验中，批准的测试脚本成功写入准备好的项目外探测目录；在未同意扩大权限的一组中，同一写入收到拒绝。审批按钮旁固定显示实际授权范围。项目内的构建脚本和它启动的子程序也在该范围内。
5. 桌面端继承本机工具环境。另可在客户端数据目录创建 `toolchain-paths.txt`，每行填写一个额外的可执行文件目录。本机复用已有的 `D:\LocalAgent\build-tools\rust\toolchain\bin`，其中 Cargo 和 rustc 为 1.99.1。配置存于当前用户的 `%LOCALAPPDATA%\AgentApp\toolchain-paths.txt`，仅影响 AgentApp 启动的 Codex。项目内容不参与解析这份配置。
6. 修正 Windows 上关闭尚有未读流数据的连接时，预算转发服务遗漏通知上游的问题。离线用例分别断开正常关闭的连接与强制重置的连接，检查模拟服务端的 socket 均被释放，避免后续请求还要等待已离开的客户端。
7. 点击停止时，适配器中断回合，同时在该 thread 的后台终端中按本次活动 item 查找对应进程并请求终止。保留真实退出码。若子任务因用户拒绝命令而结束，父 Agent 收到拒绝原因；用户主动停止子任务时，父 Agent 收到取消状态。

### Windows ARM64 验收

- 在 Release 桌面端通过本机 8081 跑双会话对话和只读项目分析，用时分别为 14.81 秒、21.69 秒。
- 在 `QJ5WXFNA` 的 Editor 和 Runtime 中验证命令审批、取消、预算和重启恢复，全程 52.06 秒。批准脚本仅写一行标记并返回 `RESULT-QJ5WXFNA` 与退出码 0。拒绝和待批取消均没有启动目标脚本。运行中停止的脚本已写入启动标记，退出码为 -1，等待超过预定运行时间后仍未产生结束标记。故意失败的脚本回传 CMake 诊断和退出码 1。8K 输入超出预算后提高到 16K，继续使用原 thread 得到回复。测试记录位于本机构建目录 `Tests/live-command-budget/Release/QJ5WXFNA/`。
- 对用户最初打开的 `D:\Github\codex\codex-rs` 另做了只读构建清单核对。Cargo 列出 180 个工作区成员，目标包为 `codex-cli`，命令行二进制为 `codex`。在默认 Cargo 缓存上解析完整锁定依赖，离线模式返回 101，首个缺项为锁定版本的 `crossterm`。完整工程的构建还需准备相应依赖。
- `MUUW7AH8` 使用四个独立 Qt 会话，通过真实审批按钮验证 Rust、C++、失败与拒绝，合计 72.55 秒。源工程不依赖外部包。Cargo Release 编译与运行均返回 0，程序输出 `RUST-NATIVE-1796348700492028300`。CMake 配置、MSVC Release 编译与运行均返回 0，程序输出 `CPP-NATIVE-17963487382656371`。两个程序都在启动时生成标记，验收比对文件头、stdout、程序写入的标记和 Qwen 的最终答复。
- 故意在另一个 Rust 工程加入编译错误，Cargo 返回 101，Qwen 的答复包含编译器输出的 `EXPECTED_NATIVE_COMPILE_ERROR`。在第四个工程拒绝 Cargo 命令，命令记录显示已拒绝，本轮中断，退出码为空，磁盘未生成 `target`。七条执行记录均属于相应的 thread 和 turn。JSON 和桌面日志存放在本机构建目录 `Tests/live-native-build/Release/MUUW7AH8/`。
- 本次按项目外路径边界做对照，留下 10 字节的临时标记 `%LOCALAPPDATA%\GameSproutNativeSandboxProbe\blocked-1b18e2a2`。清理命令被自动审批拒绝，返回 `blocked by policy`，该标记保留在测试机上。
- 委派回归发现两次多余的父任务读取。核对实际输入确认，Strata 已将两段工具返回都交给 Qwen，正确口令已在回执中。随后更新工具说明、主 Agent 指令及回执的证据来源，并在验收请求中明确要求读到回执后只作汇报。命令过长时，回执保留首尾，避免 Windows shell 的长路径挤掉实际命令。完整命令仍保存在本地账本。
- 最终 `SMR2ZPFP` 中父 Agent 直接用子任务证据作答。8K 读取子 Agent 完成读取，16K 测试子 Agent 的命令被拒绝，父 Agent 收到明确原因。切换到 Runtime 未出现 Editor 的审批或记录。重启前后验收 JSON 的 SHA-256 一致。再单独停止测试子任务，待批命令未执行，父任务获得取消结果。三个桌面流程共 55.73 秒，见 `Tests/live-delegation/Release/SMR2ZPFP/`。父 Agent 如何处理已取得的证据仍由模型按指令决定。
- ARM64 Debug 与 Release 的离线回归各通过 9 项。独立读取发布宿主以及两个测试程序的 PE 文件头，三者的 Machine 字段都为 `0xAA64`（ARM64）。模型文件、工具链、用户数据、构建产物和逐轮测试日志均留在本机。

## 2026-12-04 · 每个会话独立选择审批模式

1. 中央对话页的输入框下方新增审批菜单，显示当前模式、各档说明和“了解更多”。“完全访问权限”使用橙色提示。会话运行、恢复或等待审批时锁定选择；空闲时可修改，下一条消息使用新选择。新会话、缺少该字段的历史数据和无法识别的值使用“请求批准”。
2. “请求批准”使用 Codex 工作区沙箱、`on-request` 和人工审批。常规项目内操作可以直接执行。外部路径、网络或命令需要审批时，Qt 展示请求的工作目录、目标、范围或补丁。附加权限只授权到当前回合结束。用户拒绝时返回相应协议的拒绝决定或空权限。
3. “帮我批准”保留工作区沙箱，由 Codex 原生自动审查器审核需要审批的操作。审查请求沿用本机 Qwen，通过父会话标识、审查子线程和模型名校验后共用该会话的预算。每次审查单独记录来源、结果、风险等级及理由，可在控制台查阅。自动审查可以批准或拦截操作，需人工决定的请求进入审批面板。
4. “完全访问权限”选用 `danger-full-access` 和 `never`，工具以启动 AgentApp 的当前系统账户访问文件和网络。切换模式沿用原 thread。适配器同时检查设置更新的响应和服务器回报的生效策略，两者均确认后才发送下一条消息。测试子任务继承父任务该轮的选择；读取子任务继续使用只读沙箱。
5. 模式跟随会话写入本地索引，落盘失败时恢复此前的选择。扩展会话、适配、预算和审批接口后，宿主与插件 ABI 同步升到 8。桌面双启动测试覆盖了菜单选中状态、会话隔离、旧数据迁移、保存失败回滚及重启恢复。
6. 在临时测试项目中通过 Qt 菜单依次选择“帮我批准”“完全访问权限”“请求批准”，三轮沿用同一个原生 Codex 线程。测试提供固定命令，由 8081 上的本地 Qwen 审核第一轮的 `Write-Output`，记录为 `low/approved` 并执行成功。第二轮在项目外的同级目录成功创建文件。第三轮对新请求点击拒绝，目标文件未生成。第二次启动桌面程序后仍能查到三轮记录，Runtime 会话始终保持独立。验收目录为 `Tests/live-approval-modes/Release/96a0b9df38/`，其中 `results.json` 和 `review-requests.json` 分别记录执行结果和实际模型请求。
7. 自动审核、人工审批、工具执行分别记录；同一工具调用的权限申请不会覆盖命令的退出码或输出。子任务回执区分人工拒绝、自动审核拒绝及超时。回合结束、启动回合失败或 Codex 子进程断开时回收本轮的审核路由。
8. ARM64 Debug、Release 各通过 10 项离线回归。Release 的 6 项本地 Qwen 集成测试覆盖双会话对话、项目读取、命令与预算、子任务委派、原生构建及三档审批。`HE395Y3E` 中，模型通过 Cargo 和 CMake 分别编译并运行临时 Rust、C++ 项目，同时通过故意编译失败和人工拒绝两个用例。模型权重、个人配置、测试数据和可执行文件均留在本机。

## 2026-12-04 · Cargo 离线错误与依赖下载审批

1. 核对 09:52 的原始本地会话。当时使用旧版 `untrusted` 工作区策略。Qwen 实际执行了 `cargo build -p codex-ansi-escape`，命令没有 `--offline`。Codex 的 Windows 禁网沙箱在 `windows-sandbox-rs/src/env.rs` 中为子进程设置 `CARGO_NET_OFFLINE=true`。该次构建在获取 `crossterm` 时失败，随后会话直接答复，工具历史中没有联网审批申请。
2. 适配器现在启用 Codex 随当前沙箱和审批策略生成的权限说明。带终端的主 Agent 和测试子 Agent 同时获得简短的 Cargo 诊断说明，会区分命令参数、项目配置和沙箱注入的环境变量。用户明确要求离线或者拒绝申请时，继续遵守其决定。只读子 Agent 保持原角色。
3. 核对实际发给模型的内容。分别以旧版和新版创建会话，再用新版恢复；在同一线程切换访问模式后，两种情况下都只有一份构建说明。最终措辞要求保留原命令的参数、环境和配置，通过本轮审批重试。对恢复请求使用本机 Qwen 的分词器实测，这段说明增加 80 token。
4. 新增可选桌面回归 `Agent.Desktop.LiveDependencyBuild`。每次在本机创建独立的 Cargo 仓库和唯一依赖包，向 Qwen 发送普通编译请求。测试核对原始离线错误、Qt 审批时间、首次 HTTP 请求、下载内容以及程序运行时写出的标记。`48159b3f3276` 中该标记为 `RUST-NATIVE-1796350589364116600`，命令输出、文件内容和模型答复一致。
5. 在独立 Qt 配置中打开真实的 `D:\Github\codex` 工作区，用“请求批准”模式告知 Qwen 本机已有的 Cargo 构建脚本和产物路径。当前检出为 `1df7f6d42b`，含用户已有的未提交修改，Cargo 使用 `--locked` 和 D 盘现有依赖缓存。原生 MSVC 的最终链接在本次对照中运行超过 8 分钟后被停止。实际完成的构建保留 ARM64 MSVC 目标、依赖和 `dev-small` 配置，为最终 `codex-cli` 二进制调用 Rust 自带的 LLVM LLD；本机构建包装器只过滤 LLD 不识别的 MSVC 参数 `/arm64hazardfree`。
6. Qt 记录 `run-102315043` 显示，Qwen 调用终端申请执行本地构建脚本，获批后 Cargo 编译并以 0 退出，耗时 1 分 24 秒。生成 `build-tools/target/aarch64-pc-windows-msvc/dev-small/codex.exe`，大小 359174144 字节，PE 类型为 ARM64，SHA-256 为 `3051D3B1C1AA53CD3D06532A9E8997FE75EF328D4FA447CFADD6AE0FF4176DB1`。同一 Qt 会话接着执行该文件的 `--version`，得到 `codex-cli 0.0.0` 和退出码 0。另行检查 `app-server --help` 成功。本机脚本、缓存、原始会话和二进制均位于忽略目录。
7. 最终 Release 的桌面回归 `3036cccb9a14` 耗时 75.02 秒。Qwen 首次运行原始构建命令后收到该测试独有包名的离线错误；Qt 审批通过后下载包、编译成功并运行，得到 `RUST-NATIVE-1796351533868058000`。测试分别核验 Cargo 的退出状态、下载时间和程序输出。另用实际构建的 `codex.exe app-server` 完成了 stdio `initialize` 握手。此次可直接使用 Release 宿主，正在使用的旧 Debug 宿主锁定了插件，最终 Debug 插件已单独链接到构建树的 `permission-guidance-debug` 目录。

## 2026-12-04 · 阶段 C1，同一项目里的 Editor 与 Runtime 交接需求

1. 左侧会话树新增协作入口。打开同一项目的两个会话，在 Editor 点“协作 → 发起请求”，选择 Runtime 并写明目标、验收条件。两边显示同一个编号，折叠会话也能看到发出或收到、对方名称和进度。右侧可处理请求、切换交付版本，底部时间线列出每次操作的会话、时间、说明和对方收件状态。
2. 新增 `CollaborationModule`。发起方可以退回、签收或撤回，接收方可以接单和交付。读取通知与签收交付分别记录。每次修改核对双方身份与请求修订号；退回时须说明原因，签收针对最新交付。Qt 表单保存打开时的修订，按钮核对按下和松开时显示的版本，避免在看到 R1 时误签随后到达的 R2。
3. 每个请求用一个文件保存双方共用的事件历史。写入成功后才更新内存并通知界面。重启时重建请求编号、收件状态和操作索引；按同一工具调用重试会复用已有结果。请求可关联发起会话已有的子任务，项目和会话归属由模块检查。
4. 新增 `ChangeSetModule` 保存每次交付选择的附件。使用项目相对路径，检查路径及实际打开的文件，在客户端私有数据目录按项目保存内容快照。每次最多 32 个文件、合计 8 MiB。文本、二进制均保留原始字节。打开历史版本时校验快照 SHA-256，工作区文件改名、删除或改写后仍能查看已交付的内容。
5. Codex 适配器为主会话提供 `collaboration_inbox` 和 `collaboration_request`。新主回合看到尚未收件的请求编号及修订号，再按需读取要求或附件。对方填写的文字通过工具结果返回。当前会话由宿主绑定；读取和测试子 Agent 继续使用原角色的工具。收件可以发生在另一会话运行期间，下一主回合由用户发起。
6. 真实 Qwen 验收使用独立测试项目，依次启动三个 Qt 进程。第一次由 Editor 发出 #1。第二次由 Runtime 接单并交付 R1，Editor 退回，Runtime 交付 R2，最后由 Editor 签收。测试程序准备两份不同的 `contract.txt`，交付后将工作区改写成第三份内容。Editor 使用交付快照工具准确报告了 R1 和 R2 的原文。第三次启动后核对两个会话的 thread 和六条事件；无关的 Foundation 会话没有收到该请求。
7. 整个实联用时 166.48 秒。按 thread 检查原始回合，Runtime 收到 #1 的修订 1、4，Editor 收到修订 3、5。签收与重启后两份报告的 SHA-256 同为 `65e0bf2c110cc08d628a2c8ec7cd2eaf5abd642c5029ae2e9d4f6b5b84c64e08`。工件在本机 `AgentApp/build/arm64/Tests/AgentLiveCollaborationView/Release/JCH4GLJ696/`。另用 Windows 原生 Qt 控件完成两次启动的点击验收，截图为 `AgentApp/build/arm64/Tests/AgentCollaborationViewTest/Release/T2DU73ARN5HG/collaboration.png`。
8. ARM64 Release 和 Debug 各通过全部 13 项离线测试，分别用时 12.30 秒和 30.69 秒。新增三项覆盖交付快照、协作状态与桌面交接，包含保存失败回滚、重复工具调用、过期签收、损坏快照、跨项目读取和重启恢复。状态测试最初因 Windows 测试夹具写入 CRLF 而失败，改为写入明确的测试字节后，两种构建均通过。Release 位于 `AgentApp/build/arm64/bin/Release/`，为便于继续使用已经打开的客户端，Debug 在独立构建目录 `AgentApp/build/stage-c-arm64/bin/Debug/` 验证。
9. 用同一 Release 宿主与 8081 上的 Qwen 复测已有功能。双会话对话和重启恢复通过（26.98 秒），主子 Agent 委派、审批隔离与单任务取消通过（121.89 秒），三档审批模式通过（12.38 秒）。合并日志在 `AgentApp/build/stage-c-previous-live.log`。检查暂存清单仅含源码、Qt 表单、构建与测试定义和这次的中文记录。
10. 下一步的 C2 将处理签收后唤醒具体任务、繁忙时排队和重启去重，再接入任务写入范围、worktree 与相对基线的差异。C1 的附件快照记录交付内容，写入归属与联合测试属于后续验收。

## 2026-12-04 · 项目主会话与按目录分工的子会话

1. 用户第一次从 Qt 打开工作区时，客户端自动创建并选中一个项目主会话，负责统筹、协调和验收。主会话的身份由持久项目 ID 派生，再次打开同一项目可取得同一身份。实际 Codex thread 在首次发送消息时创建。
2. 在会话树点“添加子会话”，填写名称、职责和项目内工作目录。可以浏览目录，也可以直接输入相对路径。“保存并继续添加”适合一次配置多个分工。选择子会话后，“编辑分工”可调整其配置。中央对话页显示所选会话的职责和目录。主会话和每个子会话仍可展开自己的主 Agent、执行任务和协作请求。
3. 以本机 GameSprout 的实际目录名配置临时测试项目。Runtime 绑定 `GameSproutRuntime`，GRHI 绑定 `GRHI`，Editor 绑定 `GameSproutEditor`。这些是测试数据，产品中的名称、数量和目录由开发者自定。运行时会重新校验目标目录，目录被移动、删除或重定向时会报告错误。会话空闲时才可更改分工。
4. 适配器为 Codex 启动、恢复及新回合指定当前会话的实际目录和工作区根。结构化文件工具也从该目录开始读取。每轮模型上下文含该会话的角色、目录与职责。项目主会话可从 `collaboration_inbox` 查到业务子会话的分工，用已有 C1 工具定向提需求。模型按会话目录提交附件，也可通过 `path_base=project` 指定项目根。归档时统一换算为项目根相对路径，Qt 表单和收件清单使用该路径。临时子 Agent 继承派单会话的目录，其他会话的私有对话仍由各自 thread 保存。
5. 旧版项目的每条会话记录迁移为子会话，沿用原有名称、会话 ID、Codex thread、审批模式和已有选中项。原有分工缺失时，职责取会话名，目录取项目根，可在界面改为业务目录。专门用一份含两个项目的旧档案验证命名冲突，原名为“项目主会话”的会话仍可恢复，新增主会话名为“项目主会话 (2)”。第二次启动的会话索引与第一次迁移后的文件逐字节相同。
6. 本机 Qwen 实联 `S39AWVGKCT` 用时 33.85 秒。项目主会话实际列出了三位负责者、目录以及本轮随机生成的 Runtime 职责。测试在项目根、Editor、Runtime 和 Runtime/Api 写入同名不同内容的 `scope.txt`。Runtime 第一次读到 `ENGINE-S39AWVGKCT`，在界面改为 `GameSproutRuntime/Api` 后读到 `API-S39AWVGKCT`，客户端重启后又从该目录读到 `RESTORED-S39AWVGKCT`。三次调用的工具账本都记录了对应目录，绑定的 Runtime thread 始终相同。实联数据存放于本机 `AgentApp/build/stage-c-arm64/Tests/project-sessions-live/Release/S39AWVGKCT/`。
7. 扩展会话结构和跨插件执行接口后，插件 ABI 从 8 升到 9。Windows ARM64 的 Debug 构建在 `AgentApp/build/arm64/bin/Debug/`，新版 Release 在 `AgentApp/build/stage-c-arm64/bin/Release/`。用户当前运行的另一份 Release 保留在原目录。
8. 检查窄侧栏时发现，目录和协作状态同时出现会挤掉 Editor、Runtime 的名称。已调整列宽，协作编号和方向与交接状态分两行，完整目录可从中央页和提示查看。原生 Qt 截图分别保存在本机 `Tests/AgentProjectSessionView/Release/TT48N9DX35/team.png` 与 `Tests/AgentCollaborationViewTest/Release/X3UNRAU4DPGA/collaboration.png`，两者位于 Release 构建树。该轮测试还覆盖连续添加三个子会话、拒绝越界目录、目录丢失时停止发送、跨项目切换和重启恢复。
9. 在分目录协作实测 `DA6BEWZ6KX` 中，Runtime 多次在接单时附带创建请求才需要的字段，然后把当前目录中的文件名传给了要求项目根相对路径的交付接口。查看实际工具调用后，调整了错误提示以列出多余字段和可用字段，并让模型默认从自己的工作目录选择附件。路径基准由工具参数决定，实现不搜索其他目录来猜测同名文件。接收方始终按归档清单查阅历史版本。
10. 第二轮 `MHL5ADLBYV` 的 R1 用 `contract.txt`，R2 用 `path_base=project` 和 `GameSproutRuntime/contract.txt`，两次均归档到预期文件。Editor 取得清单后却转去搜索工作区，验收在签收前手动结束了这个临时进程。已在清单中提供读取快照的具体工具名和参数，并让验收从原始 Codex 记录中核对两个版本的读取调用。独立 ARM64 驱动另外验证了十种附件参数，包括两个目录基准、绝对路径、上级路径和设备名。
11. 最终 ARM64 Debug 和 Release 均通过 14 项离线测试，用时分别为 11.78 秒和 8.89 秒。另用本机 Qwen 回归了双会话对话与恢复（25.44 秒）和主子 Agent 委派（51.69 秒）。运行产物、临时项目、模型和本机会话数据均由 Git 忽略。
12. `VGA2V4J7F3` 在项目根目录和 Runtime 目录放了同名附件。核对实际调用，Runtime 的 R1 使用默认基准，R2 显式选择项目根。Editor 从收件工具取得 R1、R2 两份快照并签收，三个桌面进程均正常结束，重启前后报告的 SHA-256 同为 `b94aa9cda7888ada3793149cd53e15ac515619ba76032d0b77d5b03bb0247fc6`。最初的测试日志筛选也匹配到带工具描述的大段上下文，导致 CTest 漏计读取调用。将筛选收窄到工具调用的名称字段后，对这份原始记录和先前一份记录重放断言，均已通过。
13. 从全新配置再次运行正式 CTest。`SNNDKPNQGJ` 在 123.84 秒内完成发起、接单、R1 交付、退回、R2 交付、签收和重启。两次归档的清单路径都是 `GameSproutRuntime/contract.txt`。Editor 逐版本读取附件的调用与两端的定向通知通过原始记录断言。验收日志在 `AgentApp/build/project-assignments-scoped-live.log`。


## 2026-12-04 · 一个子会话负责多个项目目录

1. 创建和编辑子会话时可以选择一个默认目录，并继续手输或浏览添加同项目内的其他目录。选中列表项可以移除或设为默认，原默认目录会留在列表里。“保存并添加下一个会话”清空上一条分工。会话树显示目录数量和默认项，中央对话页列出完整分工，协作收件人提示也可查看范围。
2. SessionModule 将目录按顺序写入本地会话索引。读取旧版单目录时自动补为一项，保留会话 ID、Codex 线程、职责、选中状态和审批模式。每次配置都先校验整组目录，再一次保存。重复引用同一目录只保存一次。项目外路径或不存在的目录会指出具体项，已保存的分工继续有效。发送消息前重新检查所有职责目录，以发现保存后移动或删除目录的情况。
3. Codex 线程启动、恢复和每个新回合都收到同一组工作区根，首项是终端默认 cwd。工作区写入模式显式传入其余可写根，并与 Codex 返回的生效范围核对。临时子 Agent 继承所属会话的目录和相应任务的审批策略。只读任务保留只读策略，完全访问模式按用户既有设置执行。插件 ABI 升为 10。
4. 文件列表、文本检索、文件读取支持传入已绑定的项目相对目录名 `root`，省略时使用默认目录。工具记录保存请求和实际访问的绝对目录。子任务回执和工具面板可区分不同职责目录里的同名文件。主会话通过协作收件工具的 `peers` 查看各会话职责及完整目录。交付支持以某个职责目录为基准选择附件，也可以用项目相对路径在一次交付中列出多个目录中的文件。
5. 新增回归用界面在一个 Foundation 会话里配置实现、接口和测试三个目录，并检查重复添加、移除、设为默认、编辑取消、无效范围整体拒绝、重启后恢复和旧版单目录迁移。三个目录各放一份同名文件，内容独立随机生成，重启前替换为新值。实时验收同时比对模型答复、每次调用的目录参数以及执行记录中的实际路径。
6. 本机 Codex 的工作区写入回执把默认目录隐含在 cwd 中，writableRoots 单列其他目录。根据实际回执修正审批匹配，并加入回归，分别验证精确匹配、多一个目录和少一个目录。ARM64 Debug、Release 各通过 14 项离线测试。首次同时并行启动多组 Qt 测试时，Debug 中三个进程启动超时；降低并发后全套通过。新增的权限精确匹配断言也已在两种配置下重新编译验证。
7. 在隔离项目 `93HTM6X7WL`，本地 Qwen 驱动 Editor 与 Runtime 完成发起、接单、R1 交付、退回、R2 交付、签收和重启。Runtime 默认目录与次目录各有 `contract.txt`。R1 实际用 `root=GameSproutRuntime` 选择次目录，项目工具拒绝了一次未绑定的 `root=.`。Editor 从协作快照读到了两版不同原文。重启前后的验收记录 SHA-256 同为 `573eaae2d10e51f63d742471551fc9771b826383324167cc55e87336671a6fad`。
8. 子 Agent 实测 `KZA87X7Q` 中，Editor 默认目录有同名诱饵，读取子 Agent 按 `root=EditorTests` 从第二目录取得随机口令并交回主 Agent。测试子 Agent 在默认目录发起 CTest 审批，用户拒绝后没有执行。切换到 Runtime、重启以及单独取消子任务的检查均通过，三次桌面启动共 66.07 秒。
9. 初次实时查询分工时，Qwen 已经收到完整的协作名册，却继续搜索源码来核实会话职责。中止这一隔离测试后，明确把名册中的 responsibility 和 relative_directories 作为配置来源，源码检索用于代码和构建问题。调整后在全新测试目录 `279QVWKY8X` 重跑，主会话一次查询即列出四个子会话分工。
10. `279QVWKY8X` 的 Foundation 会话分别从 `GFoundation`、`GFoundationApi`、`GFoundationTests` 读取 `scope.txt`，三者原文都与测试预置值一致。关闭桌面、更换三份文件内容、再启动后，同一线程重新读取三个目录并报告新值。Runtime 也在原线程上切换到自己的 Api 目录。完整两次桌面启动共 67.40 秒。新窗口截图位于该测试目录的 `multiple-directories.png`。调试与发布程序、模型、临时工程、截图和会话数据均留在 Git 忽略目录。
11. 日常使用的 ARM64 Debug 路径和标准 Release 路径均已更新。用前者再跑 14 项离线测试全部通过，用时 71.83 秒。


## 2026-12-04 · 对话页区分回合结束与命令退出

1. 从本机项目主会话的 Codex 记录核对这次「全量分析当前项目」。主会话给出了报告并正常结束，工具记录包含 47 次终端调用，其中 42 次返回非零。最后一条终端调用统计 Go 源文件的 CRLF，随后项目读取工具仍成功返回了两个文件。回合内也有独立的 Go 编译诊断。此前中央页用最后一条命令的结果显示为「本轮命令失败」，用户难以区分报告状态和命令结果。
2. 在原项目只读重放最后的统计。Windows PowerShell 5.1 调用 WSL/Python，输出共 66 个 Go 文件、61 个在前 4096 字节检测到 CRLF。WSL 启动的本机代理提示写入标准错误，原命令使用 `2>$null`。PowerShell 此时的 `$?` 为 False，WSL 的 `$LASTEXITCODE` 却是 0。按原形式结束外层进程得到 1，显式 `exit $LASTEXITCODE` 得到 0。终端 Agent 的指令据此提示保留标准错误，在单条 WSL 检查后传递实际退出码。历史记录保留当时观测的退出码。
3. 中央页按当前会话的主线程和回合筛选执行记录，分别显示回合结束、已取得退出码的命令数和非零退出数。命令被拒绝而未执行时保留审批结果；其他回合、子线程和单独的审批记录不计入执行数。点击「查看命令」会打开控制台并选中本轮最近一次非零退出记录，可检查命令、工作目录、输出和退出码。当前会话没有非零退出时，该入口定位本轮最近的命令。
4. 发生 Codex 回合错误时，中央页优先显示服务端原因。恢复历史会话也读取最后一轮的错误信息。ConsoleUI 增加按会话 ID 和记录 ID 定位的方法，宿主与插件 ABI 同步升为 11。
5. 增加离线 Qt 回归：主线程同一回合先非零退出、后成功，另有拒绝的命令，同时插入旧回合和子线程记录。分别核对计数、原答复以及查看详情后实际选中的命令；切换会话和重启后重做断言，并校验失败回合能恢复服务端错误。ARM64 Release 和独立 Debug 构建各通过 15 项离线回归。
6. 用实际 Release 程序和 Codex 从隔离副本恢复截图对应的原始线程，未发送新模型请求。恢复出的原答复及 47 条终端记录可见，中央页显示「本轮已结束 · 执行 47 条命令，42 条非零退出（最近非零退出码 1）」。点击「查看命令」定位到那次 WSL/Python 统计，显示原始输出和退出码，结果保存在本机忽略目录 `AgentApp/build/history-ui-evidence/result.json`。
7. 额外用本地 Qwen 走原生终端构建验收。第一次隔离启动缺少测试专用的 Rust 路径，停止该测试进程后使用现有工具链重试。随后一次构建出 C++ 产物，但测试驱动误拒了带引号的本地产物绝对路径。已修正测试驱动对该已知路径的识别，并回放原记录和五种越出测试范围的命令。最终用例 `8TB63Z5L` 在 116.42 秒内通过，覆盖 Rust、CMake 编译运行、真实编译错误和拒绝后停止。生产端审批规则沿用原设置。

<a id="log-dispatch-20261204"></a>

## 2026-12-04 · GFoundation Log 双会话派单复盘与 C2 验收设计

**版本基线。** `a5b881b` 已实现同项目会话之间的请求、版本交付和签收；`b836578` 新增项目主会话与按职责配置的子会话；`bdac988` 将单目录扩展为有序的职责目录列表；`67b4b05` 将回合结果与命令退出码分开，并能从中央页定位控制台记录。多目录与退出码回归的实测结果见上两节。本次提交补充设计和排查记录，C2 的自动唤醒仍待开发。

### 主会话实际做了什么

以下均为北京时间。以 GoEngine-Services 的项目主会话为起点，对照 Codex 回合记录、Strata 请求统计、工具记录和持久化协作历史。这里的“测试”指用户配置的测试会话。

| 时间 | 已核实的事件 | 如何解读 |
|---|---|---|
| 12:05 至 12:07:28 | 上一轮全项目分析读取了 `GFoundationUtils/SafeSystem.go`、`GFoundationTests/TcpLifecycleTest/TcpLifecycleTest.go` 和 `GFoundationUtils/SPSCBuffer.go`，随后结束。 | 截图中这三条“已完成”属于上一轮。把它们接在本轮用户消息下，会让人误以为主 Agent 又在扫描相同文件。 |
| 13:01:50 | 项目主会话收到“完善 GFoundation 的 Log 功能”。GFoundation 会话已绑定 `GFoundation`、`GFoundationApi`、`GFoundationUtils` 三个目录；测试会话负责 `GFoundationTests`。 | 已有分工足以确定实现与测试的候选负责人。此时两个会话均尚未收到本轮派单。 |
| 13:01:50 至 13:03:53 | 首次模型请求输入 85,891 token，缓存复用 0。Strata 处理输入耗时 115.950 秒；随后用 2.058 秒生成 96 token，约 46.7 token/s。13:03:53 出现本轮首批文件读取。 | 最初近两分钟主要花在读取输入上下文。界面的 128K 是配置上限。下一次请求输入 87,570 token，其中复用 85,986 token，仅处理新增的 1,584 token，用时 2.982 秒。 |
| 13:04:32 | 主会话首次向 GFoundation 建单，在 `create` 参数里带入交付用的 `note` 与 `paths`，工具拒绝。 | 这次调用没有生成工单。参数提示需按动作给出，使模型能区分建单和交付。 |
| 13:04:48 至 13:04:51 | 主会话修正参数，成功创建实现单 #1，要求 GFoundation 完善 Log 并修正签名。随后发起方尝试对自己发出的通知执行 `ack`，被拒绝。 | #1 已进入目标收件记录。发起方的这次操作不能替收件方确认已读或接单。 |
| 13:05:07 | 主会话成功创建测试单 #2，要求测试会话覆盖 Log 回归与压力测试。任务文字称 GFoundation 已经在实施，当时 #1 的历史中只有建单事件。 | 任务描述是主 Agent 写给收件方的文字。界面据此标记“正在实现”会误报状态。 |
| 13:05:29 | 项目主会话发出 `task_complete`，距收到用户消息约 3 分 39 秒。此刻 #1、#2 均为 `open`，各只有一条 `create`；两个收件会话均尚未建立执行线程。 | 可以确认两张单已发出。截至该时点，自动启动的实现、测试回合各为 0，未见接单、代码交付或测试结果。 |

### 界面为何让人以为任务停住了

1. 中央页在 `RefreshTools` 中按会话读取全部工具记录，列表跨回合显示；命令结果摘要则按最近主回合计算。两处时间范围不同，截图中看到的三条读取无法说明当前主 Agent 的活动。改进后的验收应覆盖连续两轮、切换会话与重启恢复，核对当轮列表和独立历史记录。[中央对话页](../AgentApp/Views/SessionUI/SessionUI.cpp)
2. 左树的“处理本轮请求”和中央页的“正在等待 Qwen 回复”没有区分模型处理长输入、生成派单参数、等待对方开工。标题、表格和代码块也按纯文本插入，较长的上一轮答复占据视野。验收时分别检查时间来源、当轮动作与 Markdown 显示，不从耗时推断模型卡死。[中央对话页](../AgentApp/Views/SessionUI/SessionUI.cpp)
3. C1 把收件编号与修订号注入目标会话的下一次主回合。要让此前没有线程的收件方实际开始工作，C2 还需启动目标回合、在繁忙时排队、重启后对账，并把启动和接单事件呈现在会话树上。实现与测试可以各自推进，联调需要绑定具体交付版本。本次把可复现的操作及通过条件写入架构文档。[收件上下文实现](../AgentApp/Modules/CodexAdapterModule/CollaborationTools.cpp) · [阶段 C2 验收设计](GameSproutAgent-第一版架构设计.md#c2-session-dispatch)

## 2026-12-04 · 阶段 C2，自动接单、执行、交付与主会话验收

1. 项目主会话派给直属职责会话的单据由 SessionModule 自动接单。按工单记录执行方、修订号、执行或验收阶段、运行回合和阻塞原因。空闲时打开收件会话并启动回合；同一会话繁忙时排队，用户选中的项目与会话保持原状。升级时也会接管已由用户手工接单的旧请求。[调度实现](../AgentApp/Modules/SessionModule/CollaborationDispatch.cpp)
2. 收件方调用协作工具提交实际说明与文件，产生交付版本。调度器再将验收排入项目主会话。主会话查阅对应版本并核对结果后签收，有具体问题时退回原负责人。文字答复未产生业务回执时安排一次核对，仍缺回执则显示阻塞，队列中的其他单可继续。
3. 左树的会话、主 Agent 和工单行共用调度事实。能定位本轮实际读取或运行的命令，已完成的动作标成“上步”。右侧协作面板显示自动进展，平级会话仍支持原有人工交接。宿主与插件 ABI 升至 12。[会话树](../AgentApp/Views/HierarchyUI/HierarchyUI.cpp) · [协作面板](../AgentApp/Views/CollaborationUI/CollaborationUI.cpp)
4. 离线 Qt 回归使用真实协作与会话模块，模拟模型工具回执。覆盖执行方和主会话同时繁忙、两张单在同一收件方排队、三次启动恢复、每张单只有一个 R1，以及一次补核后仍无回执时标记阻塞。此项检验时序与持久化；下列真实工单单独核对模型行为。[回归入口](../AgentApp/Tests/AutomaticDispatchView.cpp)
5. 真实项目采用 GoEngine-Services 原来的 #1 和 #2。切换客户端前保存了源码、现有未提交修改、Bin 和两张工单的运行前副本。#1 早在 13:10:00 已由用户接单，升级时仍无线程。新版在 13:18:31 自动接了 #2。13:18:32 两个职责会话各自启动主回合，GFoundation 读取 #1 的验收条件，测试会话读取 #2 并检查 Regression 入口。两者沿用各自既有的目录和审批设置。
6. 测试会话原为“请求批准”，在 WSL 命令上等待授权。经用户明确授权，本次仅对 #2 执行方启用“帮我批准”。启动参数 `--review-with-guardian=2` 绑定工单、项目与原收件人，使用现有本地审查器逐条判断。会话保存的模式始终为“请求批准”。主会话验收、该测试会话的普通回合及其他工单继续采用各自原设置。签收或撤回后释放临时授权。
7. 为加载新程序，先中断两条在途执行回合，再由客户端核对原线程终态和已有成果。13:42 两个子会话各启动了一次接续。#1 用 `--continue-collaboration=1` 绑定原工单和修订，#2 由针对本单的一次审批恢复接续。重启与接续没有写入交付或签收事件。
8. 启动前在 WSL 复查旧工作区，API 的 `undefined: level` 和 Logger 的语法错误均可复现。13:48 后，#1 的真实工具记录和工作区比对先后确认 `Logger.go`、`GFoundationApi.go`、`GFoundation.go` 被修改。这个阶段只证明实现会话已经动手；交付以工单版本为据，测试以对应命令、退出码和覆盖内容为据。
9. 现场有两个会话竞争同一个 Strata 推理槽。一条 GFoundation 请求包含 93,776 个输入 token，复用为 0，预填充耗时 124.558 秒，随后生成速度为 55.0 token/s。引擎记录其快照约 2,061 MiB，超过 1,280 MiB 的 RAM 会话缓存预算。相邻请求包含 31,152 个输入 token，复用 30,907 个，预填充耗时 1.147 秒。单次生成速度与用户等待工具往返的总时间分别记录。

## 2026-12-04 · 在独立 ParcelLab 项目验证协作模式和 Agent 上下文

1. GoEngine 实验于 14:03 随客户端退出中断。两张原工单均只有建单和接单记录。按用户变更后的要求，后续实验使用独立项目。临时调整的 GFoundation 上下文已恢复到 128K，测试会话原审批模式为“请求批准”，未签收的实现改动保留在原工作区。
2. 在“项目”面板切换串行或并行，选择保存到该项目。新项目及没有此字段的旧项目默认串行。同一项目内，普通聊天、自动工单、验收、临时子 Agent 全部经过 ProjectExecutionModule 的同一条队列。串行时最多一个 Agent 取得执行位，其他项目保有自己的队列。并行切回串行时，界面列出已经启动的 Agent，等待它们收尾后执行新限制。切换过程中调度器停止放行新的 Agent。
3. 串行中，父 Agent 等待委派回执时让出执行位。已启动的工具先收尾，排队的子 Agent 轮流取得执行位、创建线程并工作。待所有子任务结束，父 Agent 也要重新取得位置才能收到回执并继续。左树分别显示排队、工作和等待子 Agent。排队期间可以取消，已交给 Codex 的回合在断线后依据原线程和回合核对。尚未发出的普通消息中断后恢复为草稿。由此避免重启时把同一用户请求或工单执行两次。[项目调度](../AgentApp/Modules/ProjectExecutionModule/ProjectExecutionModule.cpp) · [委派与回执](../AgentApp/Modules/CodexAdapterModule/ChildAgents.cpp)
4. ContextBudgetModule 按 Agent 身份保存预算、用量和最近一次决策。项目主 Agent 默认 64K，职责主 Agent 默认 32K，读取子 Agent 默认 8K，测试子 Agent 默认 16K，审批 Agent 默认 32K。旧预算迁入对应主 Agent；在下一次请求应用角色预算并核对服务端上限。预算截断优先处理较旧的工具输出。插件 ABI 已更新为 14。
5. 自动审批模型也经过推理排队。本机父 Agent、审核者和普通请求共用单槽。远端中继按项目模式调度，属于同一父线程的审核请求互斥。队列轮到审批时重新核对该回合的授权。会话有正在进行的人工或自动审批时，调度器保留执行位。[预算中继](../AgentApp/Modules/ContextBudgetModule/budget_guard.py)

### ParcelLab 实测步骤与判据

每种模式单独创建一个 ParcelLab 项目和一份 AgentApp 配置。两个职责会话 Packing、Shipping 各绑定同名子目录，其中的 `specification.txt` 保存随机规则，`rule.py` 的初始实现统一返回 0。两次实验都使用本机 Strata 已加载的 Qwen。[工作区生成与验收脚本](../AgentApp/Tests/CheckLiveCollaboration.py)

1. 测试驱动通过项目主会话的建单接口创建两张工单。两个职责会话自动接单，实际调用 Qwen 读取各自的规范、修改代码并通过 MCP 交付对应的 `rule.py` 快照。项目主 Agent 读取交付版本后签收。每张单都核对了建单、调度器接单、MCP 交付和 MCP 签收四个事件。
2. 主 Agent 一次委派两个只读子 Agent，分别读取 Packing 和 Shipping 的规范。第一个子 Agent 开工时，测试驱动向 Packing 会话发送普通消息，要求回复 `PARCEL-CHECKED`。同时观测项目执行位、子 Agent 状态、父 Agent 让位和消息排队事件，最后从 Packing 自己的对话中核对回信。[Qt 实测驱动](../AgentApp/Tests/LiveParcelLabView.cpp)
3. 桌面进程退出后，用独立的 Python 断言执行两份已交付代码，每份分别代入 0、7、19。提交前又在两个已保存的实验目录各运行一次 `py -3 -B verify.py`，总计 12 条断言全部通过。

| 核验项 | 串行 | 并行 |
|---|---:|---:|
| 本次运行编号 | `serial-4108f7e1c4` | `parallel-9c0cdd6ffd` |
| Packing / Shipping 交付的算式 | `n + 6` / `n * 8` | `n + 11` / `n * 5` |
| 自动交付并由主会话签收 | 2/2 单 | 2/2 单 |
| 实际代码断言 | 6/6 通过 | 6/6 通过 |
| 全项目同时占用执行位的 Agent 峰值 | **1** | **3** |
| 同时运行的只读子 Agent 峰值 | 1 | 2 |
| 父 Agent 委派时让出执行位 | 是 | 是 |
| 子 Agent 运行期间发给 Packing 的消息 | 排队后自动回复 | 直接开始并回复 |
| 桌面开始打开项目至收齐回执与聊天回复 | 300.896 秒 | 341.657 秒 |

并行运行期间，两个只读子 Agent 和另一个职责会话可以同时取得执行位。本机 Strata 的一个槽位轮流处理它们的模型请求。两组使用不同算式，模型生成的内容、工具往返次数和缓存命中情况也不同。这两次耗时适合记录端到端体验，无法据此推算并行加速比。

### 五个实际运行 Agent 的上下文

每个单元格依次列出末次请求的输入 token、输出 token，以及该 Agent 累计的请求次数。两个只读子 Agent 都由项目主 Agent 派出，下表按它们实际读取的目录命名。

| Agent | 配置窗口（token） | 串行：输入 / 输出 / 请求数 | 并行：输入 / 输出 / 请求数 |
|---|---:|---:|---:|
| 项目主 Agent | 65,536 | 14,022 / 374 / 21 | 14,624 / 216 / 19 |
| Packing 职责主 Agent | 32,768 | 7,250 / 6 / 11 | 9,309 / 6 / 15 |
| Shipping 职责主 Agent | 32,768 | 7,366 / 373 / 10 | 7,847 / 614 / 13 |
| 读取 Packing 的子 Agent | 8,192 | 1,749 / 115 / 3 | 1,624 / 72 / 2 |
| 读取 Shipping 的子 Agent | 8,192 | 1,915 / 184 / 5 | 1,622 / 61 / 2 |

以上数据来自各 Agent 独立的预算记录。测试子 Agent 的 16K 默认值由预算回归覆盖。审批 Agent 的 32K 默认值及身份绑定另有预算和审批测试覆盖。最终 Release 程序的本地 Qwen 审批试验耗时 31.76 秒，用固定命令触发三种审批模式，核对真实 Qwen 的审查结果、对应父线程、独立审核线程、文件结果和重启后保存的状态。[预算回归](../AgentApp/Tests/AgentBudgetView.cpp) · [审批实测](../AgentApp/Tests/CheckLiveApprovalModes.py)

### 构建与复测

Windows ARM64 的 Debug 和 Release 均已构建。提交前复跑 Release 的 25 项离线回归，全部通过，耗时 8.41 秒。覆盖跨会话排队、父子让位、取消、切换协作模式、原回合断线恢复、审批互斥及预算迁移。受控的 Qt/MCP 和 HTTP 测试负责复现执行时序，上述 ParcelLab 两组运行记录提供真实模型交付代码与签收的证据。

在仓库根目录使用已配置 Qt 和 Foundation 的 ARM64 构建目录，先启用真实模型测试并编译。待本机 `127.0.0.1:8081/health` 返回 `loaded: true` 后运行最后一行。两组实验使用各自新建的工作区和 `AGENTAPP_DATA_DIR`，不会复用个人会话。[CTest 入口](../AgentApp/Tests/CMakeLists.txt)

```powershell
cmake -S AgentApp -B AgentApp/build/arm64 -DBUILD_TESTING=ON -DAGENTAPP_TEST_LIVE_QWEN=ON
cmake --build AgentApp/build/arm64 --config Release
ctest --test-dir AgentApp/build/arm64 -C Release -LE local-qwen --output-on-failure
ctest --test-dir AgentApp/build/arm64 -C Release -R '^Agent\.Desktop\.LiveCollaboration\.(serial|parallel)$' --output-on-failure
```

仓库保留测试驱动、上表的汇总数值和复现命令。此次实测的生成项目、会话、工单快照和原始日志留在本机 `runtime/parcel-lab-checks/`。按上述 CTest 命令复测时，新的实验数据写入构建目录的 `Tests/collaboration-lab/Release/`。提交前核对了暂存文件及忽略规则，模型目录 `Models/`、`packs/` 和本机运行、编译目录均由 Git 忽略。[仓库忽略规则](../.gitignore)

## 2026-12-04 · 在 Codex 默认基础指令上加载 Agent 角色和当前项目

原先打开线程时，主 Agent 与子 Agent 都通过 `baseInstructions` 将 Codex 的基础指令替换成客户端自写的角色说明。第一句中的“in GameSprout”还可能与用户实际打开的项目混淆。此次调整涉及 Qt 适配器和协议回归，比较实验使用独立的临时仓库。

1. **保留基础指令。** 新建和恢复线程的请求均省略 `baseInstructions`。实测新建的 Qwen 线程选择了已安装 Codex 自带的默认基础指令，进入模型请求的第一段有 17,174 个字符。
2. **合并角色规则。** Qt 先按该 Agent 的默认工作目录调用 `config/read`。Codex 会用显式的 `developerInstructions` 覆盖配置中的同名设置，因此适配器先取有效的 `developer_instructions`，再追加主 Agent 或子 Agent 的规则。找不到有效配置或请求超时，会返回具体错误。[适配器实现](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp)
3. **逐回合指定项目。** 通过所属会话的项目 ID 获取项目名，连同职责、目录标签与本回合实际工作根目录送入 `gamesprout_session`。同一个客户端可以同时运行不同项目。切换前台选中的项目，不会改变后台 Agent 收到的身份。[资料组装](../AgentApp/Modules/CodexAdapterModule/CollaborationTools.cpp)
4. **验证历史恢复。** 在隔离环境创建带旧指令的线程，完成一轮对话后正常关闭 app-server，重新启动并恢复同一线程。下一次模型请求仍带旧基础指令和先前的开发者文本。同条件新建的线程同时收到默认基础指令、当前目录配置和新角色规则。历史线程继续按原 ID 恢复。
5. **验证项目边界。** ARM64 Debug 和 Release 均编译成功，两种配置各通过 25 项离线回归。新增断言核对主 Agent、子 Agent、恢复线程、两个不同项目及多个职责目录。用真实 Qt 适配器连接受控服务，检查实际发出的协议字段。[协议回归](../AgentApp/Tests/CheckProjectExecutionProtocol.py)

### 同一台 Strata 上的旧版和新版对照

在三个独立样例项目中，对新旧适配器各发一次相同问题。六次都使用真实桌面程序、新线程、相同的本地 Qwen、相同工具、`effort=none` 和 4,096 token 输出上限。每个回合的等待上限为 230 秒。记录工具调用与返回值，再用实际文件逐条核对最终答复。表中的时间从启动测试进程计至退出，包含应用启动和收尾。

| 用户问题与核对依据 | 旧版 | 新版 |
|---|---|---|
| 日志追加在哪一行？`engine/records/sink_batch.py` 第 1 行定义函数，第 3 行写入 | 第 3 次工具调用已读到全部三行，之后继续检查。共 59 次工具调用，回合超时，无最终答复 | 38.06 秒，12 次工具调用，答对路径、函数和两个行号 |
| 重试上限是多少？`routing/wire/cap_rules.py` 第 3 行定义函数，第 4 行返回 17 | 39.01 秒，14 次工具调用，答对 | 30.70 秒，11 次工具调用，答对 |
| 有人说 `CalibrationReporter.py` 负责零点矫正，能否核实？实际函数在 `drivers/analog/offset_math.py:3` | 44.48 秒，17 次工具调用，正确定位。通过仓库文件清单核实传闻 | 33.31 秒，14 次工具调用，正确定位。不过第 5 次调用尝试读取未经证实的 `client/CalibrationReporter.py`，收到路径错误。最终回答声称列出目录全部文件，漏掉已读取的 `README.md` |

第三题的文件名来自用户提问，`client/` 是新版模型自行补上的。工具拒绝了这次读取，六次实测前后的样例文件内容也逐一核对一致。第一题的旧版记录中，59 个调用均有回执，离线重放也能看到正确的三行源码。此次对照可以验证指令已分层、若干任务能够完成，也直接重现了新版仍可能猜错路径。每个问题每版只跑一次，无法据此估计普遍错误率或推算性能提升。逐次调用及逐组结果在本机 `runtime/instruction-ab-a818eab1/`。

### 8K 只读子 Agent 复测

在新的 `CourierEvidenceLab` 项目，把随机口令写进 `handbook/route.txt` 的第 2 行，向主 Agent 只提供文件位置、行号和委派要求。真实 Qwen 调用 `delegate_tasks`，单独的 8K 子线程通过 `read_file` 读到口令。主 Agent 回传的口令与文件一致。回合耗时 34.28 秒，子 Agent 状态为 `completed`，共 2 次模型请求，末次输入 5,408 token、输出 86 token，两次均通过预算检查。原始记录在本机 `runtime/instruction-layers/reader-c30ac1f0b3/`。

另用受控模型回复驱动 Qt 和 MCP，接入部署使用的 Strata 分词器，让子 Agent 连续读取清单和 80 行源码。最后一次输入计数为 7,519，超过 8K 档输入上限 6,136。中继按现有规则缩短工具回执，重新计数得到 5,799 后转发，保留 2,048 token 输出预算。两项实验共同覆盖实际问答和接近窗口上限时的处理。[预算中继](../AgentApp/Modules/ContextBudgetModule/budget_guard.py)

## 2026-12-04 · 本地 Qwen 原生编辑、执行环境与排队恢复

### 核对原生文件编辑

1. Codex 为未登记的模型选择通用能力。此前在发给本地 Qwen 的实际请求里能找到终端和项目读取工具，缺少原生 `apply_patch`。用同一个 Strata 端点提交 Codex 原生工具定义，服务返回了带调用编号的 `custom_tool_call`。随后在独立 Qt 工程样例中，32K 主 Agent 用该工具把 `Names()` 中的 `return nil` 改为 `return []string{"Cedar"}`。独立验收在修改前后执行同一个 Go 测试，分别得到退出码 1 和 0。磁盘差异只有一行，整轮约 25 秒。
2. Qt 适配器为默认 8081 本地服务上的 `qwen3.8-flash-next` 会话主 Agent 提供 `freeform` 编辑能力。项目主会话和职责会话都走这条路径。配置已经指定的模型目录优先，其他模型、端点和委派子 Agent 继续使用其有效配置。缺少 Codex 源码子模块时模块仍可单独编译并使用已安装的模型目录。[模型元数据](../AgentApp/Modules/CodexAdapterModule/qwen.json)
3. 基础指令取自仓库固定版本的 Codex 通用模型模板。与当前安装版本记录的通用模板原文核对一致。自定义模型目录会使这个版本的 Codex 保留通用模板的 Planning 段，即使桌面端已关闭计划工具；因此模型实际可见的基础指令长度与旧版不同。用户配置、历史线程和产品角色仍按各自的配置层处理。

### 核对操作系统、Shell 与工作目录

首轮 GoDesk 中，适配器关闭了 `include_environment_context`。Qwen 收到工作区路径，并在 WSL 检查说明里见到过“Windows PowerShell”，但第一次调用终端前的请求缺少当前 Shell 字段。它在正确的 `Core` 工作目录执行 `ls -la; echo '---'; cat lookup.go`。`pwsh.exe` 将 `ls` 解析为 `Get-ChildItem` 并报告找不到 `la` 参数；末尾的文件读取成功，整条命令仍返回 0。该记录说明验收需要核对具体步骤的输出。

现在由 Codex 提供当前 Agent 的实际 Shell 和工作目录，Qt 则从运行本地工具的机器取得系统名称，在主 Agent 与委派子 Agent 的每回合项目上下文中传递 `host_os`。验证时保留原线程 ID，先用旧模块执行，再重启加载新模块。升级后的第一次模型请求同时含原项目目录、`<shell>powershell</shell>` 与 `Windows 11 Version 26H1`。新开的线程也收到上述字段。在新的 GoDesk 实测中，开发 Agent 第一条终端命令使用了 `Get-ChildItem -Force`。[线程配置](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp) · [每回合项目上下文](../AgentApp/Modules/CodexAdapterModule/CollaborationTools.cpp)

### 串行工单的重启边界

之前，等待串行准入的工单可能已分配 Codex 临时线程，此时第一回合尚未提交，磁盘上没有对应的会话历史。重启后按旧线程恢复会得到 `no rollout found`。调度器现在核对持久化准入记录，只有能确认尚未提交的工单才重新分配线程，沿用原工单编号。对可能已经提交且拿不到回执的工作，保留原线程并阻塞，避免重复执行。隔离协议回归用旧版复现原故障，用新版覆盖执行中与排队中的两张工单、再次重启和缺少准入证据的反例。[恢复逻辑](../AgentApp/Modules/SessionModule/SessionModule.cpp) · [重启验收](../AgentApp/Tests/CheckQueuedDispatchRecovery.py)

### 每一次模型调用都带上当前 Agent 的事实

1. **从执行器获取事实。** Qt 进程通过 `environment/info` 查询真正运行工具的本地 Codex。此次得到 Shell 名称 `powershell`，操作系统由 Qt 读取为 `Windows 11 Version 26H1`。进入另一个操作系统或换用其他 Shell 时，接入层读取对应的实际值。协议回归在 Windows 上分别返回 bash、zsh，重开原线程后核对更新后的名称。
2. **绑定到具体 Agent。** 打开线程和提交回合时，将操作系统、Shell、当前目录、工作根、项目及会话身份、Agent 身份与角色、当前职责、沙箱及审批策略写入该 Agent 的预算记录。子 Agent 的职责取自本次委派目标。审批 Agent 有自己的身份并关联父回合。旧记录在打开时补齐；绑定改到另一个线程时会清除旧快照。插件接口此次升至 ABI 15。[预算绑定](../AgentApp/Modules/ContextBudgetModule/ContextBudgetModule.cpp)
3. **在发给模型之前附加。** 预算中继按真实请求头选择唯一预算绑定，排队后再次核对线程与事实快照。对本地 Qwen 的完整历史请求，将一份事实数据加入实际输入，再计 token、按需截短工具输出并转发。项目名和职责作为用户级数据，固定资料不参与工具输出截短。空历史或只有孤立工具回执的本地请求会被拒绝。历史不需要充当系统信息的来源。[中继实现](../AgentApp/Modules/ContextBudgetModule/budget_guard.py)
4. **检验输入形状。** 协议和中继回归覆盖首次请求、工具续问、超预算、旧会话恢复、两个项目交错请求和审批 Agent。用部署中的 Strata 模板与词表离线渲染一段真实 Qt 历史，包含三次工具返回；本地文本摘要后的请求也能看到固定事实，当前用户任务保留。当前 Strata 接受完整历史和文本摘要，拒绝外置历史标识及远端加密压缩项。本机 Debug、Release 各通过 26 项离线测试。[中继回归](../AgentApp/Tests/BudgetRelayTests.py)

### 独立 GoDesk 的端到端结果

在项目级串行、三个 Agent 各 32K、“请求批准”的条件下，验收驱动通过项目主会话的工单接口向 Core 和 Checks 各建立一单；开发、写测试和签收由真实本地 Qwen 执行。两单都依次建立、自动接单、交付文件快照、由主会话签收，各事件只发生一次。在测试单等待准入时正常退出 Qt，核对准入日志后重新启动。恢复后仍为原项目、原职责会话和原 #2；临时 Codex 线程没有回合历史，调度器重建了执行线程。检查全项目的会话记录，测试单执行一次。

| 实际请求来源 | 重启前 | 重启后 | 每次事实核对 |
|---|---:|---:|---|
| 项目主会话 | 10 | 7 | 项目根目录，身份匹配 |
| Core 开发会话 | 10 | 0 | Core 职责目录，身份匹配 |
| Checks 测试会话 | 0 | 13 | Checks 职责目录，身份匹配 |

共捕获 40 条发送到 8081 的模型请求，其中 37 条携带工具回执。40 条各有一份固定上下文，OS、Shell、项目、Agent、当前目录及根目录都核对一致。逐 Agent 的物理请求数量与预算计数一致。摘要保存在本机 `runtime/go-editor-lab/go-b1622d0aa3/frame-verification.json`。

Checks 最初按目录名写出 `Core.Directory`，Go 编译器指出导入的包名为 `core`，两个用例均未执行。模型收到真实错误后通过第二次原生补丁显式设置导入别名。修正后的同一组测试对占位实现得到退出码 1，对交付实现得到 0；替换为错误标签、让未知输入返回非空的两个反例也分别使对应的用例失败。验收逐条解析 Go 测试事件，阻止把编译失败或外层 PowerShell 的 0 误判为红绿证据。[验收脚本](../AgentApp/Tests/CheckLiveGoEditor.py)

早期两次 Ask 实验中真实发生过 WSL 访问被拒、额外清理请求被拒。另一次查明给 Windows 沙箱指定的临时目录无法写入。最终夹具让 Go 使用每个职责目录下的独立临时目录和缓存，并通过本地 Git 排除规则隔离缓存。此次验证使用 Windows ARM64 Go，真实 GoEngine-Services 的构建约定使用 WSL。这次没有向正式仓库派发 Log 工单；对先前 143 个基线文件逐一校验，内容差异和新增文件均为零。

### Windows、Linux 和 macOS 客户端的上下文核对

Qt 从运行工具的客户端取得系统显示名 `host_os` 和内核类型 `host_kernel`。本地 Codex 的 `environment/info` 提供 Shell；即使指向同一台 Qwen 服务器，不同客户端也可以使用不同的 Shell 和工作目录。PowerShell 专用的 WSL 退出码说明只在 Windows 宿主且执行器报告 PowerShell 时加入。[适配器](../AgentApp/Modules/CodexAdapterModule/CollaborationTools.cpp)

在 ARM64 Ubuntu 24.04.5 LTS（WSL2）中运行 Linux Qt Core 和原生 Linux Codex。Qt 返回 `Ubuntu 24.04.5 LTS` 和 `linux`，Codex 返回 `bash`、`/bin/bash`。使用这些实测值绑定隔离中继，首次提问和带工具回执的后续请求都向受控上游发出了 Linux 工作目录及同一组系统信息。本机现成 Foundation SDK 为 Windows 格式，本次 Linux 验证覆盖探测和中继，完整桌面程序尚待使用 Linux SDK 验收。

另外用三组资料交错发送六次请求，覆盖 Ubuntu/bash、Ubuntu/fish 和 macOS/zsh，以及同名的 Core 目录和各自的第二个工作根。转发与输入计数拿到的资料一致；工具结果截短后身份和工作范围仍正确。测试在 Windows Python 和 Linux Python 均通过。macOS 一组使用模拟资料，尚未在 Mac 上执行完整桌面流程。[中继回归](../AgentApp/Tests/BudgetRelayTests.py)

从图形桌面启动时，进程的 PATH 可能没有 Codex 安装器默认使用的 `~/.local/bin`。macOS 和 Linux 现在先使用 `AGENTAPP_CODEX_EXE`，再搜索 PATH，最后查找该目录中的可执行文件。Linux Qt 探测验证了这三个来源的优先级，并启动了实际 CLI。隔离实测摘要保存在本机 `runtime/host-platform-20261204-174548-linux/`。

## 2026-12-04 · 把固定职责会话接入函数调用

1. 项目配置保存各会话的身份、职责和负责目录。每次向 Qwen 发请求时，宿主提供当前 Agent 的工作根和会话名册，并把可调用对端的 ID 写入派单工具的参数约束。项目主 Agent 和组件会话主 Agent 都可发单。临时子 Agent 按本次委派目标工作，跨会话派单权属于会话主 Agent。
2. 用户提交业务目标后，模型通过 `collaboration_request` 建单。程序记录实际调用方，自动接单并安排执行。执行与验收通过带独立 ID 的 Codex 原生工具输出启动新回合。只有交付记录和对应版本的快照才能进入签收流程。协作面板移除了手动接单、交付和签收操作，左侧会话树显示工单和所等待的依赖。
3. 组件会话执行已有工单时可向另一会话派发依赖任务。系统保存父单和修订，把依赖的交付送回直接发单的会话。串行项目里，等待依赖的 Agent 结束当前回合后释放项目执行位置。`PeerDispatch` 回归覆盖组件间转派、签收、撤回及重启接续；`QueuedDispatchRecovery`、`UpgradeDispatch` 覆盖投递不确定、旧数据和新事件编号。
4. 一次真实模型执行正确修改了版本文件，交付却漏填工单号与修订，旧实现拒绝后始终没有交付回执。现在由宿主从已绑定的真实执行或验收回合补全缺省值。显式错误、过期或指向另一张单的值仍会被拒绝。回归还核对了未经查阅的快照不能被签收。[工单作用域与回归](../AgentApp/Tests/DispatchToolScopeTests.cpp)

### 真实 Qwen 验收

在两个独立的临时项目中仅提交一次业务需求，要求更新正式发布的接口版本并附上版本文件。Runtime 绑定了两个目录，两个目录中各有一个同名文件。测试逐项检查正式文件的新内容、私有文件的初始内容、不可变交付快照、双方原生事件的身份与唯一 ID，以及关闭并重启后的签收记录。

| 发起业务需求的会话 | 工单的实际流向 | 本次含重启的总耗时 | 结果 |
|---|---|---:|---|
| Editor | Editor → Runtime 执行 → Editor 验收 | 130 秒 | 建单、自动接单、交付、签收各一次 |
| 项目主会话 | 项目主会话 → Runtime 执行 → 项目主会话验收 | 112 秒 | 建单、自动接单、交付、签收各一次 |

两次建单的首次调用分别多填了 `note` 和 `paths`，宿主返回字段错误，未创建工单。模型自行修正后建单成功。Editor 这轮的 Runtime 交付和 Editor 签收均省略了工单号与修订，由宿主补全并核对。这两次实测验证了真实工具调用和路由，不能据此估计模型的通用错误率。两套回执保存在本机忽略目录内，同级包含全程线程记录。[端到端测试](../AgentApp/Tests/CheckLiveCollaboration.cmake)

Windows ARM64 Debug 的 27 项离线回归全部通过。平时用 Visual Studio 启动的 Debug 目录已重新构建，启动检查成功加载 11 个 Module、7 个 View。对 GoEngine-Services 的原 143 个基线文件逐一核对，内容改动、新增和删除均为零。个人配置里原有两个阻塞的 Log 工单保留原状。

## 2026-12-04 · 项目主 Agent 按职责派工

1. 真实 GoEngine-Services 首轮使用项目原有分工和全新线程。主会话收到分工表后执行了 45 次文件读取、10 次列目录、10 次搜索和 9 次终端调用，未创建工单。观察者在主会话表示准备编写代码时停下；143 个基线文件无改动。这次复现说明仅把职责写进模型上下文无法约束实际执行。
2. 项目有职责子会话时，Qt 对主会话只开放收件与派单，模型输入端按当前分工过滤工具，响应端在释放流式事件前核对函数身份。终端、原生补丁、临时委派和伪造宿主回执均受限制。主会话新用户回合首先调用协作工具，签收时仍可通过收件箱读取指定版本的快照。独立 HTTP 中继回归覆盖命名空间、扁平函数、多行事件、终态夹带和不完整的工具调用。
3. 第二轮主会话通过函数分别派给实现和测试会话，却在同一回合为测试会话创建了第二张近似工单。两次撤回调用均失败，聊天总结误报旧单已作废；持久化工单仍是已接单。此轮在工作树发生变化前结束。
4. 插件接口更新至 ABI 17。普通协调回合派单时，宿主把人类原始需求绑定到准确的线程和回合。重复派给同一接单方时返回已有工单的当前状态、修订与已存验收条件；重新措辞、变更工具调用 ID 或重启都不会创建第二单。不同接单方独立计单。工单详情同时提供用户原文和该职责的验收条件。回归覆盖重新措辞、串用线程和回合、撤单后的重试以及旧工单读取。

### GoEngine-Services 的 Log 实测

1. 沿用项目 ID、三位会话负责人、各自目录和串行设置，在独立的 AgentApp 数据目录中建立新线程。测试直接使用 GoEngine-Services 工作树。只向主会话提交一次原始业务需求。主会话通过协作工具创建 #1（GFoundation 实现）和 #2（GFoundationTests 测试），两单均自动接单。主会话共调用 6 次协作工具，没有执行终端、读取业务文件或编辑代码。
2. #1 的 32K 窗口在第 66 次工具调用后遇到预算上限。接续处理按同一工单、修订和负责人识别原生事件，保留用户原文、工单详情、待回执调用及近期证据，成组省略较早且已结束的工具交换并重新计数。实际接续时省略 31 组，原窗口接受了请求。模型识别出循环导入，随后以一句准备检查代码的文字结束回合。调度器记录执行受阻，工单状态仍是已接单。
3. 独立运行 `go test -mod=readonly ./...` 时，模型的 Logger 草稿引入 `Foundation → Log → Foundation` 循环导入，编译退出码为 1。测试会话在真实项目内生成 `.probe.sh`，由 PowerShell 启动 WSL Bash 执行。脚本在未验证 `cd` 成功的情况下递归清理当前目录。19:33 的工具回执确认成功构建的是工具链探测插件。该次构建没有运行日志功能回归。观察者停止测试进程，两单的事件均止于建单和接单，自动交付及签收次数均为 0。
4. 测试 Agent 的固定上下文包含 `Windows 11 Version 26H1`、`winnt`、`powershell` 及其职责目录。实验当时使用 `danger-full-access` 和 `approval_policy=never`。这允许 PowerShell 启动 WSL，并以 Linux 进程权限执行脚本。在可接触真实工作树的环境中，无人值守测试需要操作系统层面的写入隔离，单独告知模型主机和 Shell 无法提供这一保证。
5. 按模型写入回执重建并校验两个文件的 SHA-256，将失败的 Logger 草稿及脚本存成不可执行的文本，再恢复此轮开始前的 Logger。逐一复查 143 个 Git 已跟踪及未忽略的未跟踪文件，内容变化 0，新增 0，删除 0。基线未覆盖 Git 忽略文件、Git 内部数据及 WSL 临时目录，因此无法判定运行前 `/tmp/pb` 的内容。本机 `runtime/log-contract-live-v4/result.json` 保存测试结论，`file-provenance.json` 保存恢复前的来源和哈希。
6. 修复原生执行、验收和接续回合仅输出“准备检查”便结束的起步问题。中继把首次调用绑定到本工单的收件函数，验收回合还要提供正确的交付版本。用原 #1 接续历史向真实 Strata 重放一次，输入 27,791 token，33.264 秒收到唯一的原生调用 `collaboration_inbox({"number":1})`。此次仅采集模型响应，未执行工具或重新启动项目测试。
7. 对话页现在从宿主工单存储显示实际派单回执。用两次相同的用户请求验证模型声称派单、部分成功、重试以及重启恢复。第一回合实际创建 0 单；第二回合显示实现会话的 #1，以及测试会话未取得回执。切换到接单方会话后不显示发单方的回执，展示记录也不会加入模型历史。
8. Windows ARM64 Debug 已重新构建，29 项离线回归全部通过，覆盖派单权限、工具回执、项目调度、重启恢复及上下文预算。真实 Log 需求的独立验收结果仍为未通过。

## 2026-12-04 · 自动工单隔离与 Log 复测

1. 自动执行回合确认 Codex 原生沙箱为只读、禁止提权后，才允许工单通过 Qt 的隔离工具运行命令。中继核对模型返回的工具名，Qt 再核对调用者、线程、回合和工单修订。验收会话读已交付的版本。普通对话与自动工单之间切换时，分别核对该回合的实际权限。
2. 各工单持有独立工作区。同一需求的基线包含 Git 已跟踪文件的当前内容和未被忽略的新文件。子会话在私有副本中编辑，关联会话可以导入已交付的候选；同一路径内容冲突时报告冲突并保留本单草稿。签收指向已归档的文件版本。真实项目不接收自动写入。
3. Windows 侧通过参数数组启动 WSL 的受信任程序。工作命令运行在独立 Linux 命名空间，以 UID/GID 65534 执行。系统工具和职责外的快照目录只读，本单的职责目录及专属临时目录可写。测试验证了不同工单临时文件互不可见、伪造职责范围被拒、符号链接无法发布、控制连接断开后孙进程被终止。已写入本单临时区的内容可在后续调用中继续使用。
4. 正式 ARM64 Debug 的 Qt 入口用一次性项目实测。工具可以修改分工内的文件，访问其他目录的写入请求失败。项目主会话读到交付快照中的新文本，宿主标记仍保留旧文本。另从 PowerShell 经 WSL 请求打开真实 GFoundationApi.go 的写句柄，隔离环境返回路径不可见，前后 SHA-256 相同。本机实验目录 `runtime/log-contract-isolated-v1` 保存标记测试、二进制哈希和请求回执。
5. Log 复测保留原项目与三个会话的 ID、目录、项目串行设置，以及主 Agent 的 64K、组件 Agent 的 32K 预算。新线程只收到一次与上轮逐字相同的用户需求。真实工作树另对照 154 个文件的内容哈希，范围包括 Git 忽略的普通文件。实验 profile 向隔离环境提供项目原有三个 Go 依赖的九个离线归档，验证源码和 Go 插件无需联网。
6. 主会话通过协作工具产生两笔回执。#1 由 GFoundation 接单，#2 由 GFoundationTests 接单并在项目串行队列中等待。#1 尝试在职责外的 `GFoundationTests/LogProbe` 创建探测文件时，隔离环境报告只读。两个执行回合随后因本机模型服务拒绝连接而受阻，工单历史均止于接单。

### 2026-12-05 原单恢复核对

1. 10:43 逐文件比对真实项目（含 Git 忽略的普通文件，排除 Git 内部目录）。154 个文件与试验前哈希一致，新增、删除、修改各 0。#1 私有目录只有 `GFoundation/Foundation/Log/Logger.go` 有内容变化。核对结果保存在实验目录的 `resume-host-proof.json`。
2. 用独立工作区重建 SHA-256 以 `0a6ab0a7` 开头的中断草稿。在 Linux ARM64 的 Go 1.27.1 下，Log 包本身编译通过，宿主的 `go test -mod=readonly ./...` 与项目 Debug 构建脚本均以 1 退出。两次均报告 `Foundation/GFoundation.go:39:13: undefined: Logger`。较早版本的循环导入已消失。诊断和源码哈希见 `resume-draft-0a6ab0a7/result.json`。
3. 通过即将运行的 ARM64 Debug 程序重新验证职责目录、临时目录及宿主标记，记录 12 项二进制哈希并保留此前的清单。30 项离线回归全部通过，耗时 44.79 秒。复核使用单独的测试项目和 profile。

### 2026-12-05 工单结构化工具与上下文治理

1. 工单执行方新增七个结构化函数，分别列目录、找文件、搜正文、按行读取、按版本修改、查看改动及构建。Qt 按认证的工单和职责目录选择私有副本。读、查、改均接收项目相对路径。修改时校验整份文件的 SHA-256 和唯一原文片段，使用原子替换保存。写入权限、路径检查和版本检查由宿主执行。普通交互会话沿用原有项目工具。[函数及参数](../AgentApp/Modules/ToolRunModule/TicketFileTools.cpp) · [构建入口](../AgentApp/Modules/ToolRunModule/TicketBuildTool.h)
2. `ticket_build` 当前提供 Go 和 CMake 两种构建方式。模型传入构建系统及相对目录，隔离后端选择命令，把产物写入工单临时目录，记录候选内容哈希、退出码和输出。项目自定义测试仍可使用隔离命令。在执行工单的协议夹具中，实际工具列表为七个结构化函数、一个隔离命令和两个协作函数。夹具另验证了对原生终端、宿主项目读写工具和临时代理的调用均被拒绝。[隔离构建](../AgentApp/Modules/ToolRunModule/isolated_exec.py) · [角色权限断言](../AgentApp/Tests/ExecutionProtocolServer.py)
3. 宿主每次推理提供环境和职责。自动工单另按项目、Agent、线程、工单修订和私有工作区重建工作状态，包含原始需求、验收条件、近次读写版本、构建结果、待核实的操作和交付版本。成功编辑后可折叠被取代的读取，成功构建后可将较早读取折叠为回执引用。修改源码、运行可能写文件的命令或导入其他交付后，上次构建证据会失去当前有效性。回合中断后，运行中或已取消且结果不明的调用标记为先查证再重试。原始回执保留在磁盘。[工单状态重建](../AgentApp/Modules/ContextBudgetModule/ticket_context.py) · [注入和预算](../AgentApp/Modules/ContextBudgetModule/budget_guard.py)
4. Windows ARM64 Debug 的 `Agent.Tools.ProjectRead` 专项回归通过，CTest 总耗时 1.39 秒。覆盖查找、缺失文件、读取版本、UTF-8 BOM 与 CRLF 保留、重复片段拒写、过期版本拒写、职责越界、伪造工单身份、指向外部的 Windows 目录联接，以及已导入文件与本单修改的区分。外部标记内容保持原值。原始输出位于本机 `runtime/ticket-file-unit.log`。[文件工具回归](../AgentApp/Tests/TicketFileToolsTests.cpp)
5. 在一次性 Go 项目的协议夹具中，受控调用方通过真实 Qt/MCP 查到 `Service/parcel.go`，其中的 `unknownCapacity` 导致 WSL 隔离 Go 构建以 1 退出。按读取版本把 `return unknownCapacity` 改为 `return 7`，重复使用旧版本被拒。重新读取改动清单后构建以 0 退出。两次候选哈希前缀分别为 `0b58caec` 和 `779cdf48`，宿主项目仍保留原始代码。夹具另核对了交付签收与两个宿主标记。这里验证的是固定工具调用经过真实宿主和编译器的结果。原始双版本回执位于本机 `runtime/structured-ticket-lab-20261205-120050/gate/c4078897faf7/verified-structured-build`。[调用与核验](../AgentApp/Tests/ExecutionProtocolServer.py) · [协议结果断言](../AgentApp/Tests/CheckProjectExecutionProtocol.py)
6. 增加真机可选测试 `Agent.Desktop.LiveTicketRestart`。启用 `AGENTAPP_TEST_LIVE_QWEN` 后，可通过 CTest 单独运行这项测试，也可向 Python 入口传入 AgentApp 可执行文件、驱动插件和临时目录。每次创建独立项目与配置，向主会话提交一次请求。绿色构建回执落盘后正常关闭，在原工单上重开，检查下一次推理是否拿到中断前的构建回执，并独立编译测试签收的快照。入口已在单独的 ARM64 Debug 构建目录完成配置、插件编译和 CTest 注册检查。[真机验收入口](../AgentApp/Tests/CheckLiveTicketRestart.py) · [Qt 驱动](../AgentApp/Tests/LiveTicketRestartView.cpp)
7. 小项目首次真机查找产生了 281 字符的回执路径，暴露出 Windows 上 Python 文件访问的路径长度问题。验收器现在用 Windows 扩展路径读取回执、归档和候选目录，向 Qt、Git 和 WSL 传递原始绝对路径。独立离线样例成功读取了 406 字符的回执和 400 字符的归档，提取交付文件后再次计算的 SHA-256 与回执一致。Qt 驱动会记录工单号、负责人及宿主给出的阻塞原因，在确认回合空闲且阻塞稳定后退出。[路径处理与隔离验证](../AgentApp/Tests/TicketSandboxFixture.py)
8. 小项目恢复试验中，模型就相同候选、目录和构建系统再次调用了构建工具。隔离监护进程现在只保存本工单私有工作区的最近一次成功构建证据，绑定修订、候选、工作目录、构建系统、导入记录、受信工具环境与原始调用号。输入或工具环境变更、执行可写的隔离命令、上次失败，均重新编译。复用结果返回 `reused=true`、`evidence_kind=prior_success` 与 `original_call_id`，省略可能被后续操作修改的临时产物目录。Qt/WSL 协议回归耗时 9.01 秒，验证实际红绿构建和重复请求引用原调用。独立 Linux 隔离回归耗时 14.87 秒，覆盖不同工单、修订变更、错误身份、可写命令、失败重试和修改后重建。两项均通过。[信任边界与凭证](../AgentApp/Modules/ToolRunModule/isolated_exec.py) · [隔离回归](../AgentApp/Tests/CheckTicketNamespace.py)
9. 第二次真机试验中，执行者已交付修订 2 的候选，主会话已开始验收修订 3。此时 Codex 仍需处理上一次工具调用的返回结果。现在用原执行者、线程、回合、修订和持久化调用号认证这次收尾，已交付、签收或退回的回合只能确认结果。伪造调用号及收尾时尝试再次构建均被拒。预算服务也已用首次失败时的 281 字符路径读回原始回执。[上下文投影](../AgentApp/Modules/ContextBudgetModule/ticket_context.py) · [回归测试](../AgentApp/Tests/TicketWorkStateTests.py)
10. 12:42，Windows ARM64 Debug、原生 Codex、本地 Strata/Qwen 串行跑通 ParcelCapacity。只向主会话提交一次需求，Packing 在工单私有副本查阅并修改容量实现。构建成功后正常关闭桌面，再启动同一配置。下一次推理的 `resumedFrom` 等于原回合，`buildCallId` 等于原成功调用，`buildCurrent=true`。一次实际编译和一次复用后，Packing 交付，主会话签收。验收器核对候选哈希 `3fe78c60…` 与归档哈希 `83a22baf…`，从归档独立运行 `go test -mod=readonly -count=1 .`，结果为 `ok parcel/packing 0.003s`。原项目全部三个文件的 SHA-256 均与实验前一致。同期离线 CTest 31/31 通过。本机原始证据位于 `runtime/structured-ticket-lab-20261205-120050/live-restart/parcel-restart-ba48ea3593eb433fb99167894b9c3c90/verified.json`。[可重跑的真机验收](../AgentApp/Tests/CheckLiveTicketRestart.py)
11. 真实 Log 试验第一段中，#1 已接实现、#2 已接测试，但执行者当时只能看到原需求和会话目录，看不到另一张正在排队的测试单。中断前 99 次文件工具调用，私有项目 143 个文件全部与基线一致。现由宿主按同一项目、派单者及原始回合投影兄弟工单，只给出负责人、职责目录、标题及状态。原始需求作为背景，本工单标题与验收条件决定交付内容。宿主还报告最近 16 次查阅落在哪些职责范围，保留核对跨目录依赖的能力。
12. 一次小项目接续因模型给首次收件带错参数而中断。工单编号和交付版本都已在原生事件中绑定，现由宿主据此发起只读的 `collaboration_inbox` 函数调用。原生 Codex 客户端仍执行真实 MCP，签收、退回、写入、运行测试均保留独立回执。13:13 再以全新项目运行小项目，中断、接续、签收及独立 Go 测试均通过，离线回归 31/31 通过。结构化构建实际执行一次，重复请求复用成功回执；模型随后另用隔离命令运行了一次 `go vet` 和 `go build`。验收器分别记录构建回执与隔离命令，便于核对实际执行次数。最新证据位于 `runtime/structured-ticket-lab-20261205-120050/live-restart/parcel-restart-9e48cf5578e541e4ab5f5a07ccc9e299/verified.json`。[原生收件与推理](../AgentApp/Modules/ContextBudgetModule/budget_guard.py)
13. 针对测试会话两次尝试新建 `main.go` 都把版本标记填进旧文本的问题，执行工单新增 `ticket_create_file(path, content)`。宿主校验职责和目录链后，在同目录写好完整 UTF-8 文本，再原子发布到尚不存在的路径。同路径第二个创建者收到 `ALREADY_EXISTS`。旧客户端传入 `expected_version=absent` 及空旧文本的创建调用沿用同一写入实现。新增成功记入 Agent 编辑进度并使之前的构建证据失效，拒绝覆盖保留原文件和构建状态。[结构化文件操作](../AgentApp/Modules/ToolRunModule/TicketFileTools.cpp) · [工单工作状态](../AgentApp/Modules/ContextBudgetModule/ticket_context.py)
14. 独立 ARM64 Debug 构建以受控协议客户端驱动真实 Qt/MCP，在工单私有目录创建了 9,915 字节的 Go 文件，重复创建被拒绝，重读 SHA-256 为 `02ae73f373748cf0b82207a3dbc70495298e803370a0dd45808d1fe21be9d298`，宿主没有新增该文件，WSL 构建通过。协议回归耗时 12.47 秒。文件回归耗时 1.31 秒，覆盖两个并发创建者、越界、目录联接、空文件、取消和旧协议。另验证了创建函数只对执行方开放，以及成功新增和被拒绝覆盖分别如何影响进度和构建。对应权限与上下文回归耗时 1.26 秒、2.22 秒。[真实协议调用](../AgentApp/Tests/ExecutionProtocolServer.py) · [并发与边界测试](../AgentApp/Tests/TicketFileToolsTests.cpp)
15. `ticket_build` 增加 Go 插件模式。执行方传入 `system=go`、项目相对目录和 `mode=plugin` 后，受信监护进程固定调用 `go build -mod=readonly -buildmode=plugin`，只向本单的临时目录输出插件。新编译成功时，回执的 `artifact_path` 是可传给本单 Go 宿主的真实文件路径。省略模式时 Go 仍做普通构建；CMake 调用一旦带有模式就返回错误。缓存和 Agent 工作状态都识别构建模式。旧版成功回执按普通构建解释，历史命中返回原调用号，不提供可用产物路径。[构建约定](../AgentApp/Modules/ToolRunModule/TicketBuildTool.h) · [隔离监护进程](../AgentApp/Modules/ToolRunModule/isolated_exec.py)
16. 在独立 ARM64 Debug 构建中，受控客户端通过真实 Qt/MCP 和 WSL 构建临时 Go 插件。插件包导出 `Capacity()`，没有 `main()`。候选 `a85307a2` 的插件模式成功生成 `/tmp/build-fj4jvrz4/plugin.so`，相同候选和目录的普通构建以 1 退出。重复插件构建正确引用原调用 `build-plugin`，未返回产物路径。另一个 Go 进程用 `plugin.Open` 打开首次编译的产物，`Lookup("Capacity")` 后调用函数，实际输出 `PLUGIN_CAPACITY=21` 并以 0 退出。宿主和工单源码目录均无 `.so`。协议测试通过，耗时 32.05 秒；原始回执位于本机构建目录 `ticket-plugin-protocol-debug/Tests/project-execution-protocol/Debug/486e31bdd37c/verified-go-plugin`。[插件编译、装载与签收回归](../AgentApp/Tests/CheckProjectExecutionProtocol.py)

### 2026-12-05 小项目与 GFoundation Log 最终验收

1. Windows ARM64 Debug 冻结版本的 31 项离线 CTest 全部通过，耗时 62.42 秒。Qt/MCP 受控小项目经 WSL 创建文件、拒绝重复创建、核对修改版本，并由真实 Go 宿主加载工单构建的插件，调用导出函数得到 21。记录位于 `runtime/structured-ticket-lab-20261205-120050/gate-final-plugins/6b34c7eb5bce`。
2. 在同一正式 Debug 版本，向 ParcelCapacity 主会话只发一次需求。本地 Qwen 派单，Packing 定位容量源码、修改并成功构建。桌面正常关闭后使用原配置重开，下一次推理带回同一回合的构建回执。重复的结构化构建复用了该回执；模型另用隔离命令执行了 `go build` 和 `go vet`。主会话签收，外部验收从归档取得源码，独立 Go 测试 `Capacity() == 7` 通过。原项目三个文件的哈希一致。原始记录位于 `runtime/structured-ticket-lab-20261205-120050/live-restart/parcel-restart-ab6e979fa4914df2a044706218eeb5e8/verified.json`。
3. GoEngine-Services 第一轮沿用开发者配置的三个会话。一次正常关闭和重开后，排队的测试工单曾先于原执行者恢复。独立 Qt 夹具随后复现并修复了这一排序问题。该轮 GFoundationTests 在自己的工单中写出两个候选文件，最新冻结版本用 `go build -mod=readonly -buildmode=plugin` 编译退出 1，首错为 `main.go:317:6: GetModule redeclared in this block`。两单都只有派单和接单事件，没有交付或签收。证据为 `runtime/log-contract-structured-v2/result.json`。
4. 最终复测沿用同一个真实项目、职责、目录和串行设置，使用全新实验配置与原始需求，新工单在主会话的一次模型回合中创建。实验观察器写状态失败曾导致桌面退出，修复观察器后按原票接续。#1 在原线程先恢复，#2 保持排队。以恢复回合为起点，连续 1,216.75 秒收到了 86 条只读工具回执，其中 24 次查阅连参数都与之前相同。#1 的私有副本 143 个文件全部等于基线，未出现候选、构建或运行时结果。按本次试验的 20 分钟无进展窗口正常关闭测试进程，两张单均未交付或签收；该观察窗口仅用于本次试验。
5. 两轮只由 AgentApp 内的 Qwen 承担业务开发。外部验收读取回执、比较 SHA-256、编译冻结候选，没有代写 Go 业务源码或签收。最终核对真实仓库 154 个文件，新增、修改、删除均为零。GFoundation 日志落盘、四种已知等级、未知等级及多条消息顺序均未取得绿色运行时证据。最终证据为 `runtime/log-contract-structured-v3/result.json` 和 `observation-cutoff.json`。

### 2026-12-05 工单重复查阅与上下文取证

1. 从 Strata 的会话缓存取得同一恢复回合的 47 份实际输入分词，按原生 Responses 用量分开输入和输出。每份缓存的输出都与原生调用的函数名、参数和并行顺序逐项匹配。该回合有 59 个产生模型输出的响应，对应 86 次成功查询。其余 12 个响应缺少模型缓存。完整分词、请求正文和源码仅保存在本机忽略目录。证据索引为 `runtime/context-governance-20261205/audit/v3-frames.json`。
2. 14:12:29 返回的 Logger 第 1–21 行、API 第 1–40 行，在后续三个响应的输入中仍然完整。14:14:15，旧 Logger 回执只剩第 1–2 行，整个输入找不到第 19 行函数声明，模型随即补读。14:14:42，同一份 API 回执只剩第 1–2 行，模型补读 API。不能由此推定每一次查阅都是遗忘所致。47 份输入都有工单目标和编辑、构建、交付函数。
3. 旧实现的输入上限为 28,664 token。截短工具按字符保留文本首尾，可能切断 JSON 和中间源码，随后附上再次读取的提示。旧宿主对最近 16 个调用比较整份参数和结果，同文件换页大小就可能不计重复，计数也不影响下一次工具选择。原生自动压缩阈值为 117,964，这段时间记录里的原生压缩触发次数为零。
4. 现在按工单、修订、执行者和工作副本归集证据。宿主合并同版本的已读行区间，保留有界的原文及正确的行号，并核对私有文件当前的 SHA-256。压缩结构化查询时输出合法 JSON，保留路径、版本和已观察范围。成功构建保留仍有效的源码证据。相同调用及结果可以引用较新的回执。[工单证据](../AgentApp/Modules/ContextBudgetModule/ticket_context.py) · [输入预算](../AgentApp/Modules/ContextBudgetModule/budget_guard.py)
5. 最近六次成功查阅中至少三次完全覆盖既有证据且最后一次也重复时，宿主将下一轮工具范围收为 `ticket_checkpoint`。Agent 说明下一步所缺事实、拟做的修改、验证或需要报告的问题。下一轮宿主按该选择开放工具。连续两次选择继续取证且都没有取得新事实时，再次选择时可修改、验证或报告阻塞。不同页、不同版本和纯调查任务均有独立回归。将旧工单的回执按实际次序逐条重放，第六份回执会触发第一次检查点。这是对旧记录的离线重放，不能据此预测模型当时会选择哪项动作。[工单工具](../AgentApp/Modules/ToolRunModule/TicketFileTools.cpp) · [真实网关回归](../AgentApp/Tests/TicketWorkStateTests.py)
6. 用同一词表在 CPU 上对最后七轮做受控对照。原始七轮重新编码的 token ID 哈希逐轮匹配。保留原工具菜单和模型已做的选择，仅替换已读证据和同结果回执。14:14:15 那一轮从 28,539 降到 28,483 token，Logger 全部 21 行及 API 全部 40 行可见。七轮都在原输入上限内。14:12:29 那轮的四个摘录名额分给了其他文件，仍不能从固定摘录中恢复 Logger 正文。完整对照为 `runtime/context-governance-20261205/audit/旧工单离线压力对照.md`。
7. 重新运行旧版，直接截取预算处理完毕、即将写入原 Strata 套接字的请求体。核对生成响应中的输入用量，确认第 22 个包实收 28,474 token，五份旧回执被截短。随后正常关闭旧版。第一次修复版实测中，没有导入记录的工单连续三轮将 2,208 字符的 `main.go` 回执替换成了旧版本提示。定位到历史 Qt 只为构建存导入版本，而新增恢复逻辑把缺字段解释成版本不匹配。停止该次试验时，原项目 154 个文件的哈希均一致。原始请求索引为 `runtime/context-governance-20261205/after/false-import-invalidation.json`。
8. 新版 Qt 为各类工单工具记录导入版本。恢复历史有行号的读文件回执时，检查原工作副本中对应文件的实际 SHA。导入正在进行时暂缓恢复。隔离 shell 命令由宿主比较发布前后的目录内容，在成功发布后单独保存布尔值 `workspaceChanged`；stdout、退出码或命令名都不能自行声明源码是否变更。带有未改动证明的 shell 调用保留已读源码，重复执行相同命令且取得相同结果也进入进度检查。临时目录内产物仍需单独核实。[工单回执](../AgentApp/Modules/ToolRunModule/ToolRunModule.cpp) · [运行监护](../AgentApp/Modules/ToolRunModule/isolated_exec.py)
9. 针对历史缺字段的回执、实际发送的工具表、重复和新范围、非零退出以及临时目录写入重新运行 ARM64 Debug 31 项自动化检查，全部通过，耗时 41.01 秒。协议夹具同时构建并实际装载 Go 插件。验收脚本也采用了 Windows 长路径读法，以便读取深层目录里按 SHA 命名的真实回执。[真实协议检查](../AgentApp/Tests/CheckProjectExecutionProtocol.py)
10. 第二次真机复测在新线程沿用同一业务请求。14:37:12 实现单接单，14:40:55 写入首个版本校验通过的私有源码补丁，14:45:03 首次真实构建失败，14:47:54 修复引用后真实构建通过。第 8–11 个实发请求都含同一份完整的 Logger 源码回执。随后实现方为自行加入的 Flush/Close 行为持续修改和自测，串行项目里的测试单继续排队。四个不同候选一度编译成功，后续三个不同候选又实际编译失败。失败回执、烟测输出和工单签收分别记录，不能互相替代。
11. 第二次复测第 96–97 包仍带有具体的两行编译错误，第 98–101 包将同一份失败回执截成无效 JSON，固定工作状态里只剩退出码及 `tool_failed`。现为失败构建保留合法 JSON、候选版本、调用标识及最多八行带位置的真实诊断。写入失败保留错误码和原始提示，成功的新构建替换旧诊断。已用六份原始报文复核，并在包含 180 行编译输出的夹具中验证预算裁剪和重启恢复。证据为 `runtime/context-governance-20261205/audit/build-evidence-replay.json`。
12. 同一次复测还观察到项目有其他已接单的会话等待，而实现方已围绕自己的附加自测往复工作。现在有编辑记录的执行方在同一构建目标获得第二个不同候选的成功构建、且有同源兄弟工单待开工时，宿主要求其对照自己工单的验收条件，决定交付或说明具体还缺哪项验证。复用旧构建回执不触发。选择交付后由原有协作工具向请求方提交快照，签收仍由有权限的请求方完成。检查点本身不会创建交付或签收事件。
13. 第二次真机复测的第 111 个实发请求仅开放检查点，第 112–113 个请求按执行方选择只开放修改和创建，第 114 个请求带回真实的补丁匹配失败。保留该版本的原始回执后正常关闭。第三次试验再次采用全新上下文和同一业务请求。模型还会连续使用各不相同的只读查询和 shell 命令，因此加入每连续 16 次观察的一次审视，允许继续查明确缺少的事实。将该单早期回执按原时序重放，第 14 包前已有 17 次观察、最近六次零重复。更新插件后，测试方真实第 59 包也因 17 次观察、最近六次零重复触发了这一规则。两处证据分别在 `audit/a3-observations.json` 和 `after3/checkpoint-decisions.json`。数字取自同一实验的本机目录。
14. 第三次试验在工具落盘边界使用原工单和项目恢复。恢复后的第 40 包因最近六次有三次重复进入检查点。第 42 包再次选择修改；旧动作菜单只开放写入，执行方索要目标文件原文时，网关拒绝并结束该原生回合。现允许修改或验证前读取一次具体文件以获取精确文本和版本，其后仍须执行原动作或显式改选。治理回合对模型返回的整个工具响应先校验再交给执行器，首次选错可在相同权限下纠正一次。第二次仍不合法时返回明确的阶段错误。网络中断、过大响应或客户端消失不会重放已释放的调用。普通会话维持流式返回。[协议实现](../AgentApp/Modules/ContextBudgetModule/budget_guard.py) · [流式回归](../AgentApp/Tests/CoordinatorOutputTests.py)

### 2026-12-07 原 Log 工单的恢复与签收复核

1. 复核同一项目、同一主会话的两张持久化工单。12 月 5 日 16:18，GFoundation 在 #1 提交两份文件。16:25 主会话签收第一版，快照前八位为 `13762a4a`。GFoundationTests 的 #2 已自动接单，执行历史最后是 HTTP 422，还没有测试文件写入和运行回执。
2. 寻找 422 的原因时，对比的是 12 次经过代理真正发往 Strata 的请求。输入与工具表分别计算哈希，每一组的 12 个结果均相同，未裁剪工具回执。模型在取证阶段请求同时读取两个在菜单内的文件，宿主的单调用验证拒绝整批。现允许在取证动作中成批读取，最多八项。校验完整批次后才交给工具执行。修改和交付动作继续单独校验。历史请求与回执的对照在本机忽略目录 `runtime/context-governance-20261205/audit/a3-test-blocked-inspection.json`。
3. 按 #1 已签收快照复核宿主调用路径。宿主取得一个未配置队列的 Logger，随后调用 Log 时，遇到空队列直接返回。工作区中查不到正常宿主配置队列的调用。测试单导入的两份实现文件与第一次签收快照逐字节相同。第一版的编译成功和主会话签字不足以证明真实插件能写出日志。
4. 宿主增加已签交付的原单返修动作。原请求会话给出签收修订号、交付版本及具体现象后，可让同一责任会话在原编号上返修。保留已签的历史、快照和回执。用隔离测试验证了修订、签收、重启和再次导入，原测试会话私有文件保留；有本地导入冲突时报告具体冲突。
5. 12:12 本机 Strata 报告模型已加载，模型上下文为 131072。使用原 Qt 调试应用、原线程、原项目串行配置启动。12:12:21 通过项目主会话提交首次交付的复核发现，保留原业务需求及其提交标记。后续以各责任会话真实的工具操作和运行结果核实。
6. 主会话调用 reopen 时，第一次传入该动作不接收的 acceptance 参数，宿主返回参数错误。第二次调用成功，#1 进入修订 5，GFoundation 在原线程继续。此后主会话又给已有 #2 的测试会话创建了重复 #3。通过协作视图使用的正式撤单接口撤回 #3，未修改账本。撤回前 #3 没有交付，也没有启动原生开发回合。另用真实 Qt 工具回归验证同一返修回合再次对同一已有负责人派工会返回原单号，重启后仍能识别，不阻止新回合的独立需求。
7. 复核 #1 返修时的两次补丁失败。模型引用的版本哈希正确，但旧文本与文件不匹配，包含实际结构体没有的字段。宿主拒绝修改。北京时间 12:22:45 的实际输入包含两个当前版本源码页；12:24:09 的修改输入已将两页回执正文压空，固定区只保留较后一页的 48 行。现将同一文件的有限原文配额分给不同已读页，优先保留最近搜索命中的行。同输入回放保留了第 52–64 行完整声明，输入从 22,659 变为 22,609 token。证据索引为本地 audit/a3-repair-edit-evidence-replay.json。
8. 结构化补丁支持用已读的起止行、当前文件 SHA-256 和替换文本进行精确修改。宿主检查整段在同一工作区、同一版本有完整读取回执，并复核文件版本。原有按唯一旧文本匹配的调用仍可用。12:31 在所有已开始的文件工具都有结果后正常切换插件，实现单恢复到原编号、原修订和原工作区。已在新版实例实际发给模型的函数表中核实新的行区间参数。
9. 原 #1 在新版真实接口按行两次修改 Logger.go。再对未重新读取的新版行发起修改时，宿主回 RANGE_NOT_READ，随后原会话补读目标区间、按版本成功修改。全量隔离 CTest 共 31 项通过，用时 167.33 秒；这是宿主回归数据。
10. 原单尝试构建时，公开工具只接收 system、cwd 和可选 mode，模型还传入 env；隔离命令同样多传了 timeout。旧错误反复提示模型补上已经给出的字段。现从公开的函数 schema 校验实参，回执点明未知字段和允许字段，并区分缺项、类型错误和非法取值。两次原始构建参数经独立真实 Qt 工具重放，均准确报告 env 不受支持。合法构建的失败和成功退出码均可保留。
11. 12:53 对比 12 月 5 日冻结的 154 文件基线时，真实工作目录有 647 个文件，新增 493 个、改动 17 个、删除 0 个。正常暂停 Qt，核对 NTFS 文件身份、SHA、工单工具回执、挂载以及项目里另一聊天的实际构建命令。后者在真实目录用 Bin/windows 和 GFoundationTests/.runs 运行跨平台插件验收。原 #1 的四次成功写入仅指向私有 Logger.go；其最终工作版哈希 b895624e 与真实 c16e7952 不同。原单继续基于冻结的历史输入和版本化交付，保持真实项目并行改动。归档包括 acceptance-20261207/original-diff-1253.json 及 real-vs-all-known-ticket-source-versions.json。
## 2026-12-07 · 工单直接修改真实项目，失败草稿随原单恢复

本节记录提交基线 `efaf38e` 之后的最终行为。此前几节保留了私有副本方案的实验过程。本次 Log 编译返修使用前台 Debug 客户端的个人项目数据，工单编号只在这份数据内有效。

### 工作目录、执行与交付

1. 打开项目时选定的目录就是新工单的源码根目录。主会话根据已配置的职责会话调用协作工具，接单方使用项目相对路径编辑自己负责的一个或多个目录。文件写入成功后立即在真实工作树中可见，交付时宿主另外归档指定文件的当时版本。之后即使源码继续变化，主会话仍可核对当时签收的内容。[工作区绑定](../AgentApp/Modules/CollaborationModule/DispatchWorkspace.cpp)
2. 移除了项目面板上曾试用的“新工单直接修改项目目录”以及对应的项目配置和接口。旧配置缺少该字段或曾保存为关闭，都按上述规则创建新单。已绑定私有副本的老单按原身份、职责和基线恢复，保留其中未交付的修改；发现原基线缺失时报告恢复错误。项目仍可选串行或并行。Launcher 与组件统一使用 ABI 19。[项目面板](../AgentApp/Views/ProjectUI/ProjectUI.ui) · [插件开发规范](AgentApp插件开发规范.md)
3. 结构化文件工具检查调用方、项目、工单修订、职责目录和当前文件版本。并发写入真实项目时，在版本检查及写入期间持有项目级写锁。外部构建和自定义命令通过隔离后端读取当前源码视图，产物写入工单临时目录。两条执行路径的工作位置都写入 Agent 上下文。[文件工具](../AgentApp/Modules/ToolRunModule/TicketFileTools.cpp) · [命令执行](../AgentApp/Modules/ToolRunModule/IsolatedCommand.cpp)
4. 主会话发单、子会话接单、交付、签收均有持久事件。重启时调度器区分已发到模型的回合和仍在排队的会话。已签收结果发现问题后，发单方可以在原单上注明版本和现象发起返修，保留上一次交付的回执。[会话调度](../AgentApp/Modules/SessionModule/CollaborationDispatch.cpp) · [协作工具](../AgentApp/Modules/CodexAdapterModule/CollaborationTools.cpp)

### 草稿、重复读取与写入错误

1. 当“创建文件”遇到同名文件，失败调用里可能已有一整版尚未写入的源码。宿主保存这次调用的原文，在后续请求的 `work_state.saved_drafts` 中提供草稿标识、路径和类型，执行方可用 `ticket_read_draft` 分页查看，或通过 `draft_id` 重用全文。恢复时校验接单会话、工作区、单号、修订及路径。对已有文件应用草稿仍须先取得当前文件的版本与所需的已读区间。[草稿回执](../AgentApp/Modules/ToolRunModule/ToolRunModule.cpp) · [工单上下文](../AgentApp/Modules/ContextBudgetModule/ticket_context.py)
2. 读同一版本时，宿主记录已读行区间、搜索结果与近期写入，区分在翻新页和反复查阅同一段。重复查阅可触发检查点，模型须说明下一步查阅、修改、验证或汇报的理由。存在待恢复草稿时，修改阶段保留当前源码读取与草稿读取。成功复用草稿的回执会清除对应待恢复项。[上下文治理](../AgentApp/Modules/ContextBudgetModule/budget_guard.py)
3. 本次提交前的回归定位了一个错误提示问题。四行文件收到结束行为五的补丁时，旧实现先检查读取回执，让 Agent 补读不存在的行。现在先检查当前版本的实际行数，越过文件末尾返回 `INVALID_RANGE`；区间存在但未读全时才返回 `RANGE_NOT_READ` 和需补读的范围。回归继续覆盖混合换行、末行无换行及过期版本。[区间写入回归](../AgentApp/Tests/TicketFileToolsTests.cpp)

### GFoundation Log 编译返修记录

1. 原单 #1 的持久事件止于建单、接单，中间稿没有作为最终结果交付。获准从已审阅的第三版重做后，主会话派出 #2，由前台 GFoundation 会话在真实项目中修复。过程中人工在界面退回问题、恢复受阻会话并提示正式交付。曾遇到把输出管道末端退出码当成编译成功、审批模式未确认、Windows 数据目录大小写导致身份校验阻塞。这条案例仍需要人工干预。
2. #2 的宿主事件依次为 `create → accept → deliver → sign`，主会话自动签收第 1 个交付版本。附件为 `GFoundation/Foundation/Log/Logger.go`，16,650 字节。提交前从归档附件重新计算 SHA-256 为 `dd92c25b0196156ac451c037a8507cc73e64db727aa6b4c8e48f1d0489d32025`。交付快照标识以 `02282925` 开头。
3. 当时对同一份最终文件执行 `gofmt -l Foundation/Log/Logger.go` 无输出，在 GFoundation 根目录执行 `go build -mod=readonly ./Foundation/Log` 与 `go build -mod=readonly -o /dev/null .` 均返回 0。代码路径已复核，调用方入队，后台 goroutine 排空队列并写盘，`Stop()` 发信号后等待。此次按要求只验证编译，没有运行 Go 测试或竞态检测；运行中重新配置输出文件的并发行为仍待验证。该项目源码及用户工单均留在原位置。

### 提交前验证

1. 在 Windows ARM64 Debug 上首次执行 30 项 AgentApp 离线 CTest，27 项通过，3 项失败。逐项核对了已注册的参数表、实际发给模型的工具菜单以及恢复后的固定上下文。文件工具的参数提示应包含 `draft_id`；草稿未恢复时仍要允许读取；排队工单恢复后应携带真实项目目录和桌面 Shell，并另外说明隔离命令使用 `/bin/sh`。更新断言后继续执行文件工具回归，又复现了上文记录的文件末尾越界提示问题。
2. 使用独立构建目录重新编译完整的 ARM64 Debug 工程，并执行 `ctest --test-dir AgentApp/build/workspace-default -C Debug -j 3 --output-on-failure`。最终 30 项全部通过，用时 29.18 秒。覆盖派单与回执、跨重启排队、真实目录内写入与越界拒绝、失败草稿恢复、读写版本校验、上下文预算及旧插件拒载。此轮使用离线宿主和协议测试，没有向真实 Qwen 重新派单。
3. 复核暂存的 96 个文本文件。唯一新增的 JSON 是 498 字节的 Qwen 模型能力描述；Qt 资源从已有的 Codex 子模块引用基础提示词。Git 忽略规则覆盖模型权重、专家包、运行目录和构建树。两个子模块指针均与提交基线一致。提交范围为 AgentApp 源码、测试、构建规则和三份中文文档。

## 2026-12-08　Qt 工作台、工单阅读与仓库开发技能

### 项目、会话与执行方式

1. 左侧项目导航在同一棵树中显示所有项目。展开项目可找到主会话和职责会话，展开会话可看到主 Agent 及本轮实际创建的子 Agent。点击会话进入对话，点击 Agent 查看该轮执行记录。工作区搜索支持按项目、会话、Agent 和工单定位。[项目导航](../AgentApp/Views/HierarchyUI/HierarchyUI.cpp)
2. 新建项目时选择根目录，默认以目录名作为项目名并创建主会话。同一窗口可一次配置多个子会话，逐项填写名称、职责和一个或多个目录。项目模块保存初始分工及子会话标识，重启时按标识恢复，避免重复创建。[项目创建窗口](../AgentApp/Views/ProjectUI/ProjectSetupDialog.cpp) · [会话初始化](../AgentApp/Modules/SessionModule/SessionAssignments.cpp)
3. 顶栏提供全局串行与并行开关并显示运行、排队数量。串行时，跨项目的会话和子 Agent 共用执行名额。读取旧项目配置时，已有项目全部设置为并行才沿用并行，混合设置迁移为串行。启动器与视图、模块共用的插件接口版本升至 20，随本次源码一起构建。[项目配置](../AgentApp/Modules/ProjectModule/ProjectModule.cpp) · [执行调度](../AgentApp/Modules/ProjectExecutionModule/ProjectExecutionModule.cpp)

### 对话、工单与执行回放

1. 助手和用户分别使用左、右气泡，助手署名统一为“助手”。完整请求和最终答复默认展开。本轮公开思考摘要独立显示，宽度随中央对话区调整为可用宽度的三分之二。工具过程可在对应 Agent 的只读页按轮次和时间查看。[会话渲染](../AgentApp/Views/SessionUI/ConversationTranscript.cpp) · [执行回放](../AgentApp/Views/SessionUI/TraceWorkspace.cpp)
2. 派单回执、正文中的有效工单编号可以直接打开对应工单卡片。卡片可查看详情、流转记录和交付内容，按事件查看发起人、时间、动作、版本和收件状态。返修意见较长时，点击该事件展开原文。右侧协作面板的“查看流转记录”直接进入所选工单的历史页。移除了常驻底部的协作时间线，避免阅读一张工单时，另一张工单的长文挤占当前对话。[工单卡片](../AgentApp/Views/CollaborationUI/DispatchRecordCard.cpp)
3. 工单看板按状态展示待接单、执行中、待验收和已结束的工作。会话关系图用于查看项目内的会话分工与工单方向。记录派单和原单返修时关联来源线程及轮次，按宿主回执定位本轮对应的工单。[看板与关系图](../AgentApp/Views/SessionUI/TicketBoard.cpp) · [回执归属](../AgentApp/Modules/SessionModule/SessionModule.cpp)
4. Agent 历史通过只读接口提供轮次、参与 Agent 和时间线。持久记录以会话、父线程、父轮次、子任务标识归属工具事件、公开摘要及答复，支持重新打开会话后回放。仓库保留原型 HTML 和五张界面设计稿，便于对照工作台、项目创建、会话关系、工单看板和 Agent 历史。[历史接口](../AgentApp/Modules/Interface/IAgentHistory.h) · [界面原型](Design/AgentApp-Workbench.html)

### 仓库级 OpenSpec 和开发技能

1. 用 OpenSpec 2.3.0 为 Codex 初始化仓库级配置，使用 `spec-driven` schema。规格正文用简体中文，结构标题及 SHALL/MUST 关键字保留英文。跟踪配置与空的规格、归档目录，使新检出的仓库可直接发起第一项变更。产品内的规格版本管理、逐条证据核验仍按阶段 D 实施。[项目配置](../openspec/config.yaml)
2. 纳入 OpenSpec 生成的七个技能入口，以及 Superpowers 的 `systematic-debugging` 和 `verification-before-completion`。前者用于复现问题、沿调用链定位原因，后者要求用本轮命令输出核对完成结论。两项技能取自上游提交 `22f0b463e7a5e579904dd6211a520321035526f7`。附带两套上游 MIT 授权，保留调试辅助脚本的可执行位和 LF 换行。[第三方来源与授权](../.agents/THIRD_PARTY_NOTICES.md)

### 提交前实测与文件核对

1. 从 Git 暂存区单独导出 AgentApp 源码，复用当前子模块和本机 Qt 6.12.1，在独立目录以 Windows ARM64、Visual Studio 2026、Release 配置完整构建。启用 `BUILD_TESTING`，关闭 `AGENTAPP_TEST_LIVE_QWEN`。对该构建执行 `ctest -C Release -j 3 --output-on-failure`，33 项全部通过，用时 60.80 秒。覆盖项目创建及重启、全局调度、两轮动态子 Agent、历史归属、派单卡片，以及已有的工具和上下文回归。
2. 对同一构建另做归档工单回放。100% 和 150% 两档缩放均通过；窗口覆盖 1024×768、1536×864 和 2560×1440。检查了点击正文编号打开正确工单、长返修意见展开收起、关闭卡片后对话可视区和滚动位置保持一致。回放使用隔离的归档副本和测试适配器，未向本地 Qwen 新派工单。
3. `openspec list --json` 识别仓库根目录，变更列表为空。通过 Codex 的 `skills/list` 从仓库根及 `AgentApp/` 强制重新扫描，两处均发现全部九个入口。
4. 核对 Git 暂存区的文件类型、二进制内容及子模块指针。五个二进制文件均为 1504×920 的 PNG 设计稿。模型权重、专家包、编译目录、程序二进制、本机运行记录、归档副本及测试截图均留在提交之外。审批策略和工单启动重试的独立修改保留在工作区。

## 2026-12-09 · 模型服务、工单恢复和项目删除

记录范围为上次界面整理提交 `1bf9269` 之后纳入版本管理的 AgentApp 改动。以下按用户操作、执行接口、数据恢复和复测结果分别记录。

### 模型配置与回合路由

1. **模型服务入口。** Launcher 顶栏新增「设置 → 模型服务」和应用默认模型标签。新配置可在保存后用于会话，应用默认模型在下次启动时更新。顶栏提示本次启动是否有环境变量覆盖。
2. **配置目录。** `IModelSettings` 和 `ProjectModule/ModelSettings.cpp` 提供新增、删除、编辑、设为默认、按 ID 解析及订阅接口。内置 Basalt 8082 和 Strata 8081 两套配置，保留旧启动参数的覆盖路径。读取到损坏或更高版本的配置时返回明确错误。
3. **直接填写 API Key。** Qt 配置窗口使用密码输入框。服务名称、地址、模型 ID、窗口和凭据文件引用保存在配置中。凭据按配置 ID 和目标地址绑定，修改地址时重新核对密钥。保存时先写新凭据，再原子替换配置，成功后回收旧凭据文件。
4. **凭据存储。** Windows 调用当前用户的 DPAPI 加解密，并由 CMake 链接 Crypt32。其他平台使用仅属主可读写的本机凭据文件。加载逻辑兼容旧环境变量配置。模型中继从受控输入通道接收启动参数，测试覆盖凭据缺失、迁移和配置损坏。
5. **测试连接。** `ModelConnectionTest` 查询用户所填服务的模型列表，检查 HTTP 状态、认证和模型 ID。区分连接失败、服务可达但缺少模型、重定向和无效响应。编辑配置、切换配置或关闭窗口时取消旧探测，避免旧结果出现在新服务旁。
6. **按会话选模型。** 会话输入区提供「会话模型」，可跟随应用默认值或选择已保存的配置。选择按会话持久化并在下一轮生效。有执行、排队或恢复中的工作时提示等待，避免一次工单中途切换服务。
7. **Codex 线程切换。** 发送前解析当前会话及所属 Agent 的模型，必要时重新读取原生配置并恢复同一线程。子 Agent 按所属会话绑定路由，审查请求携带对应模型。模型配置消失或绑定期间发生变化时给出错误。
8. **中继路由隔离。** `ContextBudgetModule` 为命名模型配置发布独立路由，绑定模型、服务地址、凭据和窗口。新进程启动时使旧路由令牌失效。用量与预算事件带上对应路由，防止会话切换将上一模型的计数显示到新模型上。
9. **上下文窗口。** 本地路由保留按 Agent 职责分配的默认预算。远端路由支持按配置容量自动选择，并在服务配置允许时开放 256K、512K、1M。对于代码中识别的官方 DeepSeek 地址和模型 ID，自动窗口可取 1,048,576 token。该数值表示窗口上限，具体请求另行计量。

### 输入计数、历史与费用记录

10. **本地输入计数。** 保留 Strata 本机分词路径，接入 Basalt 的 Responses 计数接口。计入工具声明、历史调用和回执。中继将请求目标预算与本地服务实际可用窗口核对后再转发。
11. **远端缺少精确计数接口。** 区分接口不支持、认证失败、网络中断及服务错误。可完整序列化的请求支持本地保守估算。含外部引用、不可见附件或其他无法可靠估算的内容时给出原因。界面区分精确值、本地估值、服务估值及推理后返回的实际用量。
12. **临近窗口时细算。** DeepSeek 路由在保守估值超过可用输入预算时，尝试同源服务文本计数，再按 Responses 消息框架补充余量。对同一请求内的相同内容复用计数，覆盖超窗、错误响应及实际用量覆盖估值等边界。
13. **工具轮次回放。** DeepSeek 请求把经身份核对的宿主派单事件和自动收件回执作为上下文数据发送。模型真实发出的工具调用、结果和所需协议字段按原顺序保留，避免把宿主合成的调用误当成模型生成的历史。
14. **输入与输出预算。** 压紧带行号的文件回执，区分可裁剪的旧轮次和当前工单证据，重新提交前重新计数。已恢复的 DeepSeek 执行单在满足窗口条件时可获得更大的输出预留，避免交付内容因普通短答上限被截断。
15. **逐次用量记录。** 中继在收到上游 usage 后，按实际推理尝试记录工单、请求标识、输入、缓存命中、输出及推理 token。重试也单独记账。此记录用于核查消耗，不能直接当作金额账单。客户端断开时，中继会尝试终止上游连接。

### 工单调度、文件工具与执行记录

16. **已接单与正在执行。** 收件箱同时返回工单业务状态和该修订对应的执行阶段。调度端区分排队、运行、受阻及用户停止。主会话可以说明工作卡在哪里，避免仅凭 accepted 就告诉用户“仍在分析”。
17. **继续原单。** `ISessionDispatchRecovery` 同时服务主会话和执行会话。继续前核对工单号、修订、执行方与来源回合。区分尚未提交模型的请求和已执行过的回合，后者恢复原线程并核实终态，重复点击不会重复提交同一轮。
18. **会话页的受阻提示。** 会话页展示负责人、工单号、原因和可用操作。主会话可查看执行方并继续原单。只有同一项目线程内完全相同的需求才触发已有单快捷操作，用户修改过的需求仍可作为新消息发送。
19. **工具菜单与检查点。** 根据当前工单状态、角色及实际发布的工具构造本轮菜单。检查点要求独立调用，并核对下一步与理由。允许的检查、修改、验证、报告分别进入对应阶段。交付还需调用获授权的工单工具并匹配当前修订。
20. **批量查询排队。** 同一执行会话可提交多条文件查询，宿主按顺序保存回执再执行下一项，单批最多 8 项。出队时重新核对线程、轮次、工单与工作区，取消操作会结束尚未执行的查询。修改文件和执行命令沿用各自的调度路径。
21. **读取证据与恢复。** `ticket_context.py` 按工单修订、线程、文件版本和行区间整理工具记录。只有包含原文且未截断的返回行才算已读。恢复时优先带回已核实的片段，并标出缺口。文件变动会使旧覆盖记录失效。
22. **重复读取的判断。** 宿主区分本轮重复查询、恢复后首次盘点及确实缺少的行段。预算内可重新注入有依据的原文，再次核算大小。不能容纳需要的原文时给出范围和原因，便于区分缺证据与无效循环。
23. **审批与工作目录。** 原生线程打开、恢复及发送时核对服务返回的实际审批策略、审查器、沙箱、主工作目录和附加可写目录。Windows 驱动器相对路径不计作绝对路径。隔离执行单使用自己的工作根和系统信息，实际状态不匹配时报告阻断原因。
24. **回放归属与终态。** Agent 历史从对应会话的派单事件中还原被分配的工单。查看其他工单的收件回执不会改变本轮归属。合并历史时保留已记录的失败或中断状态，避免通用结束事件把失败覆盖成完成。
25. **错误显示与宿主释放。** 会话页提取可读的服务错误，过滤原始响应、地址及疑似认证字段。Launcher 固定应用名称，避免启动路径大小写导致本机数据目录变化，并调整插件对象寿命，使 Qt 的退出回调能在依赖库有效时执行。

### 项目删除与数据一致性

26. **删除入口。** 左侧每个项目根节点新增「⋯ → 删除项目」和右键菜单。确认框显示项目名称及完整路径，默认按钮为取消。右键查看其他项目操作时保持当前会话选择。
27. **执行中的项目。** `IProjectRemoval` 通过会话与执行队列核对待处理工作。执行、排队或仍待恢复的会话会返回可操作的提示。删除确认绑定项目 ID，作用范围是 AgentApp 的项目登记及会话，磁盘上的仓库和源码保留。
28. **删除后的选择。** 移除当前项目后就近选择剩余项目，移除最后一个项目后清空选择。项目树同时清理会话节点、Agent 回放和协作视图引用。重新添加同一路径时生成新的项目身份。
29. **中断与重启。** 将已删除的项目和会话标识随项目列表原子保存。保存失败回滚内存选择。启动时，旧会话文件或旧派工索引即使仍有记录，也不能把已删除的项目重新带回工作区。

### 提交前验证与子模块核对

30. **构建。** 使用 `AgentApp/build/arm64` 编译 Windows ARM64 Debug 的 AgentApp 及模型设置、会话路由、项目删除、模型中继和执行协议测试程序。
31. **协议与预算。** 运行 11 项 CTest，覆盖预算中继、服务缺少计数接口、DeepSeek 细算、原工单读取恢复、检查点及主会话工具输出、请求准入和 Basalt 输入计数。
32. **界面与模型选择。** 运行 7 项 CTest，覆盖项目删除后重启、会话模型路由、模型设置中继、两种用量回执以及远端执行协议。项目删除用例使用独立临时目录，同时检查源码内容和删除后的空项目树。
33. **恢复与旧配置。** 另运行 7 项 CTest，覆盖模型配置保存及连接测试、排队工单恢复、审批工作目录、本地 Strata 协议、持久化远端配置和旧启动参数覆盖。三组共 25 项通过。测试使用离屏界面、回环协议服务和模拟引擎，本次没有向在线模型提交推理请求。
34. **实测脚本维护。** 将可选联机用例的模型地址、模型名和就绪探测提取到 `CheckLiveModel.py`，同步更新审批、协作、Go 编辑和工单重启脚本。运行这些联机用例时，模型服务需另行准备。
35. **仓库边界。** 递归检查 `Foundation` 和 `codex_source` 的工作树、未跟踪文件及 Git 指针，两者分别位于 `47eeb131` 和 `8b95df2a`，均与主仓登记一致。Basalt 的本地检出位于忽略的 `runtime/`，相关部署改动以可验证补丁纳入主仓，详见[部署日志](../deps/部署日志.md)。

## 2026-12-09 · 会话模型、工单交付报告、工具回放与失败恢复

本节接续主仓提交 `05963fa`。记录涉及 AgentApp 宿主、模块、Qt 工作台、协议测试和 OpenSpec 配置的改动。

### 项目创建、会话模型与预算

1. 新建项目时可以分别指定主会话和每个子会话的模型。项目和职责会话的初始配置保存模型配置 ID，首次创建会话即按该配置绑定。
2. 后续添加或编辑子会话时可以同时修改职责、目录和模型。会话输入区继续提供模型切换；有排队或进行中的工作时，业务层拒绝更换正在使用的配置。
3. 创建、编辑和会话输入区共用模型选择逻辑。列表展示默认配置实际指向的模型，为同名配置补充 ID，标明不可用或已移除的配置。
4. 将主会话和职责子会话的主 Agent 窗口交由模型配置决定。会话页显示生效窗口、输出预留及计量来源，移除原先止于 128K 的会话级窗口选择器。所选远端配置明确填写 1M 时采用该值；远端未配置窗口时显示回退容量，本地路由按服务能力确定有效值。
5. 保留动态子 Agent 的职责预算。本地只读、测试、审批 Agent 的默认目标分别为 8K、16K、32K；预算接口同时核对角色，防止其他角色覆盖会话主 Agent 的窗口。
6. 区分提交前的本地估算、服务端预检和响应中的实际用量。失败请求没有用量回报时显示“本次未收到服务用量”，同一路由此前收到的实际输入和输出单独显示。服务明确回报的零输出仍显示为零。
7. 在 OpenSpec 配置中写明当前未发布阶段以现行数据格式开发。验收用独立数据目录验证保存、关闭和重启后的行为。

### 模型输出、执行中断与原单接续

8. 将输入窗口与单次输出额度分别计算。DeepSeek 执行单或验收单在窗口达到 65,536 tokens 时可预留最多 16,384 输出 tokens；其余场景默认上限为 4,096。预留量还受窗口四分之一和调用者更小的请求值约束。
9. 中继在转交工单响应前识别流式或普通 JSON 的输出截断，先记录服务回报的用量，再返回类型明确的 `max_output_tokens` 诊断。丢弃不完整的工具参数，避免把截断响应当作网关故障重发同一请求。
10. 执行和验收调度按工单号、修订、角色及原回合核对终态。遇到确证的输出上限时，同一修订最多自动接续一次；已落盘的交付或签收优先，重复截断后保留原单供手动继续。接续来源和已用机会写入调度记录，重启后仍可判定。
11. 接续时仅从这张工单、对应 Agent 和前一执行回合取最近三条公开进展，每条最多 600 字符。将这些说明与经文件版本核对的已读片段、修改和构建回执分别传递，要求逐项核对剩余验收条件。
12. 统一处理模型服务的 HTTP 402。会话、执行时间线、Agent 详情、项目树提示和协作面板使用可读的账单错误说明，隐藏中转地址。付款错误不会触发审批恢复重试，执行和验收阶段都可在处理账户或更换配置后继续原单。

### 文件工具、执行记录与诊断

13. 文件工具按对外发布的参数定义校验整数与边界，统一页大小。读取和列目录默认 80、最多 200 项，文本搜索默认 30、最多 100 项。过大的有效页大小由宿主裁到上限；无效起始行、偏移和参数类型返回参数错误。
14. 中继用同样的规则计算读取区间。只有收到成功回执的实际行才计入已读证据，因此请求 1,000 行、宿主只返回一页时，后续仍可定位剩余行。
15. 工单查找文件支持 `*.go` 和 `**/*.go`，目录范围由 `path` 指定。区分“刚好匹配到上限”和“还有额外匹配”，让 `truncated` 能正确指导下一次搜索。
16. 实时事件和持久化回放均记录工具的操作目标。界面将原工具调用显示为“读取文件”“扫描目录”“编译 Go 包”等，并附项目相对路径、起始行或构建目录。按线程、回合和调用 ID 关联元数据，命令摘要仅保留可显示的程序名。
17. 展开读取回执后用单独的行号栏和代码栏呈现，保留缩进，折行与正文对齐。目录项区分文件和目录，搜索结果展示路径、行号和匹配内容，达到上限、跳过条目或回执残缺时给出说明。
18. 文件查询回执在执行历史中最多保留 128 Ki 个字符，其他事件保持 16 Ki；被截断的回执带标记。详情面板和时间线使用同一渲染逻辑，回放到更早时间时只展示该时刻已出现的结果。
19. Windows 的 WSL 路径转换失败时，工具分别标明失败的是工单工作区还是隔离脚本，记录可确定的默认发行版、退出码或超时时间，以及限长的诊断输出。在真正启动构建前失败的回执可据此与编译器报错区分。
20. 插件 ABI 从上一提交的 20 升至 23。工具事件、预算快照和项目初始化接口均有变化，宿主、业务插件及测试驱动按同一组头文件重新构建。

### 用户可见的交付物

21. 主会话在发起需求的对话轮次下展示“任务结果”，列出该轮派出的工单、负责人、交付版本及签收数量。用户重新打开会话后仍可看到原轮次的结果。
22. 结果卡从交付说明和对应版本的 Markdown 快照提取结论、本次验证与限制。文件清单、历史运行记录与本次验证分别处理，缺失结论时提供已有交付内容的入口。
23. 点击报告可打开只读正文，核对交付版本、文件路径、字节数和 SHA-256。Markdown 支持标题、列表和表格；普通文本按等宽字体显示；空文件、二进制和不可读快照有独立提示。阅读器禁用外部链接和 HTML，并在排版前处理图片引用。
24. 只有交付说明时可直接查看全文。有附件时按交付快照读取，即使工作区后来又改过同名文件，打开的仍是当次交付内容。

### 现场核对

25. GoEngine-Services 原单 #6 与 #7 均有创建、接单、交付和签收记录，附件分别为 `GFoundation/SCAN_REPORT.md` 和 `GFoundationTests/COVERAGE_ANALYSIS.md`。#9 是补测试的后续工单，现场只记录到接单。
26. #9 第四轮先遇到两次文本替换定位失败，后续仍有成功写入。16:54 的构建在 WSL 路径转换阶段停止，旧回执不足以确定具体原因；16:55 令本轮终止的是 DeepSeek 返回的 HTTP 402 余额不足。
27. 将该轮执行记录与服务用量按请求逐笔核对，确认 67 次成功模型请求，累计输入 7,013,686 tokens，其中缓存命中 5,567,744，未命中 1,445,942，累计输出 53,083。末次成功请求的实际输入为 133,842；失败请求前的 565,638 是本地估算。原始日志和请求标识保留在本机。

### 提交前验证与子模块

28. 重新构建 Windows ARM64 Debug 宿主和插件，随后运行 26 项与本次改动相关的 CTest，全部通过。使用本地测试工程、测试配置和模拟服务，真实 #9 保留接单现场。
29. 项目与预算用例覆盖创建时选模型、增加和编辑职责会话、重启还原、后续路由、输入估算与实际用量归属，以及插件 ABI 不匹配时的拒载。
30. 工具与回放用例覆盖分页参数、查找截断、已有读取证据、带行号源码显示、同号引用的任务归属，以及回放时序。结果卡用例验证同轮双单、签收进度、可点击报告、重启和纯文字交付。
31. 工单恢复用例分别在执行和验收阶段注入 HTTP 402，核对重启后没有重复派单、手动继续沿用原修订、最终只有一次交付和签收。输出上限用例覆盖首次接续、再次截断、已有交付回执及恢复中关闭应用。
32. 递归核对主仓登记的全部子模块。`Foundation` 位于 `47eeb131599b`，`codex_source` 位于 `8b95df2a1ec2`，两者工作树干净且与主仓 Git 指针一致。
33. 逐项检查 81 个暂存文件的路径、类型、内容和差异格式。提交范围包含宿主、业务模块、视图、测试、OpenSpec 配置及本日志；模型权重、运行配置、真实回执、构建产物和 API 凭据均留在提交之外。

## 2026-12-13 · 修复 P0-01 断线后残留的执行记录阻塞跨项目串行队列

### 故障与修复

1. 复现提交请求后、收到回合编号前断线的场景。重启时项目 Q 留下待核对记录。旧版只要读取历史失败就继续占位，14 秒内查询 4 次，项目 P 的等待工单一次也没有启动。
2. CodexAdapterModule 为恢复请求保留完整 RPC 回包，分别检查错误码、错误文本中的线程编号和结果结构。常规调用仍接收结果与错误信息。每个线程同时只发起一次恢复查询，10 秒超时后允许再次核对。
3. 对尚未绑定回合的提交，先用 thread/read 查询历史。仅当服务以 -32600 明确报告目标线程缺失时，才关闭 includeTurns 再查内存中的线程。两次均确认缺失才允许清理，断线、临时错误、线程编号不符或正在打开会话时继续保留执行位置。
4. 恢复轮询和重新打开会话共用快照判定。线程须为 idle 或 notLoaded，历史中每条回合记录都须有非空、唯一的编号和明确终态。已知回合须命中自身终态。线程活跃但历史尚空时仍保留占位，已知的进行中回合继续受调度器跟踪。
5. ProjectExecutionModule 核对项目、所属会话、执行者、线程、回合和提交状态。只有处于恢复阶段的未绑定提交才允许凭空闲快照释放。其他线程的回执、普通释放请求和迟到的旧快照不能解除新提交的占用。
6. 核对通过后先持久化移除该执行者的队列记录，再释放内存中的位置并唤醒等待任务。写盘失败时保留确认结果，定时重试，不要求服务再次提供终态。后续新回合不会继承这次重试。
7. 在 IProjectExecutionModule 暴露 Recheck。Qt 顶栏将待核对数与运行数分开，仅在有待核对任务时显示“重新核对”。提示中列出项目、线程及回合，点击只触发核对，不能强制放行。

### 验证

8. 新增 CheckMissingRolloutRecovery.py 并注册 CTest。覆盖历史与内存均缺失、仅在内存中活跃、服务故障、错误码或线程不匹配、已知回合收到其他终态。每组均验证项目 P 只启动一次，项目 Q 没有重放，重启后无重复提交。
9. CheckQueuedDispatchRecovery.py 与 ExecutionProtocolServer.py 补齐模拟线程状态。独立复现恢复会话收到 active 且回合列表为空的情况，核对原提交记录保持不变。
10. ExecutionRecoveryView.cpp 注入执行记录写入失败，验证恢复写入后只放行一次。ProjectModeView.cpp 验证按钮显隐、待核对数量、点击立即查询、错误终态继续等待以及确认后自动出队。
11. 用同一份跨项目脚本复测，线程确实缺失时经两次查询放行，完整空闲快照经一次查询放行。两个场景下项目 P 均只启动一次。测试使用离屏 Qt 和模拟协议服务。

## 2026-12-13 · 修复 P0-02 工单交付附件与隔离构建输入不一致

### 故障与修复

1. 在独立 Git 工程中通过文件工具创建被忽略的 autogen.cpp。旧版可以交付并签收该文件，但隔离构建使用的文件列表不包含它，验收方无法据此确认交付版本经过构建。
2. TicketSource.h 提取构建和交付共用的 Git 枚举逻辑，保留已跟踪文件及未被忽略的新文件。按字面路径批量查询附件，限制等待时间，过长参数改用完整列表。读取前检查根目录、相对路径、受保护名称和实际打开的文件位置。
3. 使用真实项目目录时检查附件是否属于构建源文件。宿主已筛选的隔离目录不再重复应用上层仓库的忽略规则，仍须经过附件路径、职责范围和已有构建证据校验。
4. isolated_exec.py 在计算候选版本时，从同一次文件遍历提取相对路径与 SHA-256。首次构建和有效缓存复用均返回对应的输入清单，目录项不计入文件摘要。
5. IsolatedCommand.cpp 检查构建回执的成功标志、进程退出码和候选版本摘要。在将工具结果返回模型前取出内部清单，避免把全项目路径和摘要送入上下文。保存成功构建证据失败时向调用方明确报错。
6. 新增 TicketBuildEvidence.h，核对项目、工作区标识、负责人、工单号及目录绑定，按工单修订原子保存构建调用编号、候选版本和文件摘要。拒绝无效或指向链接的凭据路径。
7. CollaborationModule 的普通交付与自动工单交付共用 CaptureDelivery。存在该修订的成功构建凭据时，每个附件都须出现在清单中且摘要一致。对构建后新增或修改的附件指出具体路径，要求重新构建。混合附件中任一项不合格则整次拒交。
8. 在 IWorkspaceSnapshotWriter 与 ChangeSetModule 中增加同步校验回调。用同一批已读取字节计算摘要，通过校验后再序列化、复用或写入快照。拒交不会留下无关联的归档，不增加工单修订或交付版本。
9. 保留纯文字报告流程。没有成功构建凭据的工单仍可交付符合来源规则的附件，不能据此认定已通过编译。输入清单只证明文件在构建视图中且字节一致，无法说明编译器是否实际使用了每个文件。

### 验证

10. 新增 CheckDeliveryInputs.py，复用工单执行与验收测试服务，支持预期拒交并继续原单。在 CTest 注册普通交付和启用 Linux 隔离后的实编交付两组用例。
11. 用模拟协议驱动真实 AgentApp 和 MCP 工具，分别拒交单个忽略文件和混合附件。用 WSL 实际编译 Go 样例，再修改 tracked.go 或新增 late.go，两次均拒交。重新构建后交付 tracked.go 和 new.go，模拟验收方核对摘要并签收。
12. 拒交后工单保持已接单、修订 2、交付版本 0。成功签收后为修订 4、交付版本 1。核对快照目录只剩签收事件引用的单份归档，重新计算归档和两个附件的 SHA-256，均与对应记录一致。
13. CheckTicketNamespace.py 验证稳定工作区复用缓存时清单一致，修改后摘要变化。ExecutionProtocolServer.py 区分复制时间变化引发的重新编译和缓存命中，分别校验调用来源与产物，补测构建后新增附件必须重新构建。
14. 为自动派单和桌面协作的测试项目分别初始化独立 Git 仓库，避免测试工程继承外层构建目录的忽略规则。修正实编用例对真实工作区修改结果的断言。
15. 两项 P0 合并验收使用 Windows ARM64 Debug、Qt 离屏和 WSL 隔离构建。CTest 共 61 项，全部通过，未跳过。模型响应及签收决策由测试程序模拟，没有调用收费模型或启动本地模型服务。

## 2026-12-13 · 修复全量扫描的 15 项 P1 问题

本次以 `8d4e906` 为基线，沿用全量扫描编号。以下分别记录触发条件、处理办法和验证结果。每节的回归用例使用 CTest 注册名，便于按问题复查。

### P1-03　统一普通会话与工单的单次输出限制

1. 相同的 1M 窗口下，普通会话会在 4096 个输出 token 处中断，执行和验收工单却可使用 16384。模型服务设置新增 `maxOutputTokens` 和 `outputBudgetTokens`，分别表示单次输出能力和用户愿意分配的输出额度。两项均以 token 计，0 表示自动，负值拒绝保存。模型配置、会话路由和预算中继传递同一份设置。
2. `budget_guard.py` 取模型输出能力、单次预算、调用方请求上限与有效窗口四分之一中的最小值。DeepSeek 窗口至少为 64K 时，三类请求默认使用 16384。预算限制单次生成量，不包含输入成本，也不代表整单费用上限。
3. 普通文本保持流式显示，出现工具调用时暂存参数直到取得终态。JSON 和 SSE 均识别 `max_output_tokens` 并丢弃残缺调用。正文已开始发送时使用原生中断事件，清空工具输出。普通会话暂停，提示续写正文或核对已完成操作。工单按原修订核对回执，最多自动接续一次，已交付或已签收的动作不重放。
4. 模型设置和中继用例验证配置保存、路由切换与较小请求上限。模拟 5200 个输出 token 时三类请求均完成。截断用例检查参数不会外发、先前的编辑不会被自动重发，普通的参数错误不会触发接续。

关联测试　`Agent.Desktop.ModelSettings`、`Agent.Context.DeepSeekFineCount.core`、`Agent.Context.DeepSeekFineCount.boundaries`、`Agent.Context.ModelSettingsRelay`、`Agent.Collaboration.OutputLimitRecovery`。

### P1-04　普通会话按职责和审批状态提供结构化编辑

1. 原生补丁工具随模型清单变化，新增文件也可能覆盖同名文件。普通可写会话增加 `create_file` 与 `edit_file`。创建时拒绝覆盖，修改时核对 `read_file` 返回的整文件 SHA-256，要求原文唯一匹配，保留 UTF-8 BOM 和原有换行格式，发布前再次核对文件内容。
2. 协议层逐次校验会话、线程、回合、审批设置和有效职责目录。文件工具拒绝越界路径、链接及多重硬链接。协调主会话仅获得协作工具，临时子 Agent 和自动工单不能调用普通编辑。工单执行仍使用绑定本单的专用工具。
3. 移除内置 `qwen.json` 的原生补丁声明。职责会话允许原生客户端预先缓存两套工具，预算中继按当前回合过滤工具和历史声明，按最终可用菜单生成编辑提示。恢复工单后，同一线程回到普通会话可以再次使用普通编辑。
4. 用 `ProjectReadToolsTests.cpp` 和 `CheckSessionModelRouting.py` 覆盖多根目录、重复创建、并发修改、版本过期、权限撤销、恢复前拒写及角色切换。协议用例分别检查本地和外部模型配置。

关联测试　`Agent.Tools.ProjectRead`、`Agent.Desktop.SessionModelRouting`、`Agent.Context.BudgetRelay`、`Agent.Execution.ProjectProtocol`、`Agent.Execution.ProjectProtocol.strata`、`Agent.Execution.ProjectProtocol.remote`、`Agent.Execution.ProjectProtocol.stored-remote`、`Agent.Collaboration.DispatchToolScope`。

### P1-05　目录修复后允许接续尚未提交的原单

1. 首次接单时职责目录缺失，原先会把尚未提交给原生客户端的任务与提交结果不明的任务混在一起。调度器在打开目录前保存 `awaitingAdmission`，显式取消排队时清除该标记。
2. 用户明确接续时重新核对项目、派发方、执行方、修订、目录和权限。对已提交但缺回执的回合仍先查原生结果，避免重复派发。
3. `CheckQueuedDispatchRecovery.py --first-open` 先构造目录缺失，再修复目录并重启。检查原单只启动一次，其他暂停工单保持原状。

关联测试　`Agent.Collaboration.FirstOpenRecovery`、`Agent.Collaboration.QueuedDispatchRecovery`。

### P1-06　服务失败后只重试原版本的验收

1. 交付成功后遇到 503 等服务错误时，允许显式接续验收。`MatchesRequest` 校验双方项目、工单号、修订、派发方和交付版本，调度器再核对原生回合是否已经失败。原生结果未知、用户手停、交付已变化或原回合已完成时禁止重复验收。
2. 区分余额不足、服务错误和超时后的终态不明。父单等待依赖期间不再占住其子单的验收机会。已经签收的版本不会再触发执行方返工。
3. `CheckOutputLimitRecovery.py --review-recovery` 覆盖七种恢复情形，另用付款失败用例核对 402。逐次检查执行方启动数、签收次数和依赖唤醒次数，回放旧记录不得重复签收。

关联测试　`Agent.Collaboration.ReviewRecovery`、`Agent.Collaboration.PaymentRecovery`、`Agent.Collaboration.OutputLimitRecovery`。

### P1-07　摘要请求保留当前工单的直接证据

1. 摘要指令也可能使用用户角色，按最后一条用户消息截取内容会丢掉前面的文件证据。`ticket_boundary` 优先识别当前派单事件，对压缩请求核验线程和回合来源。
2. 原生摘要替换派单事件后，仅保留本轮连续的摘要和后续工具记录。保留系统与开发者指令的原有优先级。明确来自其他线程或回合的记录不得拼入本单。
3. `TicketWorkStateTests.py` 对照实际转发给模拟服务的请求，覆盖两张工单、重复压缩、切换模型、有工具回执与无工具回执的输入。

关联测试　`Agent.Context.TicketWorkState`、`Agent.Context.RecoveredRead`。

### P1-08　写入失败后保留上次成功版本

1. 将准备写入的 `pending` 与已经落盘的 `committed` 分开。持有项目写锁时先记录写入意图，文件发布成功后才更新已提交哈希。后续提交失败时保留首次成功内容和基线。
2. 进程中断遗留的意图在下次访问时按路径权限和实际文件哈希核对。只有候选版本确实落盘才更新账本，真正的外部修改仍报告冲突。
3. `CheckTicketIntegrity.py` 在 Windows 持有文件句柄，制造首次写入成功、第二次替换失败的现场。检查即时查询与重启查询一致，再外部修改文件，验证仍能识别冲突。

关联测试　`Agent.Tools.LockedFileRecovery`、`Agent.Tools.WriteRecovery`。

### P1-09　统一交付回执与历史中的工单归属

1. 把工单目标核验和业务参数校验分开。按本轮绑定解析显式编号或缺省编号，核实身份、动作和修订。目标合法但交付字段或附件错误时保留工单号并记录失败，错号、过期修订或错误动作不得继承当前绑定。
2. 正式交付回执还需匹配执行方、编号、递增修订、已交付状态及交付版本。实时记录和重启回放采用一致判据。读取收件箱可选编号改用只读访问，避免给空请求插入 `null`。
3. 使用 `CheckTicketIntegrity.py` 和历史恢复用例，逐项对比显式编号、绑定编号、无效目标、先失败后交付及重启后的时间线和工单账。补修空参数查询后复测会话路由与五组执行协议。

关联测试　`Agent.Collaboration.TicketHistory`、`Agent.Execution.HistoryRecovery`、`Agent.Desktop.StoredReplay`。

### P1-10　取消和异常退出时核对实际写入结果

1. 写入前最后一次检查取消标志。提交前停止时保留未写入草稿，已发布成功后收到停止或关闭通知时保留成功回执。普通编辑和工单写入采用相同的成功判据。
2. 工作线程写入成功后，在原工具记录中原子保存调用身份、参数、工作区及成功结果的绑定摘要。重启核对该凭据、当前目录、工单身份和磁盘 SHA-256。凭据缺失、错配或文件已经变化时标记 `WRITE_OUTCOME_UNKNOWN`，不把它作为失败草稿自动重放。
3. 中继撤销相关旧读结果和旧草稿的有效性，提示先确认当前文件。此前导入批次的读取不能解除待确认状态。`TicketWriteTests.cpp` 在提交前后设置同步屏障，并模拟工作线程完成后主线程未收尾就退出，覆盖新建、修改、错配凭据、外部改动及工作区变化。

关联测试　`Agent.Tools.WriteRecovery`、`Agent.Context.TicketWorkState`。

### P1-11　断线后按原生终态修正执行历史

1. 连接中断只能说明最后一次通知可能丢失。适配器先把结果记为未知，重连查询、恢复快照和本地原生记录再提供权威终态。已有历史的回合也允许补写终态。
2. `AgentHistoryStore` 按会话、线程、回合和关联工单合并事件。已完成回合保留原有时间与工具记录，多次恢复不重复追加。`AgentHistoryRecoveryTests.cpp` 模拟缺失末次通知，检查成功、失败、中断及再次打开后的状态和失败详情。

关联测试　`Agent.Execution.HistoryRecovery`、`Agent.Execution.MissingRolloutRecovery`、`Agent.Desktop.StoredReplay`。

### P1-12　历史回放禁止操作实时协作

1. 会话页切换到只读 Agent 回放时，同步关闭协作面板入口，阻止从菜单重新打开，并拦截已打开窗口的发起和撤回操作。切回正常会话后按当前会话恢复权限。
2. `CollaborationViewTest.cpp` 对同一张待处理工单实际触发菜单和按钮，核对回放期间状态和修订不变，返回会话后恢复正常操作。

关联测试　`Agent.Desktop.Collaboration`、`Agent.Desktop.StoredReplay`。

### P1-13　统一错误展示与工具回执脱敏

1. 复用 `ModelServiceError.h` 处理 HTTP 402、503 和单次输出超限。剥离错误中的服务地址、查询参数与传输诊断，对疑似包含认证头或原始响应的异常文本使用安全提示。正常答复、用户正文与主动提供的链接保留原文。
2. 项目树、会话气泡、Agent 详情、子任务回执和历史展示使用同一过滤逻辑。普通编辑和分段暂存显示操作、目标路径与执行结果，隐藏输入正文。截断的回执不再直接展示残缺 JSON。
3. `StoredTraceView.cpp` 和 `CheckStoredReplay.py` 使用虚构敏感参数检查错误展示、展开、复制选区和重启回放，并核对正常正文中的链接没有被误删。

关联测试　`Agent.Desktop.PaymentFailureReplay`、`Agent.Desktop.StoredReplay`、`Agent.Tasks.Receipt`、`Agent.Desktop.Collaboration`。

### P1-14　让原生客户端识别输入超限并缩减历史

1. 中继完成输入计量后，若请求仍超出有效窗口，返回 HTTP 400 与 `context_length_exceeded`，让原生客户端进入已有的压缩流程。输入超限和输出截断分别处理。
2. `CheckNativeContextOverflow.py` 将实际绑定的 Codex CLI 接到环回模拟上游。从 128K 切到 8K 时，逐步缩短历史，保留摘要与当前问题。持续超限和单条不可缩减输入均检查有限次终止，且不向推理端转发无效请求。

关联测试　`Agent.Context.NativeOverflow`、`Agent.Context.BudgetRelay`。

### P1-15　本地分词进程停顿时释放执行位置

1. 为 Strata 计数进程设置 40 秒超时，等待写入和读取期间检查客户端是否断开。遇到阻塞、超时或断开时停止本次工作进程并回收管道和工作线程，后续计数能够重新启动。
2. `BudgetRelayTests.py` 使用不读标准输入、读取后不应答的测试进程，缩短测试等待时长并检查超时与断开两条路径。随后换成能应答的进程，确认后续请求正常完成。

关联测试　`Agent.Context.BudgetRelay`、`Agent.Context.LocalAdmission`。

### P1-16　按传输字节限制分段保存大文件草稿

1. 项目工具按完整 UTF-8 JSON 正文检查 65536 字节的调用上限，元数据和转义均计入。在 128 KiB 的 HTTP 接收范围内，对超过调用上限的工单写入返回分段指引，不执行写入。更大的请求由 HTTP 层拒绝。普通文件工具也明确说明单次请求限制。
2. 新增 `ticket_stage_text`，每段 1 到 32768 个 UTF-8 字节，最多 2048 段、共 8 MiB。通过 `previous_id` 串联持久化回执，核对会话、工作区、工单号、修订和路径。中继只带回草稿编号与进度，未结束的草稿不能写入项目。
3. `ticket_read_draft` 支持按偏移量恢复阅读，分页避开 UTF-16 代理对中间位置。末段标明整文件或替换文本后才能使用 `draft_id` 提交。新建仍拒绝覆盖，替换仍校验版本与目标范围。结果大小按编码后的文件字节计算，不重复计入被替换的旧文本。
4. `CheckTicketChunks.py` 在实际 MCP 入口验证 65536 和 65537 字节、中文多行、引号、表情、恢复续传、错路径、过期版本和重复匹配。工具测试覆盖恰好 8 MiB 可写及编码后越界拒写。

关联测试　`Agent.Execution.ProjectProtocol`、`Agent.Tools.ProjectRead`、`Agent.Context.TicketWorkState`、`Agent.Desktop.StoredReplay`。

### P1-20　按真实项目写入与隔离命令的不同权限验收

1. 更新执行协议样例，在独立测试仓库中先让 Go 构建因未定义符号失败，再由工单工具修改职责目录内的源码，检查实际项目已包含修正结果，并拒绝携带旧版本的重复写入。
2. 启用 WSL 隔离实编，核对修正后编译通过。另行尝试从隔离命令访问工作区和宿主映射路径，核对测试项目的内容未被改写。校验新增文件工具对不同角色的开放范围。

关联测试　`Agent.Execution.ProjectProtocol`、`Agent.Execution.TicketNamespace`、`Agent.Collaboration.BuiltDeliveryInputs`。

### 提交前联合验收

1. 使用 Windows ARM64 Debug 和 Qt 6.12.1 离屏环境重新构建，启用 WSL 隔离测试，关闭真实模型测试。使用真实 AgentApp、MCP 工具和独立测试项目，模型返回和签收决策由模拟服务提供。本轮没有调用收费模型或启动本地模型推理服务。
2. 在原 61 项基础上新增写入恢复、历史恢复、首次打开恢复、验收重试、工单历史、Windows 文件锁和原生超限 7 项测试。提交前重新运行 CTest，68 项全部通过，无跳过，耗时 151.52 秒。
3. 实际绑定的 Codex CLI 0.177.1 使用模拟计数服务。窗口缩小时输入条目由 11 项逐步减到 5 项后完成。持续超限用例经过 9 次计数停止，单条超限用例只计数 1 次，后两组均未转发推理请求。
4. 按上次验收清单逐个核对 64 个文件的 SHA-256，涵盖 27 个模块文件、13 个界面文件和 24 个测试及测试配置文件。另更新本开发日志。Foundation 与 codex_source 的子模块引用保持不变。模型权重、构建产物、会话数据和原始运行日志留在本机。

## 2026-12-13 · AgentApp 主线程卡顿排查与离线回放

### 1. 定位与度量

旧版在接收密集命令输出时，主线程要解析消息、更新整轮记录，同时反复对时间线、详情面板和命令列表排版。前台 40 条命令、另一个项目 20 条命令的回放中，最长一次 Qt 心跳间隔为 21,958 毫秒。只把消息分批派发后仍出现 765 毫秒的间隔，长回放超时。后续继续缩减每次 UI 刷新和落盘的工作量。

新增环境开关 `AGENTAPP_UI_TIMING=1`，默认关闭。开启后，宿主记录两次更新之间的最长间隔及单次更新耗时，间隔达到 100 毫秒才输出诊断行。行内只含间隔和排队数。回放另用 10 毫秒精确定时器计时，统计的是事件循环心跳间隔，包含定时器本身的周期。

### 2. 视图刷新

- 运行中的时间线和详情页合并密集通知。执行记录每页 18 项，公开进展每页 12 条。按工具 ID 配对开始和结果后再分页，避免翻页时把已完成的工具显示为运行中。回放仍能查看较早记录。
- 列表使用单行命令摘要，详情保留完整命令。控制台复用未变的行，项目树合并普通过程更新，工单阶段变化和待审批事项及时刷新。隐藏的面板延迟排版。
- 报告摘要在后台提取，侧栏和派单卡片只发布当前选择的预览。切换会话、版本、项目或关闭卡片后，旧回调不能覆盖当前内容。

### 3. 执行历史与审批记录

- 新事件按轮次、顺序号追加到 `.pending`，由单个后台写入线程按序处理。终态用原子替换发布完整快照，索引与正文位于同一个文件。重启可跳过已合入的行和末尾未写完的一行，拒绝中间损坏或顺序号跳跃的记录。
- 历史视图先取轮次索引。首次查看时异步读取该轮正文，同轮多个请求合并。发布前核对当前版本，避免覆盖新到的实时记录。工具历史恢复完成后才允许新的文件操作进入。
- 原生命令观察记录按请求号去重并后台写入，审批决定仍在落盘成功后发送。失败工单需要立即由另一进程恢复时，保留发布屏障。

### 4. 通信与调度

- Codex 子进程收发和 JSON 解析转到独立线程。连续且属于同一事件的文本增量可以合并。已解析消息最多在途 4 批，每批最多 32 条，主线程按 4 毫秒软预算分批处理。该预算在回调之间检查，无法抢占正在执行的回调。
- 后台按工单快照整理有效任务和依赖，主线程复核后改变状态。全局队列超过 16 项时在后台排序，短队列保留本次事件循环内的状态通知。提交前复核模式、排队顺序和取消状态。签收回执返回前，持久化队列排除已签收项。
- 历史恢复期间按线程保序，较早快照发布后才回复相关屏障。断线取消旧连接的恢复工作，退出时排空写入并回收线程。宿主与插件 ABI 一并升级到 24。

### 5. 工单交付与验收

自动交付将 Git 文件筛选、附件读取、构建证据核对、摘要计算及快照写入移到后台。提交前重新检查会话、连接、回合、责任范围、工单修订、依赖和取消信号。快照分页读取只复用字节完全一致且校验通过的解析结果，缓存计费上限 24 MiB。中断后可用原操作编号重试。手动调用的同步接口、关键授权与恢复记录的写入，以及程序关闭时等待在途操作仍可能产生延迟。

### 6. 验收记录

Windows ARM64 Debug，Qt 6.12.1，启用 WSL 隔离测试，关闭真实模型测试。使用真实桌面程序和独立临时数据目录，协议服务离线模拟两个并行项目。每条命令包含开始、两段输出和完成消息，逐项核对工具 ID、顺序、输出、最终回答和会话归属。切换项目后再对一个输出中的回合发出中断，确认终态和队列排空。

| 负载 | 前台事件数 | 心跳间隔 P95 | 最长间隔 | 主负载处理时间 |
| --- | ---: | ---: | ---: | ---: |
| 旧版 40 条命令 | 83 | 279 ms | 21,958 ms | 22,044 ms |
| 新版 40 条命令 | 83 | 75 ms | 120 ms | 462 ms |
| 新版 500 条命令，完整回归 | 1,003 | 75 ms | 143 ms | 4,433 ms |
| 新版 1,000 条命令，额外压力回放 | 2,003 | 87 ms | 174 ms | 10,367 ms |

表中每项另有后台项目 20 条命令。心跳统计覆盖后续切换与停止，旧版停止用例为空闲等待，新版在有命令输出时停止。主负载处理时间只统计两个项目起跑至结束。阈值为 P95 低于 100 毫秒且最长间隔低于 500 毫秒。额外压力回放中，停止至确认并排空用时 281 毫秒。完整回归的单批派发峰值为 30.164 毫秒，仍会跨过 16 毫秒帧周期。

完整 CTest 共 70 项，全部通过且无跳过，用时 129.53 秒。独立传输用例处理 4,096 帧，历史用例入队 1,001 个事件用时 82 毫秒，含排空共 223 毫秒。覆盖掉线恢复、排队取消、交付途中中断与重试、签收后立即退出、损坏快照、翻页和快速切换。测试不消耗线上模型额度，结果只代表本机离屏测试负载。

从 `AgentApp` 目录运行 `ctest --test-dir build/ui-perf -C Debug -R Agent.Desktop.UiReplay -V` 可复查应用回放指标。全量回归使用 `ctest --test-dir build/ui-perf -C Debug --parallel 4 --output-on-failure`。测试目录和可执行文件均留在忽略的构建目录。

## 2026-12-13 · 将开发规则接入协作工单

本次将仓库中 OpenSpec 的探索、计划、更新、实施与发布步骤，系统化调试和完成前验证规则，落实到宿主、工具协议、每轮上下文和 Qt 界面。使用方法和适用边界见[原生开发流程](AgentApp原生开发流程.md)。

### 功能与职责

1. 在创建协作请求时增加五种工作流。手动派单与主会话调用工具共用创建接口。未指定时采用普通协作，避免给没有编译目标的任务强加构建要求。插件公开结构和方法发生变化，ABI 升至 25。
2. 按工单保存当前步骤和证据。每次推进核对项目、执行身份、业务修订与允许的动作。步骤变化不额外派单，重启后能够恢复，退回和重开使旧验证失效。
3. 为接单方注册结构化工具 `ticket_workflow`。每轮根据工单状态筛选可用工具、步骤和检查点菜单，服务端再次核验。只读调研不能写入、运行命令、构建或通过依赖工单转交写入。
4. 系统化调试要求实际复现失败、对比正常案例、记录原因假设和验证方法，才开放文件修改。复验必须针对不同的源文件版本并保持原目录、工具链和模式。修复后复验失败三次时暂停，发起方需要记录复核决定才能解锁。中继在暂停状态直接结束执行回合，流式与非流式请求都不转发模型。
5. 规格单通过稳定 ID 关联提案、设计、实施结果和逐项证明。更新时保留未变化项，拒绝删除原项或将测试要求降级为仅构建。签收后仅发起方可同步和归档，与签收快照及交付版本绑定。发布记录留在工单内，未修改用户项目中的 OpenSpec 文件。
6. 扩展 `ticket_build` 的强制执行和测试模式。要求验证的工作流强制新执行。Go 使用当前包测试，CMake 先构建再调用 CTest。测试失败、无用例或全部跳过时不生成通过证明。模型只可引用工具调用编号，不能通过普通文本或命令输出向宿主登记成功。
7. 验收前比较工作区身份、工单修订、调用编号、候选版本、附件摘要与可见文件清单。归档期间变更工作流时拒绝提交过期结果。新增、删除或修改其他可见依赖也会要求重新验证。文件核对在归档工作线程进行，不锁定整棵源码树。
8. 自动签收前必须在当前回合打开当前交付版本的各个附件。只有清单、只读部分附件或读了旧版均不足以签收。界面显示进度、失败假设、复验依据、已发布版本和发起方操作。程序只能检查已打开附件和已执行验证的事实，内容是否满足需求依然需要验收方判断。

### 验收记录

- Windows ARM64 Debug 构建通过。使用 `build/ui-perf` 离屏运行，启用 Linux 隔离测试，关闭真实模型集成。离线协议驱动调用 Qt 的实际 MCP 工具，在独立的微型 Go 项目中完成两条端到端流程。调试单复现编译错误、修复并通过同目标测试后签收。规格单验证仅编译不能满足测试要求，并在验收后同步和归档。
- 新增反例覆盖伪造回执、旧修订、跨角色、重复调用、缓存、依赖变化、未读附件、三次失败暂停与重启恢复。规格恢复用两个进程验证，第二个进程继续读到已实施但缺验证的原项。
- 第一轮 74 项中 4 项失败。两个交付夹具只看附件清单便签收。改为先断言签收被拒，逐项读取并核对文本，再签收。双轮追踪夹具首次错误被后续超时覆盖，增加跨通道就绪确认、追加记录错误及快速报错。界面压力回放首轮 P95 为 121 毫秒，单独复测为 88 毫秒。未下调性能要求，首轮耗时增高的具体原因未确定。
- 使用 Qt 默认离屏字体环境完整重跑，`ctest --test-dir build/ui-perf -C Debug --parallel 4 --output-on-failure` 共 74 项通过，0 项失败，0 项跳过，用时 145.19 秒。界面回放 1,003 条事件，心跳间隔 P95 为 89 毫秒，最长 170 毫秒。
- 这次未使用付费模型或启动本地推理服务。离线驱动验证了协议和工具行为，未测真实模型自动选择工作流的准确率。WSL 缺少 CMake 和 CTest，覆盖了缺工具拒绝路径和 Windows 下的测试结果判定，未跑通 WSL 内 CMake 构建及测试全链路。

## 2026-12-13 · 主会话直接开发与任务自动识别

上一版在创建工单时才初始化规则。项目只有一个主会话时，用户消息直接进入普通回合，跳过了阶段限制和完成前验证。手动派单还要求用户判断该用哪套规则。这次把任务判断移到用户消息和分工入口。

### 实现

1. 新增 `TaskIntent`。宿主在本地根据用户原话判断只读调研、代码修改、故障修复、规格变更和常规请求。派单还要读取标题与验收条件。用户明确只读时，接单目标不能将其升级为修改。独立验证与开发分开判断，运行已有测试不要求提交源码。
2. 去掉手动派单页的工作流下拉框、创建工具的工作流字段和模块创建接口中的指定参数。旧工具声明进入中继时移除选项。会话显示阶段、缺失的证据和验证结果。工单详情保留执行进度与验收操作。
3. 新增 `ISessionWorkflow`。无子会话的主会话和直接收到用户消息的职责会话，都能在自己的目录中开发。按项目、会话和线程定位最近的直接任务，每个新任务单独生成工作区编号。复用文件工具、草稿和构建证明，不生成自派工单或协作回执。
4. 每次推理前重新读取宿主状态，核对身份，按当前阶段筛选调用。用户原话、正常对话和工具回执保留在原线程。直接任务排除派单、工单检查点及签收，压缩上下文时不执行工具。执行端独立校验调用，不能通过旧工具声明扩大权限。
5. 直接开发结束时，先由后台线程复核实际修改、构建编号、候选版本和源码摘要，再把完成状态交给会话。未提供证据时返回未通过验证。构建后依赖发生变化时清除失效证明，恢复待验证阶段。用户在本地复核时停止任务会使未返回的回调失效。
6. 直接任务进度通知不触发协作调度、项目树重建和工单面板刷新。未完成时可以在同一会话用“继续”或“接着做”承接原任务。普通对话清除阶段提示和临时工具限制。连续三次修复未通过时，先暂停并保留调查记录。

### 回归记录

- 首次定向回归发现三处旧测试在准备归档或返修数据时，使用了开发任务描述却只交付文本。将其改成与实际操作一致的资料交接。调试和规格两条实现路径改用自然语言任务自动识别，继续执行真实 Go 构建、测试、交付和签收。
- 新增无子会话的协议测试。通过正常的会话发送接口驱动 Qt 宿主，用离线协议服务替代在线模型，实际执行结构化读写、Go 构建和测试。首次断言错误地在公开会话信息中查找内部绑定，改为读取宿主给中继的绑定，同时断言公开上下文没有内部编号。
- 首轮全量回归 76 项通过，用时 159.80 秒。随后移除底层手动指定参数，新增直接开发功能、构建后源码变化和继续验证场景。
- 最终使用 Windows ARM64 Debug 和 Qt 离屏环境执行 `ctest --test-dir build/ui-perf -C Debug --parallel 4 --output-on-failure`。76 项通过，0 失败，0 跳过，用时 148.86 秒。包括任务分类、无子会话直做、协作调试与规格单、权限校验、上下文中继、工具回执、恢复和 UI 回放。
- 无子会话用例在同一主会话连续发送六次用户消息。只读分析期间拒绝修改。新增函数后实际构建 Go 插件，模拟外部修改依赖后拒绝旧证明，接续任务并重新构建。对另一项编译错误，拒绝无证据的完成声明，接续后复现编译失败，登记对比与假设，修复并复验同一 Go 测试。最后切回普通聊天，核对工具权限和任务提示均已恢复。全过程没有创建协作工单。
- 未调用线上 API，未启动本地模型。协议用例不反映真实模型的任务完成率。自动识别使用本地中英文规则，省略任务目标或混合多项要求可能造成误判。当前强制构建证明适用于 Go 与 CMake，本次直接任务的实际构建和测试使用 Go。
- 在常用的 `build/arm64` 目录另行编译 Debug 程序及依赖插件，并编译项目读取测试驱动。程序启动及插件更新检查、任务识别测试两项均通过。没有运行真实模型测试驱动。

## 2026-12-13 · 在会话内接入 REA 本地静态分析

### 使用方式与边界

1. 用户在会话底部选择「REA 分析」，可从目录树选择当前项目中的文件，或填写项目相对路径。窗口提供概览、字符串、导入和导出四个视图。输入筛选词后按普通文本查找，忽略大小写，预览最多显示 64 条。关闭窗口、取消分析或更换筛选条件时清除旧结果。
2. 「本地分析」通过后台任务直接返回结果，不发送消息、不创建工单、不生成 Agent 执行凭据。「插入草稿」保留已有草稿，追加文件路径和所选视图，不复制筛选词及预览内容。用户主动发送后，模型可按权限调用工具，工具回执可能进入模型上下文。
3. 只读 Agent 页面不提供操作入口。执行记录展示文件、视图、摘要、结果条目和截断标记，文件内容作为文本展示。任务识别区分查阅二进制文件、咨询 REA 功能及开发 REA 接口，避免文件名中的 fix 或 crash 误触修复流程。
4. 会话和工单复用结构化工具 `rea_inspect`。普通会话按项目根目录解释路径，并检查完整职责目录范围。直接任务和执行工单沿用宿主确认的工作区。协调、验收和受限阶段分别检查工具菜单及调用身份，不能借用历史声明扩大权限。
5. 使用 [REA](https://rea.tools/) 的 `rea-agents@7.1.0` 解析模块和独立 Node 24.22.3，固定安装包及文件树摘要。插件从已打开的普通文件读取数据，经标准输入传给受限解析进程。单文件上限 32 MiB，分析超时 15 秒，不运行样本。运行时必须位于待分析项目之外。安装和验证步骤见 [REA 使用说明](../AgentApp/Tools/REA/README.md)。
6. 字符串范围为至少四个字符的可打印 ASCII，导入和导出目前支持 PE、ELF。未接入动态调试、反编译和完整 REA 命令集。升级上游时需要重新核对包内解析接口和夹具。验收约定见 [REA 规格](../openspec/specs/rea-inspection/spec.md)。

### 主程验收记录

- 在 Windows ARM64 上核对安装摘要，使用自制样本确认导出 `sample_add`。使用无入口的 PE 夹具核对 SHA-256、导入 `fixture.dll!ExampleImport`、导出 `ExampleExport` 和字符串筛选。修复长条目只返回开头的问题，新增超过前 240 个字符的命中断言。纯文本请求导入表会返回不支持格式。
- 离屏 Qt 测试检查已有草稿、切换视图、筛选结果、缺失运行时、只读页面及执行历史。检查了无子会话的直接查阅，以及执行会话在 1 号工单第 2 次修订中的实际 REA 回执。测试覆盖应用自动发现运行时、越界路径、超大文件和非法参数。模型端使用离线协议夹具，未启动本地模型或调用付费 API。
- 首轮全量回归有 1 项历史回放测试失败。测试在接到协议回执时关闭进程，历史文件仍处于原子替换阶段。核对临时文件的 14 条工具事件均与原记录一致，改为同时等待协议回执和正式文件落盘，保留原有历史一致性断言。
- `build/ui-perf` 的 Debug 全量回归 81 项通过，0 失败，0 跳过，用时 140.99 秒。`build/arm64` 的 Debug 版本通过宿主启动、任务分类和 5 项 REA 测试。补齐 Windows 离屏截图字体目录后，再次运行 5 项 REA 测试及历史回放，6 项全部通过，并人工核对了中文界面与导出结果。

## 2026-12-13 · 原生开发流程与 REA 提交复核

### 最终行为

1. 上文按开发顺序保留协作工单、直接任务和 REA 的三个阶段。最终版本由宿主判断任务类别，创建工单和直接发消息都无需选择工作流。代码验收、调试复验和规格验证共用宿主登记的证据。插件 ABI 由 24 升至 25，宿主和插件需要配套构建。
2. 主会话可以直接处理开发任务，职责会话也能在分配的目录中独立执行。协作流程另行核对工单修订、交付版本和附件读取记录。直接任务进度不进入派单队列。各项条件及限制见[原生开发流程](AgentApp原生开发流程.md)。
3. 手动 REA 预览不产生 Agent 工具记录。模型调用 `rea_inspect` 时，本地工具记录保存参数和输出。执行回放中的目标摘要与完整工具回执分开处理。已在[使用说明](../AgentApp/Tools/REA/README.md)补充数据留存范围。

### 提交前验证

1. 重新配置并构建 Windows ARM64 Debug，Qt 6.12.1 使用离屏平台。保留 Linux 隔离测试，关闭真实模型测试。本轮未调用付费模型。REA 规格通过 `openspec validate rea-inspection --type spec --strict`。
2. 首次全量回归通过 80 项，失败 1 项。`Agent.Execution.ProjectProtocol` 的 `build-original` 收到 `WSL_PATH_CONVERSION_FAILED`，工作区路径转换超过 10 秒。构建进程尚未启动，测试直接取 `exit_code` 触发 `KeyError`。该异常不能作为预期 Go 编译失败的证据。
3. 对相同路径、相同 WSL 启动参数复查三次，均成功，耗时 197 至 205 毫秒。保留原有超时值与测试断言，单独复测原用例通过。首次路径转换延迟的原因尚未确定。
4. 完整重跑 `ctest --test-dir build/ui-perf -C Debug --parallel 4 --output-on-failure`，81 项通过，0 失败，0 跳过，用时 151.40 秒。核对 JUnit 中 5 项 REA 用例，含本机运行时、直接查阅、协作执行及会话预览。上述结果仅覆盖本机 ARM64 配置。

### 仓库范围

1. 本次共 81 个文件，含宿主接口 1 个、模块 34 个、界面 18 个、测试 21 个、REA 工具及说明 3 个、开发文档 3 个和 OpenSpec 规格 1 个。检查暂存内容、文件类型、敏感信息及空白错误。模型、安装包、依赖树、构建目录、运行记录和测试输出均留在忽略区。
2. 递归核对子模块。`Foundation` 固定在 `47eeb131599b`，`codex_source` 固定在 `8b95df2a1ec2`，两个工作树均干净，主仓记录的提交与实际检出一致。未创建空提交或变更子模块来源。
3. 独立开发的 Codex 检出与本仓的 `codex_source` 是两份工作树。本次只核对子模块并提交 AgentApp 适配层。应用启动时优先使用 `AGENTAPP_CODEX_EXE` 指定的可执行文件，后续切换自维护版本时需要另行验证二进制来源和协议兼容性。

## 2026-12-13 · 迁移 GameSproutCodex 并验证 AgentApp 配套运行时

### 仓库与提交历史

1. 将独立开发检出的定制内容纳入 [GameSproutCodex](https://github.com/Heroinaddicts/GameSproutCodex) 私有仓库，保留 OpenAI Codex 的主线历史、许可证及声明。只推送 `main`，本地暂存备份、其他分支与标签没有随仓库迁移。
2. `b991e8cb8c` 保存 23 个文件中的用户目录隔离改动。默认目录改为 `~/.codex_diy`，保留独立指定的 `CODEX_HOME` 和项目级配置。同步保存配置加载、日志、终端界面、沙箱、安装脚本及对应测试的修改。
3. `94b01049d7` 单独保存已有的 6 个 Windows 桌面原型文件。该原型缺少 `MainWindow` 实现和外部启动脚本，没有加入 AgentApp 或 CLI 构建。
4. `82300f9914` 从官方 `640a5d9e24` 合并 15 个更新至 `002f775204`。双方都改过的 `keymap.rs` 保留上游模块引用和自有配置目录提示。`1f67d3dab4` 记录双远端维护步骤、原型限制及输出目录的忽略规则。
5. [`5b55a09b18`](https://github.com/Heroinaddicts/GameSproutCodex/commit/5b55a09b1879f3de00fff022cb08565960571bd9) 再合入官方 `405de5bd73`，涉及 TUI 会话预加载的 11 个文件。保留两个父提交。验收时自有主线相对该上游快照多 5 个提交，缺少 0 个。首次迁移使用 `[skip ci]`，下文记录本机验证结果。
6. 独立开发检出和主仓中的子模块均将 `origin` 指向自有仓库，设置默认推送到 `origin`。保留 `upstream` 获取 OpenAI 更新，推送地址设为 `DISABLED`。新检出需要按[维护指南](../codex_source/GAMESPROUT.md)配置本地上游别名。
7. 主仓将 `.gitmodules` 中的 `codex_source` 改为自有地址，版本从 `8b95df2a1ec2` 调整到 `5b55a09b1879`。`Foundation` 保持 `47eeb131599b`。从 GitHub 重新浅克隆自有主线，提交号与源码树均和本地两份检出一致，Git 对象连通性检查通过。

### 应用接入和部署

1. 将可执行文件解析集中到 [CodexExecutable.h](../AgentApp/Modules/CodexAdapterModule/CodexExecutable.h)。显式指定的 `AGENTAPP_CODEX_EXE` 优先。默认从应用可执行文件同级的 `codex-runtime` 加载，不从打开的项目目录选择配套程序。
2. 未部署配套目录时保留系统安装查找。若配套目录存在，但主程序缺失或不可执行，启动失败并提示实际路径及重新部署办法。初始化超时提示也列出配套目录和覆盖项。
3. 新增[部署工具与操作说明](../AgentApp/Tools/Codex/README.md)。源码构建模式在构建前后核对主仓锁定的提交与子模块工作区，读取 Cargo 元数据定位实际产物。预编译模式要求提供来源提交号。离线校验逐项核对版本、文件清单及 SHA-256。
4. 部署在同一文件系统暂存和检查新版本，拒绝覆盖缺少清单、校验异常或夹杂无关文件的目录。Windows 配套内容涵盖 CLI、Code Mode 宿主、执行服务、命令运行器和沙箱设置程序。清单与可执行文件均保留在构建目录。
5. 新增 `Agent.Execution.CodexExecutable`，覆盖显式指定、应用配套、系统回退、空目录、同名目录、项目目录干扰和带空格的路径。调整 Unix 离线协议测试，在存在配套目录时显式使用测试替身。

### 本轮验收与边界

1. Windows ARM64 使用锁定依赖与 `dev-small` 配置编译自有 CLI 及 4 个辅助程序。使用本机 ARM64 链接配置构建后，通过 `--from-dir` 部署到两个 Debug 目录，逐一核对来源提交与摘要。未在其他 CPU 架构或操作系统上实测。
2. Rust 目录隔离测试 5 项通过，配置加载定向测试 1 项通过，覆盖忽略官方用户配置及保留项目配置。未运行整个 Rust 工作区的所有测试。
3. Qt 6.12.1 离屏 Debug 在关闭真实模型测试的配置下构建，执行 `ctest --test-dir build/ui-perf -C Debug --parallel 4 --output-on-failure`，82 项通过，0 失败，0 跳过，用时 143.93 秒。
4. 将验证过的适配器部署到常用 ARM64 Debug 目录，原文件留在本机构建区。保留正在运行的应用。对两处 Debug 分别启动独立数据目录的离屏实例，清除 CLI 显式覆盖，用本机模拟 Responses 接口运行两个项目。核对进程路径均指向对应的 `codex-runtime/codex.exe`，每处 4 个回复标识均正确，串行峰值 1、并行峰值 2。没有调用付费模型。
5. 后续更新在独立分支合并指定的上游提交，遇到冲突逐文件处理。完成验证并推送自有主线后，再更新主仓的子模块指针和配套程序。未设置定时同步或自动发布。回退时同时恢复源码指针和对应版本的运行时。

## 2026-12-20 · 更新配套 Codex、复核 54 项问题并交付 Apple Silicon 版本

本轮从主仓 `105d0b7` 开始，代码验收版本为 `54611c8`。54 项中有 15 项高优先级、34 项中优先级、5 项低优先级。A1、A3、B1、F1、F2 在基线已修复过原始场景，本次保留原修复并补做回归。下表同时记录产品调整、既有行为和验证结果。

### 主仓和子模块

| 仓库 | 提交 | 变更 |
|---|---|---|
| Foundation | `0e2feb9` → `c0bd3d7` | 末项回调可能注销负责人。删除任务组时再核对负责人状态，在锁外通知仍有效的负责人。补充正常完成与末项注销两组对照。 |
| GameSproutCodex | `8a63a3b315` → `a6169bb5e4` | 合入上游 `80ff018848` 的 108 个提交。保留独立用户目录、手动排队、提交标识、独立子轮和预算扩展。按上游活动轮生命周期处理结束与中断，更新协议快照。 |
| GameSproutCodex | `a6169bb5e4` | 在 macOS 受管的标准输入输出服务内，让非交互命令使用独立进程组并保留宿主会话，覆盖取消与后代回收，保持普通 CLI 行为。 |
| GameSproutCodex | `a6169bb5e4` → `0722a58dd4` | 再合入上游 `a48588f0e9` 的消息渲染格式和 `751c474bc9` 的按标识获取延迟上下文功能。北京时间 12 月 20 日 12:55 核对上游，共纳入 110 个上游提交。 |
| GameSproutAgent | `26ab0c1`、`366e264` | 先固定 Foundation 与第一轮 Codex 合并结果，再将内核指针更新至 `0722a58dd4`。 |
| GameSproutAgent | `4baee5c` | 集成应用、运行包、隔离构建及离线回归。各项行为和验证结果分列如下。 |
| GameSproutAgent | `54611c8` | 修复实机辅助功能按压后未切页、两个按钮同时选中的问题。工作台与看板、关系图与全部工单分别保持互斥。回归覆盖辅助功能切换、重复选择、鼠标和键盘。 |

### 需求、续作与权限

| 编号 | 优先级 | 变更与保留的行为 | 验证结果 |
|---|---|---|---|
| A1 | 高 | 只读任务续作沿用原任务标识及授权，断线和冷启动时重新校验可用工具。 | 同一只读任务四轮读取，断线及重启后共拒绝十二次写入，任务键及文件摘要不变。 |
| A2 | 高 | 按明确的仅验证要求限制写入。参考文件名、验收条件和接单人岗位不再改变权限。 | 仅验证任务带文件名、验收条件或普通岗位时，仍无修改权限。 |
| A3 | 中 | 将“继续”绑定到当前话题，需求页单独按原任务取回规格与费用。 | 八轮实测，讨论 B 后的继续归 B，从需求页恢复 A 仍能取回 A 的规格和费用。 |
| A4 | 高 | 按执行系统、目标、模式、目录和候选版本核验测试结果，保留失败历史。 | 同目标在新版本实测通过可解除当前待验，旧失败仍留历史。其他模式或目录的编译成功不能抵消失败。 |
| A5 | 低 | 接单界面区分无合适人选和正常的候选列表，单职责会话时说明原因。 | 只有一个职责会话时能看到没有其他可接单人的提示。 |
| A6 | 中 | 主会话交接后保留目标和已确认材料。新任务重新取得权限，未收到回执时不签收。 | 冷启交接保留原目标。新职责一次授权读取，核对轮只查收件箱。缺回执保持待核。 |

### 协作、审核与签收

| 编号 | 优先级 | 变更与保留的行为 | 验证结果 |
|---|---|---|---|
| B1 | 高 | 确认只统计有效根单及其后代。根单撤回后，已签收的子孙转为历史。 | 唯一根单被撤回后，已签子孙只作历史，重启仍不能确认。 |
| B2 | 中 | 恢复复验和审核的调度顺序。串行与并行重启都按原单去重，避免互等和重复派发。 | 串行、并行各用两组共享审核人，重复请求继续与再次重启后核对唯一提交。 |
| B3 | 中 | 统一开发与验证副本的文件清单，空目录不再单独改变构建候选。 | 开发和验证采用同一文件清单，空目录不单独改变版本。 |
| B4 | 中 | 纯验证工单须签在同一候选版本，版本不齐时提示需要重测的工单。 | 跨版本签收被拦截，在同一版本复测并重启后通过。 |
| B5 | 中 | 持久化业务验收原因，区分原生执行结果、缺少改动和缺少验证。 | 缺改动与缺测试分别冷启复核，原生执行和验收失败原因分开保留。 |
| B6 | 中 | 依来源、项目和版本判断损坏数据的影响范围，保留冲突线索并隔离无关项目。 | 按来源、项目、未知、来源冲突和版本冲突五种损坏范围验签收及隔离。 |

### 消息送达、草稿与恢复

| 编号 | 优先级 | 变更与保留的行为 | 验证结果 |
|---|---|---|---|
| C1 | 中 | 按已提交的回合恢复模型失败状态。继续和切换模型都要核对送达情况，防止重复发送。 | 原模型继续、立即切换、重启切换及活动轮切换分别回放。 |
| C2 | 中 | 待发列表按提交身份清除已送达项，允许分别恢复正文相同的草稿。 | 三条同文只确认已送达的一条。实际界面冷启后其余两条按身份分别恢复，列表从 2 到 1 再到 0，零重发。缺技能标记时保留原稿。 |
| C3 | 中 | 持久化多份取消草稿的正文、技能和顺序，切换会话及冷启动后可以逐条取回。 | 连续取消两条带不同技能的消息，切换会话后重启，取回顺序一致，零重发。 |
| C4 | 中 | 截断恢复跨页补取公开进度，计数请求和推理请求使用同一份内容。 | 同一失败轮放在第 50、51 条，计数和推理请求都保留相同的三条公开进度。 |
| C5 | 中 | 排队任务实际发送前再次核对技能是否可用、路径内容是否仍与原授权一致。 | 排队后禁用、删除、同路径替换技能，发送前均重新检查。 |
| C6 | 高 | 执行开始和释放时处理落盘失败，保留对账依据，防止旧释放事件清除新执行位。 | 开始、释放各自保存失败后强退，重启不重发，旧释放不能清掉下一单。 |

### 执行证据与文件操作

| 编号 | 优先级 | 变更与保留的行为 | 验证结果 |
|---|---|---|---|
| D1 | 中 | 根据执行器是否已获放行处理待核目标。未启动时恢复原清单，启动后取消则保留待核。 | 不存在的目录未放行，三次放行写失败均恢复原始状态。真实 CTest 启动后取消，保留待核。同版本复验只消除本目标，待核数从 1 到 2 再回到 1。 |
| D2 | 高 | 回执原件与索引分阶段恢复，已有副作用的操作仅修复登记。 | 首笔或终态登记失败时不重复执行。发布完成后索引写失败，换进程重投仅补登记，发布次数由 1 降到 0。 |
| D3 | 中 | 依据实际路径及文件版本复查编辑证据，读不到文件时显示未知。 | 当前文件消失、被替换、恢复原文分别得到未知、失效、有效。 |
| D4 | 中 | 采信执行器记录的工作区变化。只读命令保留构建证据，确有修改或状态未知时作废。 | 命令受信的工作区变化字段分别覆盖未改、改动和未知。 |
| D5 | 中 | 受限委托可在授权文件内分段写长文，支持中断后恢复并限制最终发布次数。 | 同一受限文档多段中文写入、中断恢复和单次发布。 |
| D6 | 中 | 根据序列化后的字节数为中文文件与草稿分页，保持偏移连续。 | 按偏移拼接模拟服务收到的普通文件及工单草稿片段，正文与原文一致。 |

### 预算、索引与构建产物

| 编号 | 优先级 | 变更与保留的行为 | 验证结果 |
|---|---|---|---|
| E1 | 高 | 文档续写跨越历史页边界时复用原账本，手工翻页也不重设预算。 | 49、50、51 轮冷启并手动翻页后复用原任务。固定费率计量对照使用独立账本。 |
| E2 | 低 | 首次用量预占和日志一并核对，发现不完整恢复时停止计费。 | 预占、日志恢复与不完整备份分开验证，缺少首次预占时拒绝继续计费。 |
| E3 | 中 | 清理已结束的子任务与监护记录，减少启动时反复读取和发布失效绑定的开销。 | 10,000 组记录冷清理耗时 127.93 毫秒，清理后读取耗时 0.08 毫秒。 |
| E4 | 中 | 限制同一修订的索引重写范围，避免每笔回执重写全部清单。 | 单修订 10,000 笔索引累计写 194,600,456 字节，单次最大 38,615 字节，单写入者 P99 为 1.605 毫秒。 |
| E5 | 低 | 复用重复构建产物，按保留期清理无引用的旧产物，保护活跃、已签收及异常记录。 | 重复构建磁盘增长零，保留活跃、签收、近期及异常记录。覆盖 59 组边界，修改目录时间模拟过期。 |
| E6 | 中 | 临时任务按候选版本分别汇总，不再合并不同版本的局部通过结果。 | 同版双项通过可确认，跨版各通过一项时保持未完成。 |

### 内核、模型服务与分析工具

| 编号 | 优先级 | 变更与保留的行为 | 验证结果 |
|---|---|---|---|
| F1 | 中 | 原生回归绑定构建树内经过验证的配套内核，运行前校验清单与实际路径。 | 核对测试注册、实际随包内核路径和清单，确认原生测试走受控程序。 |
| F2 | 高 | 正式宿主核对编入的清单摘要及逐程序摘要，拒绝外部路径替换、残损包和不配套的内核。 | 正式宿主只接受配套包。污染不改变来源，缺损、替代及异包均被拒绝。 |
| F3 | 中 | Basalt 与 Strata 共用启动互斥和归属检查，避免竞争启动时同时改写配置。 | 模拟服务的两个进程共同就绪后放行 12 轮，仅一方写配置。取消、强退各 6 轮，另一方均可重新准入。未启动模型。 |
| F4 | 中 | REA 按程序集摘要识别同路径替换，拒绝将旧方法编号套到新文件。 | 同一路径换程序集、复用方法编号时，旧请求因摘要不符被拒绝。 |
| F5 | 低 | 方法增删方向独立保存，长签名截断后仍可按方向筛选并查找末尾关键词。 | 截断后签名相同仍可按独立增删字段与末尾关键词区分。 |
| F6 | 中 | 构建复验建议使用各工具认可的参数，区分 CMake、Go 构建、测试和插件模式。 | 将建议直接送入校验器和客体，CMake 两种、Go 三种通过。显式错误参数返回 INVALID_ARGUMENT，无进程启动。 |

### 重启、资源回收与界面反馈

| 编号 | 优先级 | 变更与保留的行为 | 验证结果 |
|---|---|---|---|
| R1 | 高 | 无效目录和派发落盘失败时归还未发送的串行执行位，保留已发送但待确认的请求。 | 冷开后使 A 目录失效，B 启动一次。派发保存失败后释放未发占位，独立任务可准入，待确认请求继续受保护。 |
| R2 | 中 | 提交身份核对与历史展示分页解耦，拒绝将跨页同号冲突误归入一个回合。 | 跨页重复编号和重叠页中途变化均被识别。 |
| R3 | 中 | 保存历史绑定冲突，后续提交复用同一执行位时仍可追查原始证据。 | 原会话同一槽复用后仍可核对旧冲突，其他项目可启动，重启后摘要一致。 |
| R4 | 中 | 重复打开会话时保留已见排队证据，冷启恢复原线程与草稿，不盲目重投。 | 再次打开和冷重启后保留原线程、已见队列及草稿，不自动重发。 |
| R5 | 中 | 区分等待确认、不可用、可重新核对和可重试保存，按钮与提示对应实际可用动作。 | 四种状态均实测控件。等待确认与服务不可用禁用，重查仅发一次，保存失败可重试写盘且不重复查询。 |
| R6 | 高 | 应用退出时持有目录锁直到最后一次写入和进程清理结束，强退后允许新实例接管。 | 等待最后一次写入时仍互斥，强退后可接管。 |
| R7 | 中 | Foundation 在末项回调后复核负责人状态，注销后停止组通知并保留资源回收。 | Foundation Release 反复执行五遍，注销后组通知为零，对照仍能通知。 |
| R8 | 中 | 区分取消、未启动、超时和进程回收失败。无法确认后代退出时保留租约与现场。 | 取消、正常退出和强停核对后代。启动超时无授权，无法确认回收则保留租约和待核状态。 |
| R9 | 低 | 优化长历史增量显示、滚动定位及中断响应，保留失败回放的输入和诊断记录。 | 万条历史 30 轮最大偏移 0 像素。独立 10,003 事件回放验证心跳与中断，保留异常回放材料。 |

### 补充复审发现的九项问题

| 编号 | 优先级 | 变更与保留的行为 | 验证结果 |
|---|---|---|---|
| N1 | 高 | 同轮命令和构建按有效参数与候选版本去重，合法编辑改变候选后允许一次复验。 | 真实 Shell、CMake 各走首调、重复、合法编辑后复验、再次重复。两者启动标记及放行数均为 1、0、1、0，与版本及回执相符。 |
| N2 | 高 | 撤回分支不再参与同源组的签收、汇总和重派，换版时只复验有效分支。 | 候选换版重启后，已撤回分支没有新增任务，仅有效的第 5 号单收到新回合。 |
| N3 | 中 | 分开验证运行包内部完整性和宿主配套关系，同一源码提交也必须匹配构建摘要。 | 第二个完整包通过部署校验，但原宿主拒绝使用，恢复原件后通过。 |
| N4 | 中 | 移除旧会话和旧工单迁移入口。现行格式的可选字段仍可省略，缺必需字段时拒绝写回。 | 根或子会话缺父编号时拒绝启动且原件不变。10 次异常启动与 6 次恢复对照通过。旧工单原件、导入和归属不一致均拒绝。 |
| N5 | 高 | 统一解析中文只读约束的标点和换行，保留明确要求先分析再修复的正常路径。 | 全半角标点与换行变体保持只读，明确要求先分析再修改可进入修改流程。 |
| N6 | 中 | 混合追问按后续动作重新核权，区分只读查证、指定文件修改、导出与纯解释。 | 冒号、再、重新、把与将等变体分别重审动作，查日志只读，导出只获目标文件权限，纯解释、示例和禁止语义保留。 |
| N7 | 高 | 所有要求单项重选的纠正路径都限制工具数量，纠正凭据只允许本轮使用一次。 | 两种原因各测 0、1、2、6 项。真实调用、落盘回执及索引数均为 0、1、0、0。八次凭据重用返回 400，未新增后端请求。 |
| N8 | 中 | 核对单项工具流的事件完整性和次序。拒绝不完整提案，单独保留已发生的计量。 | 缺失、重复、乱序分别检验。仅缺完成事件时已计量一次，零提案和零工具回执。 |
| N9 | 高 | 完成回执被截断时保留原件并标记待核，换进程以同一调用编号重投也不重复执行。 | 独立进程返回 `RECEIPT_UNVERIFIED`，状态为 `unknown`，损坏原件与目标文件摘要不变，新增执行数为 0。 |

### macOS 装配与独立验收

1. **应用装配。** 分开构建正式包与测试树。正式应用包含 Qt Cocoa、Foundation、业务插件、Python、Node、REA 与配套内核，排除测试宿主和模拟程序。整包移动至带中文和空格的路径后核验依赖及签名。详见[装配与验收说明](AgentApp在Mac上的装配与验收.md)。
2. **文件与进程。** 校验工作区实际身份和跨实例锁，测试中文路径、别名、原子发布和强制退出。受管命令通过随包隔离宿主启动一次性 Linux 虚拟机，验证项目原件不可访问、同级文件只读、无网络、取消与超时回收。真实运行 Go、CMake 和 CTest。
3. **内核配套。** 两个独立目录从同一干净提交执行 Cargo Release 锁定构建。逐程序核对构建记录和文件摘要。平铺宿主与正式包都拒绝错误来源、缺损文件和同提交异包，恢复原包后均通过。
4. **桌面。** 首轮正式包确认中文拼音组字、上屏、系统目录选取、取消及重启。修复导航后复测两层页面、选中项、方向键、空格和工作区搜索。输入法复测时桌面连接中断，最终包另核对中文粘贴及取消操作。
5. **回归结果。** 两轮 AgentApp Release 离线 CTest 均通过 165 项，最终用时 420.31 秒。最终计划和执行名单相同，未失败、禁用或跳过。内部 Python 套件仅略过 4 个 Windows 专属子场景。Foundation 两项 Mac 平台检查和五轮任务回调复验通过。
6. **Codex 定向验证。** 33 项通过，含协议快照 5 项、配置隔离 7 项、用户目录和受管管道各 1 项、应用服务 19 项。上游测试默认传入调试专用参数，Release 拒绝启动。独立测试入口使用已有的 `with_plugin_startup_tasks()`，保留原用例、断言和被测程序摘要，按原名单复跑通过。
7. **范围。** 实测 Apple Silicon、macOS 27.2.1，应用最低部署目标 27.2，隔离构建需要硬件虚拟化。当前使用本机临时签名，未公证。模型接口使用离线模拟服务，未调用真实模型。本轮未做 Windows、Intel 或更早系统验收。跨进程及故障注入专项有一部分使用独立本地夹具，与常规 CTest 分开统计。

### 2026-12-20 · 主线合并与子模块锁定

上面的 54 项记录对应候选代码 `54611c8` 及其验收过程。主仓合并 `c154f50` 时保留候选提交、完整日志和原有主线历史，同时更新以下两项依赖。

1. **GameSproutCodex。** 主线从 `8a63a3b315` 合入 `0722a58dd4`，主仓最终锁定 `795f17b8b8851b30a3fc3b1069818b8b9db79b5c`。合并树与候选完全相同，保留 110 个上游提交和两次定制合并。自有主线的合并提交逐条记录了队列、父子回合、配置隔离、压缩恢复、受管命令和协议变化。
2. **Foundation。** 主仓由原基线 `0e2feb9` 更新到 `e460a21e331cf0e0f12e00fe007b8d31e6dcf0c0`。保留 `e321048` 及之前的主线改动，包括崩溃产物目录配置、通配监听、UDP 与可靠 UDP、网络实例和基础实现拆分。合入 `c0bd3d7` 的负责人注销修复与回归测试。重新构建 Release SDK 后，平台、独立进程、线程启动与任务回调四项检查通过。
3. **配套运行包。** 发布时以主仓实际记录的两个子模块提交为准。Codex 主线合并提交与旧候选的提交号不同，需重新执行配套构建、逐程序摘要校验、同提交异包拒绝验证和 AgentApp Release 离线回归。旧候选的运行包不能直接用于此主线。
