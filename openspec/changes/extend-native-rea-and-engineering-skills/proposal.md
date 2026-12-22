# Proposal

## Why

RA21。配套 REA 的目录含 285 项，工作台原有 38 个官方入口。部分查询只显示计数，无法查看对应成员。工程构建所需的编译器、依赖和验证工具也缺少统一的发现入口。

## What Changes

- 用配套 Codex 原生 MCP 及 REA 自带接口提供使用指南，文件分析复用 REA 返回的原始证据。
- 在工作台分别展示可用分析能力、仅通过会话访问的指南和暂未接入的目录项。
- 随包提供 Codex 原生工程技能，通过标准工具定位 .NET、C++、游戏资产和 Web 工程问题。
- 独立构建 Windows ARM64 Release，在隔离数据目录内验收，不替换正在运行的正式版本。

## Capabilities

### New Capabilities

- `engineering-skills` 随应用提供使用本机标准工具的工程技能。

### Modified Capabilities

- `rea-inspection` 扩展受控静态查询、官方结果视图和会话资料查询。

## Impact

涉及 AgentApp 的工具模块、协议适配、会话技能、工作台、发布装配与离线验收。沿用主仓锁定内核和配套 REA，保持现有项目与用户自己的技能。
