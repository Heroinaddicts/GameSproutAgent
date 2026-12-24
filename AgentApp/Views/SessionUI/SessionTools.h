#pragma once

#include "ISessionModule.h"
#include <QPointer>
#include <QTabWidget>

class QLabel;
class QComboBox;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QListWidget;
class BoardPage;

// One modeless view of a specific native root. Queries only run on opening
// the relevant page or on explicit user actions.
class SessionTools final : public QTabWidget {
public:
    SessionTools(ISessionModule& sessions, const QString& thread, std::function<bool()> valid);
    void display(const QJsonObject& state);
    void openPage(int index);
    void readBoard(const QString& operation, QJsonObject arguments, ISessionModule::Reply done);
private:
    void request(const QString& method, QJsonObject params, ISessionModule::Reply done);
    void buildGoal();
    void buildHooks();
    void refreshGoal(const QJsonObject& state, bool reload = false);
    void goalAction(const QString& action);
    void listHooks(QJsonObject trust = {});
    void showHookRuns(const QJsonArray& rows);
    ISessionModule& sessions_;
    const QString thread_;
    std::function<bool()> valid_;
    QLabel *goalState_, *goalUsage_, *goalNotice_, *resumeReason_;
    QPlainTextEdit* objective_;
    QLineEdit* budget_;
    QComboBox* budgetMode_;
    QPushButton *save_, *toggle_, *clear_, *get_, *resume_;
    QJsonObject original_;
    bool initialized_ = false, editing_ = false, sending_ = false, filling_ = false;
    bool objectiveChanged_ = false, hasObjective_ = false;
    BoardPage* board_;
    QLabel *hooksStatus_, *runState_;
    QListWidget *hooks_, *runs_;
    QPushButton *trust_, *refreshHooks_;
    QJsonArray hookRuns_;
    bool hooksOpened_ = false;
};
