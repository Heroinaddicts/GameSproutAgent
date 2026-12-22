# Spec Delta

## ADDED Requirements

### Requirement: 原生动态工具回执
宿主 SHALL 在原请求 ID 返回一份符合原生协议的结果，复用同一项目授权与本地分析逻辑。

#### Scenario: 项目内查询成功
- **WHEN** 已绑定的会话或子线程发出允许的查询
- **THEN** 返回 `success=true` 与对象形式的 `structuredContent`，保留视图、条目、分页和证据范围，不附加重复文本

#### Scenario: 越界或未绑定
- **WHEN** 请求未获授权、资料越界、分析失败或被取消
- **THEN** 如请求仍待答复则返回 `success=false` 和非空 `errorMessage`，不含成功对象或项目内容
- **AND** 工具自身失败保留错误码与安全说明，手动预览仍可独立使用，不创建原生回合

### Requirement: 原生指南的统一授权
宿主 SHALL 以同一声明提供目录中的会话指南和原生 MCP 可用工具，区分目录收录、线程服务就绪和项目文件预览。

#### Scenario: 配套包可用或缺失
- **WHEN** 线程配置 REA 指南或用户浏览本地目录
- **THEN** 仅批准的三项指南可进入该服务，原生就绪核对与目录分类一致，未核实配套包时不开放服务
- **AND** 指南不可借本地预览读取任意项目文件
