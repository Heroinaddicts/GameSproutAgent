# Spec Delta

## Purpose

让开发者在新的 Windows 工作树中按受控路径准备基础库、配套运行包和工程工具，能够离线核实目标架构、来源和升级结果，并定位阻碍构建的具体步骤。

## ADDED Requirements

### Requirement: 可核对的工程前置条件

工程入口 SHALL 核对目标架构、Foundation、锁定的 Codex 和 REA 配套工具及 Windows 后端，说明缺件和来源异常。

#### Scenario: 新工作树缺少必要工具

- **WHEN** 开发者在全新工作树执行环境诊断
- **THEN** 输出明确缺项与受控准备入口，禁止静默替换系统中的同名程序

#### Scenario: 已准备工程离线复验

- **WHEN** 完整配套已就绪或同提交的包内容发生变化
- **THEN** 验证实际配套内容，仅复用核对通过的结果，异常包明确失败或按受控路径重建

### Requirement: 双架构准备说明

仓库 SHALL 给出 Windows ARM64 和 x64 的 VS 预设、独立工作树、更新配套与 Release 验收步骤。

#### Scenario: 开发者重新准备工程

- **WHEN** 按文档从新工作树配置和验证工程
- **THEN** 可以区分源码、缓存、测试输出和正式使用目录，并能核查失败、跳过和遗留项
