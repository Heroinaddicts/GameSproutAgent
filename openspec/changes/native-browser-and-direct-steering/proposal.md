# Proposal

## Why

运行中补充要求目前需要先排队再撤回，增加回合结束或连接中断时的未决操作。Web 工程技能尚不能离线核对字面量导入和 import map，能力目录也容易让人把平台不支持的工具当成可直接预览。

## What Changes

- P0 在活动会话提供独立的「立即引导」，直接向原回合提交输入。保留默认发送、排队、移出队列和选中待发消息转引导。
- P0 在受控隔离环境调用配套 Chromium 与 REA 的模块追踪能力，检查授权的本地脚本导出、导入方 URL 和 import map。禁止联网、执行所选脚本或连接已有浏览器。
- P1 核实 Web 相关能力的实际使用入口，默认目录按宿主平台展示，保留完整索引和直接预览筛选。
- P2 仅评估原生队列原子转引导的可行性、并发和断线成本。保留现有内核和两步转换，不新增协议。

## Capabilities

### New Capabilities

- `native-client-continuity` 为活动回合增加独立引导与确认边界，延续同名在途变更的能力路径。
- `offline-project-tools` 为工程技能增加离线模块解析及依赖核验。

### Modified Capabilities

- `rea-inspection` 在现有「本地能力发现」基础上增加平台筛选和实际调用入口要求。

## Impact

影响会话模块、Qt 工作台、REA 能力目录、Web 工程技能、受控工具部署及离线验证。协议适配沿用现有 `turn/steer`。Windows Release 在隔离位置验收，保留正在使用的应用、用户资料和两个子模块。
