#pragma once

#include <QInputMethodEvent>
#include <QGuiApplication>
#include <QInputMethod>
#include <QKeyEvent>
#include <QWidget>

// Install last, ahead of the editor's Return handlers and shortcut map.
// Native input methods commit/cancel through InputMethod, not KeyPress.
class InputComposition final : public QObject {
public:
    explicit InputComposition(QWidget* editor) : QObject(editor) { editor->installEventFilter(this); }
    bool active() const { return active_; }
    void reset() {
        if (active_) QGuiApplication::inputMethod()->reset();
        active_ = false;
    }

private:
    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::InputMethod)
            active_ = !static_cast<QInputMethodEvent*>(event)->preeditString().isEmpty();
        if (event->type() == QEvent::FocusOut || event->type() == QEvent::Hide) active_ = false;
        if (!active_ || (event->type() != QEvent::ShortcutOverride && event->type() != QEvent::KeyPress))
            return false;
        const auto key = static_cast<QKeyEvent*>(event)->key();
        if (key != Qt::Key_Return && key != Qt::Key_Enter && key != Qt::Key_Tab &&
            key != Qt::Key_Up && key != Qt::Key_Down && key != Qt::Key_Escape) return false;
        event->accept();
        return true;
    }
    bool active_ = false;
};
