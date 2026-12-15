# Proposal

## Why

当前设置、插件装载和验收决策存在跨模块不一致。单份异常历史记录还会阻塞整个应用启动。第一阶段优先恢复可用性与交付可信度。

## What Changes

- 模型请求与回合调度消费同一份现行执行设置。
- 隔离异常工单及相关依赖，保护原件、调度记录和编号。
- **BREAKING** 更新插件接口版本，装载前核对公共接口构建指纹。
- 同源协作开发收尾时核对最终输入和验证回执。

## Capabilities

### New Capabilities

- `execution-reliability`：回合调度、异常恢复、插件装载和最终签收的可验证条件。

### Modified Capabilities

无。

## Impact

涉及 AgentApp 宿主、业务模块、视图、中继及离线测试。所有插件与宿主需要配套重编。保持 GameSproutCodex 与 Foundation 子模块版本不变。
