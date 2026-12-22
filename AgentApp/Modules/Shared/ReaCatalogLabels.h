#pragma once

#include "../Interface/ReaViews.h"
#include "ReaGuidance.h"
#include <QHash>
#include <QStringList>

// Presentation only. Discovering a tool or a family does not authorize it.
namespace ReaCatalogLabels {
struct Label {
    QString group, title, description, scope;
    QString channel = QStringLiteral("index");
};

// Hard constraints from the pinned REA 7.1 provider contracts only. Input
// format, provider family and the presence of an SDK do not imply a host.
enum class Host { Any, Mac, Windows, Linux, LinuxX64, MacLinux, MacWindows, LinuxWindows };

inline Host requiredHost(const QString& id) {
    static const QHash<QString,Host> hosts{
#define REA_HOST(id, host) {QStringLiteral(#id),Host::host},
#include "ReaHosts.def"
#undef REA_HOST
    };
    return hosts.value(id,Host::Any);
}

inline bool hostSupported(const QString& id) {
    const auto host = requiredHost(id);
    if (host==Host::Any) return true;
#if defined(Q_OS_WIN)
    return host==Host::Windows || host==Host::MacWindows || host==Host::LinuxWindows;
#elif defined(Q_OS_MACOS)
    return host==Host::Mac || host==Host::MacLinux || host==Host::MacWindows;
#elif defined(Q_OS_LINUX)
#if defined(Q_PROCESSOR_X86_64)
    if (host==Host::LinuxX64) return true;
#endif
    return host==Host::Linux || host==Host::MacLinux || host==Host::LinuxWindows;
#else
    return false;
#endif
}

inline QString hostName(Host host) {
    switch (host) {
    case Host::Mac: return QStringLiteral("macOS");
    case Host::Windows: return QStringLiteral("Windows");
    case Host::Linux: return QStringLiteral("Linux");
    case Host::LinuxX64: return QStringLiteral("Linux x64");
    case Host::MacLinux: return QStringLiteral("macOS 或 Linux");
    case Host::MacWindows: return QStringLiteral("macOS 或 Windows");
    case Host::LinuxWindows: return QStringLiteral("Linux 或 Windows");
    case Host::Any: return {};
    }
    return {};
}

// A second input may supply supporting material rather than another build.
// Only the tool module reads that material and checks its provenance.
struct ManagedInput {
    QString name, format, result;
};

inline const ManagedInput* managedInput(const QString& id) {
    if (!ReaViews::needsMaterial(id)) return nullptr;
    if (id=="verify_managed_native_boundaries") {
        static const ManagedInput observations{
            "原生观察资料","请提供 UTF-8 JSON（不超过 4 MiB），native_observations 数组中每项须为完整的 REA 原生观察证据。",
            "互操作声明核验结论"
        };
        return &observations;
    }
    if (id=="import_managed_reconstruction") {
        static const ManagedInput reconstruction{
            "重建资料","请提供 UTF-8 JSON（不超过 4 MiB），包含 decompiler 和 methods，方法标识应与当前程序集匹配。",
            "重建结果（仅为推断）"
        };
        return &reconstruction;
    }
    return nullptr;
}

inline QString inputLabel(const QString& id) {
    if (!ReaViews::needsFile(id)) return QStringLiteral("无需文件");
    if (ReaViews::needsMaterial(id)) return QStringLiteral("程序集 + JSON 资料");
    if (ReaViews::needsOther(id)) return QStringLiteral("双文件对比");
    if (ReaViews::needsDirectory(id)) return QStringLiteral("项目子目录");
    return QStringLiteral("单文件");
}

inline bool guidance(const QString& id) {
    return ReaGuidance::find(id)!=nullptr;
}

inline Label catalogEntry(const QString& family, const QString& id) {
    if (const auto* guide=ReaGuidance::find(id))
        return {"使用指南",guide->title,guide->description,QStringLiteral("会话原生 MCP（需服务就绪）"),"native-mcp"};
    if (const auto* tool = ReaViews::officialEntry(id)) {
        auto detail = tool->description;
        if (const auto* material=managedInput(id))
            detail = material->name+QStringLiteral(" · ")+material->result;
        else if (id=="inspect_analysis_view")
            detail = QStringLiteral("按文件类型选择分析内容，分页查看条目。部分内容支持按精确名称查找。");
        return {tool->group, tool->label, detail, QStringLiteral("本地可调用 · ")+inputLabel(id),"preview"};
    }

    // These describe the integration boundary, not the installation state of
    // third-party software. A registered operation always takes precedence.
    const auto backend = QStringLiteral("仅索引 · 需要外部后端");
    const auto context = QStringLiteral("仅索引 · 需要原生分析上下文");
    const auto restricted = QStringLiteral("仅索引 · 未开放此权限");
    const auto unbound = QStringLiteral("仅索引 · 尚未适配");
    const auto worker = QStringLiteral("仅索引 · 需要独立处理进程");
    const auto build = QStringLiteral("仅索引 · 需匹配构建产物和版本");
    const auto debugger = QStringLiteral("仅索引 · 需要调试器会话");
    // Skills expose a reviewed workflow, not a callable REA method. A helper
    // invoked inside that workflow does not become an independent entry.
#if defined(Q_OS_WIN)
    const auto web=QStringLiteral("仅工程技能 · web-engineering");
    const auto asset=QStringLiteral("仅工程技能 · asset-engineering");
    const auto managed=QStringLiteral("仅工程技能 · dotnet-engineering");
    static const QHash<QString,Label> skills{
        {"inspect_wasm_artifact",{"文件与软件包","WebAssembly 校验","使用配套 WABT 离线核对模块和接口，不运行模块。",web,"skill"}},
        {"compare_wasm_interfaces",{"文件与软件包","WebAssembly 接口对比","对比两份已核实的模块导入、导出声明。",web,"skill"}},
        {"analyze_javascript_application",{"Web 工程","脚本工程结构","仅解析明确选择的本地脚本及工程资料。",web,"skill"}},
        {"compare_application_versions",{"Web 工程","工程版本对比","比较本地工程静态分析结果。",web,"skill"}},
        {"compare_source_to_bundle",{"Web 工程","源码与构建产物","核对本地源码清单与构建产物。",web,"skill"}},
        {"compare_javascript_export_shapes",{"Web 工程","脚本导出对比","比较静态导出声明，不执行脚本。",web,"skill"}},
        {"trace_web_source_location",{"Web 工程","来源位置","需要已有脚本清单、文件及本地映射表。",web,"skill"}},
        {"trace_web_module_imports",{"Web 工程","离线模块导入","仅核对已有清单与本地模块。字面量解析需配套的隔离 Chromium，不连接用户浏览器。",web,"skill"}},
        {"compare_web_captures",{"浏览器","对比已有记录","仅核对两份获授权的本地记录，不采集新内容。",web,"skill"}},
        {"inspect_apktool_client",{"Android 资源","Apktool 版本","只核对配套客户端版本。",asset,"skill"}},
        {"inspect_android_package",{"Android 应用","APK 声明","通过配套 JADX 和 JDK 统计本地 APK 声明，不运行应用。",asset,"skill"}},
        {"decode_interface_builder",{"文件与软件包","界面资源","读取本地应用包的界面资源快照，只统计文档、对象和连接。",asset,"skill"}},
        {"inspect_sqlite_database",{"文件与软件包","SQLite 结构","仅统计独立数据库副本的结构，不查询数据行。",asset,"skill"}},
        {"get_evidence_bundle",{"分析会话","收集证据包","仅从本次静态检查取得证据包。",managed,"skill"}},
        {"compare_bundles",{"分析会话","比较证据包","比较两份项目内的证据包。",managed,"skill"}},
        {"list_unknowns",{"分析会话","未决事项","列出所选证据包内的未决项。",managed,"skill"}},
        {"verify_unknown_resolution",{"分析会话","核对未决事项","需要证据包和其中的事项标识。",managed,"skill"}},
        {"build_reconstruction_obligation_ledger",{"应用与工作流","重建事项","根据已核对的工程证据整理候选事项。",managed,"skill"}},
        {"evaluate_reconstruction_coverage",{"应用与工作流","重建覆盖","根据已有证据和审阅资料评估覆盖范围。",managed,"skill"}},
        {"verify_reconstruction",{"分析会话","重建核对","需要已冻结的要求和本包内的真实证据。",managed,"skill"}},
        {"analyze_function",{"原生分析","互操作声明核对","仅限已声明的互操作入口，由配套静态核对流程使用。",managed,"skill"}}
    };
    if (const auto match=skills.constFind(id); match!=skills.cend()) return match.value();
#endif
    static const QHash<QString,Label> exceptions{
        {"inspect_with_objdump",{"原生文件","外部文件检查","工作台未接入外部 objdump 程序。",backend}},
        {"inspect_packet_fields",{"文件与软件包","协议字段目录","查询协议和字段定义需要外部 TShark 后端。",backend}},
        {"inspect_packet_capture",{"文件与软件包","网络记录","读取记录需要外部 TShark 后端。",backend}},
        {"inspect_signal_decoders",{"文件与软件包","信号解码器","需要 sigrok 外部解码后端。",backend}},
        {"decode_signal_recording",{"文件与软件包","信号记录","工作台未接入外部信号解码后端。",backend}},
        {"inspect_plist",{"原生文件","属性列表","需要 plutil 和已打开的应用资源或二进制分析会话。",context}},
        {"inspect_asset_catalog",{"文件与软件包","资源目录","需要 assetutil 和已打开的 Apple 应用包。",context}},
        {"decode_interface_builder",{"文件与软件包","界面资源","需要已打开的 Apple 应用包及界面资源。",context}},
        {"inspect_keyed_archive",{"文件与软件包","归档资源","需要已打开的 Apple 应用包及归档资源。",context}},
        {"trace_dylib_resolution",{"文件与软件包","动态库关联","需要原生会话中的 Mach-O 文件或应用包。",context}},
        {"inspect_sqlite_database",{"文件与软件包","SQLite 数据库","当前未授权访问数据库及关联日志。",restricted}},
        {"inspect_ntfs_journal",{"应用与工作流","NTFS 日志","涉及同卷文件表及文件系统日志，工作台未开放此类数据读取。",restricted}},
        {"update_analysis_settings",{"应用与工作流","更改运行参数","工作台仅支持只读查询，不能修改 REA 运行参数。",restricted}}
    };
    if (const auto match=exceptions.constFind(id); match!=exceptions.cend()) return match.value();
    struct Family { QString name, description, scope; };
    static const QHash<QString,Family> families{
        {"adb",{"Android 设备","工作台不连接或操作设备。",restricted}},
        {"android",{"Android 应用","需要外部 JADX 分析服务与 Java 运行环境，工作台未接入。",backend}},
        {"apktool",{"Android 资源","依赖外部 Apktool 后端，当前未接入。",backend}},
        {"application",{"应用与工作流","需要已有分析记录、对比材料或已核实的应用结构。",context}},
        {"artifact",{"文件与软件包","当前未适配此类文件的输入和结果。",unbound}},
        {"browser",{"浏览器","工作台不连接浏览器或采集浏览会话。",restricted}},
        {"direct",{"原生文档","需要分析器打开的文档及其当前状态。",context}},
        {"electron",{"Electron 应用","需要连接运行中的 Electron 应用，工作台不连接应用进程。",restricted}},
        {"enhanced",{"原生分析","依赖原生分析器维护的文档或分析结果。",context}},
        {"firmware",{"固件文件","依赖外部固件分析后端，当前未接入。",backend}},
        {"flutter",{"Flutter 应用","该查询需要特定的 Flutter 构建产物及受支持的 Dart 快照版本，当前未开放。",build}},
        {"frida",{"进程操作","工作台不连接进程或控制设备。",restricted}},
        {"javascript-runtime",{"JavaScript 运行环境","工作台不连接运行中的脚本环境。",restricted}},
        {"jeb",{"JEB 工程","依赖外部 JEB 后端，当前未接入。",backend}},
        {"managed",{".NET 托管代码","需要已生成的分析记录及配套的结构化核对材料。",context}},
        {"native",{"原生文件","当前未适配此类文件的输入和结果。",unbound}},
        {"pcap",{"网络记录","依赖外部数据包分析后端，当前未接入。",backend}},
        {"session",{"分析会话","工作台不管理独立的 REA 分析会话或记录。",context}},
        {"uefi",{"UEFI 文件","解析压缩区段可能需独立解压进程，工作台未开放该权限。",worker}}
    };
    const auto group = families.constFind(family);
    if (group==families.cend()) return {QStringLiteral("其他"),{},QStringLiteral("此操作尚未适配。"),unbound};

    // Mixed families have different prerequisites. Match complete catalog IDs,
    // never infer a capability or a dependency from a verb in the name.
    struct Rule { QString scope, description; QStringList ids; };
    static const Rule rules[] = {
        {restricted,"需要访问运行中的进程或窗口。工作台不连接、采样或控制应用。",{
            "observe_native_ui","capture_native_ui_scenario","sample_windows_process","observe_native_calls",
            "capture_process_scenario","capture_electron_scenario"}},
        {restricted,"需要控制构建主机或记录其操作，工作台未开放主机控制与采集权限。",{
            "start_build_computer","act_on_build_computer","start_build_capture","mark_build_checkpoint",
            "stop_build_capture","export_build_environment","check_build_task","record_build_consent","close_build_computer"}},
        {restricted,"需要运行构建任务并调用模型，本地只读预览不执行任务或发起模型请求。",{
            "measure_build_task"}},
        {debugger,"依赖外部 GDB 或 Rizin 调试器，工作台不启动、连接或管理调试会话。",{
            "start_gdb_session","gdb_console","gdb_session_status","close_gdb_session",
            "start_rizin_debug_session","rizin_debug_command","rizin_debug_session_status","close_rizin_debug_session"}},
        {backend,"需要外部 Cutter 或 Rizin 后端，工作台未开放外部会话或命令执行。",{
            "execute_rizin_command","list_cutter_sessions","cutter_command"}},
        {backend,"需要配套命令行工具，工作台未接入此后端。",{
            "inspect_macho","inspect_signature","list_architectures","demangle_swift"}},
        {backend,"需要独立的文件解析后端，工作台未接入此后端。",{
            "inspect_binary_layout","inspect_recorded_crash","inspect_evm_interface"}},
        {backend,"需要外部规则引擎及独立规则文件，工作台未开放该入口。",{
            "inspect_yara_matches"}},
        {backend,"需要外部 ADB 客户端，工作台不探测本机设备工具。",{
            "inspect_adb_client"}},
        {backend,"需要已有脚本清单；字面量解析依赖离线浏览器后端。",{
            "trace_web_module_imports"}},
        {context,"需要已有采集记录、脚本清单或分析结果，单个项目文件不能提供这些材料。",{
            "compare_web_captures","reconcile_javascript_runtime","trace_web_source_location"}},
        {restricted,"需要写出文件或导出分析资料，超出工作台的只读预览范围。",{
            "export_web_scripts","export_environment_bundle","recover_javascript_sources","extract_artifact",
            "extract_uefi_firmware","export_evidence_bundle"}},
        {restricted,"工作台不创建、关闭或重置独立的 REA 分析会话，也不更改其中的记录。",{
            "open_binary","open_bundle_resources","close_binary","reset_investigation","import_evidence_bundle",
            "record_unknown","update_unknown"}},
        {restricted,"需要修改原生分析文档或标注，工作台未开放写入权限。",{
            "annotate_native_function","define_native_data_types","set_address_name","set_addresses_names",
            "set_bookmark","set_comment","set_inline_comment","unset_bookmark"}},
        {restricted,"涉及可能包含私密内容的记录或持久化配置，当前未开放此类数据读取。",{
            "inspect_web_network_capture","inspect_esp_nvs","inspect_uefi_nvram"}},
        {restricted,"该检查超出当前授权的文件结构与编译质量预览范围。",{
            "audit_release_exposure"}},
        {worker,"静态解析依赖单独的 JavaScript 分析进程，工作台未开放该进程权限。",{
            "analyze_javascript_application"}},
        {restricted,"还需指定目标架构和基址，超出工作台普通文件声明查询的范围。",{
            "inspect_firmware_vector_table","inspect_firmware_mmio"}}
    };
    for (const auto& rule : rules)
        if (rule.ids.contains(id)) return {group->name,{},rule.description,rule.scope};
    return {group->name,{},group->description,group->scope};
}

inline Label describe(const QString& family, const QString& id) {
    auto label=catalogEntry(family,id);
    if (!hostSupported(id)) {
        label.channel=QStringLiteral("index");
        label.scope=QStringLiteral("平台不支持 · 需要 ")+hostName(requiredHost(id));
    }
    return label;
}

inline QString searchText(const QString& family, const QString& id) {
    const auto row = describe(family,id);
    auto text = row.group+" "+row.title+" "+row.description+" "+row.scope;
    if (const auto* material=managedInput(id))
        text += " "+material->name+" "+material->format;
    if (id=="inspect_analysis_view")
        for (const auto& c : ReaViews::collections())
            text += " "+c.label+" "+c.fileType+" "+c.selector;
    return text;
}
} // namespace ReaCatalogLabels
