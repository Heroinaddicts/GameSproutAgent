#pragma once

#include <QAbstractButton>
#include <QEvent>
#include <QJsonObject>
#include <QKeyEvent>
#include <QPointer>
#include <functional>
#include <utility>

// A Qt button may emit pressed again when a held mouse re-enters it.
// Preserve the original target until release, including across coalesced renders.
class PressBinding final : public QObject {
public:
    using Target = std::function<QJsonObject()>;
    explicit PressBinding(QObject* parent) : QObject(parent) {}

    void bind(QAbstractButton* button,Target target,std::function<void(const QJsonObject&)> run) {
        button->installEventFilter(this);
        connect(button,&QAbstractButton::pressed,this,[this,button,target] {
            if (button == held_ && captured_) return;
            armed_ = button;
            captured_ = true;
            current_ = target;
            original_ = target();
        });
        connect(button,&QAbstractButton::clicked,this,[this,button,run] {
            if (armed_ != button) return;
            const bool valid = !original_.isEmpty() && original_ == current_();
            auto snapshot = std::exchange(original_,QJsonObject{});
            armed_ = nullptr;
            current_ = {};
            if (valid) run(snapshot);
        });
    }

    void check() {
        if (armed_ && (!armed_->isDown() || original_.isEmpty() || current_() != original_)) cancel();
    }
    void cancel() {
        if (armed_) armed_->setDown(false);
        armed_ = nullptr;
        original_ = {};
        current_ = {};
    }
private:
    bool eventFilter(QObject* object,QEvent* event) override {
        const auto type = event->type();
        if (type == QEvent::MouseButtonPress || type == QEvent::MouseButtonDblClick ||
            (type == QEvent::KeyPress && !static_cast<QKeyEvent*>(event)->isAutoRepeat())) {
            held_ = object;
            captured_ = false;
        } else if (object == held_ && (type == QEvent::MouseButtonRelease || type == QEvent::KeyRelease ||
                                       type == QEvent::Hide || type == QEvent::FocusOut)) {
            held_ = nullptr;
        }
        return false;
    }
    QPointer<QObject> held_;
    QPointer<QAbstractButton> armed_;
    bool captured_ = false;
    Target current_;
    QJsonObject original_;
};
