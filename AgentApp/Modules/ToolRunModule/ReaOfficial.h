#pragma once

#include "ReaViews.h"
#include "ReaCoreProjection.h"
#include "ReaManagedProjection.h"
#include "ReaMetadataProjection.h"
#include "ReaDeclarationProjection.h"
#include "ReaFormatProjection.h"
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
    if (code=="PARSE_LIMIT") return QStringLiteral("文件结构超过官方工具解析上限。");
    return QStringLiteral("官方工具无法解析此文件，请检查格式与完整性。");
}

inline QString inputTool(const QString& id) {
    if (id=="compare_artifacts") return "inspect_artifact";
    if (id=="compare_managed_members") return "inspect_managed_members";
    return id;
}

// An entry determines its entire request, including size bounds. Neither a
// project file nor a caller can supply MCP parameters or a retained evidence ID.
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
    }
    return args;
}

// One request, one local server. Nothing is persisted between calls. Read only
// the bundled package and this call's fixed-name copies, never the live tree.
class Session final {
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
        if (!ReaViews::officialEntry(id)) return fail("REA_INVALID_RESULT");
        const auto result=rpc("tools/call",{{"name",id},{"arguments",arguments}});
        if (result["isError"].toBool()) {
            const auto content=result["content"].toArray();
            if (content.isEmpty()) return fail("PARSE_FAILED");
            const auto text=content.at(0).toObject()["text"].toString();
            const auto code=QJsonDocument::fromJson(text.toUtf8()).object()["error"].toObject()["code"].toString();
            if (code=="unsupported_target" || code=="unsupported_format") return fail("UNSUPPORTED_FORMAT");
            if (code=="capability_unavailable" || code=="backend_unavailable") return fail("CAPABILITY_UNAVAILABLE");
            if (code.contains("limit") || code.contains("budget")) return fail("PARSE_LIMIT");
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
    bool start(const QString& node,const QString& package,const CommandScratch& scratch) {
        const auto temp=QDir::toNativeSeparators(scratch.path());
        QProcessEnvironment env;
        scratch.apply(env);
        env.insert("PATH",QFileInfo(node).absolutePath());
#ifdef Q_OS_WIN
        env.insert("SystemRoot",qEnvironmentVariable("SystemRoot"));
#endif
        child.setProcessEnvironment(env);
        child.setWorkingDirectory(scratch.path());
        // One absolute budget for startup, handshake and all tool calls,
        // including both input inspections and the final comparison.
        budget=ToolProcess::Budget(25000);
        const auto started=ToolProcess::start(child,node,{"--permission","--allow-fs-read="+QDir::toNativeSeparators(package),
            "--allow-fs-read="+temp,"--no-addons","--no-global-search-paths",
            "--disallow-code-generation-from-strings","--max-old-space-size=192",
            QDir(package).filePath("scripts/rea.mjs"),"mcp"},stopped,trace,"rea_start",2000);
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
    QJsonObject inspect(const QString& id,const QString& path,const QString& sha) {
        RequestPhase phase(*this);
        const auto evidence=invoke(id,fileArguments(id,path));
        const auto identity=evidence["subject"].toObject()["identity"].toObject();
        if (identity["kind"]!="file" || identity["sha256"]!=sha) return fail("REA_INVALID_RESULT");
        return phase.complete() ? evidence : QJsonObject{};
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
        items.append(row.size()>240 ? row.left(row.at(238).isHighSurrogate() ? 238 : 239)+QChar(0x2026) : row);
    }
    const int next=offset+int(items.size());
    auto summary=QStringLiteral("官方工具 · %1 · %2 · 匹配 %3 项").arg(entry.label,id).arg(rows.size());
    if (partial) summary+=QStringLiteral(" · 仅部分结果");
    QJsonObject page{{"ok",true},{"summary",summary},{"items",items},{"truncated",partial || next<rows.size()}};
    if (next<rows.size()) page["next_offset"]=next;
    return {{},page,budget};
}

inline Result runSpecial(const QString& node,const QString& package,const ReaViews::Entry& entry,
                         const QJsonObject& request,const CommandScratch& scratch,const QString& root,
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
                  const QByteArray& input,const QJsonObject& request,const CommandScratch& scratch,
                  const std::function<bool()>& stop,ToolProcess::Phase& prepare) {
    const auto onExit=qScopeGuard([&] { prepare.finish(stop() ? ToolProcess::Outcome::Cancelled : ToolProcess::Outcome::Failed); });
    const auto& id=entry.id;
    const bool pair=ReaViews::needsOther(id);
    const auto size=request["length"].toInt();
    const auto fileTool=inputTool(id);
    QStringList paths,digests;
    for (int i=0;i<(pair ? 2 : 1);++i) {
        const auto bytes=i ? QByteArrayView(input).sliced(size) : QByteArrayView(input).first(size);
        const auto path=scratch.filePath(i ? "other.bin" : "input.bin");
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly|QIODevice::NewOnly) ||
            !ProjectFileAccess::openedWithin(scratch.path(),file,scratch.drive())) return {"REA_INPUT_FAILED",{}};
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
    if (!server.start(node,package,scratch)) return {server.status(),{}};
    auto evidence=server.inspect(fileTool,paths.first(),digests.first());
    if (evidence.isEmpty()) return {server.status(),{}};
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
        (id=="inspect_model_artifact" && data["model"].toObject()["counts"].toObject()["tensors"].toInt()>128);
    return projectPage(entry,request,rows,partial,server.window());
}
} // namespace ReaOfficial
