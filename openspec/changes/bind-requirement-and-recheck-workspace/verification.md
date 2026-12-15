# 第四阶段 P1 首批离线验收

## 范围和环境

2026-12-15，Windows ARM64，主仓基线 `4e2f8b3`。本批覆盖 P4-03、P4-06 及对应的 P4-08 离线回归。使用隔离数据目录、Qt 离屏窗口、模拟协议服务和本地测试仓库。未启动推理服务，未发送收费模型请求。Foundation 和 GameSproutCodex 版本保持不变。

## 主程复测结果

- Debug 全量构建成功。按 CTest 注册清单剔除 local-qwen 和 live-qwen 两类测试，离线用例共 116 项。并行组 113 项通过，耗时 243.81 秒。串行组 3 项通过，耗时 73.51 秒。逐名核对，无遗漏、无重复。
- Release 构建主程序和对应夹具成功。下列 5 项在 Release 下再次通过，耗时 37.05 秒。另用独立配置验证正常记录、冲突记录、身份不符和损坏 JSON 的启动行为。四种情况进程退出码均为 0，异常记录未被覆盖。
- 构建前后比对本批 AgentApp 目录内变动的 42 个文件，路径和内容汇总摘要均为 `32b83eabb6d7fc975e756951c5e191d74550c4e9b01a47bf0e3d729d7d7c0f50`。此范围不含文档或生成文件。

## 验收场景

| 测试 | 已核对的行为 |
|---|---|
| `Agent.Workflow.RequirementContext` | 直接开发、显式续作和归档规格使用原版本。 |
| `Agent.Workflow.RequirementDispatch` | 原生串行排队期间分别从无规格升至第一版、从第一版升至第二版。协调、执行、复核收到的规格相同。核查持久化的创建、接单、交付和签收事件。 |
| `Agent.Workflow.RequirementRecovery` | 启动通知先于响应并重复到达。升版后重启，缺失绑定的副本不能首派，保留绑定的副本能按原规格首派。两次恢复均未新发模型回合。 |
| `Agent.Desktop.ProjectRequirements` | 直接任务核验期间禁用确认，修改源码后旧结果不能放行，恢复后重新确认。确认过程中切走再切回、关闭窗口、分页及重启。验证 Git 诊断和缺损的调试假设或验收项。 |
| `Agent.Collaboration.IntegrationAcceptance` | 单工单及集成签收后的依赖变动、清单缺失、恢复与确认，纯报告免检。重启后验证工单经过额外一次异步事件处理仍处于暂停状态。 |

## 回归中修正的问题

- 读取文件的回执按行提供，工单磁盘记录以事件表达签收。协议夹具改为验证实际回执和完整事件链。
- 模拟中断时，原夹具在中断点前处理了新派发。将异步核对放到对应交付完成后，并在恢复后再次检查暂停状态。
- 原生回合结束后清除本次提交关联，拒绝用迟到通知覆盖其他回合。冷恢复时仅在来源可核对时恢复协调者的首派资格。
- 需求窗口按需求和候选追踪尚未完成的确认。用户切换选中项时，确认结果只更新原候选。
- 核对源码时，Git 枚举虽成功但带诊断的情况按无法完整核实处理。此策略限于需求实时核对，可能包含 Git 调试跟踪输出。

## 复测命令

在已配置的 Windows ARM64 构建目录下执行。测试进程使用 `QT_QPA_PLATFORM=offscreen` 和隔离的夹具配置。

```powershell
cmake --build AgentApp/build/arm64 --config Debug --parallel 3 -- /p:CL_MPCount=4 /verbosity:minimal
ctest --test-dir AgentApp/build/arm64 -C Debug -LE 'local-qwen|live-qwen' --no-tests=error -j 4 --output-on-failure -E '^Agent\.(Workflow\.(Direct|spec)|Execution\.ProjectProtocol)$'
ctest --test-dir AgentApp/build/arm64 -C Debug -LE 'local-qwen|live-qwen' --no-tests=error -j 1 --output-on-failure -R '^Agent\.(Workflow\.(Direct|spec)|Execution\.ProjectProtocol)$'
cmake --build AgentApp/build/arm64 --config Release --parallel 2 --target AgentApp AgentIntegrationAcceptanceView AgentProjectRequirementsView AgentDispatchAdapter AgentProjectExecutionProtocolView AgentExecutionProtocolHost -- /p:CL_MPCount=2 /verbosity:minimal
ctest --test-dir AgentApp/build/arm64 -C Release -LE 'local-qwen|live-qwen' --no-tests=error -j 1 --output-on-failure -R '^Agent\.(Workflow\.Requirement(Context|Dispatch|Recovery)|Desktop\.ProjectRequirements|Collaboration\.IntegrationAcceptance)$'
```

## 边界

核验比对构建可见文件路径和内容。空目录、被源文件过滤规则排除的内容和扫描完成后的外部编辑均不属于这次采样。确认时重新采样，历史签收保留。没有对外部编辑器或其他机器加锁。Qt 部署工具提示缺少可选的 dxcompiler.dll 和 dxil.dll，本批离屏核验未涉及 Direct3D 12。
