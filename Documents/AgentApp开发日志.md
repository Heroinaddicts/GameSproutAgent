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
