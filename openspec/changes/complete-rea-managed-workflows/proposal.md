# Proposal

## Why

现有工作台能查看托管程序集的原生接口声明，但无法将声明与原生分析资料核对，也不能导入已有的、按方法标识的重建资料。仅看声明或静态文本容易误判验证范围。

## What Changes

- 在现有 REA 文件入口中补上原生接口核对和重建资料导入。工作台及会话使用同一对项目文件。
- 在 .NET 工程技能中提供资料准备和缺项说明。由 REA 验证证据、成员及方法标识，客户端仅展示必要结果。
- 在独立 Windows Release 构建树验证真实 REA 调用、错误输入、资料隔离和工作台操作。

## Capabilities

### New Capabilities

- `managed-evidence` 覆盖 .NET 接口声明的证据核对、重建资料导入及其结果展示。

### Modified Capabilities

## Impact

影响 ToolRunModule、共享 REA 视图声明、Qt 工作台、.NET 技能、测试与说明。沿用 Codex 调用、权限和审批，不改变内核和用户会话格式。
