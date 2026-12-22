# Proposal

## Why

新工作树需要能重现配套的 Windows 工程与运行包。会话已用原生项目和线程，计划、权限、待发消息、阅读位置和工程分析结果仍需对齐内核，避免把本地推测当作已确认状态。

## What Changes

- 串联工程前置检查、受控配套准备、离线核对、升级和隔离验收说明。
- 按原生回执展示计划、模式、审批人和模型改派，隔离异常恢复记录。
- 统一工程分析入口，复用相同输入，按摘要和分页展示结果。
- 使用原生队列编辑、阅读标记、正文搜索、后台终端和技能设置，评估其他原生能力的授权边界。

## Capabilities

### New Capabilities

- `windows-engineering-bootstrap` 覆盖 Windows 工作树准备和可重复验收。
- `native-session-actions` 覆盖会话运行时控制、查看和持久状态。
- `engineering-result-pages` 覆盖配套工具身份、摘要及结果分页。

### Modified Capabilities

无。

## Impact

涉及 AgentApp 构建部署、配套校验、会话模块、协议适配、工程工具、Qt 界面、测试与用户文档。以主仓锁定的内核和运行包为准。只支持现行插件接口与数据格式。
