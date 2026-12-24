# AgentApp 的私有 REA 运行时

## 在会话中使用

普通会话和获授权的子 Agent 可直接使用 Codex 原生 MCP 服务 `rea`，无需选择技能。需要模型解读时，说明项目内的资料和核对范围。只想在本机查看时，按以下步骤操作。

1. 选中项目或根会话，点击 **REA 分析**。从 **可用视图** 选择内置功能，或进入 **官方目录**。默认按当前宿主平台显示，可按中文名、用途、分组或工具 ID 查找。勾选 **仅本地预览** 可以只看可直接运行的项目。选择 **完整目录** 可查看其他平台的限制。点击绿色名称切换分析方式。
2. 从项目文件树选择获授权的文件，或输入项目相对路径。对比时先选基准文件，再选对比文件。程序或镜像分析请选择项目内子目录。查询工具清单和运行参数不需要路径。
3. 点击 **查询目录**、**本地分析** 或 **运行官方工具** 在窗口内查看结果。可以按关键词筛选、切换每页条数或翻页。手动预览不请求模型，不计模型费用。

| 选择视图 | 查看内容 |
| --- | --- |
| 概览、字符串 | 文件格式、大小、SHA-256、可打印 ASCII 字符串 |
| 节表、ELF 注记 | PE、ELF、Mach-O 节表或 ELF 的 GNU Build ID。多架构文件显示选中的切片 |
| 程序集、类型、引用、字段、托管资源 | .NET 元数据与清单声明。结果不展示资源内容 |
| .NET IL | 按方法查看指令，不生成中间文件 |
| 公开 API 对比 | 两个 .NET 程序集公开类型名和方法签名的增删，保留同名重载次数。忽略程序集归属、字段、泛型约束和方法体 |
| WebAssembly、压缩包目录 | WASM v1 核心模块的节目录或 ZIP 中央目录，不解压项目文件 |
| 包与编译信息 | NuGet 标识、版本及依赖，VSIX 标识、版本及目标平台，或 Go 编译版本与架构 |
| 可用视图、官方目录 | 前者列出 16 个内置视图（含两个目录），后者覆盖 REA 7.1.0 的 285 项工具、19 个分组，区分本地预览、会话指南、工程技能、仅索引和平台限制 |

Agent 使用同一个 `rea_inspect` 工具。用 `{"view":"catalog"}` 查可用视图，用 `{"view":"inventory","query":"managed"}` 查官方索引。索引名称不能作为命令或插件入口。升级运行时须同步核对官方目录摘要、解析器接口和样例。

在 **官方目录** 中查找 PE 导入表、ELF 依赖清单、导出表与 PE 资源清单。它们统一使用 REA 的证据和分页。可按名称检索导入库、导出名、修饰名或 Unicode 资源名，无名称时可显示原生序号。声明标签限 160 个 UTF-16 单元，只允许字母、数字、组合标记及有限标点（含 `?`、`@`）。不显示疑似密钥、路径或长串。资源清单只展示声明和长度。

内置视图按同一份快照投影，保留各自的名称筛选、翻页和信息隐藏规则。

| 用途 | 取数方式 |
| --- | --- |
| 概览、节表、ELF 注记 | 概览和节表共用 REA 的 PE、ELF 节目录及名称脱敏。概览可识别普通文本和原始文件，显示文件大小、摘要和节名。ELF 注记只读取 GNU Build ID |
| 字符串 | 使用 REA 的可打印 ASCII 解码，过滤敏感行、长串并按字面匹配 |
| 程序集、引用、托管资源 | 与 `inspect_managed_artifact` 共用同一份官方证据。程序集使用摘要，引用和资源按 `inspect_analysis_view` 原生集合翻页。保留本次构建的元数据令牌、区域性和资源声明，不展示资源数据 |
| 类型、字段、IL、公开 API 对比 | 继续使用 REA SDK 的声明、归属、嵌套和解析预算。原生集合的名称可能只含内层类型名。此处保留外层限定名、字段可见性和重载次数。IL 按所选方法读取，字符串字面量只显示令牌 |
| 压缩包目录、包与编译信息 | ZIP 只向 REA 配套读取器提供有界中央目录，按官方规则读取 Unicode 名称及 ZIP64 大小。包摘要使用原生 NuGet、VSIX、Go 解析器，按清单内容选取，并过滤路径、描述及编译参数 |
| WebAssembly | 复用 REA 的模块头和有界整数读取器，仅查看节布局。完整的 WABT 工程检查交给专用技能 |
| 可用视图、官方目录 | 由执行服务分别投影已注册视图和已核验的官方工具目录，显示本机可用范围 |

公开签名差异是静态展示。判断 .NET API 兼容性请在工程技能中运行受控的 Microsoft ApiCompat。Android 包声明、SQLite 结构和 Apple 界面资源见[本地平台资料检查](StaticPlatforms.md)，这些独立检查不会扩大预览进程的权限。

本地预览无需先创建会话。想请 Agent 解读时，先选择可输入的会话，再从预览中点击 **插入草稿**。这一步只会把文件路径和分析要求追加到输入框，不会自动发送。检查并编辑草稿后，**主动发送可能产生模型费用**。

REA 只对当前项目内可读的普通文件做只读静态分析，不运行目标文件。单文件上限为 32 MiB，不支持链接、受限路径及项目外文件。

## 官方技能适用范围

配套 npm 包的 `.codex-plugin/plugin.json` 指向 `./skills` 和 `.codex-plugin/mcp.json`。本版只有 `reverse-engineer-anything` 一个技能，`SKILL.md` 声明元数据版本 63、工具数 285。该数字描述整个上游目录。技能负责向模型提供操作建议，实际执行仍须具备相应服务、工具链和授权。

这份指南可用于理解获授权的现有构建产物和静态对比。普通源码架构阅读不需要启用它。其默认 MCP 启动项通过程序名 `node` 启动插件脚本，且整份技能覆盖了本地预览以外的工作流。AgentApp 不自动安装或启用整个插件，也不会自动把整份说明加入模型上下文。

`rea` 提供 `rea_inspect` 及三项指南。预览和会话分析都使用只读项目快照。需要编译、测试或准备专用资料时，可按需选择随应用部署的工程技能。技能启停不改变 MCP 清单、项目权限或后端授权，也不会自动下载依赖。

## 官方工具

本版可在工作台和会话的 `rea_inspect` 中使用下表的 64 项官方工具。目录中的 `search_guidance`、`read_guidance_section`、`guided_workflows` 由 Codex 会话在原生 MCP 服务就绪后单独调用。其余索引项会显示所需后端或限制，例如需要活动文档或第三方工具。内置 WebAssembly 视图可查看节表。

`inventory` 在 Windows 默认列出 265 项。用 `query="available:"` 分页查询 64 个本地预览 ID，用 `query="all:"` 查看全部 285 项，可在前缀之后加筛选词。平台筛选、文字检索均在分页前完成。回执 `capabilities[id]` 中的 `channel`、`scope` 与 `description` 说明支持方式和限制。`host_supported` 仅表示未遇到明确的宿主限制，不能据此判断工具已安装。只有 `callable=true` 的项目才能在本次预览中直接选择。

工程技能有独立的输入和权限。现有页面资料、离线模块解析与实际浏览器操作的区别，以及全部官方工具的分组统计见[浏览器依赖和平台范围](BrowserCapabilities.md)。查目录不会启动分析后端。

| 工作台分组 | 名称 | 官方工具 ID | 结果范围 |
| --- | --- | --- | --- |
| 文件 | 分析详情 | `inspect_analysis_view` | 按集合分页，默认 methods。可用 types、fields、references 或 methods:精确名称 |
| .NET | 程序集关系图 | `project_managed_application_graph` | 查看同一程序集的类型、成员与静态关系 |
| 软件包 | Android 应用图 | `project_android_application_graph` | 查看 APK 中组件与运行时类别统计 |
| 软件包 | Apple 应用图 | `project_apple_application_graph` | 查看 IPA 或 ZIP 的应用包及组件统计 |
| 软件包 | HarmonyOS 应用图 | `project_harmony_application_graph` | 查看 HAP、HSP 或 App Pack 的组件统计 |
| 软件包 | Flutter 构建摘要 | `identify_flutter_build` | 统计 APK 的 ABI 数量和有效应用 ELF 头，显示引擎声明中的 Dart VM 数字版本及覆盖情况 |
| 软件包 | Dart AOT 声明 | `inspect_dart_aot` | 统计 APK 中一个 ABI 的快照节数与版本标识候选数。无法从这些计数推断 SDK 版本 |
| 原生文件 | PE 加载声明 | `inspect_pe_load_config` | 查看加载配置和线程本地存储声明统计 |
| 原生文件 | PE 附加数据 | `inspect_pe_overlay` | 查看文件大小与附加数据区数量，不提取内容 |
| 原生文件 | 构建保护声明 | `inspect_binary_hardening` | 仅统计映像声明数量，不评估安全性 |
| 原生文件 | 初始化表 | `inspect_native_initializers` | 查看 ELF、Mach-O 的初始化条目统计 |
| 原生文件 | 编译工具链 | `identify_native_toolchain` | 查看编译标识的识别状态与候选语言 |
| 原生文件 | ELF 架构声明 | `inspect_firmware_architecture_candidates` | 汇总有效 ELF 头声明的架构、位数、字节序和扫描覆盖范围。文件中可能有多个不同架构的映像，不能推断设备型号 |
| 原生文件 | ELF 展开表 | `inspect_elf_unwind_ranges` | 统计异常展开条目与公共信息记录 |
| 原生文件 | PE 展开表 | `inspect_pe_unwind_ranges` | 统计异常目录中的展开条目 |
| 原生文件 | Mach-O 函数表 | `inspect_macho_function_starts` | 统计函数起点及代码内数据条目 |
| 文件 | 字节熵 | `inspect_byte_entropy` | 查看文件整体字节熵、分块大小和数量 |
| 数据文件 | 快捷方式格式 | `inspect_windows_shortcut` | 只查看 Shell Link 文件头与数据块统计，不解析目标路径 |
| 原生文件 | Electron 配置声明 | `inspect_electron_fuses` | 仅统计架构切片和配置声明数量 |
| 数据文件 | 事件日志结构 | `inspect_evtx_archive` | 仅查看 EVTX 文件版本、块数与记录统计 |
| 数据文件 | Playwright 跟踪摘要 | `inspect_playwright_trace` | 仅查看离线归档的事件分类计数，不显示内容或地址 |
| 原生文件 | 内核模块声明 | `inspect_kernel_module` | 只统计未压缩 ELF 模块中的声明和版本条目 |
| 原生文件 | 内核构建版本 | `inspect_kernel_build_config` | 仅查看 Linux 版本，不显示构建身份或配置项 |
| 文件 | PNG 像素对比 | `compare_web_screenshots` | 比较两张已有 PNG 的尺寸与变化像素，仅离线，合计最多 10 MiB |
| 文件 | 文件概览 | `inspect_artifact` | 格式、大小、架构、文件摘要和检查范围 |
| 文件 | 文件对比 | `compare_artifacts` | 对比基准文件和新版文件的内容与清单变化 |
| .NET | 程序集原生接口 | `inspect_managed_native_boundaries` | 统计托管程序集中的原生接口声明 |
| .NET | 核对程序集原生接口 | `verify_managed_native_boundaries` | 对照已有 REA 证据，统计已核实、推断、未解决和冲突的声明 |
| .NET | 导入程序集重建结果 | `import_managed_reconstruction` | 核对已有方法重建记录与当前程序集的对应关系 |
| .NET | Protobuf 描述符 | `recover_protobuf_descriptors` | 查看已识别的协议文件和声明统计 |
| .NET | 程序集概览 | `inspect_managed_artifact` | 查看运行时、程序集标识和元数据统计 |
| .NET | 程序集成员 | `inspect_managed_members` | 查看声明的类型和成员统计 |
| .NET | 程序集特性 | `inventory_managed_features` | 查看类型特性与覆盖范围 |
| .NET | 程序集成员对比 | `compare_managed_members` | 比较两份成员清单，统计声明变化 |
| 原生文件 | UniFFI 接口 | `inspect_uniffi_library` | 查看公开接口命名空间及声明数量 |
| 原生文件 | PE 导入表 | `inspect_pe_imports` | 依赖库、延迟导入、按名称或序号导入的声明 |
| 原生文件 | 导出表 | `inspect_native_exports` | 查看已发布的 PE、ELF 导出名与序号 |
| 原生文件 | PE 资源清单 | `inspect_pe_resources` | 统计资源项，显示类型、语言和大小 |
| 原生文件 | PE 证书目录 | `inspect_pe_certificates` | 核对证书表条目数量，不判定签名是否可信 |
| 原生文件 | ELF 注记清单 | `inspect_elf_notes` | 查看注记数量和 GNU Build ID |
| 原生文件 | ELF 依赖清单 | `inspect_elf_dependencies` | 查看 ELF 架构、依赖库和导入项 |
| 原生文件 | DWARF 编译单元 | `inspect_dwarf_units` | 查看编译单元和调试节统计 |
| 原生文件 | Rust 编译信息 | `inspect_rust_binary` | 检查是否声明 Rust 构建元数据 |
| 原生文件 | Go 编译信息 | `inspect_go_binary` | Go 编译版本与包信息统计 |
| 原生文件 | ELF 调试信息关联 | `inspect_elf_debug_link` | 查看调试节声明和关联状态，不跟随链接 |
| 数据文件 | Apple 崩溃报告 | `inspect_apple_ips` | 查看报告类型、线程和帧数统计 |
| 数据文件 | 设备树文档 | `inspect_devicetree` | 查看 FDT 文档版本与节点数量 |
| 数据文件 | V8 缓存格式 | `inspect_v8_code_cache` | 查看缓存头格式和载荷大小，不加载代码 |
| 数据文件 | 模型结构 | `inspect_model_artifact` | 读取受支持的模型格式、张量数量和形状 |
| 数据文件 | GPU 编译信息 | `inspect_gpu_code_objects` | 查看编译目标和架构统计 |
| 数据文件 | API 契约 | `inspect_api_contract` | 查看 OpenAPI 文档版本和声明计数 |
| 数据文件 | Python 版本 | `inspect_python_pyc` | 查看 PYC 声明的 Python 版本和对象数量 |
| 数据文件 | BAML 结构 | `inspect_baml` | 查看 BAML 文档的记录、类型和元素统计 |
| 数据文件 | LabVIEW 文件 | `inspect_labview_artifact` | 查看 RSRC 格式、版本和块数量 |
| 数据文件 | Unity IL2CPP 元数据 | `inspect_il2cpp_metadata` | 查看版本及声明表计数 |
| 数据文件 | Erlang BEAM | `inspect_erlang_beam` | 查看模块名、区块和声明数量 |
| 软件包 | Maven 和 Gradle | `inspect_maven_gradle_metadata` | 查看构建元数据声明 |
| 软件包 | Debian 软件包 | `inspect_deb_package` | 查看包的控制信息与版本 |
| 软件包 | NuGet 软件包 | `inspect_nuget_nupkg` | 查看 NuGet 包标识与依赖统计 |
| 软件包 | VSIX 扩展 | `inspect_vsix_package` | 查看扩展声明和目标平台 |
| 软件包 | APK 签名概览 | `inspect_apk_signature` | 核对签名方案与签署者数量，不作为信任判断 |
| 目录与环境 | 桌面程序目录 | `inspect_desktop_application` | 选择项目内的程序子目录，查看运行时类型和组件统计 |
| 目录与环境 | OCI 镜像目录 | `inspect_oci_image_layout` | 选择包含 oci-layout 的子目录，查看布局版本和镜像统计 |
| 目录与环境 | 运行参数 | `inspect_analysis_settings` | 查看当前本地 REA 服务的请求、返回和清单限制，无需文件 |

### 查看原生详情

在 **分析详情** 选择集合和输入文件。程序先在受限的本地 REA 服务中生成该文件的摘要，再由同一个服务用刚生成的证据读取所选页。调用方只能指定集合、名称和页码，不能自行传入证据、第三方路径或字段清单。每页返回 `selector`、`producer`、`sha256` 和 `total`。使用 `next_offset` 翻页，文件摘要变化时从头查询。总数只涵盖已记录的行。集合为空可得到零条结果，未记录的集合会说明无法核实。

```json
{"view":"inspect_analysis_view","path":"bin/Calculator.dll","query":"methods:Calculate","offset":0,"limit":10}
```

| 输入 | `query` 中可用的集合 |
| --- | --- |
| .NET 方法、类型、字段、成员引用、导出类型、调用和字段访问 | `methods`（默认）、`types`、`fields`、`member_refs`、`exported_types`、`call_edges`、`field_accesses`，均可追加 `:精确名称`。另有 `unresolved_definitions` 显示无法解析的定义 |
| .NET 引用、资源、特性声明 | `references`、`resources`、`attributes` |
| 导出、ELF 依赖及导入 | `exports`、`needed`、`elf_imports`，均可追加 `:精确名称` |
| 容器、Go、Rust、设备树 | `occurrences`、`go_dependencies`、`rust_packages`、`nodes` |
| LabVIEW、模型、Python、OpenAPI | `labview_blocks`、`labview_sections`、`tensors`、`code_objects`、`operations` |
| 分块字节熵、GPU、BEAM、IL2CPP、APK 签署声明 | `entropy_blocks`、`gpu_objects`、`beam_chunks`、`il2cpp_sections`、`signers` |

原生详情把精确名称交给 REA 匹配，例如 `exports:ExampleExport`。普通视图的 `query` 在脱敏后的显示行中做不区分大小写的子串检索。导出、ELF 依赖、程序集引用和资源清单沿用同一受限服务中的原生页。无筛选时直接跳到所需行，子串检索按每批最多 128 项读取，仍受同一调用的时间与传输预算约束。ELF 的版本计数按官方摘要中的版本要求条数展示。

`source_coverage.status` 说明原生来源的覆盖程度，取值为 `complete`、`partial` 或 `unknown`。`filtered` 表示应用了筛选，`unmatched_type_names` 按原始类型去重后逐项脱敏，因此相同的占位符可以代表不同的未匹配类型。`unresolved_filter_rows` 统计无法判定的行。只有 `next_offset` 表示还有下一页。方法参数超过 24 个或张量维度超过 32 个时，列表用省略号标记截短，`truncated` 为真，来源覆盖和翻页位置仍按原始结果报告。

Go 的完整性仅指构建记录，运行时依赖仍未知。EVTX 的 `scope=record-headers` 只覆盖记录头，不解码事件正文。NuGet 和 VSIX 的 `scope=zip-listing` 仅描述 ZIP 条目清单对归档成员范围的覆盖情况，不能据此推断依赖完整。筛选到单条记录时仍保留这些范围。ELF 名称不可读时用 `?` 保留该行。来源有缺口时，`truncated` 同样为真，即使当前页为空，也不能据此判定目标不存在。

方法声明显示 REA 解出的参数和返回类型。字段值、特性正文、原始记录和证据 ID 不随回执发送。四种应用图沿用同一服务中的文件证据。托管图展示静态成员关系，移动应用图展示打包组件与运行时类别线索，仅支持项目内已有的 APK、IPA、ZIP、HAP、HSP 和 App Pack 文件，无法证明运行时行为。

### 用已有资料核对 .NET 程序集

在工作台选择上表中的核对或导入工具，选择自己的程序集和配套 JSON 文件。会话调用时，`path` 是程序集，`other` 是 UTF-8 JSON 资料，最多 4 MiB。两者均须是项目内可读的普通文件。目录用 `input=assembly-json` 标出这两项。

```json
{"view":"verify_managed_native_boundaries","path":"bin/Calculator.dll","other":"records/observations.json"}
```

资料仅含非空的 `native_observations` 数组。每项是既有 REA 调用返回的完整 Evidence 对象，可从官方 MCP 的 `structuredContent` 取得。不能使用摘要、留存引用或 AgentApp 的分页回执。宿主在同一次本地服务中调用 `inspect_managed_native_boundaries`，再用其留存证据发起核对。资料中不能指定 `managed_boundaries`。

REA 7.1.0 仅支持用既有 `inspect_macho` 和 `analyze_function` 记录核对声明。`inspect_native_exports` 等其他完整记录计入 `unsupported`。工具成功返回只表示核对流程完成。查看 `verified`、`inferred`、`unresolved` 和 `contradicted` 了解各类声明数量。`coverage=partial` 表示材料覆盖不全，`unknown` 表示范围未知，`complete-within-inputs` 仅涉及所给资料。没有已核实的声明时不能据此判定通过。静态声明匹配也无法证明运行时加载或调用成功。

```json
{"view":"import_managed_reconstruction","path":"bin/Calculator.dll","other":"records/reconstruction.json"}
```

导入资料包含 `decompiler`、非空的 `methods` 数组和可选的 `notes` 字符串数组。`decompiler` 至少包含工具名 `name` 和类别 `family`。每个方法都要提供 `token`、`signature_sha256`、`normalized_il_sha256` 和含 `kind`、`language`、`text` 的 `reconstruction`。两个摘要分别对应官方成员记录的 `signature.raw_sha256` 和 `body.normalized_il_sha256`。宿主调用 `inspect_managed_members` 并在同一服务内引用完整结果，拒绝调用方指定 `static_members`。无方法体、方法版本不符或正文摘要不符时，REA 拒绝导入。已有重建结果仅供推断，此操作不会启动外部工具、编译、执行或改写程序集。

JSON 仅作为数据在内存中传递。资料中的路径只是注释，宿主不会按其读取文件。回执列出两个输入的 SHA-256 和官方统计，不回显路径、地址、重建正文、备注或证据标识。筛选及翻页保留结论。收到 `INVALID_MATERIAL` 时请核对资料格式、证据完整性及程序集版本。

### 在 Windows 为已授权的互操作库准备资料

没有现成的原生记录时，使用 [.NET 工程技能](../Skills/dotnet-engineering/SKILL.md)中的 [native.py](../Skills/dotnet-engineering/scripts/native.py)。它只核对已明确选择的 P/Invoke 声明与对应 PE DLL 中的直接导出，不加载或执行待检库。先安装本页的 REA 运行时和[独立 Windows 工程后端](WindowsBackend.md)。后端需要匹配的 x64 Node、完整 JDK 25、Ghidra 12.2 和 REA 的 Windows 原生组件，使用本机回环桥接。在 Windows ARM64 上也使用上述 x64 后端。

在获准的项目根目录中，将 `$python` 和 `$native` 分别设为受控 Python 3.11 以上解释器和已安装脚本的绝对路径。以下例子假设程序集和 DLL 都在项目根目录。先用 `probe` 检查安装完整性。实际能否取得记录以 `prepare` 结果为准。

```powershell
& $python -I -S -B $native probe
& $python -I -S -B $native prepare ZstdNet.dll --library libzstd.dll --export ZSTD_maxCLevel --export ZSTD_compressBound --output observations.json
```

用 `--export` 重复指定本次需要的名称，区分大小写，每批最多 256 个不同的 C 导出名。没有对应声明、仅按序号导出、转发到其他库或资料不完整时会拒绝。脚本只读项目内普通文件，每个输入最多 32 MiB，输出须在项目的现有目录中新建。请为项目外独立的本机临时目录预留至少 2 GiB。脚本校验一次性后端副本，在同一 REA 会话内打开 DLL 静态快照一次，按实际入口取得完整记录并交给 REA 核对。Ghidra 的临时文件和锁随副本清理。

返回的 `selected` 是所选名称数，`accepted` 是官方接受的原生记录数。多个导出名可能共用一个入口，同一名称也可能对应多个托管声明。脚本保留原始记录中的名称，`verified` 和 `unresolved` 等数字取自 REA 对整个程序集的核对结果，不能以所选数量代替。将生成的 JSON 直接作为 `verify_managed_native_boundaries` 的 `other`。文件中包含完整证据，可能含有原始路径和程序内容，仅留在获准的本地项目中，不要粘贴给模型。

资料超过 4 MiB 或核对时出现 `MATERIAL_LIMIT`，请减少单批名称，分别使用新的输出文件。每批独立核对，同一声明可能在不同批次重复出现。完整证据不能裁剪。只有原生声明核对入口允许一次提交最多 262144 个 JSON 成员和数组元素，其他入口继续使用 REA 的默认上限。

### 分析程序或镜像目录

选择 **官方 · 目录与环境**，再选择 **桌面程序目录** 或 **OCI 镜像目录**。选择项目内专用的构建子目录，点击 **运行官方工具**。桌面程序结果列出候选运行时和依据文件数，不能证明程序能够正常启动。OCI 结果仅列出布局、索引、镜像与数据块统计，不展示配置中的环境变量、命令或镜像内容。

- 宿主逐项核对文件权限、链接和路径，拒绝项目根目录、空目录、越界目标及含受限项的目录。会话调用只读取该线程绑定的项目。切换界面中的项目不会改变后台线程的读取范围。
- 每次生成独立快照，最多 512 项、16 层、合计 32 MiB，准备快照限时 15 秒。超限即停止，不会只扫描前几个文件再返回完整成功。
- 结果首行的 **目录 SHA-256** 来自相对路径、目录标记和每份文件的内容摘要。每次查询都重新检查，不复用文件缓存。目录可能在构建期间改变，请优先选择构建完成后的目录。

**运行参数** 只查询该次 REA 服务的五项启动值，包含归档成员数、请求与响应大小、工具输出及返回给 Agent 的大小上限。此查询不接收路径，不修改配置，也不能代替项目文件证据。AgentApp 的输入限制仍独立生效。

### 会话调用

GameSproutCodex 通过原生 MCP 发现和调用 `rea` 的工具，接收结果并决定下一步。服务按本次授权核实项目和文件。子 Agent 只可使用其获准的范围，调用参数不能选择其他项目。缺少配套运行包时仍可普通聊天，不能据此声称已经检查文件。

先查可调用 ID，再用 ID 指定视图。三项官方对比工具 `compare_artifacts`、`compare_managed_members` 和 `compare_web_screenshots` 都用 `path` 指定基准文件，用 `other` 指定对比文件。内置的公开 API 对比 `compare` 也按这一顺序接收两个程序集。以下是独立的参数示例。

```json
{"view":"inventory","query":"available:","limit":64}
```

```json
{"view":"inspect_artifact","path":"bin/Calculator.dll"}
```

```json
{"view":"compare_managed_members","path":"bin/old/Calculator.dll","other":"bin/new/Calculator.dll"}
```

```json
{"view":"inspect_desktop_application","path":"release/app"}
```

```json
{"view":"inspect_oci_image_layout","path":"release/image"}
```

```json
{"view":"inspect_analysis_settings"}
```

### 隔离与资源限制

`AgentReaService` 是应用按需启动的独立进程。会话中的 [MCP 前端](Mcp/server.mjs)和本地预览都向它提交分析。是否支持异步任务取决于调用双方协商的 MCP 扩展。一般调用直接返回结果，等待分析时无需重复提交。查询目录不占用文件分析名额。取消预览用「取消分析」，取消后请核对最终状态。

Windows 下，服务及各工程技能发起的 REA 分析共用[系统资源限额](Service/Resources.h)。每两个逻辑处理器和每 2 GiB 物理内存各折算为一路，取两者较小值作为容量，限制在一到八路之间。每次申请还要为系统预留 512 MiB 可用内存，余量每 768 MiB 允许一路，余量不足时暂缓启动。所有可用位置被占用时，工程脚本向服务表明正在等待，信号不含项目、文件或命令。服务检测到竞争时会清退空闲后端，短暂让出空位。等待计入原有时限，已开始的分析不会因容量收缩而重跑。工程脚本保留各自的输入、权限和工具链校验，独立运行时也不从环境读取桌面授权。

执行服务检查项目归属和文件，再将需要的快照放入独占的临时目录。服务与工程技能共用 [MCP 客户端](../Skills/dotnet-engineering/scripts/rea_mcp.mjs)。预览分析后端只读配套包和本次快照，不能启动子进程或写入项目。PNG 对比将两张已有的非交错 8 位 RGB 或 RGBA PNG 直接作为含长度和 SHA-256 的内存快照提交，合计最多 10 MiB，不打开浏览器。内置 IL 视图直接传送字节，不产生程序集副本。

只有 Flutter 和 Dart AOT 两项会在本次临时区再创建一个独立空目录，专供 REA 写入并回收自己的 APK 和库副本。宿主将这两个入口的 `TEMP`、`TMP`、`TMPDIR` 都指向此目录。项目、输入快照、运行包不授予写权限。结果不含字符串池、库路径、原始字节或设备标识。若返回 `coverage=partial`，统计只涵盖已确认的部分。

回执中 `provider=rea-mcp` 表示官方调用，`official_tool` 记录具体 ID。宿主核对服务版本和请求类型。文件分析核对 SHA-256，目录分析核对官方摘要与当前临时快照的关联，最终仅提取各项工具允许的字段。文件对比和程序集成员对比复用同一进程内的两份文件证据，核对证据关联与左右顺序。PNG 对比核对两张图片的摘要、顺序、尺寸和像素统计。工具的完整原始对象、绝对临时路径和诊断文本不会传给模型。输出是摘要，文件概览、签名清单和依赖数量不代表已验证程序行为或签名可信性。

### 大结果与原生留存

能用集合表达的详情直接请求 `inspect_analysis_view`。对于省略 `detail` 的调用，REA 可能返回完整证据，或返回 `summary` 和 `delivery`。摘要也超出原生预算时，只有当前操作返回的传输层资源限制、明确携带 `details.reported_limits.agent_budget` 且留存于本次服务内，才允许继续取页。普通分析失败、部分观察、外部文件引用和未留存结果均不能据此恢复。

受限 MCP 客户端使用 REA 的预算结构定义和证据校验器，按固定的 `evidence-json` 视图取页，不保存页记录。每页最多 131,072 个 UTF-16 单元，完整证据最多 8 MiB。核对来源操作、父证据摘要、文件身份、页序、覆盖和累计字节后才投影允许展示的字段。不会重跑生产者、执行返回的任意指令或提高请求预算。执行服务单次官方请求有 25 秒截止和 16 MiB 总回包上限。若提示输出受限，可改选精确集合或缩小输入范围。

## 对比两个 .NET 程序集

在 **公开 API 对比** 中，红色减号表示旧版中移除的声明，绿色加号表示新版中新增的声明。名称筛选只影响列表，摘要统计整个比较结果。示例调用如下。

```json
{"view":"compare","path":"bin/old/Calculator.dll","other":"bin/new/Calculator.dll","limit":20}
```

两条路径均须位于同一个已绑定项目中。每次查阅都会重新核对文件并对内容计算摘要。结果按项目和 Codex 线程或独立预览窗口隔离，调用参数不能指定所属会话。

- `cache_hit=true` 表示命中相同输入和查询的整页结果。每个工作线程的页面缓存预算为 2 MiB。
- `evidence_reused=true` 表示复用了同一输入的官方来源记录或已核对的展示数据。详情翻页可沿用受限服务和临时快照，双文件核对及比较完成后只保留展示数据。取消、授权撤销或资源回收后，原有证据可能无法继续复用。确认进程停止且目录身份未变后清理副本。异常退出可能留下临时目录。

托管图将程序集、成员和互操作声明的证据一并交给 REA。成员、成员比较、托管图及成员详情支持 `type_names`，方法、字段、成员引用、调用和字段访问详情还支持 `declaring_types`。每组最多 32 个精确名称。窗口内用中文或英文分号分隔，变更后回到第一页，筛选条件不随草稿发送。未解析的定义可在分析详情中单独查看。核对重建声明及覆盖范围请参阅[托管工程证据](ManagedEvidence.md)。

## 直接查看 .NET 方法指令

选择含有托管元数据的 DLL 或 EXE，切换到 **.NET IL**，输入类型名或方法名后点击 **本地分析**。留空可浏览所有方法。点击方法名即可查看指令偏移、操作码和操作数。长列表每页最多显示 64 条，点击 **返回方法列表** 会回到当前筛选结果和页码。选择方法后插入草稿会带上方法标识，不带筛选词和指令内容。

Agent 可通过同一个 `rea_inspect` 工具查询方法和读取指令。以下两次调用以自制测试程序集为例。

```json
{"path":"Calculator.dll","view":"il","query":"Calculator::LongAnswer"}
```

从列表中选择方法，使用返回的 MethodDef 标识，并把该次结果的 `sha256` 原样传给 `expected_sha256`。下面的摘要仅示意格式。标识仅对当前程序集版本有效，重新构建后应重新查询。

```json
{"path":"Calculator.dll","view":"il","method":"0x06000003","expected_sha256":"0000000000000000000000000000000000000000000000000000000000000000","limit":64}
```

回执中有 `next_offset` 时，将该值作为下次请求的 `offset`，保留同一筛选条件或方法标识。`offset` 从 0 开始计数，表示结果行序号。指令左侧的 `IL_0040` 表示方法体内的字节偏移。方法列表按名称筛选，已选方法的指令按原顺序显示。

分析器只接收经宿主核对的文件字节，按需解析所选方法，无需写出程序集副本、IL 文本或报告。调用和字段引用尽量附上名称，并保留元数据标识。`ldstr` 只显示标识。此视图不生成 C# 源码。原生程序、没有 IL 方法体的声明和损坏的数据会给出相应的错误说明。

## 安装与运行时位置

Windows ARM64 和 x64 使用受控的 Python 3.11 或更高版本。默认离线。先在绝对缓存目录准备对应架构的 `node.exe` 和官方 `rea-agents-7.1.0.tgz`。从仓库根目录执行，示例中的解释器和缓存路径应替换为实际位置。

```powershell
$python = 'C:/Program Files/Python315/python.exe'
$arch = 'arm64'
$packages = (Join-Path $PWD "build-tools/rea/$arch")
$installer = 'AgentApp/Tools/REA/install.py'
& $python -I -B -S $installer --arch $arch --packages $packages --check-packages
& $python -I -B -S $installer --arch $arch --packages $packages --install
& $python -I -B -S $installer --arch $arch --verify
& $python -I -B -S AgentApp/Tools/REA/check.py --arch $arch
```

显式加 `--fetch` 才会从 [Node 官方发行目录](https://nodejs.org/dist/v24.22.3/SHASUMS256.txt) 和 [npm 注册表](https://registry.npmjs.org/rea-agents/7.1.0) 获取缺失的原件。Node 24.22.3 的 SHA-256、压缩包的 SHA-512、完整包及关键入口的摘要都来自 [ReaRuntime.def](../Skills/dotnet-engineering/scripts/ReaRuntime.def)。安装器使用标准库解包，不调用 npm 或安装脚本。若已有完整安装，可用 `--from-runtime <绝对路径>` 替代 `--packages`。安装器先验证来源，只复制独立 Node 和完整 REA 包，复核同卷暂存目录后一次发布。指定 `--root <绝对路径>` 可隔离安装和验收。

默认安装在仓库的 `runtime/rea/` 下，Git 会忽略该目录。两个入口相对于仓库根目录的路径如下。

- `runtime/rea/node.exe`
- `runtime/rea/node_modules/rea-agents/scripts/rea.mjs`

**待分析项目不得包含所用的 REA 运行时。** Windows 正式宿主从应用目录逐级向上查找本地的 `runtime/rea/`，不会从待分析项目、系统 PATH 或环境变量选择 Node 和 REA。请让应用和配套运行时位于待分析项目外。macOS 使用应用包的 `Resources/rea/`。只有离线验收使用的 `AgentAppTestHost` 可以通过 `AGENTAPP_REA_ROOT` 指定独立测试运行包，正式应用忽略此变量。

安装器按目录层级依照文件名排序，逐文件将相对路径的 UTF-8 字节、零分隔符、文件 SHA-256 二进制摘要送入 SHA-256，核对整个包。已存在的文件只校验，校验失败即停止。重复运行不覆盖已有运行时。`--verify` 离线核验已安装的 Node 和完整包，不下载、不运行包内代码。

Windows 运行包校验逻辑在后台核对同一份 Node 架构摘要与完整文件树。核验前开始监听运行目录变化，根目录身份或内容变化会使已核验结果及相关页面、留存证据失效。会话还需核实 `AgentReaMcp/server.mjs`、配套服务程序和本次 MCP 工具清单。运行包不可核实时拒绝本地分析和 REA 注册。目录中的技能和索引项仍需各自的后端与授权。

## 离线验收

在 Windows 上安装并核验配套运行时、构建 AgentApp Release 和测试目标后，将 `$ctest` 设为准备阶段确认的 CTest 绝对路径，在仓库根目录运行下列定向检查。测试使用隔离项目、自制样本、离屏界面与模拟 App Server，调用本机真实 REA 运行时，不访问模型。缺少配套运行时会导致验收失败。

```powershell
& $ctest --test-dir AgentApp/build -C Release -R '^Agent\.(Tools\.Rea(Collections|Managed|Capacity|Service)?|Execution\.McpIdentity)$' --output-on-failure
```

`Agent.Tools.ReaManaged` 用合成程序集和资料核对声明与重建记录，匹配结论由本机 REA 给出。`Agent.Tools.ReaCollections` 核对原生详情选择器、分页、精确匹配以及空集合与不可用状态。`Agent.Tools.Rea` 先核对缺包拒绝，再验证内置解析器和实际开放的官方目录。分别核对手动预览和通过原生 MCP 发出的会话请求，检查成功和失败回执。范围包括未绑定线程、越界与链接拒绝、取消、摘要、双文件顺序、分页、缓存和临时目录清理。

Windows 的 `Agent.Tools.ReaCapacity` 在独立的命名空间内核对跨进程占用、内存压力、等待信号、超时、取消和启动失败后的资源回收。工程脚本首次启动 REA 前先将自身加入匿名 Windows 作业，加入失败则停止启动。测试用隔离脚本异常退出，核实其子进程随作业关闭而终止，名额可重新取得。整个过程无需启动桌面应用。

独立 `check.py` 先核验安装树，复用 [ReaDelivery.py](../../Tests/ReaDelivery.py) 的无入口 PE 和合成程序集，以受限进程内 MCP 会话验证真实大结果、摘要未交付、错源、错页和缺页。该步骤只准读取 REA 包和两个临时文件。其余内置检查通过标准输入传递数据。测试不启动桌面、模型、网络服务或目标程序。

| 视图 | 通过条件 |
| --- | --- |
| `overview` | `items` 包含测试数据的 SHA-256 |
| `strings` | 忽略大小写筛选 `reafixture`，上限 1，仅返回 `ReaFixture one` 且 `truncated` 为真 |
| `inspect_pe_imports` | 包含 `fixture.dll!ExampleImport` |
| `inspect_native_exports` | 包含 `ExampleExport`，大样本可按原始顺序逐页核对 2,048 项 |
| `il` | 找到指定方法，核对常量、调用、分支目标、跨页指令和无方法体时的提示 |
| .NET 元数据与对比 | 核对可见性、重载次数、资源清单和新增删除的声明 |
| 文件结构 | 核对节表、资源目录、GNU Build ID、WASM 节和 ZIP 条目 |
| 包信息 | 核对 NuGet、VSIX、Go 版本，拒绝超限清单 |
| 格式错误 | 对纯文本请求导入表返回 `ok=false` 和 `UNSUPPORTED_FORMAT` |

解析程序接收 `{view, query, limit, length, offset}`。IL 支持 `method`，对比时添加 `other_length`，按顺序传入两份字节。执行服务读取已核实的官方目录，无需启动分析后端。结果包含 `{ok, summary, items, truncated}` 和可选的 `next_offset`，失败时返回 `{ok:false, code}`。客户端确认项目归属，执行服务逐次复核授权。

`rea_inspect` 的可选参数 `limit` 表示期望返回的条数，默认 20。执行服务在调用解析程序前将超过 64 的正整数限制为 64。成功回执中的 `effective_limit` 表示本次实际采用的上限，`truncated` 表示结果是否有截断。非正数、小数、字符串、布尔值和 `null` 会收到 `INVALID_ARGUMENT` 工具回执。调用方可以省略该参数或改用正整数。失败回执返回原生内核，由内核决定下一步。

手动点击「本地分析」不会创建模型请求或写入会话。通过 Agent 调用时，原生线程记录可能包含相对路径、筛选词和匹配内容。执行服务不另存调用历史。请勿将本机会话记录或样本提交到仓库。

## 与官方 CLI 对照

以下是对自制 PE 的单文件只读探测结果，适合排查版本或解析差异。调用格式为 `node.exe <rea.mjs 绝对路径> <命令> <测试文件绝对路径> --json --no-retain`。限定空的独立 HOME，Node 的 `--permission` 仅放行该空目录、包目录和该文件的读取。CLI 可能在 JSON 中包含本地路径，避免把原始结果写入执行历史。

| 官方命令 | 退出码为 0 时的 JSON 字段 |
| --- | --- |
| `inspect-artifact` | `subject.identity.{sha256,format,architecture}`、`normalized_result.observations[]` |
| `inspect-pe-imports` | `normalized_result.imports[].name`、`functions[].name`、`normalized_result.delay_imports[]` |
| `inspect-native-exports` | `normalized_result.{format,architecture,bits}`、`normalized_result.exports[].name` |

三者成功时均返回 `evidence_format=2`，失败时先检查退出码，再查看 `code` 或 `error.code`。CLI 的 `search` 在本机缺少深度分析后端。应用的字符串视图使用包内静态解码器，独立于该后端。
