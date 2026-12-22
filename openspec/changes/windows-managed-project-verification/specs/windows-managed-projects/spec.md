# Spec Delta

## Purpose

让 Windows 用户对授权的 .NET 工程取得可复核的接口资料和实际编译结果。

## ADDED Requirements

### Requirement: Windows 原生证据

工程技能 SHALL 支持对授权原生文件生产 REA 原生资料并交由官方工具核对。

#### Scenario: 核对边界

- **WHEN** 用户提供托管组件和对应原生文件
- **THEN** 使用真实后端取得可追溯的记录，由 REA 核对声明，区别未支持、未解决和已核实项

#### Scenario: 缺项

- **WHEN** 后端、输入或受支持证据不足
- **THEN** 给出缺项或覆盖限制，不拼造记录或提升可信度

### Requirement: C# 工程与编译

工程技能 SHALL 支持导出授权程序集的 C# 工程并通过微软工具验证编译。

#### Scenario: 可构建工程

- **WHEN** 用户要求导出并编译受信任的工程且依赖齐全
- **THEN** 保留原件，在新目录导出工程，记录还原和编译状态，核验实际生成的程序集

#### Scenario: 失败

- **WHEN** 工具、依赖缺失，输入越界或编译失败
- **THEN** 反馈具体阶段，不能用已有产物表示成功
