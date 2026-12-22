# Windows Web 工程静态核验

在 Codex 中选择已安装的 `web-engineering` 技能，工作目录为获授权的普通项目根。只提供已脱敏的自有源码、构建物、导出文件或合成样本。不要提供凭据、浏览器资料或线上地址。工具沿用本回合权限和审批，不运行目标代码，也不发起采集。

## 从工程入口开始

下例用受控 Python 3.11 以上版本的绝对路径 `$python`，`$bin` 为实际 AgentApp.exe 所在目录。两个脚本均仅接收项目相对输入路径。

~~~powershell
$scripts = Join-Path $bin 'AgentSkills/web-engineering/scripts'
$check = Join-Path $scripts 'web.py'
$rea = Join-Path $scripts 'rea_web.py'
& $python -I -B -S $check probe
& $python -I -B -S $check ts-project 'ui/tsconfig.json'
& $python -I -B -S $rea wasm 'v1/math.wasm'
& $python -I -B -S $rea interfaces 'v1/math.wasm' 'v2/math.wasm' --scope exports
& $python -I -B -S $rea app 'v1/app.asar' --source 'main.js' --source 'preload.js'
& $python -I -B -S $rea versions 'v1' 'v2' --source 'main.js'
& $python -I -B -S $rea exports 'v1' 'v2' --source 'main.js' --module 'main.js' --export 'data'
& $python -I -B -S $rea source 'v1' --source 'main.js' --reference 'src/main.js'
~~~

**TypeScript** 使用随包的 5.9.3 编译器和受控 Node。请先确认配置所在目录可整体检查。工具在临时副本使用 TypeScript 的配置解析、程序创建与诊断 API，强制类型检查和 noEmit。复制 JS、TS 和 JSON 文件，按 resolveJsonModule 等选项解析导入，跳过隐藏项与 node_modules。拒绝插件、扩展配置、项目引用和生成追踪文件的配置。一次最多遍历 4096 项，复制上限 64 MiB。缺少外部声明可能导致诊断。结果列出配置选中的文件数、诊断总数和前 16 个诊断码。能定位到工程文件时，file 相对 tsconfig.json 所在目录，行列从 1 起算。

**WASM** 使用 REA 7.1 和配套 WABT 1.0.42，`wasm` 对应 `inspect_wasm_artifact`，返回校验、接口状态及节和导入导出数。`interfaces` 把两份真实检查证据交给 `compare_wasm_interfaces`，范围为 imports、exports 或 both。签名有变化时查看 summary.changed 和 coverage。静态检查不实例化模块。

**JS 与 Electron** 使用 `analyze_javascript_application`，对目录或 ASAR 逐一指定 1 至 64 个 JS 入口。目录只复制选中的文件，ASAR 需要授权整个归档。`versions` 和 `exports` 分别使用 `compare_application_versions` 和 `compare_javascript_export_shapes`。右侧路径或导出名改变时显式给出 `--other-source`、`--other-module` 和 `--other-export`。静态窗口计数不证明窗口曾打开。

`source` 使用 `compare_source_to_bundle`。已有 REA HistoricalSourceGraph 时用 `--graph reference.json` 传图对象。Windows 上 REA 的目录导入器需要当前平台不提供的文件打开能力。也可以多次指定 `--reference`，通过 REA 的图构造器和索引函数，仅把明确指定的文件名、大小和实际摘要登记为部分历史清单。该清单不含仓库历史和依赖关系，不能据此判断构建来源或完整覆盖。

## 已有导出与 Source Map

~~~powershell
& $python -I -B -S $rea location 'export/manifest.json' --index 0 --map 'entry.map' --url 'https://fixture.invalid/entry.map' --line 1 --column 0
& $python -I -B -S $rea imports 'export/manifest.json' --index 0
& $python -I -B -S $rea imports 'export/manifest.json' --index 0 --importer-url 'https://fixture.invalid/src/entry.js' --import-map-path 'import-map.json' --import-map-base-url 'https://fixture.invalid/maps/config.json'
& $python -I -B -S $rea captures 'before.json' 'after.json'
~~~

- `trace_web_source_location` 接收 REA 已有脚本导出、从 0 起的脚本索引和本地 Source Map。生成代码的行从 1 起算，列从 0 起算。URL 仅用作映射标签，不下载内容。最多显示前 16 个位置。映射成功也不能证明原始文件真实或被执行。
- `trace_web_module_imports` 复核相同导出。脚本必须位于清单同级的 `files/<relative_path>` 且长度与摘要匹配。解析上下文和匹配结果见下文。
- `compare_web_captures` 比较两份已有的 REA 本地捕获 JSON，按官方维度报告变化。保留缺失观测与不确定性。

### 解释模块导入

通过技能提交的清单和脚本分别最多 16 MiB。REA 原生解析器对可选的 import map 另有 4 MiB 上限。

REA 使用清单中的模块 URL 作为相对导入基址，basis 为 reported-source-url。内联脚本或其他已知上下文可显式指定 `--importer-url`，basis 为 caller-selected。给出本地 import map 时，`--import-map-path` 和 `--import-map-base-url` 必须成对出现。映射里的相对目标按映射基址计算。两种 URL 都是无凭据的 HTTP(S) 解析上下文。map_sha256 为实际映射文件摘要，未给出时为空。

只有 REA 语法收集器检测到字面量时才校验随包的 `EngineeringTools/chromium` 完整目录。使用 Chrome Headless Shell 159.0.8154.6，保持 Chromium 沙箱，独立临时配置。REA 原生解析器本地应答文档和受信的 import.meta.resolve 脚本，其余页面请求被拦截。只传入模块标识和解析上下文，不运行被检查的源码。requests 为 REA 记录的本地应答和阻断数。没有字面量时 engine 为空，缺少浏览器也能检查。浏览器缺件或整包摘要不符时恢复正式配套组件，不使用用户浏览器或环境覆盖。

先看 parser 和 total。unparseable 表示无法可靠解析。imports 最多列出前 32 条，每条包含导入种类、行号（从 1 起）、UTF-16 列号（从 0 起）和解析状态。resolved 仅表示地址可解析，rejected 表示原生解析器未能解析该标识，unknown 可见于计算导入。matched 是清单候选总数，candidates 最多列出 8 个从 0 起的脚本索引及匹配方式。候选按原生 URL 规则区分查询串和片段，未对其他脚本重新验字节。execution 始终为 unknown。输出省略原始 URL、表达式和浏览器诊断。

## 运行边界

REA 入口依赖配套运行包和受控 Windows x64 Node，包括 ARM64 主机上的 x64 后端。单文件最多 16 MiB，选择最多 256 个文件和 64 MiB。输入在副本中处理，原始证据不写回项目。输出为限量 JSON，`ok` 表示操作是否成功返回，`limitations` 为官方限制条数。partial、unknown 和各维度的结论必须一并报告。缺少工具、输入越界或无法确认原件时停止，不换用项目内依赖。

离线回归入口为 `Agent.Tools.Web25`。亦可用隔离安装包运行 `CheckWeb25.py --app <AgentApp.exe> --scratch <独立临时目录>`。测试只生成合成文件，逐项检查原件未改变、工具结果和异常拒绝。
