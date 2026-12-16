#pragma once

#include "Header.h"
#include <QHash>
#include <QThreadPool>
#include <atomic>
#include <memory>
#include <mutex>

class IProjectModule;

class ApprovalModule final : public IApprovalModule {
private:
    struct NativeWrite {
        std::mutex mutex;
        std::atomic<quint64> generation{0};
        bool retry = false;
    };
    struct Entry {
        ProjectCommandRecord record;
        std::shared_ptr<NativeWrite> write;
    };
    struct NativePrompt {
        QString recordId, approvalId, command, cwd, reason, kind;
        QList<NativeDecision> replies;
    };
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) override;
    QList<ProjectCommandRecord> Records(const QString& sessionId) const override;
    bool Decide(const QString& sessionId, const QString& id, bool allow, QString& error) override;
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }
    void Cancel(const QString& sessionId, const QString& turnId, bool disconnected, const QString& callId,
                const QString& threadId) override;
    QList<ProjectCommandRecord> Pending(const QString& sessionId) const override;
    QString RequestNativeApproval(const NativeCommandItem&, const QString& approvalId, const QString& reason,
                                  NativeDecision reply) override;
    void ResolveNativeApproval(const QString& promptId) override;
    void ObserveNative(const NativeCommandItem&, const QString& status, const QString& output,
                       std::optional<int> exitCode) override;
    void EndNativeTurn(const QString& sessionId, const QString& threadId, const QString& turnId) override;
    void ObserveAutoReview(const NativeApprovalReview& review) override;
    static QString ItemKey(const NativeCommandItem&);
    QString EnsureNative(const NativeCommandItem&);
    bool FinishPrompt(const QString& promptId, const QString& decision, bool answer, QString& error);
    void CancelNative(const QString& recordId, bool disconnected);
    void ClearNativePrompts(const QString& recordId, const QString& decision, bool reply);
    bool Save(const ProjectCommandRecord& record, QString& error) const;
    void SaveObservation(Entry& entry);
    void Notify(QString sessionId, const QString& nativeId = {});
    IProjectModule* projects_ = nullptr;
    QString directory_;
    QHash<QString, Entry> entries_;
    mutable QHash<QString,QList<ProjectCommandRecord>> rows_;
    QThreadPool observations_;
    QHash<QString, NativePrompt> nativePrompts_;
    QHash<quint64, std::function<void(const QString&)>> listeners_;
    quint64 nextId_ = 0;
};
