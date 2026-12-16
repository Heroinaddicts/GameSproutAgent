    // Included in CodexAdapterModule. These bindings only live for one native turn.
    struct NativeChild {
        QString thread;
        QStringList roots;
        QSet<QString> tools;
        QHash<QString,QString> calls;
        QSet<QString> returned;
        bool submitted = false;
    };
    QHash<QString,NativeChild> nativeChildren_;
    bool IsNativeReview(const QString& actor) const;
    bool NativeChildOwner(const QString& actor) const;
    bool ConfigureNativeChild(const QString& actor, QJsonObject& params, QString& error) const;
    bool AcceptNativeChild(const QString& actor, const QJsonObject& params,
                           const QJsonObject& result, QString& error);
    bool PrepareNativeChildTurn(const QString& actor, QJsonObject& params, QString& error);
    bool RecoverNativeChild(const ProjectExecutionWork& work);
    bool CurrentNativeChild(const QString& actor, const QString& thread, const QString& turn) const;
    bool NativeChildToolAllowed(const ProjectToolCall& call) const;
    void ForgetNativeChild(const QString& actor);
