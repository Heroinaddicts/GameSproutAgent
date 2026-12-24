#pragma once

#include <QList>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>
#include <QString>
#include <QStringView>

// The workbench and the native MCP tool use the same public view IDs.
// A catalog entry is metadata only. It never supplies executable code.
namespace ReaViews {
inline constexpr int MaxInputBytes=32*1024*1024;
struct Entry { QString id, label, group, description; };

inline const QList<Entry>& all() {
    static const QList<Entry> entries{
        {"overview","概览","通用","文件格式、架构、大小、SHA-256 和节名"},
        {"strings","字符串","通用","筛选可打印的 ASCII 文本（至少 4 个字符）"},
        {"sections","节表","原生文件","PE、ELF、Mach-O 节名、偏移和大小"},
        {"elf_notes","ELF 注记","原生文件","查看 ELF GNU Build ID"},
        {"assembly","程序集",".NET","查看托管程序集和模块信息"},
        {"types","类型",".NET","按名称查找类型及成员数量"},
        {"references","引用",".NET","查看引用的程序集和版本"},
        {"fields","字段",".NET","按类型和字段名筛选声明"},
        {"resources","托管资源",".NET","查看清单资源名称，不提取内容"},
        {"il",".NET IL",".NET","按方法名筛选，再用 method 标识查看指令"},
        {"compare","公开 API 对比",".NET","静态展示 path 旧版与 other 新版的公开类型和方法签名差异，兼容性请用 ApiCompat 核验"},
        {"wasm","WebAssembly","文件结构","查看 WASM v1 模块结构"},
        {"archive","压缩包目录","文件结构","列出 ZIP 条目，不解压"},
        {"packages","包与编译信息","文件结构","查看 NuGet、VSIX 清单或 Go 编译版本"},
        {"catalog","可用视图","目录","查询 AgentApp 已接入的视图，无需选择文件"},
        {"inventory","官方目录","目录","查看本机工具，按已接入状态筛选"}
    };
    return entries;
}

// Only these fixed, file-scoped operations have a reviewed input and result adapter.
// Neither a name in the upstream catalog nor the caller can add a runnable operation.
inline const QList<Entry>& official() {
    static const QList<Entry> entries{
        {"inspect_analysis_view","分析详情","文件","按集合分页，默认 methods。可用 types、fields、references 或 methods:精确名称"},
        {"project_managed_application_graph","程序集关系图",".NET","查看同一程序集的类型、成员与静态关系"},
        {"project_android_application_graph","Android 应用图","软件包","查看 APK 中组件与运行时类别统计"},
        {"project_apple_application_graph","Apple 应用图","软件包","查看 IPA 或 ZIP 的应用包及组件统计"},
        {"project_harmony_application_graph","HarmonyOS 应用图","软件包","查看 HAP、HSP 或 App Pack 的组件统计"},
        {"identify_flutter_build","Flutter 构建摘要","软件包","查看 APK 内 ABI 数量、Dart VM 的数字版本和覆盖情况"},
        {"inspect_dart_aot","Dart AOT 声明","软件包","查看 APK 中选定 ABI 的快照版本候选数与节数，不能推算 SDK 版本"},
        {"inspect_pe_load_config","PE 加载声明","原生文件","查看加载配置和线程本地存储声明统计"},
        {"inspect_pe_overlay","PE 附加数据","原生文件","查看文件大小与附加数据区数量，不提取内容"},
        {"inspect_binary_hardening","构建保护声明","原生文件","仅统计映像声明数量，不评估安全性"},
        {"inspect_native_initializers","初始化表","原生文件","查看 ELF、Mach-O 的初始化条目统计"},
        {"identify_native_toolchain","编译工具链","原生文件","查看编译标识的识别状态与候选语言"},
        {"inspect_firmware_architecture_candidates","ELF 架构声明","原生文件","仅统计文件中有效 ELF 头声明的架构、位数、字节序和扫描覆盖范围"},
        {"inspect_elf_unwind_ranges","ELF 展开表","原生文件","统计异常展开条目与公共信息记录"},
        {"inspect_pe_unwind_ranges","PE 展开表","原生文件","统计异常目录中的展开条目"},
        {"inspect_macho_function_starts","Mach-O 函数表","原生文件","统计函数起点及代码内数据条目"},
        {"inspect_byte_entropy","字节熵","文件","查看文件整体字节熵、分块大小和数量"},
        {"inspect_windows_shortcut","快捷方式格式","数据文件","只查看 Shell Link 文件头与数据块统计，不解析目标路径"},
        {"inspect_electron_fuses","Electron 配置声明","原生文件","仅统计架构切片和配置声明数量"},
        {"inspect_evtx_archive","事件日志结构","数据文件","仅查看 EVTX 文件版本、块数与记录统计"},
        {"inspect_playwright_trace","Playwright 跟踪摘要","数据文件","仅查看离线归档的事件分类计数，不显示内容或地址"},
        {"inspect_kernel_module","内核模块声明","原生文件","只统计未压缩 ELF 模块中的声明和版本条目"},
        {"inspect_kernel_build_config","内核构建版本","原生文件","仅查看 Linux 版本，不显示构建身份或配置项"},
        {"compare_web_screenshots","PNG 像素对比","文件","比较两张已有 PNG 的尺寸与变化像素，仅离线，合计最多 10 MiB"},
        {"inspect_managed_native_boundaries","程序集原生接口",".NET","统计托管程序集中的原生接口声明"},
        {"verify_managed_native_boundaries","核对程序集原生接口",".NET","path 选程序集，other 选含 native_observations 完整 REA 证据的 JSON，核对声明与覆盖范围"},
        {"import_managed_reconstruction","导入程序集重建结果",".NET","path 选程序集，other 选含 decompiler、methods 的 JSON，按本次构建核对已有重建记录，不编译或执行"},
        {"recover_protobuf_descriptors","Protobuf 描述符",".NET","查看已识别的协议文件和声明统计"},
        {"inspect_uniffi_library","UniFFI 接口","原生文件","查看公开接口命名空间及声明数量"},
        {"inspect_apple_ips","Apple 崩溃报告","数据文件","查看报告类型、线程和帧数统计"},
        {"inspect_devicetree","设备树文档","数据文件","查看 FDT 文档版本与节点数量"},
        {"inspect_v8_code_cache","V8 缓存格式","数据文件","查看缓存头格式和载荷大小，不加载代码"},
        {"inspect_desktop_application","桌面程序目录","目录与环境","选择项目内的程序子目录，查看运行时类型和组件统计"},
        {"inspect_oci_image_layout","OCI 镜像目录","目录与环境","选择包含 oci-layout 的子目录，查看布局版本和镜像统计"},
        {"inspect_analysis_settings","运行参数","目录与环境","查看当前本地 REA 服务的请求、返回和清单限制，无需文件"},
        {"inspect_artifact","文件概览","文件","格式、大小、架构、文件摘要和检查范围"},
        {"compare_artifacts","文件对比","文件","对比基准文件和新版文件的内容与清单变化"},
        {"inspect_managed_artifact","程序集概览",".NET","查看运行时、程序集标识和元数据统计"},
        {"inspect_managed_members","程序集成员",".NET","查看声明的类型和成员统计"},
        {"inventory_managed_features","程序集特性",".NET","查看类型特性与覆盖范围"},
        {"compare_managed_members","程序集成员对比",".NET","比较两份成员清单，统计声明变化"},
        {"inspect_pe_imports","PE 导入表","原生文件","按名称或序号查看依赖的库和导入项"},
        {"inspect_native_exports","导出表","原生文件","查看已发布的 PE、ELF 导出名与序号"},
        {"inspect_pe_resources","PE 资源清单","原生文件","统计资源项，显示类型、语言和大小"},
        {"inspect_pe_certificates","PE 证书目录","原生文件","核对证书表条目数量，不判定签名是否可信"},
        {"inspect_elf_notes","ELF 注记清单","原生文件","查看注记数量和 GNU Build ID"},
        {"inspect_elf_dependencies","ELF 依赖清单","原生文件","查看 ELF 架构、依赖库和导入项"},
        {"inspect_dwarf_units","DWARF 编译单元","原生文件","查看编译单元和调试节统计"},
        {"inspect_rust_binary","Rust 编译信息","原生文件","检查是否声明 Rust 构建元数据"},
        {"inspect_go_binary","Go 编译信息","原生文件","Go 编译版本与包信息统计"},
        {"inspect_model_artifact","模型结构","数据文件","读取受支持的模型格式、张量数量和形状"},
        {"inspect_gpu_code_objects","GPU 编译信息","数据文件","查看编译目标和架构统计"},
        {"inspect_maven_gradle_metadata","Maven 和 Gradle","软件包","查看构建元数据声明"},
        {"inspect_deb_package","Debian 软件包","软件包","查看包的控制信息与版本"},
        {"inspect_nuget_nupkg","NuGet 软件包","软件包","查看 NuGet 包标识与依赖统计"},
        {"inspect_vsix_package","VSIX 扩展","软件包","查看扩展声明和目标平台"},
        {"inspect_api_contract","API 契约","数据文件","查看 OpenAPI 文档版本和声明计数"},
        {"inspect_apk_signature","APK 签名概览","软件包","核对签名方案与签署者数量，不作为信任判断"},
        {"inspect_python_pyc","Python 版本","数据文件","查看 PYC 声明的 Python 版本和对象数量"},
        {"inspect_baml","BAML 结构","数据文件","查看 BAML 文档的记录、类型和元素统计"},
        {"inspect_labview_artifact","LabVIEW 文件","数据文件","查看 RSRC 格式、版本和块数量"},
        {"inspect_il2cpp_metadata","Unity IL2CPP 元数据","数据文件","查看版本及声明表计数"},
        {"inspect_elf_debug_link","ELF 调试信息关联","原生文件","查看调试节声明和关联状态，不跟随链接"},
        {"inspect_erlang_beam","Erlang BEAM","数据文件","查看模块名、区块和声明数量"},
    };
    return entries;
}

inline const Entry* officialEntry(const QString& id) {
    for (const auto& entry : official()) if (entry.id==id) return &entry;
    return nullptr;
}

// Every selector is a reviewed projection of a REA 7.1 collection. The query
// never supplies a producer, source object, evidence ID, path or field list.
struct Collection {
    QString selector, label, fileType, producer, kind, collection;
    QStringList columns;
    bool named=false;
    QJsonObject view(const QJsonObject& request) const {
        QJsonObject spec{{"kind",kind},{"collection",collection},
                         {"offset",request.value("offset")},{"limit",request.value("limit")}};
        if (!columns.isEmpty() && (kind=="managed-members" || kind=="model-artifact" ||
            kind=="inventory" || kind=="elf-dependencies" || kind=="go"))
            spec["fields"]=QJsonArray::fromStringList(columns);
        if (request.contains("declaring_types")) spec["declaring_types"]=request.value("declaring_types");
        const auto query=request.value("query").toString();
        if (named && query.contains(':')) spec["names"]=QJsonArray{query.section(':',1)};
        return spec;
    }
};

inline const QList<Collection>& collections() {
    static const QList<Collection> list{
        {"methods","方法与签名",".NET 程序集","inspect_managed_members","managed-members","methods",{"name","declaring_type","signature"},true},
        {"types","类型与成员数量",".NET 程序集","inspect_managed_members","managed-members","types",{"full_name","field_list","method_list"},true},
        {"fields","字段与类型",".NET 程序集","inspect_managed_members","managed-members","fields",{"name","declaring_type","signature"},true},
        {"member_refs","成员引用",".NET 程序集","inspect_managed_members","managed-members","member_refs",{"name","parent_name","signature"},true},
        {"exported_types","导出类型",".NET 程序集","inspect_managed_members","managed-members","exported_types",{"namespace","name","forwarder"},true},
        {"call_edges","静态调用关系",".NET 程序集","inspect_managed_members","managed-members","call_edges",{"caller","target_declaring_type","target_name"},true},
        {"field_accesses","字段访问关系",".NET 程序集","inspect_managed_members","managed-members","field_accesses",{"method","field_declaring_type","field_name"},true},
        {"unresolved_definitions","未解析的定义",".NET 程序集","inspect_managed_members","managed-members","unresolved_definitions",{}},
        {"references","程序集引用",".NET 程序集","inspect_managed_artifact","managed","references",{"name","version"}},
        {"resources","资源声明",".NET 程序集","inspect_managed_artifact","managed","resources",{"name","visibility","data_length"}},
        {"attributes","特性声明",".NET 程序集","inspect_managed_artifact","managed","attributes",{"type_name","value_length"}},
        {"occurrences","归档条目类型","REA 支持的容器或程序","inspect_artifact","inventory","occurrences",{"entry_kind","artifact_format","declared_size"}},
        {"exports","原生导出名","PE、ELF","inspect_native_exports","native-exports","exports",{"name","ordinal"},true},
        {"needed","依赖库","ELF","inspect_elf_dependencies","elf-dependencies","needed",{"name"},true},
        {"elf_imports","导入符号","ELF","inspect_elf_dependencies","elf-dependencies","imports",{"name"},true},
        {"go_dependencies","Go 依赖版本","含 Go 构建信息的程序","inspect_go_binary","go","dependencies",{"version"}},
        {"rust_packages","Rust 包","含 Rust 包清单的程序","inspect_rust_binary","rust","packages",{"name","version"}},
        {"nodes","设备树节点","FDT","inspect_devicetree","devicetree","nodes",{"source_index","property_count"}},
        {"labview_blocks","LabVIEW 块","LabVIEW RSRC","inspect_labview_artifact","labview-artifact","blocks",{"identifier","section_count"}},
        {"labview_sections","LabVIEW 节","LabVIEW RSRC","inspect_labview_artifact","labview-artifact","sections",{"block","index","stored_bytes","decoded_bytes"}},
        {"tensors","张量形状","REA 支持的模型文件","inspect_model_artifact","model-artifact","tensors",{"index","shape"}},
        {"code_objects","代码对象声明","Python PYC","inspect_python_pyc","python-pyc","code_objects",{"name","argcount","firstlineno"}},
        {"operations","接口方法","OpenAPI JSON","inspect_api_contract","api-contract","operations",{"method","declared_id"}},
        {"entropy_blocks","分块字节熵","普通文件","inspect_byte_entropy","byte-entropy","blocks",{"length","entropy"}},
        {"gpu_objects","编译目标","REA 支持的 GPU 编译产物","inspect_gpu_code_objects","gpu-code-objects","objects",{"kind","target"}},
        {"beam_chunks","BEAM 区块","Erlang BEAM","inspect_erlang_beam","beam","chunks",{"index","name"}},
        {"il2cpp_sections","元数据节","IL2CPP 元数据","inspect_il2cpp_metadata","il2cpp-metadata","sections",{"index","name","size","count"}},
        {"signers","签署声明","APK","inspect_apk_signature","apk-signature","signers",{"scheme","index"}},
    };
    return list;
}

inline const Collection* selection(const QString& query) {
    if (query.isEmpty()) return &collections().first();
    const auto name=query.section(':',0,0);
    for (const auto& c : collections())
        if (c.selector==name && (query==name || (c.named && !query.section(':',1).trimmed().isEmpty()))) return &c;
    return nullptr;
}

// These local presentations read exactly the same official parent. They keep
// token, culture and substring search distinct from a collection's exact names.
inline QString previewProducer(const QString& view) {
    if (view=="assembly" || view=="references" || view=="resources") return "inspect_managed_artifact";
    return view;
}

inline constexpr int MaxFilterNames = 32;
inline constexpr int MaxFilterNameUnits = 256;

inline bool allowsTypeNames(const QString& id,const QString& query={}) {
    if (id=="inspect_analysis_view") {
        const auto* c=selection(query);
        return c && c->kind=="managed-members";
    }
    return id=="inspect_managed_members" || id=="compare_managed_members" ||
           id=="project_managed_application_graph";
}

inline bool allowsDeclaringTypes(const QString& id,const QString& query={}) {
    const auto* c=id=="inspect_analysis_view" ? selection(query) : nullptr;
    return c && c->kind=="managed-members" && (c->collection=="methods" || c->collection=="fields" ||
        c->collection=="member_refs" || c->collection=="call_edges" || c->collection=="field_accesses");
}

// Shape only. The active schema, not these exceptions, grants access to a view.
struct InputShape {
    int paths = 1;
    bool allowMethod = false;
    bool needsFile() const { return paths > 0; }
    bool needsOther() const { return paths == 2; }
};

inline InputShape inputs(QStringView id) {
    struct Rule { QStringView name; InputShape shape; };
    static constexpr Rule exceptions[] = {
#define REA_VIEW_INPUT(name, count, allow) {u"" #name, {count, allow}},
#include "../Shared/ReaViewInputs.def"
#undef REA_VIEW_INPUT
    };
    for (const auto& rule : exceptions)
        if (rule.name == id) return rule.shape;
    return {};
}

// Directory inspections use the same project-relative path field as a single file.
inline bool needsFile(const QString& id) { return inputs(id).needsFile(); }
inline bool needsOther(const QString& id) { return inputs(id).needsOther(); }

// For these operations other is inline JSON material, never a second assembly.
inline QString materialProducer(const QString& id) {
    if (id=="verify_managed_native_boundaries") return "inspect_managed_native_boundaries";
    if (id=="import_managed_reconstruction") return "inspect_managed_members";
    return {};
}
inline bool needsMaterial(const QString& id) { return !materialProducer(id).isEmpty(); }

inline QString label(const QString& id) {
    if (const auto* entry=officialEntry(id)) return entry->label;
    for (const auto& view : all()) if (view.id==id) return view.label;
    return {};
}
inline bool needsDirectory(const QString& id) {
    return id=="inspect_desktop_application" || id=="inspect_oci_image_layout";
}
} // namespace ReaViews
