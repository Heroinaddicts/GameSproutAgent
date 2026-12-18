#pragma once

#include <QScopedValueRollback>
#include <QScrollBar>
#include <QTextBrowser>
#include <functional>

// Keep the reader's intent separate from the transient scrollbar values
// produced by clearing a document, fitting tables and lazy Qt layout.
class FollowTextBrowser : public QTextBrowser {
public:
    explicit FollowTextBrowser(QWidget* parent=nullptr) : QTextBrowser(parent) {
        auto* bar=verticalScrollBar();
        connect(bar,&QScrollBar::sliderPressed,this,[this] { PauseFollowing(); });
        connect(bar,&QScrollBar::sliderReleased,this,[this,bar] { ReadPosition(bar->sliderPosition()); });
        connect(bar,&QScrollBar::actionTriggered,this,[this,bar] { ReadPosition(bar->sliderPosition()); });
        connect(bar,&QScrollBar::valueChanged,this,[this](int value) {
            if (!adjusting_) ReadPosition(value);
        });
        connect(bar,&QScrollBar::rangeChanged,this,[this,bar](int,int maximum) {
            if (adjusting_ || bar->isSliderDown()) return;
            // Qt emits rangeChanged before clamping the old value. A shorter
            // page must not silently turn a clamp into "follow latest".
            if (following_ || bar->value()>maximum) Position(maximum);
        });
    }

    std::function<void(bool)> followChanged;
    std::function<bool()> onLatestPage;
    bool Following() const { return following_; }
    quint64 ReadingRevision() const { return revision_; }
    auto AdjustLayout() { return QScopedValueRollback<bool>(adjusting_,true); }

    void PauseFollowing() { SetFollowing(false); }
    void FollowEnd() {
        SetFollowing(true);
        Position(verticalScrollBar()->maximum());
    }
    void Position(int value) {
        const auto guard=AdjustLayout();
        verticalScrollBar()->setValue(value);
    }

protected:
    virtual void FitContents() {}
    void resizeEvent(QResizeEvent* event) override {
        auto* bar=verticalScrollBar();
        const int previous=bar->value();
        const bool anchor=!following_ && !adjusting_ && previous>0 && !bar->isSliderDown();
        const auto guard=AdjustLayout();
        const auto top=anchor ? cursorForPosition(QPoint(viewport()->width()/2,1)) : QTextCursor{};
        const int y=top.isNull() ? 0 : cursorRect(top).top();
        QTextBrowser::resizeEvent(event);
        FitContents();
        if (bar->isSliderDown()) return;
        if (following_) bar->setValue(bar->maximum());
        else if (!top.isNull()) bar->setValue(bar->value()+cursorRect(top).top()-y);
        else bar->setValue(previous);
    }

private:
    void ReadPosition(int value) {
        const auto* bar=verticalScrollBar();
        SetFollowing(!bar->isSliderDown() && value==bar->maximum() && (!onLatestPage || onLatestPage()));
    }
    void SetFollowing(bool follow) {
        ++revision_;
        if (following_==follow) return;
        following_=follow;
        if (followChanged) followChanged(follow);
    }
    bool following_=true, adjusting_=false;
    quint64 revision_=0;
};
