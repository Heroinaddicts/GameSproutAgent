#pragma once

#include <QList>
#include <QString>
#include <QStringView>

// The workbench, MCP declaration and receipts use the same public view IDs.
// A catalog entry is metadata only. It never supplies executable code.
namespace ReaViews {
struct Entry { QString id, label, group, description; };

inline const QList<Entry>& all() {
    static const QList<Entry> entries{
        {"overview","概览","通用","文件格式、架构、大小、SHA-256 和节名"},
        {"strings","字符串","通用","筛选可打印的 ASCII 文本（至少 4 个字符）"},
        {"imports","导入","原生文件","PE、ELF 依赖库和导入项"},
        {"exports","导出","原生文件","PE、ELF 导出名与序号"},
        {"sections","节表","原生文件","PE、ELF、Mach-O 节名、偏移和大小"},
        {"pe_resources","PE 资源","原生文件","查看 PE 资源目录，不提取内容"},
        {"elf_notes","ELF 注记","原生文件","查看 ELF GNU Build ID"},
        {"assembly","程序集",".NET","查看托管程序集和模块信息"},
        {"types","类型",".NET","按名称查找类型及成员数量"},
        {"references","引用",".NET","查看引用的程序集和版本"},
        {"fields","字段",".NET","按类型和字段名筛选声明"},
        {"resources","托管资源",".NET","查看清单资源名称，不提取内容"},
        {"il",".NET IL",".NET","按方法名筛选，再用 method 标识查看指令"},
        {"compare","公开 API 对比",".NET","对比 path 旧版与 other 新版的公开类型和方法签名"},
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
        {"inspect_managed_native_boundaries","程序集原生接口",".NET","统计托管程序集中的原生接口声明"},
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
        {"inspect_pe_imports","PE 导入表","原生文件","依赖的库和导入名"},
        {"inspect_native_exports","导出表","原生文件","查看已发布的 PE、ELF 导出名"},
        {"inspect_pe_resources","PE 资源清单","原生文件","统计资源项，显示类型、语言和大小"},
        {"inspect_pe_certificates","PE 证书目录","原生文件","核对证书表条目数量，不判定签名是否可信"},
        {"inspect_elf_notes","ELF 注记清单","原生文件","查看注记数量和 GNU Build ID"},
        {"inspect_elf_dependencies","ELF 依赖清单","原生文件","查看 ELF 架构和动态库依赖"},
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

inline QString label(const QString& id) {
    if (const auto* entry=officialEntry(id)) return entry->label;
    for (const auto& view : all()) if (view.id==id) return view.label;
    return {};
}
inline bool needsDirectory(const QString& id) {
    return id=="inspect_desktop_application" || id=="inspect_oci_image_layout";
}
} // namespace ReaViews
