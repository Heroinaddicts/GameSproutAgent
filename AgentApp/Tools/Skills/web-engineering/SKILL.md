---
name: web-engineering
description: 在授权项目中检查 TypeScript 工程、JS 与 Electron 构建物、WebAssembly 接口，核对已有 Web 导出及 Source Map，或离线检查 Python、Java 和 Android 资源。适合比较版本差异和验证编译质量。
---

# Web 与跨平台静态检查

仅处理用户授权的普通工程文件。保持 Codex 当前工作目录为项目根，沿用原生沙箱和审批。脚本路径从本技能的实际安装位置取得，不使用项目里的同名脚本、PATH、包管理器或下载工具。不得读取密钥、凭据或其他未授权资料，不运行项目代码、安装钩子、Gradle 脚本、设备工具或编译产物。

使用受控的 Python 3.11+ 绝对路径，以隔离模式运行 [web.py](scripts/web.py)。以下 PowerShell 示例中，$python 为该解释器，$check 为本技能 scripts/web.py 的绝对路径。先运行探测，按任务只选需要的命令。

每次执行前，将 `$check` 设为当前已核验技能目录中的脚本绝对路径，在同一条 PowerShell 命令中读取宿主清单并检查解释器。禁止通过环境变量选择工具。路径是数据，勿回显本机目录。

~~~powershell
$manifest = [IO.Path]::Combine([IO.FileInfo]::new($check).Directory.Parent.Parent.FullName, 'manifest.json')
$entry = (Get-Content -LiteralPath $manifest -Raw -Encoding UTF8 | ConvertFrom-Json).toolchain.files.python
$python = [string]$entry.path
if ($python -notmatch '^[A-Za-z]:[\\/]' -or (Get-FileHash -LiteralPath $python -Algorithm SHA256 -ErrorAction Stop).Hash -ne $entry.sha256) { throw 'Run Setup.ps1' }
& $python -I -B -S $check probe
& $python -I -B -S $check js "src/view.mjs"
& $python -I -B -S $check ts "src/model.ts"
& $python -I -B -S $check ts-project "ui/tsconfig.json"
& $python -I -B -S $check wasm "dist/math.wasm"
& $python -I -B -S $check wasm "src/math.wat"
& $python -I -B -S $check python "tools/prepare.py"
& $python -I -B -S $check java "src/Card.java"
& $python -I -B -S $check android-java "src/Label.java"
& $python -I -B -S $check android-res "app/src/main/res/values/strings.xml"
~~~

- Node 检查 JS 语法，.mjs 为模块，.js 与 .cjs 为 CommonJS。WABT 的 wasm-validate 校验二进制模块，.wat 先由 wat2wasm 在临时目录编译。禁止实例化或运行模块。
- TypeScript 使用随包的官方编译器 API。`ts` 严格检查单个文件。`ts-project` 要求用户授权整个配置所在目录，复制其中的 JS、TS 和 JSON，按项目配置检查类型，支持 resolveJsonModule，强制 noEmit。跳过隐藏项和 node_modules，拒绝插件、extends 与项目引用。外部类型依赖缺失时报告检查范围。Python 只编译语法，不导入源码。
- Java 使用 javac，禁用注解处理器。Android Java 将已核验的 Android SDK `android.jar` 用作 `-bootclasspath`，资源用 Google 原版 AAPT2 编译单个 values 或布局 XML 等资源。输出仅在独立临时目录中验证并清理。单文件通过不能证明 APK、完整应用或跨文件依赖可构建。

只接受项目相对路径，单文件上限 16 MiB。探测只说明工具位置。报告实际检查的文件、工具、结果和首个有效诊断。退出码 0 表示所选检查通过，1 表示输入未通过，2 表示缺少依赖、输入范围不符或检查无法完成。缺工具时说明缺口，不切换执行权限。

## 需要结构证据或版本比较时

$rea 为同一已安装技能内 [rea_web.py](scripts/rea_web.py) 的绝对路径。仅选用户授权、无敏感信息的本地材料。不要采集网页、访问 URL、操作用户浏览器或执行选中的脚本。仅模块导入解析可按需使用 REA 管理的随包无头解析器。

~~~powershell
& $python -I -B -S $rea wasm "dist/math.wasm"
& $python -I -B -S $rea interfaces "a/math.wasm" "b/math.wasm" --scope exports
& $python -I -B -S $rea app "dist/app.asar" --source "main.js"
& $python -I -B -S $rea versions "a" "b" --source "main.js"
& $python -I -B -S $rea exports "a" "b" --source "main.js" --module "main.js" --export "data"
& $python -I -B -S $rea source "dist" --source "main.js" --reference "src/main.js"
& $python -I -B -S $rea location "export/manifest.json" --index 0 --map "entry.map" --url "https://fixture.invalid/entry.map" --line 1 --column 0
& $python -I -B -S $rea imports "export/manifest.json" --index 0
& $python -I -B -S $rea imports "export/manifest.json" --index 0 --importer-url "https://fixture.invalid/src/entry.js" --import-map-path "import-map.json" --import-map-base-url "https://fixture.invalid/maps/config.json"
& $python -I -B -S $rea captures "before.json" "after.json"
~~~

目录或 ASAR 中的 JS 入口用 `--source` 逐个指定。`source` 可改用 `--graph` 传官方 HistoricalSourceGraph。单独选择源码只形成部分摘要清单。`location` 和 `imports` 要求已有 REA 脚本导出及匹配的 files 目录。只比较已有的脱敏本地捕获。

`imports` 默认使用清单记录的模块 URL。上下文有误或内联代码需要文档基址时，用 `--importer-url` 指定 HTTP(S) 上下文。导入映射必须同时指定本地文件和映射基址。URL 仅用于解析，不得包含凭据。字面量由独立的 Chrome Headless Shell 在 REA 本地应答页中用 import.meta.resolve 解析，缺少受控组件时停止。纯计算导入无需浏览器，结果为 unknown。

按返回行列和候选索引说明结果。resolved 表示解析到地址，rejected 表示当前映射下原生解析器拒绝，unknown 表示目标未知。候选匹配只基于已有记录，execution 保持 unknown，不应推断曾加载或执行。

成功只表示 REA 返回了对应证据。保留范围、限制数、partial 与 unknown，不能据此宣称应用完整、代码执行过或两版运行行为相同。
