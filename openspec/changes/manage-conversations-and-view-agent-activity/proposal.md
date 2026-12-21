# Proposal

## Why

工作台把会话与执行者显示为同一行。用户难以找回对话，也无法在多项操作同时进行时定位负责的 Agent。删除会话历史与移除本地项目需要明确区分。

## What Changes

- 为会话提供可辨认标题、原生重命名和删除，保留独立的项目删除入口。
- 导航显示项目、会话及其原生 Agent 树。点击执行者可核对其正在执行的操作、等待状态和公开进展。
- 在配套内核与 Qt 离屏工作台验证状态变化和删除范围。

## Capabilities

### New Capabilities

- `conversation-navigation` 管理项目导航中的会话与 Agent 实况。

### Modified Capabilities

无。

## Impact

变更 ISessionModule、SessionModule、Qt 视图、插件接口版本和测试，复用锁定的 Codex App Server。不会改写用户的项目文件。
