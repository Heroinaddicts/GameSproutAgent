# Proposal

## Why

工作台和 Windows 技能分别处理 MCP 会话。已完成的 REA 分析在翻页时可能重复计算。单程序集编译无法证明多个工程的依赖和资源已恢复。用户明确设置的完全访问权限在重启后也会丢失。

## What Changes

- 使用配套 MCP 客户端和 REA 原生证据、托管图、分页与验证结果。
- 通过微软构建工具核对多程序集项目的依赖、资源和编译诊断。
- 仅对用户授权的原线程恢复已确认的权限，核对中的界面明确表示状态。

## Capabilities

### New Capabilities

- `rea-evidence-and-solutions` 覆盖静态分析复用、重建核对和多程序集验证。
- `confirmed-thread-permissions` 覆盖权限持久化、原生确认和界面反馈。

### Modified Capabilities

## Impact

涉及工具和会话模块、工作台、工程技能、测试与文档。使用配套版本协议及当前数据格式，隔离验证，不更新用户正在使用的程序。
