#include "SkillSuggestions.h"

#include <QApplication>
#include <QKeyEvent>
#include <QPlainTextEdit>
#include <climits>
#include <cstdio>
#include <stdexcept>

struct INativeSkills::Binding {
    QString name;
};

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

class Skills final : public INativeSkills {
public:
    Choice guide = std::make_shared<const Binding>(Binding{"guide"});
    Choice other = std::make_shared<const Binding>(Binding{"other"});

    void ListSkills(const QString&, Callback callback) override {
        callback({{"guide", {}, guide}, {"other", {}, other}}, {});
    }
    QString SkillName(const Choice& choice) const override { return choice ? choice->name : QString{}; }
    QJsonArray EncodeSkills(const Selection&) const override { return {}; }
    bool DecodeSkills(const QJsonArray&, Selection&) const override { return false; }
};

void exercise() {
    Skills skills;
    QWidget panel;
    panel.resize(600, 400);
    QPlainTextEdit input(&panel);
    input.setGeometry(0, 300, 600, 100);
    SkillSuggestions list(&panel, &input, skills);
    AgentSession owner;
    owner.id = "primary";
    owner.threadId = "original-thread";
    list.SetOwner(owner);
    panel.show();
    QApplication::processEvents();
    auto capture = [&] {
        AgentDraft draft;
        draft.threadId = owner.threadId;
        draft.text = input.toPlainText();
        check(list.Selected(owner.id, draft.text, draft.skills, draft.skillSpans), "Selection no longer matches the editor");
        return draft;
    };
    auto restore = [&](const AgentDraft& draft) {
        list.SetOwner({});
        input.setPlainText(draft.text);
        list.SetOwner(owner);
        return list.Restore(owner.id, draft);
    };
    auto replace = [&](int first, int end, const QString& replacement) {
        QTextCursor cursor(input.document());
        cursor.setPosition(first);
        cursor.setPosition(end, QTextCursor::KeepAnchor);
        cursor.insertText(replacement);
        input.setTextCursor(cursor);
    };
    auto choose = [&](const QString& prefix) {
        input.insertPlainText(prefix);
        check(list.isVisible() && list.count() == 1, "Expected exactly one offered skill");
        QKeyEvent accept(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
        QApplication::sendEvent(&input, &accept);
    };

    const QString prefix = QStringLiteral("示例🌱\n$guide 和 ");
    input.insertPlainText(prefix);
    check(capture().skills.isEmpty(), "Ordinary text selected a skill");
    choose("$gu");
    const auto original = capture();
    const int second = int(prefix.size());
    check(original.text == prefix + "$guide " && original.skills == INativeSkills::Selection{skills.guide} &&
          original.skillSpans == QList<AgentSkillSpan>{{second, "$guide"}}, "Incorrect UTF-16 location or binding");
    check(restore(original), "Recovery with a same-named literal failed");
    replace(second, second + 6, {});
    check(capture().skills.isEmpty() && input.toPlainText().contains("$guide"),
          "Deleting a choice transferred permission to a literal");
    replace(second, second, "$guide");
    check(capture().skills.isEmpty(), "Retyping a deleted choice restored permission");

    check(restore(original), "Second recovery failed");
    const int first = int(prefix.indexOf("$guide"));
    replace(first, first + 6, {});
    auto moved = capture();
    check(moved.skills == original.skills && moved.skillSpans == QList<AgentSkillSpan>{{second - 6, "$guide"}},
          "Removing a literal dropped the explicit choice");
    replace(0, 0, QStringLiteral("🌱"));
    check(capture().skillSpans.first().start == second - 4, "A surrogate pair shifted the selection incorrectly");
    replace(second + 2, second + 2, "-extra");
    check(capture().skills.isEmpty(), "Extending a name kept the shorter skill");

    check(restore(original), "Could not restore for insertion");
    input.moveCursor(QTextCursor::Start);
    choose("$ot");
    const auto both = capture();
    check(both.skills == INativeSkills::Selection{skills.other, skills.guide} &&
          both.skillSpans == QList<AgentSkillSpan>{{0, "$other"}, {second + 7, "$guide"}},
          "Locations did not follow document order");
    check(!list.Restore("foreign-session", both) && capture().skills == both.skills,
          "Another session changed the active choices");
    list.SetOwner({});
    input.setPlainText("another session");
    list.SetOwner(owner);
    INativeSkills::Selection selected;
    QList<AgentSkillSpan> locations;
    check(!list.Selected(owner.id, input.toPlainText(), selected, locations) && selected.isEmpty() && locations.isEmpty(),
          "A mismatching document exported stale choices");
    check(restore(both) && capture().skills == both.skills, "Multiple choices changed on restore");
    for (int corrupt = 0; corrupt < 9; ++corrupt) {
        auto bad = both;
        switch (corrupt) {
        case 0: bad.skillSpans.last().start = -1; break;
        case 1: bad.skillSpans.last().start = INT_MAX; break;
        case 2: bad.skillSpans.last().start++; break;
        case 3: bad.skillSpans.last().text = "$other"; break;
        case 4: bad.skillSpans.removeLast(); break;
        case 5: bad.skillSpans.last() = bad.skillSpans.first(); bad.skills.last() = bad.skills.first(); break;
        case 6: bad.skills.last() = skills.other; break;
        case 7: bad.threadId = "replacement-thread"; break;
        case 8: bad.text.insert(bad.skillSpans.last().start + 6, "-longer"); break;
        }
        check(!restore(bad) && capture().skills.isEmpty() && input.toPlainText() == bad.text,
              "A bad location must request reselection and preserve only plain text");
    }
}
} // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    try {
        exercise();
        std::puts("Verified exact skill spans, same-name edits, UTF-16 offsets and ambiguous recovery");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Skill spans: %s\n", error.what());
        return 1;
    }
}
