#pragma once

#include "FollowTextBrowser.h"
#include <QJsonArray>

class ChatTranscript final : public FollowTextBrowser {
public:
    ChatTranscript();
    void display(const QJsonArray& messages, bool switched, bool busy);

private:
    void paintEvent(QPaintEvent*) override;
    // Transcripts are display-only, including Markdown images and links.
    QVariant loadResource(int, const QUrl&) override { return {}; }
    QJsonArray rows_;
    QList<int> starts_;
    bool streaming_ = false;
};
