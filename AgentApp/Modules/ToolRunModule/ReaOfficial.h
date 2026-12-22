#pragma once

#include "ReaViews.h"
#include "ReaCoreProjection.h"
#include "ReaManagedProjection.h"
#include "ReaManagedMaterial.h"
#include "ReaMetadataProjection.h"
#include "ReaDeclarationProjection.h"
#include "ReaFormatProjection.h"
#include "ReaAnalysisView.h"
#include "ReaInput.h"
#include "ToolProcess.h"
#include <QMap>
#include <QSet>

#include <QCryptographicHash>
#include <QScopeGuard>
#include <QJsonDocument>
#include <QProcess>
#include <functional>

namespace ReaOfficial {
struct Result { QString code; QJsonObject page; ToolProcess::Budget budget{}; };

inline QString message(const QString& code) {
    if (code=="MATERIAL_LIMIT") return QStringLiteral("原生证据超出本次核对的资源上限。请减少每份资料的导出项数，保留每条完整记录。");
    if (code=="INVALID_MATERIAL") return QStringLiteral("请检查 UTF-8 JSON 资料。提供完整的 REA 证据或与当前程序集对应的重建记录，不能指定来源或留存引用。");
    if (code=="INVALID_DIRECTORY") return QStringLiteral("请选择项目内包含文件的程序或镜像子目录。");
    if (code=="DIRECTORY_LIMIT") return QStringLiteral("目录超过分析上限。请选择更小的子目录，最多 512 项、16 层、32 MiB，快照限时 15 秒。");
    if (code=="OUT_OF_SCOPE") return QStringLiteral("所选目录含受限文件、链接或越界项目，未运行分析。");
    if (code=="UNREADABLE") return QStringLiteral("无法完整读取目录，请检查所选目录和其中的文件。");
    if (code=="VERSION_CHANGED") return QStringLiteral("生成快照时文件已变化，请在构建结束后重试。");
    if (code=="PROCESS_STOP_FAILED") return QStringLiteral("未能确认 REA 进程树已停止，已保留临时区。");
    if (code=="REA_START_FAILED") return QStringLiteral("无法启动配套的 REA 服务，请检查本地运行时。");
    if (code=="REA_TIMEOUT") return QStringLiteral("本地官方工具超过 25 秒，已停止。");
    if (code=="REA_OUTPUT_LIMIT") return QStringLiteral("官方工具返回过大，已停止。可改用本地概览。");
    if (code=="REA_INPUT_FAILED") return QStringLiteral("未能准备或传送文件快照。");
    if (code=="REA_PROCESS_FAILED") return QStringLiteral("本地 REA 服务提前退出，请检查文件大小和运行时。");
    if (code=="REA_INVALID_RESULT") return QStringLiteral("官方工具返回与请求、文件摘要或版本不符，未展示结果。");
    if (code=="UNSUPPORTED_FORMAT") return QStringLiteral("文件与所选官方工具不匹配，请先查看文件概览。");
    if (code=="CAPABILITY_UNAVAILABLE") return QStringLiteral("本机未安装所需的 REA 后端。");
    if (code=="COLLECTION_UNAVAILABLE") return QStringLiteral("该文件未记录所选集合，无法核实其中的条目。");
    if (code=="PARSE_LIMIT") return QStringLiteral("文件结构超过官方工具解析上限。");
    return QStringLiteral("官方工具无法解析此文件，请检查格式与完整性。");
}

inline bool mobileGraph(const QString& id) {
    return id=="project_android_application_graph" || id=="project_apple_application_graph" ||
           id=="project_harmony_application_graph";
}

inline bool needsApkCopy(const QString& id) {
    return id=="identify_flutter_build" || id=="inspect_dart_aot";
}

// REA determines the package family from the snapshot suffix. Never rename
// an arbitrary ZIP to a requested platform, or copy an untrusted file name.
inline QString mobileSuffix(const QString& id,const QString& path) {
    const auto suffix=QFileInfo(path).suffix().toLower();
    if (id=="project_android_application_graph" && suffix=="apk") return suffix;
    if (id=="project_apple_application_graph" && (suffix=="ipa" || suffix=="zip")) return suffix;
    if (id=="project_harmony_application_graph" && (suffix=="hap" || suffix=="hsp" || suffix=="app")) return suffix;
    return {};
}

inline QStringList graphRows(const QString& id,const QJsonObject& result) {
    QStringList rows;
    if (mobileGraph(id)) {
        const auto groups=result.value("components").toObject();
        if (result.value("root_format").toString().isEmpty() || groups.isEmpty() ||
            !result.value("runtime_families").isArray() || !result.value("unavailable_components").isArray()) return {};
        rows << QStringLiteral("%1 · 静态应用图").arg(declaration(result.value("root_format")).toUpper());
        qsizetype total=0;
        for (auto it=groups.constBegin();it!=groups.constEnd();++it) {
            if (!it.value().isArray()) return {};
            total+=it.value().toArray().size();
        }
        rows << "components="+QString::number(total);
        for (const auto& key : QStringList{"manifests","bundle_metadata","resources","frameworks","executables",
                                           "native_libraries","dex","bytecode","jvm_classes","javascript","signing"}) {
            if (groups.contains(key)) rows << key+"="+QString::number(groups.value(key).toArray().size());
        }
        for (const auto& key : QStringList{"unavailable_components","application_roots","bundles",
                                            "app_pack_children","unclassified_components"}) {
            if (result.contains(key)) {
                if (!result.value(key).isArray()) return {};
                rows << key+"="+QString::number(result.value(key).toArray().size());
            }
        }
        for (const auto& family : result.value("runtime_families").toArray())
            rows << QStringLiteral("运行时线索 · ")+declaration(family);
        return rows;
    }
    if (id!="project_managed_application_graph") return {};
    const auto counts=result.value("summary").toObject();
    const auto graph=result.value("graph").toObject();
    const auto nodes=graph.value("nodes").toArray(),edges=graph.value("edges").toArray();
    if (nodes.isEmpty() || !graph.value("edges").isArray() ||
        counts.value("graph_nodes").toInt(-1)!=nodes.size() || counts.value("graph_edges").toInt(-1)!=edges.size())
        return {};
    rows << QStringLiteral(".NET · 静态应用图");
    for (const auto& key : QStringList{"graph_nodes","graph_edges","types","methods","fields","calls","field_accesses"}) {
        const int count=counts.value(key).toInt(-1);
        if (count<0) return {};
        rows << key+"="+QString::number(count);
    }
    QMap<QString,QString> labels;
    for (const auto& value : nodes) {
        const auto node=value.toObject();
        const auto key=node.value("node_id").toString();
        const auto facts=node.value("observations").toArray();
        if (key.isEmpty() || labels.contains(key) || facts.isEmpty()) return {};
        const auto label=declaration(facts.first().toObject().value("label"));
        labels.insert(key,label);
        rows << declaration(node.value("kind"))+" · "+label;
    }
    for (const auto& value : edges) {
        const auto edge=value.toObject();
        const auto from=labels.value(edge.value("source_node_id").toString());
        const auto to=labels.value(edge.value("target_node_id").toString());
        if (from.isEmpty() || to.isEmpty()) return {};
        rows << from+" → "+to+" · "+declaration(edge.value("relation"));
    }
    return rows;
}

inline QString inputTool(const QString& id,const QString& query) {
    if (const auto producer=ReaViews::materialProducer(id); !producer.isEmpty()) return producer;
    if (id=="inspect_analysis_view") {
        const auto* c=selection(query);
        return c ? c->producer : QString{};
    }
    if (id=="project_managed_application_graph") return "inspect_managed_members";
    if (mobileGraph(id)) return "inspect_artifact";
    if (id=="compare_artifacts") return "inspect_artifact";
    if (id=="compare_managed_members") return "inspect_managed_members";
    return id;
}

// An entry determines its entire request, including size bounds. Neither a
// project file nor a caller can supply file access options or retained references.
inline QJsonObject fileArguments(const QString& id,const QString& path) {
    QJsonObject args{{"path",path}};
    if (id=="inspect_managed_artifact" || id=="inspect_managed_members" || id=="inventory_managed_features") {
        args["detail"]="summary";
        args["max_snapshot_bytes"]=ReaInput::MaxBytes;
        args["max_metadata_representation_bytes"]=16777216;
        if (id=="inventory_managed_features") {
            args["max_entries"]=4096;
            args["max_text_bytes"]=262144;
        }
    } else if (id=="inspect_nuget_nupkg" || id=="inspect_vsix_package") {
        args["detail"]="summary";
        args["max_file_bytes"]=ReaInput::MaxBytes;
        args["max_entries"]=4096;
        if (id=="inspect_nuget_nupkg") args["max_nuspec_bytes"]=262144;
        else {
            args["max_manifest_bytes"]=262144;
            args["max_member_bytes"]=1;
        }
    } else if (id=="inspect_go_binary") {
        args["detail"]="summary";
        args["max_input_bytes"]=33554432;
        args["max_build_info_bytes"]=262144;
        args["max_header_search_bytes"]=33554432;
        args["max_structure_bytes"]=8388608;
        args["include_string_literals"]=false;
    } else if (id=="inspect_managed_native_boundaries" || id=="recover_protobuf_descriptors") {
        args["max_snapshot_bytes"]=ReaInput::MaxBytes;
        args["max_metadata_representation_bytes"]=16777216;
        if (id=="recover_protobuf_descriptors") {
            args["detail"]="summary";
            args["max_descriptor_bytes"]=1048576;
            args["max_descriptor_depth"]=32;
        }
    } else if (id=="inspect_uniffi_library") {
        args["detail"]="summary";
        args["max_structure_bytes"]=8388608;
        args["max_file_bytes"]=ReaInput::MaxBytes;
        args["max_entries"]=4096;
        args["max_text_bytes"]=262144;
    } else if (id=="inspect_v8_code_cache") {
        args["max_file_bytes"]=ReaInput::MaxBytes;
        args["min_string_bytes"]=256;
        args["max_strings"]=64;
    } else if (id=="inspect_model_artifact") {
        args["hash"]="full";
        args["view"]=QJsonObject{{"collection","tensors"},{"fields",QJsonArray{"index","shape"}},{"limit",128}};
    } else if (id=="inspect_deb_package" || id=="inspect_labview_artifact" || id=="inspect_devicetree") {
        args["detail"]="summary";
    } else if (id=="inspect_evtx_archive" || id=="inspect_playwright_trace" || id=="inspect_byte_entropy") {
        args["detail"]="summary";
        if (id=="inspect_evtx_archive") args["max_file_bytes"]=ReaInput::MaxBytes;
    } else if (id=="inspect_windows_shortcut") {
        args["max_file_bytes"]=16*1024*1024;
    } else if (needsApkCopy(id)) {
        args["apk_limits"]=QJsonObject{{"apk_bytes",ReaInput::MaxBytes},{"metadata_read_bytes",8*1024*1024},
            {"library_bytes",ReaInput::MaxBytes},{"extraction_bytes",2*ReaInput::MaxBytes},
            {"abi_count",16},{"library_path_bytes",1024},{"snapshot_hash_candidates",64}};
        if (id=="inspect_dart_aot") {
            args["detail"]="summary";
            args["pool_policy"]=QJsonObject{{"uri_limit",1},{"token_limit",1},{"run_bytes",128},{"token_bytes",128}};
        }
    } else if (id=="inspect_firmware_architecture_candidates") {
        args["max_file_bytes"]=ReaInput::MaxBytes;
    } else if (id=="inspect_kernel_module" || id=="inspect_kernel_build_config") {
        args["max_file_bytes"]=ReaInput::MaxBytes;
        if (id=="inspect_kernel_build_config") {
            args["limit"]=1;
            args["max_payload_bytes"]=ReaInput::MaxBytes;
        }
    } else if (id=="inspect_pe_load_config" || id=="inspect_pe_overlay" || id=="inspect_binary_hardening" ||
               id=="inspect_native_initializers" || id=="identify_native_toolchain" ||
               id=="inspect_elf_unwind_ranges" || id=="inspect_pe_unwind_ranges" || id=="inspect_macho_function_starts") {
        args["max_file_bytes"]=ReaInput::MaxBytes;
        if (id=="inspect_native_initializers" || id=="inspect_elf_unwind_ranges" ||
            id=="inspect_pe_unwind_ranges" || id=="inspect_macho_function_starts") args["limit"]=1;
    }
    return args;
}

// One request, one local server. Nothing is persisted between calls. Read only
// the bundled package and this call's fixed-name copies, never the live tree.
class Session final {
    // Keep the child directory pinned until the server and its handles close.
    // The enclosing Scratch owns cleanup, including cancellation and failed starts.
    std::unique_ptr<ProjectFileAccess::Directory> apkPin;
    QString apkOperation;
    QProcess child;
    const ToolProcess::Trace& trace;
    ToolProcess::Budget budget;
    ToolProcess::Outcome fault = ToolProcess::Outcome::Failed;
    const std::function<bool()> stopped;
    QByteArray buffer;
    qsizetype received=0,diagnostics=0;
    int sequence=0;
    QString error;

    // Include result validation in the RPC outcome. A well-formed envelope
    // alone does not prove the subject or a comparison's input identities.
    struct RequestPhase {
        Session& session;
        ToolProcess::Phase phase;
        explicit RequestPhase(Session& owner,const char* name="rea_call")
            : session(owner),phase(owner.trace,name,owner.budget) {}
        ~RequestPhase() { phase.finish(session.fault); }
        bool complete() {
            if (!session.active()) return false;
            if (phase.finish()==ToolProcess::Outcome::End) return true;
            session.fail("REA_TIMEOUT");
            return false;
        }
    };

    QJsonObject fail(const QString& code) {
        if (error.isEmpty()) error=code;
        return {};
    }
    bool active() {
        if (!error.isEmpty()) return false;
        if (stopped()) {
            fault=ToolProcess::Outcome::Cancelled;
            fail("CANCELLED");
        } else if (budget.deadline.hasExpired()) {
            fault=ToolProcess::Outcome::Timeout;
            fail("REA_TIMEOUT");
        }
        return error.isEmpty();
    }
    QJsonObject rpc(const QString& method,const QJsonObject& params,bool notify=false) {
        if (!active()) return {};
        QJsonObject request{{"jsonrpc","2.0"},{"method",method},{"params",params}};
        if (!notify) request["id"]=++sequence;
        const auto bytes=QJsonDocument(request).toJson(QJsonDocument::Compact)+'\n';
        if (child.write(bytes)!=bytes.size()) return fail("REA_INPUT_FAILED");
        if (notify) return {};
        qsizetype scanned=0;
        for (;;) {
            if (!active()) return {};
            const auto chunk=child.readAllStandardOutput();
            received+=chunk.size();
            diagnostics+=child.readAllStandardError().size();
            if (received>16*1024*1024 || diagnostics>64*1024) return fail("REA_OUTPUT_LIMIT");
            buffer+=chunk;
            const auto end=buffer.indexOf('\n',scanned);
            if (end<0) {
                if (child.state()==QProcess::NotRunning) return fail("REA_PROCESS_FAILED");
                scanned=buffer.size();
                child.waitForReadyRead(budget.slice(40));
                continue;
            }
            const auto reply=QJsonDocument::fromJson(QByteArray::fromRawData(buffer.constData(),end)).object();
            if (!active()) return {};
            buffer.remove(0,end+1);
            scanned=0;
            if (reply["jsonrpc"]!="2.0") return fail("REA_INVALID_RESULT");
            if (!reply.contains("id") && reply["method"].toString().startsWith("notifications/")) continue;
            if (reply["id"].toInt()!=sequence || reply.contains("error") || !reply["result"].isObject())
                return fail("REA_INVALID_RESULT");
            return reply["result"].toObject();
        }
    }
    QJsonObject invoke(const QString& id,const QJsonObject& arguments) {
        if (!ReaViews::officialEntry(id) || (apkPin ? id!=apkOperation : needsApkCopy(id)))
            return fail("REA_INVALID_RESULT");
        const auto result=rpc("tools/call",{{"name",id},{"arguments",arguments}});
        if (result["isError"].toBool()) {
            const auto content=result["content"].toArray();
            if (content.isEmpty()) return fail("PARSE_FAILED");
            const auto text=content.at(0).toObject()["text"].toString();
            const auto code=QJsonDocument::fromJson(text.toUtf8()).object()["error"].toObject()["code"].toString();
            if (id=="verify_managed_native_boundaries" && code=="resource_constraint") return fail("MATERIAL_LIMIT");
            if (code=="unsupported_target" || code=="unsupported_format") return fail("UNSUPPORTED_FORMAT");
            if (code=="capability_unavailable" || code=="backend_unavailable") return fail("CAPABILITY_UNAVAILABLE");
            if (code.contains("limit") || code.contains("budget")) return fail("PARSE_LIMIT");
            if (ReaViews::needsMaterial(id)) return fail("INVALID_MATERIAL");
            return fail("PARSE_FAILED");
        }
        const auto evidence=result["structuredContent"].toObject();
        if (id=="inspect_analysis_settings") return evidence;
        const auto data=evidence["normalized_result"].toObject();
        const auto operation=evidence["operation"].toString();
        if (evidence["evidence_format"].toInt()!=2 || data.isEmpty() ||
            (operation!=id && !(operation=="inspect_analysis_view" && data["parent_operation"]==id)))
            return fail("REA_INVALID_RESULT");
        return evidence;
    }

public:
    Session(std::function<bool()> stop,const ToolProcess::Trace& operation): trace(operation), stopped(std::move(stop)) {}
    ~Session() { ToolProcess::stop(child,trace,1500); }
    QString status() const { return error; }
    const ToolProcess::Budget& window() const { return budget; }
    bool start(const QString& node,const QString& package,const ToolProcess::Scratch& scratch,
               const QString& operation={}) {
        const auto temp=QDir::toNativeSeparators(scratch.path());
        auto env=scratch.environment(node);
        // A complete offline observation may itself exceed REA's default
        // 1,024 JSON members. Keep the 4 MiB document, heap and time caps.
        if (operation=="verify_managed_native_boundaries")
            env.insert("REA_MCP_MAX_INPUT_ELEMENTS","262144");
        QStringList args{"--permission","--allow-fs-read="+QDir::toNativeSeparators(package),"--allow-fs-read="+temp};
        if (needsApkCopy(operation)) {
            // FlutterBuildProvider creates and then deletes its own private copy.
            // Never grant write access to the caller's input, the read-only staged
            // file beside this directory, the package or the whole scratch root.
            const auto copy=scratch.filePath("provider");
            if (!scratch.current() || copy.contains('*') || !QDir().mkdir(copy)) {
                fail("REA_INPUT_FAILED");
                return false;
            }
            apkPin=std::make_unique<ProjectFileAccess::Directory>(copy);
            if (apkPin->resolved!=copy || ProjectFileAccess::isLink(QFileInfo(copy)) ||
                !QDir(copy).isEmpty(QDir::AllEntries|QDir::NoDotAndDotDot|QDir::Hidden|QDir::System)) {
                fail("REA_INPUT_FAILED");
                return false;
            }
            apkOperation=operation;
            const auto privateTemp=QDir::toNativeSeparators(copy);
            for (const auto key : {"TEMP","TMP","TMPDIR"}) env.insert(key,privateTemp);
            args << "--allow-fs-write="+privateTemp;
        }
        args << "--no-addons" << "--no-global-search-paths" << "--disallow-code-generation-from-strings"
             << "--max-old-space-size=192" << QDir(package).filePath("scripts/rea.mjs") << "mcp";
        child.setProcessEnvironment(env);
        child.setWorkingDirectory(scratch.path());
        // One absolute budget for startup, handshake and all tool calls,
        // including both input inspections and the final comparison.
        budget=ToolProcess::Budget(25000);
        const auto started=ToolProcess::start(child,node,args,stopped,trace,"rea_start",2000);
        if (started!=ToolProcess::Outcome::End) {
            fail(started==ToolProcess::Outcome::Cancelled ? "CANCELLED" : "REA_START_FAILED");
            return false;
        }
        RequestPhase phase(*this,"rea_initialize");
        const auto hello=rpc("initialize",{{"protocolVersion","2025-06-18"},{"capabilities",QJsonObject{}},
            {"clientInfo",QJsonObject{{"name","AgentApp"},{"version","1.0"}}}});
        const auto server=hello["serverInfo"].toObject();
        if (hello["protocolVersion"]!="2025-06-18" || server["name"]!="rea" || server["version"]!="7.1.0") {
            fail("REA_INVALID_RESULT");
            return false;
        }
        rpc("notifications/initialized",{},true);
        return phase.complete();
    }
    QJsonObject inspect(const QString& id,const QString& path,const QString& sha,bool retained=false) {
        RequestPhase phase(*this);
        auto args=fileArguments(id,path);
        if (retained) {
            args.remove("view");
            args["detail"]="summary";
        }
        const auto evidence=invoke(id,args);
        const auto identity=evidence["subject"].toObject()["identity"].toObject();
        if (identity["kind"]!="file" || identity["sha256"]!=sha) return fail("REA_INVALID_RESULT");
        if (apkPin) {
            const auto data=evidence.value("normalized_result").toObject();
            const bool summary=id=="inspect_dart_aot";
            const auto report=summary ? data.value("summary").toObject() : data;
            if (report.value("target").toObject().value("sha256")!=sha ||
                (summary && (data.value("kind")!="summary" || data.value("parent_operation")!=id ||
                    data.value("artifact").toObject().value("sha256")!=sha))) return fail("REA_INVALID_RESULT");
        }
        if (retained) {
            const auto data=evidence["normalized_result"].toObject();
            const auto digest=data["parent_digest"].toString();
            static const QRegularExpression valid(QStringLiteral(R"(\A[0-9a-f]{64}\z)"));
            if (evidence["operation"]!="inspect_analysis_view" || data["kind"]!="summary" ||
                data["parent_operation"]!=id || !valid.match(digest).hasMatch() || data["parent_evidence_id"]!="ev_"+digest ||
                data["artifact"].toObject()["sha256"]!=sha || !data["summary"].isObject()) return fail("REA_INVALID_RESULT");
        }
        return phase.complete() ? evidence : QJsonObject{};
    }

    // The only source is this server's own verified summary. Never accept
    // inline records, evidence files or references supplied by the client.
    QJsonObject project(const QString& id,const QJsonObject& source,const QString& sha,
                        const QJsonObject& request) {
        RequestPhase phase(*this);
        const auto parent=source.value("parent_evidence_id").toString();
        const QJsonObject reference{{"kind","retained-evidence"},{"evidence_id",parent}};
        const bool detail=id=="inspect_analysis_view";
        const auto* collection=detail ? selection(request.value("query").toString()) : nullptr;
        QJsonObject args;
        if (collection) args={{"source",reference},{"view",collection->view(request)}};
        else if (id=="project_managed_application_graph") args={{"managed_members",reference}};
        else if (mobileGraph(id)) args={{"inventory_evidence",QJsonArray{reference}}};
        else return fail("REA_INVALID_RESULT");
        const auto evidence=invoke(id,args);
        const auto identity=evidence.value("subject").toObject().value("identity").toObject();
        const auto params=evidence.value("parameters").toObject();
        const auto data=evidence.value("normalized_result").toObject();
        if (evidence.value("operation")!=id || identity.value("kind")!="file" ||
            identity.value("sha256")!=sha) return fail("REA_INVALID_RESULT");
        if (collection) {
            if (params.value("parent_evidence_id")!=parent || params.value("view")!=args.value("view") ||
                data.value("parent_evidence_id")!=parent || data.value("parent_digest")!=source.value("parent_digest") ||
                data.value("parent_operation")!=collection->producer || data.value("kind")!=collection->kind ||
                data.value("view")!=args.value("view") || data.value("artifact").toObject().value("sha256")!=sha)
                return fail("REA_INVALID_RESULT");
            if (data.value("coverage").toObject().value("status")=="unavailable") return fail("COLLECTION_UNAVAILABLE");
        } else if (mobileGraph(id)) {
            const auto manifest=source.value("summary").toObject().value("manifest").toObject();
            if (params.value("inventory_evidence_ids")!=QJsonArray{parent} ||
                data.value("source_evidence_ids")!=QJsonArray{parent} || data.value("root_sha256")!=sha ||
                manifest.value("root_sha256")!=sha || data.value("root_format")!=manifest.value("root_format"))
                return fail("REA_INVALID_RESULT");
        } else if (params.value("managed_members_evidence_id")!=parent ||
                   data.value("source_evidence")!=params || data.value("root_artifact_sha256")!=sha)
            return fail("REA_INVALID_RESULT");
        return phase.complete() ? data : QJsonObject{};
    }

    Material::Report managed(const QString& id,const QJsonObject& source,const QString& sha,QJsonObject input) {
        RequestPhase phase(*this);
        const auto invalid=[&] { fail("REA_INVALID_RESULT"); return Material::Report{}; };
        const bool verify=id=="verify_managed_native_boundaries";
        const auto data=source.value("normalized_result").toObject();
        const auto parent=(verify ? source.value("evidence_id") : data.value("parent_evidence_id")).toString();
        if (!ReaViews::needsMaterial(id) || !Material::validId(parent) ||
            (verify && source.value("operation")!=ReaViews::materialProducer(id)) ||
            data.value("artifact").toObject().value("sha256")!=sha) return invalid();
        input[verify ? "managed_boundaries" : "static_members"]=QJsonObject{
            {"kind","retained-evidence"},{"evidence_id",parent}};
        const auto evidence=invoke(id,input);
        if (evidence.value("operation")!=id) return invalid();
        const auto report=verify ? Material::verification(evidence,input,parent,sha)
                                 : Material::reconstruction(evidence,input,parent,sha);
        if (report.rows.isEmpty()) return invalid();
        return phase.complete() ? report : Material::Report{};
    }

    QStringList settings() {
        RequestPhase phase(*this);
        // A new server reports its own launch parameters. Do not describe
        // these as permissions, live worker telemetry or AgentApp settings.
        static const QMap<QString,QString> keys{
            {"artifact.member_count",QStringLiteral("归档成员数量")},
            {"bridge.max_request_bytes",QStringLiteral("请求大小")},
            {"bridge.max_reply_bytes",QStringLiteral("响应大小")},
            {"producer.output_bytes",QStringLiteral("工具输出")},
            {"delivery.agent_result_budget_bytes",QStringLiteral("发送给 Agent 的结果")}};
        const auto result=invoke("inspect_analysis_settings",{{"settings",QJsonArray::fromStringList(keys.keys())}});
        const auto settings=result.value("settings").toArray();
        const auto invalid=[&]() -> QStringList { fail("REA_INVALID_RESULT"); return {}; };
        if (result.value("scope")!="rea-runtime" || settings.size()!=keys.size()) return invalid();
        QStringList rows{QStringLiteral("运行参数 · 当前本地 REA 服务的启动值")};
        QSet<QString> seen;
        for (const auto& setting : settings) {
            const auto item=setting.toObject();
            const auto key=item.value("setting").toString();
            const auto value=item.value("launch_value").toInteger(-1);
            const bool count=key=="artifact.member_count";
            if (!keys.contains(key) || seen.contains(key) || value<0 ||
                item.value("unit")!=(count ? "count" : "bytes")) return invalid();
            seen.insert(key);
            rows << keys.value(key)+QStringLiteral("上限 ")+QString::number(value)+
                (count ? QStringLiteral(" 项") : QStringLiteral(" 字节"));
        }
        return phase.complete() ? rows : QStringList{};
    }

    QJsonObject inspectDirectory(const QString& id,const QString& path) {
        RequestPhase phase(*this);
        if (!ReaViews::needsDirectory(id)) return fail("REA_INVALID_RESULT");
        const bool desktop=id=="inspect_desktop_application";
        QJsonObject options{{"path",path},{"detail","summary"},{"max_entries",ReaInput::MaxEntries}};
        if (desktop) options["max_probe_bytes"]=8*1024*1024;
        else {
            options["include_env_values"]=false;
            options["max_blob_bytes"]=ReaInput::MaxBytes;
        }
        const auto evidence=invoke(id,options);
        const auto data=evidence.value("normalized_result").toObject();
        const auto summary=data.value("summary").toObject();
        const auto report=summary.value(desktop ? "root" : "artifact").toObject();
        const auto artifact=data.value("artifact").toObject();
        const auto sha=artifact.value("sha256").toString();
        const auto parent=data.value("parent_digest").toString();
        static const QRegularExpression digest(QStringLiteral(R"(\A[0-9a-f]{64}\z)"));
        // REA's own directory snapshot covers metadata or OCI descriptors.
        // It differs from the host digest of all copied bytes.
        if (data.value("kind")!="summary" || data.value("parent_operation")!=id ||
            !digest.match(sha).hasMatch() || !digest.match(parent).hasMatch() ||
            data.value("parent_evidence_id")!="ev_"+parent || report.value("snapshot_sha256")!=sha ||
            artifact.value("path")!=path || report.value("path")!=path) return fail("REA_INVALID_RESULT");
        return phase.complete() ? data : QJsonObject{};
    }

    QStringList comparePng(const QJsonObject& before,const QJsonObject& after) {
        RequestPhase phase(*this);
        const auto evidence=invoke("compare_web_screenshots",{{"before",before},{"after",after},{"channel_threshold",0}});
        const auto params=evidence.value("parameters").toObject();
        const auto data=evidence.value("normalized_result").toObject();
        const auto invalid=[&] { fail("REA_INVALID_RESULT"); return QStringList{}; };
        if (evidence.value("operation")!="compare_web_screenshots" ||
            params.value("before_artifact_sha256")!=before.value("sha256") ||
            params.value("after_artifact_sha256")!=after.value("sha256") ||
            params.value("channel_threshold").toInt(-1)!=0 || data.value("channel_threshold").toInt(-1)!=0)
            return invalid();
        const auto a=data.value("before").toObject(),b=data.value("after").toObject();
        const int w=a.value("width").toInt(),h=a.value("height").toInt();
        const int w2=b.value("width").toInt(),h2=b.value("height").toInt();
        if (qMin(qMin(w,h),qMin(w2,h2))<=0) return invalid();
        const auto status=data.value("status").toString();
        const auto count=data.value("compared_pixels").toInteger(-1);
        const auto changed=data.value("changed_pixels").toInteger(-1);
        QStringList rows{QStringLiteral("PNG · %1 × %2 → %3 × %4").arg(w).arg(h).arg(w2).arg(h2)};
        if (w!=w2 || h!=h2) {
            if (status!="dimension_mismatch" || count!=0 || !data.value("changed_pixels").isNull()) return invalid();
            rows << QStringLiteral("尺寸不同，未逐像素比较");
        } else {
            if (count!=qint64(w)*h || changed<0 || changed>count ||
                status!=(changed ? "different" : "identical")) return invalid();
            rows << "compared_pixels="+QString::number(count) << "changed_pixels="+QString::number(changed);
        }
        return phase.complete() ? rows : QStringList{};
    }

    QJsonObject compare(const QString& id,const QJsonObject& left,const QJsonObject& right) {
        RequestPhase phase(*this);
        const bool members=id=="compare_managed_members";
        if (!members && id!="compare_artifacts") return fail("REA_INVALID_RESULT");
        const auto ref=[&](const QJsonObject& evidence) {
            return (members ? evidence["normalized_result"].toObject()["parent_evidence_id"]
                            : evidence["evidence_id"]).toString();
        };
        const auto lhs=ref(left),rhs=ref(right);
        static const QRegularExpression valid(QStringLiteral(R"(\Aev_[0-9a-f]{64}\z)"));
        if (!valid.match(lhs).hasMatch() || !valid.match(rhs).hasMatch()) return fail("REA_INVALID_RESULT");
        const auto evidence=invoke(id,{
            {"left",QJsonObject{{"kind","retained-evidence"},{"evidence_id",lhs}}},
            {"right",QJsonObject{{"kind","retained-evidence"},{"evidence_id",rhs}}}});
        const auto parameters=evidence["parameters"].toObject();
        const auto data=evidence["normalized_result"].toObject();
        const auto matches=[&](const QString& side,const QJsonObject& initial,const QString& evidenceId) {
            if (members) {
                // Own the digest. A subscript on the temporary identity object
                // would leave a QJsonValueRef pointing at a destroyed object.
                const QString digest=initial.value("subject").toObject().value("identity").toObject().value("sha256").toString();
                return !digest.isEmpty() && parameters[side+"_evidence_id"]==evidenceId &&
                    data[side].toObject()["artifact_sha256"]==digest;
            }
            const auto manifest=initial["normalized_result"].toObject()["subject"].toObject()["manifest_id"].toString();
            return !manifest.isEmpty() && parameters[side+"_evidence_ids"].toArray()==QJsonArray{evidenceId}
                && data[side+"_manifest_id"]==manifest;
        };
        if (!matches("left",left,lhs) || !matches("right",right,rhs)) return fail("REA_INVALID_RESULT");
        return phase.complete() ? evidence : QJsonObject{};
    }
};

inline Result projectPage(const ReaViews::Entry& entry,const QJsonObject& request,QStringList rows,bool partial,
                          const ToolProcess::Budget& budget) {
    const auto& id=entry.id;
    const auto query=request["query"].toString();
    if (!query.isEmpty()) rows=rows.filter(query,Qt::CaseInsensitive);
    const int offset=request["offset"].toInt(),limit=request["limit"].toInt();
    QJsonArray items;
    for (int i=offset;i<rows.size() && items.size()<limit;++i) {
        const auto& row=rows.at(i);
        items.append(clipped(row));
    }
    const int next=offset+int(items.size());
    auto summary=QStringLiteral("官方工具 · %1 · %2 · 匹配 %3 项").arg(entry.label,id).arg(rows.size());
    if (partial) summary+=QStringLiteral(" · 仅部分结果");
    QJsonObject page{{"ok",true},{"summary",summary},{"items",items},{"truncated",partial || next<rows.size()}};
    if (next<rows.size()) page["next_offset"]=next;
    return {{},page,budget};
}

inline Result runSpecial(const QString& node,const QString& package,const ReaViews::Entry& entry,
                         const QJsonObject& request,const ToolProcess::Scratch& scratch,const QString& root,
                         const QString& target,const std::function<bool()>& stop,ToolProcess::Phase& prepare,
                         const ProjectFileAccess::DriveBinding* drive) {
    const auto onExit=qScopeGuard([&] { prepare.finish(stop() ? ToolProcess::Outcome::Cancelled : ToolProcess::Outcome::Failed); });
    const auto& id=entry.id;
    const bool directory=ReaViews::needsDirectory(id);
    ReaInput::Snapshot snapshot;
    if (directory) {
        const auto issue=ReaInput::snapshot(root,target,scratch,stop,snapshot,drive);
        if (!issue.isEmpty()) return {issue,{}};
    } else if (id!="inspect_analysis_settings") return {"REA_INVALID_RESULT",{}};

    if (stop()) return {"CANCELLED",{}};
    prepare.finish();
    Session server(stop,prepare.operation());
    if (!server.start(node,package,scratch)) return {server.status(),{}};
    if (!directory) {
        const auto rows=server.settings();
        if (rows.isEmpty()) return {server.status(),{}};
        return projectPage(entry,request,rows,false,server.window());
    }
    const auto data=server.inspectDirectory(id,snapshot.path);
    if (data.isEmpty()) return {server.status(),{}};
    const auto summary=data.value("summary").toObject();
    QStringList rows{QStringLiteral("目录 SHA-256 ")+snapshot.digest,
        QStringLiteral("快照包含 %1 个文件 · %2 字节").arg(snapshot.files).arg(snapshot.bytes)};
    bool partial=false;
    if (id=="inspect_desktop_application") {
        const auto coverage=summary.value("source_coverage").toObject();
        const auto counts=summary.value("available_counts").toObject();
        const auto families=summary.value("candidates").toArray();
        const int files=coverage.value("files_probed").toInt(-1);
        const int candidates=counts.value("candidates").toInt(-1);
        const int components=counts.value("components").toInt(-1);
        if (files<0 || candidates<families.size() || components<0) return {"REA_INVALID_RESULT",{}};
        partial=coverage.value("status")!="complete-within-scan" || counts.value("omissions").toInt()>0 ||
            candidates>families.size();
        rows << QStringLiteral("已检查 %1 个文件 · 候选运行时 %2 个 · 组件 %3 个").arg(files).arg(candidates).arg(components);
        static const QMap<QString,QString> labels{{"dotnet",".NET"},{"electron","Electron"},{"unity","Unity"},
            {"unity-mono","Unity Mono"},{"unity-il2cpp","Unity IL2CPP"},{"unreal","Unreal"},
            {"godot","Godot"},{"gamemaker","GameMaker"},{"native","原生程序"}};
        for (const auto& record : families) {
            const auto candidate=record.toObject();
            const auto label=labels.value(candidate.value("family").toString(),QStringLiteral("其他"));
            const auto count=candidate.value("basis_file_count").toInt(-1);
            if (count<0) return {"REA_INVALID_RESULT",{}};
            rows << QStringLiteral("可能使用 %1 · 依据 %2 个文件").arg(label).arg(count);
        }
        if (!candidates) rows << QStringLiteral("未识别到已知运行时。");
    } else {
        const auto layout=summary.value("artifact").toObject().value("layout_version").toString();
        const auto indexes=summary.value("index_count").toInt(-1);
        const auto images=summary.value("image_count").toInt(-1);
        const auto blobs=summary.value("blob_count").toInt(-1);
        const auto findings=summary.value("finding_count").toInt(-1);
        static const QRegularExpression version(QStringLiteral(R"(\A[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}\z)"));
        if (!version.match(layout).hasMatch() || indexes<0 || images<0 || blobs<0 || findings<0)
            return {"REA_INVALID_RESULT",{}};
        partial=summary.value("coverage").toObject().value("status")!="complete";
        rows << QStringLiteral("OCI %1 · 索引 %2 个 · 镜像 %3 个 · 数据块 %4 个").arg(layout).arg(indexes).arg(images).arg(blobs)
             << QStringLiteral("布局检查记录 %1 条").arg(findings);
    }
    return projectPage(entry,request,rows,partial,server.window());
}

inline Result run(const QString& node,const QString& package,const ReaViews::Entry& entry,
                  const QByteArray& input,const QJsonObject& request,const ToolProcess::Scratch& scratch,
                  const std::function<bool()>& stop,ToolProcess::Phase& prepare) {
    const auto onExit=qScopeGuard([&] { prepare.finish(stop() ? ToolProcess::Outcome::Cancelled : ToolProcess::Outcome::Failed); });
    const auto& id=entry.id;
    const bool material=ReaViews::needsMaterial(id);
    const bool pair=ReaViews::needsOther(id) && !material;
    const auto size=request["length"].toInt();
    const auto query=request["query"].toString();
    const auto fileTool=inputTool(id,query);
    const bool retained=fileTool!=id && !pair && (!material || fileTool=="inspect_managed_members");
    const bool png=id=="compare_web_screenshots";
    QJsonArray images;
    QStringList paths,digests;
    QJsonObject document;
    QString materialDigest;
    if (material) {
        // The second file is data, never an accessible file in the MCP tree.
        const auto bytes=QByteArrayView(input).sliced(size);
        document=Material::parse(id,bytes);
        if (document.isEmpty()) return {"INVALID_MATERIAL",{}};
        materialDigest=QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
    }
    for (int i=0;i<(pair ? 2 : 1);++i) {
        const auto bytes=i ? QByteArrayView(input).sliced(size) : QByteArrayView(input).first(size);
        if (png) {
            if (stop()) return {"CANCELLED",{}};
            const auto raw=QByteArray::fromRawData(bytes.data(),bytes.size());
            if (!raw.startsWith("\x89PNG\r\n\x1a\n")) return {"UNSUPPORTED_FORMAT",{}};
            const auto digest=QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
            digests << digest;
            images.append(QJsonObject{{"bytes",bytes.size()},{"media_type","image/png"},{"sha256",digest},
                                      {"data_base64",QString::fromLatin1(raw.toBase64())}});
            continue;
        }
        const auto path=scratch.filePath(i ? QStringLiteral("other.bin") :
            QStringLiteral("input.")+request["package_suffix"].toString(QStringLiteral("bin")));
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly|QIODevice::NewOnly) ||
            !ReaInput::ordinaryFile(scratch.path(),file)) return {"REA_INPUT_FAILED",{}};
        QCryptographicHash hash(QCryptographicHash::Sha256);
        for (qsizetype pos=0;pos<bytes.size();) {
            if (stop()) return {"CANCELLED",{}};
            const auto chunk=bytes.sliced(pos,qMin<qsizetype>(128*1024,bytes.size()-pos));
            if (file.write(chunk.data(),chunk.size())!=chunk.size()) return {"REA_INPUT_FAILED",{}};
            hash.addData(chunk);
            pos+=chunk.size();
        }
        if (!file.flush()) return {"REA_INPUT_FAILED",{}};
        paths.append(QDir::toNativeSeparators(path));
        digests.append(QString::fromLatin1(hash.result().toHex()));
    }
    if (stop()) return {"CANCELLED",{}};
    prepare.finish();
    Session server(stop,prepare.operation());
    if (!server.start(node,package,scratch,id)) return {server.status(),{}};
    if (png) {
        auto rows=server.comparePng(images.first().toObject(),images.last().toObject());
        if (rows.isEmpty()) return {server.status(),{}};
        rows.prepend(QStringLiteral("对比 SHA-256 ")+digests.last());
        rows.prepend(QStringLiteral("基准 SHA-256 ")+digests.first());
        return projectPage(entry,request,rows,false,server.window());
    }
    auto evidence=server.inspect(fileTool,paths.first(),digests.first(),retained);
    if (evidence.isEmpty()) return {server.status(),{}};
    if (material) {
        auto report=server.managed(id,evidence,digests.first(),std::move(document));
        if (report.rows.isEmpty()) return {server.status(),{}};
        report.rows.prepend(QStringLiteral("资料 SHA-256 ")+materialDigest);
        report.rows.prepend(QStringLiteral("程序集 SHA-256 ")+digests.first());
        auto result=projectPage(entry,request,report.rows,report.partial,server.window());
        // Keep the qualification visible even on filtered or later pages.
        result.page["summary"]=result.page.value("summary").toString()+" · "+report.conclusion;
        return result;
    }
    if (retained) {
        const auto source=evidence.value("normalized_result").toObject();
        const auto result=server.project(id,source,digests.first(),request);
        if (result.isEmpty()) return {server.status(),{}};
        const auto summary=source.value("summary").toObject();
        const auto coverage=summary.value("coverage").toObject();
        const bool partial=coverage.value("state")=="partial" || coverage.value("status")=="partial" ||
            summary.value("source_complete")==false || summary.value("metadata").toObject().value("status")=="partial";
        if (const auto* c=id=="inspect_analysis_view" ? selection(query) : nullptr) {
            const auto page=detailPage(*c,result,c->view(request),digests.first(),partial);
            if (page.isEmpty()) return {"REA_INVALID_RESULT",{}};
            return {{},page,server.window()};
        }
        auto rows=graphRows(id,result);
        if (rows.isEmpty()) return {"REA_INVALID_RESULT",{}};
        rows.prepend("SHA-256 "+digests.first());
        return projectPage(entry,request,rows,partial || (mobileGraph(id) &&
            !result.value("coverage").toObject().value("inventory_complete").toBool()),server.window());
    }
    if (pair) {
        const auto right=server.inspect(fileTool,paths.last(),digests.last());
        if (right.isEmpty()) return {server.status(),{}};
        evidence=server.compare(id,evidence,right);
        if (evidence.isEmpty()) return {server.status(),{}};
    }

    const auto data=evidence["normalized_result"].toObject();
    auto rows=coreRows(id,data);
    if (rows.isEmpty()) rows=managedRows(id,data);
    if (rows.isEmpty()) rows=metadataRows(id,data);
    if (rows.isEmpty()) rows=declarationRows(id,data);
    if (rows.isEmpty()) rows=formatRows(id,data);
    if (rows.isEmpty()) rows=staticRows(id,data,size);
    if (id=="inspect_v8_code_cache") {
        const auto header=data.value("header").toObject();
        const auto headerSize=header.value("header_bytes").toInt(-1);
        const auto payload=data.value("payload").toObject().value("bytes").toInt(-1);
        if ((headerSize!=24 && headerSize!=28 && headerSize!=32) || payload<0 || payload!=size-headerSize)
            return {"REA_INVALID_RESULT",{}};
        rows << QStringLiteral("V8 缓存 · 文件头 %1 字节 · 载荷 %2 字节").arg(headerSize).arg(payload);
    }
    if (rows.isEmpty()) return {"UNSUPPORTED_FORMAT",{}};
    if (pair) {
        rows.prepend(QStringLiteral("对比 SHA-256 ")+digests.last());
        rows.prepend(QStringLiteral("基准 SHA-256 ")+digests.first());
    } else {
        if (id=="inspect_artifact") {
            const auto arch=evidence["subject"].toObject()["identity"].toObject()["architecture"].toString();
            static const QRegularExpression validArch(QStringLiteral(R"(\A[A-Za-z0-9_.+-]{1,32}\z)"));
            if (validArch.match(arch).hasMatch()) rows.prepend(QStringLiteral("架构 ")+arch);
            rows.prepend(QStringLiteral("大小 %1 字节").arg(size));
        }
        rows.prepend("SHA-256 "+digests.first());
    }
    const bool partial=data["coverage"].toObject()["status"]=="partial" ||
        (id=="identify_flutter_build" && data["coverage"]!="complete") ||
        (id=="inspect_dart_aot" && data["summary"].toObject()["coverage"]!="complete") ||
        (id=="inspect_firmware_architecture_candidates" &&
            (data["coverage"].toObject()["status"]!="complete" || data["elf_census"].toObject()["omitted_tallies"].toInt()>0)) ||
        (id=="inspect_model_artifact" && data["model"].toObject()["counts"].toObject()["tensors"].toInt()>128);
    return projectPage(entry,request,rows,partial,server.window());
}
} // namespace ReaOfficial
