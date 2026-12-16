## Why

升级后的 GameSproutCodex 已负责原生执行与历史。重复读取整卷、不同层用不同身份认定验收结果、工作流覆盖用户授权，都会导致错误恢复或重复执行。

## What Changes

- 统一回合身份、验证授权与回执消费，按原生协议恢复和按页显示历史。
- 业务证据按任务取用，按模型声明能力，对短期代理、队列、隔离审阅、技能和记忆做离线准入测试。
- 明确内核与宿主的唯一执行职责，撤销可以证明重复的路径。

## Capabilities

### New Capabilities

- `native-runtime-ownership` 约定一次执行在内核和业务侧的唯一归属、恢复和验证边界。

### Modified Capabilities

## Impact

涉及 AgentApp 的模块、接口、视图和测试，依赖锁定的 GameSproutCodex。保留需求、工单、签收、原始证据与费用归属。无须增加数据库或启动模型。
