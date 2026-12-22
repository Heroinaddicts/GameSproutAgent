#pragma once

#include "FollowTextBrowser.h"
#include <QJsonArray>
#include <QStringList>
#include <functional>

class ChatTranscript final : public FollowTextBrowser {
public:
    ChatTranscript();
    void display(const QJsonArray& messages, bool switched, bool busy);
    std::function<void(const QString&, const QString&)> readOutput;

private:
    void paintEvent(QPaintEvent*) override;
    // Transcripts are display-only, including Markdown images and links.
    QVariant loadResource(int, const QUrl&) override { return {}; }
    QJsonArray rows_;
    QList<int> starts_;
    QStringList outputLinks_;
    bool streaming_ = false;
};
