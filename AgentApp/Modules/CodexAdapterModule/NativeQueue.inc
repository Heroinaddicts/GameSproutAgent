    // The native queue owns the pending input. Keep only the grant and identities.
    struct NativeAdmission {
        QString thread, client, id;
        quint64 request = 0;
        qint64 rpc = 0;
        int probes = 0;
    };
    QHash<QString,NativeAdmission> nativeQueue_;
    bool QueueStarting(const QString& actor) const {
        const auto entry = nativeQueue_.constFind(actor);
        return entry != nativeQueue_.cend() && entry->request != 0;
    }
    bool AcceptQueueTurn(const QString& actor, const QString& thread, const QJsonObject& turn);
    void CheckQueueStart(const QString& actor, quint64 request, int attempt = 0);
    void QueueInput(const QString& project, const QString& owner, const QString& actor,
                    const QString& thread, const QString& text, std::function<void(const QString&)> admitted);
    void ReconcileNativeQueue(const QString& actor, const QString& thread, std::function<void(QString)> done,
                              std::optional<QSet<QString>> observed = std::nullopt);
    void CancelNativeQueue(const QString& actor);
    bool PrepareQueueStart(const QString& actor, QJsonObject& params, QString& error) const;
    void StartQueuedTurn(const QString& actor, const QJsonObject& params, Reply reply);
    enum class QueueEvidence { CheckAbsent, Record, Clear };
    QSet<QPair<QString,QString>> seenQueues_;
    bool QueueEvidenceFor(const QString& actor, const QString& thread, QueueEvidence action, const QString& id = {});
    void ReadNativeQueue(const QString& actor, const QString& thread, Reply reply, RpcReply unavailable = {});
    void DeleteNativeInput(const QString& thread, const QString& id, std::function<void(QString)> done = {});
