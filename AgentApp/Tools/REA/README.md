# AgentApp 的私有 REA 运行时

## 在会话中使用

1. 在会话底部点击 **REA 分析**，从当前项目选择已获授权的文件，或输入项目相对路径，如 `bin/app.exe`。
2. 选择 **概览**、**字符串**、**导入** 或 **导出**。概览显示格式、大小和 SHA-256 等信息，字符串显示可打印的 ASCII 文本。导入和导出仅支持 PE、ELF 文件。
3. 点击 **本地分析** 即可在窗口内查看结果。此操作不请求模型，不产生模型费用。

如果想请 Agent 解读，点击 **插入草稿**。这一步只会把文件路径和分析要求追加到输入框，不会自动发送。检查并编辑草稿后，**主动发送可能产生模型费用**。

REA 只对当前项目内可读的普通文件做只读静态分析，不运行目标文件。单文件上限为 32 MiB，不支持链接、受限路径及项目外文件。

## 安装与运行时位置

适用于 Windows ARM64 和 x64，使用 Python 3.10 以上及系统自带的 `tar.exe`。从仓库根目录运行以下命令。

```powershell
python -I -B AgentApp/Tools/REA/install.py
python -I -B AgentApp/Tools/REA/install.py --verify
python -I -B AgentApp/Tools/REA/check.py
```

首次安装从 [Node 官方发行目录](https://nodejs.org/dist/v24.22.3/SHASUMS256.txt) 下载对应架构的 Node 24.22.3，从 [npm 注册表](https://registry.npmjs.org/rea-agents/7.1.0) 获取 [REA](https://rea.tools/) 的 `rea-agents@7.1.0`。脚本固定 Node 的 SHA-256 和压缩包的 SHA-512。官方压缩包已包含 44 个直接运行依赖，验证后直接解包，跳过所有安装脚本和可选依赖，不需要 npm、npx、全局配置或 agent 注册。

默认安装在仓库的 `runtime/rea/` 下，Git 会忽略该目录。两个入口相对于仓库根目录的路径如下。

- `runtime/rea/node.exe`
- `runtime/rea/node_modules/rea-agents/scripts/rea.mjs`

**待分析项目不得包含所用的 REA 运行时。** 如果默认运行时位于待分析项目内，请将已核验的运行时部署到项目外的可信本地目录，保留 `node.exe` 和 `node_modules/rea-agents/` 的相对布局。启动 AgentApp 前，在同一个 PowerShell 窗口中设置 `AGENTAPP_REA_ROOT` 指向该目录。以下示例将相对路径解析为应用要求的绝对路径，仅对当前进程及其子进程生效。

```powershell
$env:AGENTAPP_REA_ROOT = (Resolve-Path -LiteralPath '../trusted-runtime/rea').Path
```

此环境变量只影响 AgentApp 查找运行时的位置。安装器和下方验收脚本仍使用仓库内的 `runtime/rea/`。

安装器按目录层级依照文件名排序，逐文件将相对路径的 UTF-8 字节、零分隔符、文件 SHA-256 二进制摘要送入 SHA-256，核对整个包。已存在的文件只校验，校验失败即停止。重复运行不覆盖已有运行时。`--verify` 离线核验已安装的 Node 和完整包，不下载、不运行包内代码。

## 离线验收

先通过 `--verify`，再运行 `check.py`。它调用 CLI 的 `--version`，随后复用 [ReaInspection.py](../../Tests/ReaInspection.py) 的无入口 PE 测试数据，与 [ReaInspect.h](../../Modules/ToolRunModule/ReaInspect.h) 采用相同的 Node 权限和 [rea_inspect.mjs](../../Modules/ToolRunModule/rea_inspect.mjs) 解析程序。只向标准输入传一行 JSON 和紧随其后的字节。子进程可读目录限于 REA 包，样本没有磁盘路径。测试不启动桌面、模型、MCP 服务或目标程序。

| 视图 | 通过条件 |
| --- | --- |
| `overview` | `items` 包含测试数据的 SHA-256 |
| `strings` | 忽略大小写筛选 `reafixture`，上限 1，仅返回 `ReaFixture one` 且 `truncated` 为真 |
| `imports` | 包含 `fixture.dll!ExampleImport` |
| `exports` | 包含 `ExampleExport` |
| 格式错误 | 对纯文本请求导入表返回 `ok=false` 和 `UNSUPPORTED_FORMAT` |

解析程序接收 `{view, query, limit, length}`，返回 `{ok, summary, items, truncated}` 或 `{ok:false, code}`。主程序负责项目归属和文件授权。

`rea_inspect` 的可选参数 `limit` 表示期望返回的条数，默认 20。AgentApp 在调用解析程序前将超过 64 的正整数限制为 64。成功回执中的 `effective_limit` 表示本次实际采用的上限，`truncated` 表示结果是否有截断。非正数、小数、字符串、布尔值和 `null` 会收到 `INVALID_ARGUMENT` 工具回执。模型可以省略该参数或改用正整数继续，模型中继不会因条数错误中断响应或自动重试。

手动点击「本地分析」不会生成 Agent 工具记录。模型调用 `rea_inspect` 时，工具模块会在本地保存调用参数和返回结果，其中可能包含筛选词、路径及匹配内容。执行回放的目标摘要仅额外提取 `view`，取值限定为 `overview`、`strings`、`imports`、`exports`。请勿将本机工具记录或样本提交到仓库。

## 与官方 CLI 对照

以下是对自制 PE 的单文件只读探测结果，适合排查版本或解析差异。调用格式为 `node.exe <rea.mjs 绝对路径> <命令> <测试文件绝对路径> --json --no-retain`。限定空的独立 HOME，Node 的 `--permission` 仅放行该空目录、包目录和该文件的读取。CLI 可能在 JSON 中包含本地路径，避免把原始结果写入执行历史。

| 官方命令 | 退出码为 0 时的 JSON 字段 |
| --- | --- |
| `inspect-artifact` | `subject.identity.{sha256,format,architecture}`、`normalized_result.observations[]` |
| `inspect-pe-imports` | `normalized_result.imports[].name`、`functions[].name`、`normalized_result.delay_imports[]` |
| `inspect-native-exports` | `normalized_result.{format,architecture,bits}`、`normalized_result.exports[].name` |

三者成功时均返回 `evidence_format=2`，失败时先检查退出码，再查看 `code` 或 `error.code`。CLI 的 `search` 在本机缺少深度分析后端。应用的字符串视图使用包内静态解码器，独立于该后端。
