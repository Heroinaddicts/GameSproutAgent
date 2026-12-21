## Why

AgentApp 已把执行循环交给配套 Codex，项目名册、恢复时的权限以及发送条件仍有多处由桌面端独立决定。不同来源的项目、服务和运行状态会让正常会话失去输入或删除入口。

## What Changes

- **BREAKING** 用 Codex 项目和线程归属取代自建名册，项目操作改为异步，更新插件接口。
- 根据内核返回的服务、权限和状态恢复线程，保留必要的本地凭据与界面偏好。
- 为运行中补充消息、排队、计划模式和原生审批提供界面，保留 Agent 树和 REA 的专业能力。

## Capabilities

### New Capabilities

- `native-project-controls` 管理原生项目、恢复会话设置和运行中的交互。

### Modified Capabilities

无。

## Impact

涉及 Launcher 插件接口、ProjectModule、CodexAdapterModule、SessionModule、SessionUI、离线测试及操作说明。配套内核和 Foundation 维持主仓锁定版本。只支持当前接口和当前格式，用户目录内文件不参与删除。
