# 第三阶段主程验收记录

2026-12-15，在 Windows ARM64 上使用 Visual Studio 18、Qt 6.12.1 和 Debug 构建，基线为主仓 `5d90b93`。七个固定职责会话分工实现与补测，主程统一联编、复现失败、协调返修并复跑。测试使用隔离数据、Qt 离屏界面和离线模型夹具。未连接计费接口或启动本地大模型。

## 验收结果

| 项目 | 实际检查 |
|---|---|
| 需求与规格 | 两个项目、三次应用启动、同线程不同任务、107 项历史分页。检查规格并发更新、冲突保留草稿、手写条件确认、拒绝过期候选。 |
| 原生请求 | 读取协议夹具捕获的六次原生请求，核对修订 0 不补入后续规格、已有任务普通继续和指定恢复沿用旧正文、新任务使用新正文和裁剪标记。 |
| 独立复验 | 普通验证、规格和调试任务均核对最终签收、成员修订和同一候选回执。用首次签收的验证单替换重开后的单据，模拟两次写入之间断电。重启仅补一次待复验，第二次重启文件 SHA-256 不变，未自动请求模型。 |
| 工作区 | 同一目标普通编辑与工单互斥、不同文件可并行、取消后可重试，旧版本写入被拒绝。 |
| 历史规模 | 1,100 条构建回执首次读取 1,100 份正文，原样复查读取 0 份，原子替换一条后读取 1 份。验证跨修订和删除失效。此计数不包含目录枚举和文件元数据访问。 |
| 平台与界面 | 720×520 离屏窗口核对按钮可见、异步检测和关闭取消。单独运行 AgentPlatformProbe，在空工作区核实 WSL 隔离及 Go、CMake、CTest 入口。另测缺少启动程序时拒绝执行。 |

## 返修和复测

- 原先集成夹具期望保持首次签收。落盘记录保留了首次签收和新增的自动重开。更新夹具核对历史、重开次数、再次签收和重启，保留旧候选拒绝断言。
- 模拟适配器在重启时缺少真实协议中激活原工作键的步骤。补齐后验证只能继续原工作，不能继续已被替换的工作。
- 未绑定规格的初始工作流统一以修订 0 表示。已有规格的任务按冻结版本投影，缺失或损坏的历史版本不能替换为最新版。

全量离线 CTest 通过 **110/110**，用时 289.03 秒。随后重新编译 `Verification.cpp`、`ProjectRequirementsView.cpp` 和 `AgentHistoryRecoveryTests.cpp`，在此构建上复测 **11/11**，用时 41.62 秒。第二组是重复验证，未计入新增用例。

```powershell
$env:QT_QPA_PLATFORM = 'offscreen'
$env:PYTHONDONTWRITEBYTECODE = '1'
$env:AGENTAPP_CODEX_EXE = (Resolve-Path 'AgentApp/build/arm64/bin/Debug/codex-runtime/codex.exe').Path
cmake --build AgentApp/build/arm64 --config Debug --parallel 7
ctest --test-dir AgentApp/build/arm64 -C Debug -LE 'local-qwen|live-qwen' --no-tests=error -j 4 --output-on-failure
ctest --test-dir AgentApp/build/arm64 -C Debug -LE 'local-qwen|live-qwen' --no-tests=error -j 3 --output-on-failure -R '^(Agent\.(Desktop\.ProjectRequirements|Workflow\.RequirementContext|Collaboration\.(IntegrationAcceptance|QueuedDispatchRecovery|CorruptRecovery|TicketHistory|FirstOpenRecovery)|Execution\.HistoryRecovery|Tools\.WriteRecovery|Context\.ReceiptHistory|Tasks\.Lifecycle))$'
```

## 范围

- 宿主对受管的直接工作和已有协作工单追踪验收，普通聊天不建开发需求。自动复验使用同一需求已经分配的独立验证单，最多自动安排三轮。
- 不能判明归属的损坏工单会使涉及工单的完成判定采取保守策略，可能影响其他项目。处理损坏记录后再核对。
- 路径协调只覆盖同一账户下参与协议的宿主写入。其他进程和其他主机上的写入仍依赖版本检查。没有测试其他操作系统、真实在线模型和生产数据。
