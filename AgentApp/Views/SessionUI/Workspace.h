#pragma once
#include "PressBinding.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QSet>
#include <QWidget>
#include <functional>
#include <utility>

class IProjectModule;
class IModelSettings;
class ISessionModule;
class IToolRunModule;
class QAction;
class QComboBox;
class QBoxLayout;
class QCheckBox;
class QDialog;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSplitter;
class QTimer;
class QTextBrowser;
class QTreeWidget;
class QTreeWidgetItem;
class ChatTranscript;
class SessionTools;
class RequestPanel;
class ReaAnalysisDialog;

class Workspace final : public QWidget {
public:
    Workspace(IProjectModule&, ISessionModule&, IToolRunModule&, IModelSettings&);
    bool mount();
    void detach();

private:
    void buildNavigation();
    void buildConversation();
    void buildSidebar();
    void showSidebar(bool visible);
    void updateTree(bool creating);
    QJsonObject threadRow(const QString& id) const;
    void updateNavigation(const QJsonObject& state,bool aligned,bool switched);
    void updateMessages(const QJsonObject& state,bool switched,bool busy);
    void discardEmptyDraft(const std::pair<QString,QString>& key);
    void startThread(const QString& profile, const QString& permission);
    void editThread(bool deleting);
    void threadHistoryAction(const QString& action);
    void browseHistory(bool archived);
    void showSearchHit(const QJsonObject& hit);
    void setReadState();
    enum class Catalog { Permissions, Skills, Terminals };
    void showCatalog(Catalog kind);
    void showSessionTools();
    void updateActivities(const QJsonObject& row, bool busy, bool ready);
    void filterTree();
    void openProject();
    void projectPending(bool pending);
    void chooseThreadModel(const QString& preferred = {});
    void renameProject();
    bool canRemoveProject(const QJsonObject& state) const;
    void removeProject();
    void showModels();
    void showRea();
    void updateModels(const QString& selected);
    void updateSkills(const QJsonArray& skills);
    void selectPermission(const QString& mode, bool creating);
    void send();
    void steerNow();
    void submitDraft(const QString& text, const QJsonArray& skills, bool steer);
    bool selectedSkills(const QJsonObject& state, QJsonArray& selected);
    void confirmSteerSkill(bool immediate, const QString& text, std::function<void()> proceed);
    void steerQueued(const QJsonObject& target);
    QJsonObject queueTarget(bool head) const;
    void reviewRecovery();
    void reviewRecoveryIssue();
    void editQueued();
    QDialog* sessionDialog(const char* name, const QString& title);
    bool dialogCurrent(const QDialog* dialog, const QJsonObject& state) const;
    void updateQueueActions();
    void updateInputActions();
    void updateQueue(const QJsonArray& queued, bool switched);
    void schedule();
    void render();
    bool current(const QJsonObject& state) const;
    bool canNavigate(const QJsonObject& state) const;
    void resizeEvent(QResizeEvent*) override;
    bool eventFilter(QObject*, QEvent*) override;

    IProjectModule& projects_;
    ISessionModule& sessions_;
    IToolRunModule& tools_;
    IModelSettings& models_;
    quint64 projectSubscription_ = 0, sessionSubscription_ = 0, modelSubscription_ = 0;
    QTimer* refresh_ = nullptr;
    QPushButton* refreshThreads_ = nullptr;
    QSplitter* split_ = nullptr;
    QWidget* navigation_ = nullptr;
    QWidget* conversation_ = nullptr;
    QLabel *brand_ = nullptr, *connection_ = nullptr, *title_ = nullptr, *usage_ = nullptr, *status_ = nullptr;
    QLabel* mcpStatus_ = nullptr;
    QLabel* reroute_ = nullptr;
    QLabel* reviewer_ = nullptr;
    QLineEdit* search_ = nullptr;
    QTreeWidget* tree_ = nullptr;
    QHash<QString,QTreeWidgetItem*> projectNodes_, threadNodes_;
    QHash<QString,qsizetype> threadIndices_;
    QString treeProject_;
    QAction *renameThread_ = nullptr, *deleteThread_ = nullptr;
    QAction *rename_ = nullptr, *remove_ = nullptr, *create_ = nullptr;
    QAction *archive_ = nullptr, *fork_ = nullptr, *compactThread_ = nullptr;
    QAction *searchHistory_ = nullptr, *archivedThreads_ = nullptr;
    QAction *markRead_ = nullptr, *terminals_ = nullptr, *permissions_ = nullptr, *manageSkills_ = nullptr;
    QString menuReadRevision_;
    bool menuUnread_ = false;
    QString menuTarget_, menuProject_, menuTitle_;
    bool threadPopup_ = false;
    QWidget *activityPanel_ = nullptr, *sidebar_ = nullptr;
    QPushButton* toggleSidebar_ = nullptr;
    QPushButton* sessionTools_ = nullptr;
    QPointer<SessionTools> toolsPanel_;
    bool narrow_ = false, restoreNavigation_ = false;
    QLabel* activityState_ = nullptr;
    QTextBrowser* activities_ = nullptr;
    QString activityId_, activityProgress_;
    QJsonArray activityItems_;
    int runningAgents_ = 0, waitingAgents_ = 0;
    QPushButton* reconnect_ = nullptr;
    QPushButton *earlier_ = nullptr, *latest_ = nullptr, *stop_ = nullptr, *send_ = nullptr, *rea_ = nullptr;
    QPushButton *steer_ = nullptr, *steerNow_ = nullptr, *recover_ = nullptr, *removeQueued_ = nullptr;
    QPushButton *startQueued_ = nullptr, *editQueued_ = nullptr, *reviewIssue_ = nullptr;
    QCheckBox* plan_ = nullptr;
    QComboBox* queue_ = nullptr;
    QWidget* queueBar_ = nullptr;
    ChatTranscript *history_ = nullptr, *thinking_ = nullptr;
    RequestPanel* requests_ = nullptr;
    QPlainTextEdit* input_ = nullptr;
    QBoxLayout* composer_ = nullptr;
    QComboBox *model_ = nullptr, *permission_ = nullptr, *skill_ = nullptr;
    QPointer<ReaAnalysisDialog> preview_;
    QPointer<QDialog> recoveryDialog_;
    QJsonObject reviewedRecovery_;
    QPointer<QDialog> historyDialog_;
    QPointer<QDialog> sessionDialog_;
    QJsonArray threads_, skills_, queued_, conversationRows_, summaryRows_, requestRows_;
    QList<qsizetype> messageSlots_;
    qint64 messagesRevision_ = -1, threadsRevision_ = -1;
    bool lastBusy_ = false;
    enum class Activity { Approval, Input, Optional, Authentication, Reviewing, StrictReview };
    static QString activityLabel(Activity activity,bool compact=false);
    QHash<QString,Activity> waiting_;
    QSet<QString> collapsedProjects_;
    QHash<QString,QSet<QString>> collapsedThreads_;
    QString projectId_, threadId_, profileId_, mode_, steerTurn_;
    PressBinding queuePress_{this};
    QString stopTurn_, pressedThread_, pressedTurn_, queueFingerprint_, queueTurn_;
    bool projectsChanged_ = true, modelsChanged_ = true, canSend_ = false, compact_ = false;
    bool readOnly_ = false, subAgent_ = false;
    bool projectPending_ = false, canSteer_ = false, canReorder_ = false;
    QString selectedTitle_, skillWarning_;
    struct Draft {
        QString text, skillPath, skillName;
        QString steerError, sendError;
        enum class Pending { None, Send, Steer };
        Pending pending = Pending::None;
        bool guiding = false;
        int position = 0;
        quint64 revision = 0;
    };
    QHash<std::pair<QString, QString>, Draft> drafts_;
};
