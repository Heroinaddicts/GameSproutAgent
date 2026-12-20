public:
    void ListSkills(const QString& sessionId, INativeSkills::Callback done) override;
    QString SkillName(const Choice& choice) const override;
    QJsonArray EncodeSkills(const Selection& skills) const override;
    bool DecodeSkills(const QJsonArray& data, Selection& skills) const override;

private:
    void EnsureNativeConnection();
    struct SkillRequest {
        AgentSession owner;
        NativeWorkspace workspace;
        INativeSkills::Callback done;
    };
    QHash<quint64, SkillRequest> skillRequests_;
    quint64 nextSkillRequest_ = 0;
    bool CurrentSkillOwner(const AgentSession& owner) const;
    void FinishSkillConnection(bool connected);
    void RequestSkillCatalog(quint64 id);
    void VerifyQueuedSkills(const QString& actor, const QString& text, CodexInputKind kind);
    bool BindNativeSkills(const QString& sessionId, const QStringList& roots, const INativeSkills::Selection& skills,
                          QJsonArray& input, QString& error) const;
