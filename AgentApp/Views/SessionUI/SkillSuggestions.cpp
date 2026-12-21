#include "SkillSuggestions.h"

#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPointer>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QTextBlock>
#include <QTextDocument>
#include <algorithm>
#include <utility>

SkillSuggestions::SkillSuggestions(QWidget* panel, QPlainTextEdit* input, INativeSkills& source)
    : QListWidget(panel), input_(input), notice_(new QLabel(viewport())), source_(source) {
    setObjectName("nativeSkillSuggestions");
    setAccessibleName(QStringLiteral("当前会话的技能，方向键选择，回车或 Tab 插入，Esc 关闭"));
    setFocusPolicy(Qt::NoFocus);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setUniformItemSizes(true);
    notice_->setObjectName("nativeSkillNotice");
    notice_->setTextFormat(Qt::PlainText);
    hide();
    input_->installEventFilter(this);
    connect(input_->document(), &QTextDocument::contentsChange, this, &SkillSuggestions::Edit);
    connect(input_, &QPlainTextEdit::textChanged, this, &SkillSuggestions::UpdateToken);
    connect(input_, &QPlainTextEdit::cursorPositionChanged, this, &SkillSuggestions::UpdateToken);
    connect(this, &QListWidget::itemClicked, this, &SkillSuggestions::Accept);
}

void SkillSuggestions::SetOwner(const AgentSession& owner) {
    if (owner_.id == owner.id && owner_.projectId == owner.projectId && owner_.threadId == owner.threadId &&
        owner_.relativeDirectories == owner.relativeDirectories) return;
    Dismiss();
    composing_ = false;
    owner_ = owner;
}

bool SkillSuggestions::Valid(const QString& text, const QList<Span>& spans) const {
    qsizetype end = 0;
    for (const auto& span : spans) {
        if (!span.choice || span.location.start < end ||
            !span.location.Matches(text, source_.SkillName(span.choice))) return false;
        end = span.location.start + span.location.text.size();
    }
    return true;
}

bool SkillSuggestions::Restore(const QString& sessionId, const AgentDraft& draft) {
    if (sessionId.isEmpty() || owner_.id != sessionId) return false;
    Dismiss();
    selections_.remove(sessionId);
    // Never search for a replacement occurrence. A typed $name and a selected
    // token can be identical, even within a single line of the same draft.
    if (draft.skillSpans.size() != draft.skills.size() || input_->toPlainText() != draft.text ||
        (!draft.skills.isEmpty() && !draft.threadId.isEmpty() && draft.threadId != owner_.threadId)) return false;
    QList<Span> spans;
    for (qsizetype i = 0; i < draft.skills.size(); ++i)
        spans.append({draft.skillSpans.at(i), draft.skills.at(i)});
    if (!Valid(draft.text, spans)) return false;
    if (!spans.isEmpty()) selections_.insert(sessionId, spans);
    return true;
}

// SessionUI detaches the owner before replacing the document with another
// session's draft. Only actual edits to the owning draft move or retire spans.
void SkillSuggestions::Edit(int position, int removed, int added) {
    auto draft = selections_.find(owner_.id);
    if (draft == selections_.end() || (!removed && !added)) return;
    const auto next = input_->document()->characterAt(position);
    const bool extendsName = AgentSkillSpan::ExtendsName(next);
    for (auto span = draft->begin(); span != draft->end();) {
        const auto end = span->location.start + span->location.text.size();
        if (position + removed <= span->location.start) {
            span->location.start += added - removed;
        } else if (position < end || (position == end && extendsName)) {
            span = draft->erase(span);
            continue;
        }
        ++span;
    }
    if (draft->isEmpty()) selections_.erase(draft);
}

bool SkillSuggestions::Selected(const QString& sessionId, const QString& text, INativeSkills::Selection& skills,
                                QList<AgentSkillSpan>& locations) const {
    skills.clear();
    locations.clear();
    const auto spans = selections_.value(sessionId);
    if (sessionId != owner_.id || !Valid(text, spans)) return false;
    for (const auto& span : spans) {
        skills.append(span.choice);
        locations.append(span.location);
    }
    return true;
}

void SkillSuggestions::Dismiss() {
    ++request_;
    start_ = -1;
    prefix_.clear();
    status_.clear();
    skills_.clear();
    hide();
    clear();
}

void SkillSuggestions::UpdateToken() {
    if (inserting_ || composing_ || owner_.id.isEmpty() || !input_->isVisible() || !input_->isEnabled()) return;
    const auto cursor = input_->textCursor();
    const auto line = cursor.block().text();
    if (start_ < 0 && !line.contains('$')) return;
    const auto end = cursor.positionInBlock();
    static const QRegularExpression token(QStringLiteral(R"((?:^|[\s\p{Han}，。！？、：])\$([\p{L}\p{N}_:-]*)\z)"));
    const auto match = token.match(line.left(end));
    if (cursor.hasSelection() || !match.hasMatch()) {
        if (start_ >= 0) Dismiss();
        return;
    }
    const auto prefix = match.captured(1);
    const int start = cursor.position() - int(prefix.size()) - 1;
    if (start_ == start) {
        if (prefix_ != prefix) {
            prefix_ = prefix;
            Display(status_);
        }
        return;
    }
    Dismiss();
    start_ = start;
    prefix_ = prefix;
    Display(QStringLiteral("正在获取当前会话的技能…"));
    source_.ListSkills(owner_.id, [self=QPointer<SkillSuggestions>(this), request=request_](
            const QList<INativeSkills::Skill>& skills, const QString& error) {
        if (!self || self->request_ != request) return;
        self->skills_ = skills;
        self->Display(error);
    });
}

void SkillSuggestions::Display(const QString& status) {
    status_ = status;
    clear();
    for (const auto& skill : std::as_const(skills_)) {
        if (!skill.name.startsWith(prefix_, Qt::CaseInsensitive)) continue;
        QString title = '$' + skill.name;
        if (!skill.description.isEmpty()) title += QStringLiteral("    ") + skill.description;
        auto* row = new QListWidgetItem(title, this);
        row->setData(Qt::UserRole, skill.name);
        row->setToolTip(QStringLiteral("<qt>%1</qt>").arg(title.toHtmlEscaped()));
    }
    notice_->setVisible(!count());
    if (count()) {
        setCurrentRow(0);
    } else {
        const auto message = !status.isEmpty() ? status : skills_.isEmpty()
            ? QStringLiteral("当前会话没有可选技能") : QStringLiteral("没有匹配的技能");
        notice_->setText(message);
    }
    show();
    Place();
    raise();
}

void SkillSuggestions::Place() {
    const auto anchor = input_->mapTo(parentWidget(), QPoint(0, 0));
    const int row = qMax(fontMetrics().height() + 6, sizeHintForRow(0));
    const int height = qMin(qBound(1, count(), 6) * row + 2 * frameWidth() + 8, qMax(row, anchor.y() - 6));
    setGeometry(anchor.x(), qMax(0, anchor.y() - height - 3), qMin(input_->width(), 600), height);
    notice_->setGeometry(viewport()->rect());
}

void SkillSuggestions::Accept(QListWidgetItem* item) {
    const auto name = item ? item->data(Qt::UserRole).toString() : QString{};
    if (start_ < 0 || name.isEmpty() || !isVisible() || !input_->isEnabled()) return;
    const auto skill = std::find_if(skills_.cbegin(), skills_.cend(), [&](const auto& s) { return s.name == name; });
    if (skill == skills_.cend() || !skill->choice) return;
    auto cursor = input_->textCursor();
    if (cursor.hasSelection() || cursor.position() != start_ + prefix_.size() + 1) return;
    const bool space = !input_->document()->characterAt(cursor.position()).isSpace() || cursor.atEnd();
    cursor.setPosition(start_, QTextCursor::KeepAnchor);
    if (cursor.selectedText() != '$' + prefix_) return;
    const QScopedValueRollback<bool> inserting(inserting_, true);
    const Span selection{{start_, '$' + name}, skill->choice};
    Dismiss();
    cursor.insertText('$' + name + (space ? QStringLiteral(" ") : QString{}));
    auto& draft = selections_[owner_.id];
    auto at = std::lower_bound(draft.begin(), draft.end(), selection.location.start,
                               [](const Span& span, int start) { return span.location.start < start; });
    draft.insert(at, selection);
    input_->setTextCursor(cursor);
    input_->setFocus();
}

bool SkillSuggestions::eventFilter(QObject* watched, QEvent* event) {
    if (watched == input_ && event->type() == QEvent::InputMethod) {
        composing_ = !static_cast<QInputMethodEvent*>(event)->preeditString().isEmpty();
        if (composing_) Dismiss();
    }
    if (watched == input_ && (event->type() == QEvent::FocusOut || event->type() == QEvent::Hide))
        composing_ = false;
    if (watched == input_ && start_ >= 0) {
        switch (event->type()) {
        case QEvent::Hide:
        case QEvent::FocusOut:
        case QEvent::EnabledChange:
            Dismiss();
            break;
        case QEvent::Move:
        case QEvent::Resize:
            Place();
            break;
        case QEvent::KeyPress: {
            const auto* key = static_cast<QKeyEvent*>(event);
            if (key->modifiers() != Qt::NoModifier) break;
            if (key->key() == Qt::Key_Escape) {
                Dismiss();
                return true;
            }
            if (!currentItem() || !currentItem()->flags().testFlag(Qt::ItemIsEnabled)) break;
            if (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter || key->key() == Qt::Key_Tab) {
                Accept(currentItem());
                return true;
            }
            if (key->key() == Qt::Key_Up || key->key() == Qt::Key_Down) {
                setCurrentRow((currentRow() + count() + (key->key() == Qt::Key_Down ? 1 : -1)) % count());
                return true;
            }
            break;
        }
        default: break;
        }
    }
    return QListWidget::eventFilter(watched, event);
}
