#include "DocumentDelivery.h"
#include "OutputDraftStore.h"
#include "../Shared/OutputIntent.h"
#include <QMetaObject>
#include <algorithm>
#include <utility>

namespace DocumentOutput {
bool Publication::beginPreparation(const Policy& policy, bool ordinary) {
    if (checked_ || !(policy.continuation || (policy.hostBound && ordinary))) return false;
    checked_ = true;
    return true;
}

QString Publication::prepared(Policy& policy, Prepared prepared, const QString& key, bool mayPublish, bool sessionWork) {
    using Result = OutputDraftStore::LoadResult;
    auto& [result,expectedKey,name,error,draft] = prepared;
    if (result == Result::Invalid)
        error = QStringLiteral("无法核对原文档的暂存记录。请检查本地数据目录。");
    else if (result == Result::Missing && policy.hostBound &&
             (key != expectedKey || !mayPublish))
        error = QStringLiteral("无法写入文档，请检查项目输出目录和本轮写入权限。");
    else if (result != Result::Missing &&
             (result == Result::Mismatch || key != expectedKey ||
              sessionWork || policy.userRequest.isEmpty() || !mayPublish ||
              (!policy.fileName.isEmpty() && policy.fileName != ProjectOutputPath::relative(draft.path))))
        error = QStringLiteral("暂存文档与当前任务、输出目录或写入权限不符。请恢复原项目设置和工作目录后再继续。");
    else if (result == Result::Occupied)
        error = QStringLiteral("目标文件 %1 已存在，未覆盖。请先核对文件，确认移走同名文件后再继续。")
                    .arg(QDir(policy.directory).filePath(ProjectOutputPath::relative(draft.path)));
    if (!error.isEmpty())
        return error + (result == Result::Missing ? QStringLiteral("未请求模型。")
                                                  : QStringLiteral("原稿已保留，未请求模型。"));
    if (!policy.suggestedName.isEmpty()) policy.fileName = name;
    draft_ = std::move(draft);
    return {};
}

QJsonObject Publication::progress() const {
    return draft_.path.isEmpty() ? QJsonObject{} : OutputDraftStore::progress(draft_);
}

Decision Publication::decide(const Target& target, QJsonObject& arguments, bool required,
                             const std::function<bool()>& recorded) {
    const auto reject = [](const QString& code, const QString& message) {
        return Decision{Decision::Reject,failure(code,message),{}};
    };
    const auto& path = target.path;
    const bool segmented = target.segmented;
    if (staging_)
        return reject("OUTPUT_PENDING",QStringLiteral("请等待当前分段的保存回执。"));
    if (!draft_.path.isEmpty() && (!segmented || path != draft_.path))
        return reject("OUTPUT_DRAFT_PENDING",QStringLiteral("请先完成当前文件 %1 的第 %2 段。").arg(draft_.path).arg(draft_.nextPart));
    if (required && !segmented)
        return reject("INVALID_ARGUMENT",QStringLiteral("本轮文档须分段提交，请从 part=1 开始，每段填写 final 和 content。"));
    if (segmented) {
        if (publishing_)
            return reject("OUTPUT_PENDING",QStringLiteral("请等待上一次文件发布的回执后再提交分段。"));
        const int part = arguments.value("part").toInt();
        const auto last = arguments.value("final");
        const auto text = arguments.value("content").toString();
        // A complete, validated long-document section may exceed the suggested
        // writing size. Keep the original per-document ceiling and leave room
        // for a non-empty final section when staging.
        constexpr qsizetype documentLimit = OutputDraftStore::documentLimit;
        constexpr qsizetype sectionLimit = 32768;
        if (part < 1 || part > 64 || !last.isBool() || (part == 64 && !last.toBool()) ||
            text.isEmpty() || text.size() > sectionLimit || !text.isValidUtf16() ||
            std::any_of(text.cbegin(),text.cend(),[](QChar c) {
                return c.unicode() < 32 && c != '\n' && c != '\r' && c != '\t' && c != '\f';
            }))
            return reject("INVALID_ARGUMENT",QStringLiteral("part 须为 1–64 的整数，final 须为布尔值。每段正文须为 1–%1 个有效 UTF-16 单元，第 64 段必须结束。").arg(sectionLimit));
        if (part != draft_.nextPart)
            return reject("OUTPUT_PART_ORDER",QStringLiteral("分段序号不符，请提交第 %1 段。").arg(draft_.nextPart));
        const auto remaining = documentLimit - draft_.text.size();
        if (text.size() > remaining || (text.size() == remaining && !last.toBool()))
            return reject("INVALID_ARGUMENT",QStringLiteral("文档最多 %1 个 UTF-16 单元，还可提交 %2 个。用尽额度时必须以 final=true 结束。")
                          .arg(documentLimit).arg(remaining));
        // Non-final parts are deliberately absent from the durable tool log.
        // Do not admit an ID that already identifies a real worker operation.
        if (recorded()) return reject("DUPLICATE_CALL",QStringLiteral("工具调用标识已使用，未重复提交。"));
        if (!last.toBool()) {
            staging_ = true;
            auto prefix = draft_;
            prefix.path = path;
            return {Decision::Save,{},{std::move(prefix),text}};
        }
        arguments = {{"path",path},{"content",draft_.text + text}};
    }
    // A simultaneous ordinary write or command export must not race a draft.
    // Keep the accepted prefix until publication succeeds, never append it twice.
    ++publishing_;
    return {Decision::Publish,{},{}};
}

QString Publication::acknowledge(const QString& id, bool saved, OutputDraftStore::Draft next) {
    staging_ = false;
    if (!saved) return QStringLiteral("文档分段未保存，原进度未改变。");
    draft_ = std::move(next);
    stagedCalls_.insert(id);
    const QJsonObject receipt{{"ok",true},{"staged",true},{"path",draft_.path},
                              {"part",draft_.nextPart-1},{"next_part",draft_.nextPart}};
    return QString::fromUtf8(QJsonDocument(receipt).toJson(QJsonDocument::Compact));
}

bool Publication::complete(const Target& target, bool create, bool ok, const QString& result, History& history) {
    --publishing_;
    if (create && ok)
        history.published(OutputIntent::publishedDocument(target.path,QJsonDocument::fromJson(result.toUtf8()).object()));
    if (!target.segmented || !ok) return false;
    draft_ = {};
    return true;
}

QString Publication::turnError(const QString& status, const QString& error) const {
    return publicationError(status,error,draft_.path,publishing_ > 0);
}

DraftQueue::DraftQueue() { pool_.setMaxThreadCount(1); }
void DraftQueue::waitForDone() { pool_.waitForDone(); }

void DraftQueue::discard(OutputDraftStore::Slot slot) {
    pool_.start([slot=std::move(slot)] { slot.discard(); });
}

void DraftQueue::prepare(QObject* receiver, OutputDraftStore::Slot slot, const QString& destination,
                         const Policy& policy, const QStringList& sources, std::function<void(Prepared)> reply) {
    pool_.start([receiver,slot=std::move(slot),destination,resume=policy.continuation,bound=policy.hostBound,
                 suggested=policy.suggestedName,predecessors=policy.revision ? sources : QStringList{},
                 name=policy.fileName,reply=std::move(reply)]() mutable {
        using Result = OutputDraftStore::LoadResult;
        OutputDraftStore::Draft draft;
        const auto result = resume ? slot.load(destination,draft) : Result::Missing;
        QString error;
        if (bound && result == Result::Missing) {
            if (destination.isEmpty())
                error = QStringLiteral("无法写入文档，请检查项目输出目录和本轮写入权限。");
            else if (name.isEmpty()) {
                name = OutputDraftStore::availableName(destination,suggested,predecessors);
                if (name.isEmpty()) error = QStringLiteral("无法分配文档文件名，请指定新的文件名。");
            } else if (OutputDraftStore::occupied(destination,name))
                error = QStringLiteral("目标文件 %1 已存在，未覆盖。请换一个文件名。").arg(QDir(destination).filePath(name));
        } else if (bound && result == Result::Ready && name.isEmpty())
            name = ProjectOutputPath::relative(draft.path);
        Prepared prepared{result,slot.binding,name,error,std::move(draft)};
        QMetaObject::invokeMethod(receiver,[prepared=std::move(prepared),reply=std::move(reply)]() mutable {
            reply(std::move(prepared));
        },Qt::QueuedConnection);
    });
}

void DraftQueue::save(QObject* receiver, OutputDraftStore::Slot slot, Stage stage,
                      std::shared_ptr<std::atomic_bool> cancelled, std::function<void(bool,OutputDraftStore::Draft)> reply) {
    pool_.start([receiver,slot=std::move(slot),stage=std::move(stage),cancelled,reply=std::move(reply)]() mutable {
        auto& next = stage.prefix;
        next.text += stage.text;
        ++next.nextPart;
        const bool saved = !(cancelled && cancelled->load()) && slot.save(next);
        QMetaObject::invokeMethod(receiver,[saved,next=std::move(next),reply=std::move(reply)]() mutable {
            reply(saved,std::move(next));
        },Qt::QueuedConnection);
    });
}
} // namespace DocumentOutput
