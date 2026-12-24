#pragma once

#include "FollowTextBrowser.h"
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QTextBlock>
#include <functional>
#include <utility>

class ChatTranscript final : public FollowTextBrowser {
public:
    ChatTranscript();
    struct Change {
        qsizetype index;
        QString appended;
    };
    // A null change list asks for reconciliation against the complete page.
    void display(const QJsonArray& messages, bool switched, bool busy, const QList<Change>* changes = nullptr);
    void deferLayout(bool deferred);
    bool highlightHit(const QJsonObject& hit);
    std::function<void(const QString&, const QString&)> readOutput;

private:
    void paintEvent(QPaintEvent*) override;
    // Transcripts are display-only, including Markdown images and links.
    QVariant loadResource(int, const QUrl&) override { return {}; }
    using Key = std::pair<QString,QString>;
    struct Row {
        QJsonObject message;
        QTextBlock heading;
        QString link;
        bool endsWithCR = false;
        int start() const { return heading.position(); }
        int body() const { return start()+heading.length(); }
    };
    static Key key(const QJsonObject& row);
    qsizetype rowAt(int position) const;
    int endOf(qsizetype index) const;
    void draw(QTextCursor& cursor, qsizetype index, const QJsonObject& message, bool stream);
    void patch(QTextCursor& cursor, const Change& change, const QJsonObject& message, bool before, bool after);
    QList<Row> rows_;
    QHash<Key,qsizetype> positions_;
    QHash<QString,Key> outputLinks_;
    bool streaming_ = false;
    int deferredPosition_ = -1, deferredY_ = 0;
};
