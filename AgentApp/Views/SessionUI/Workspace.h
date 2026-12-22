#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QSet>
#include <QWidget>
#include <utility>

class IProjectModule;
class IModelSettings;
class ISessionModule;
class IToolRunModule;
class QAction;
class QComboBox;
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
    void updateTree(const QJsonArray& threads, bool creating);
    void startThread(const QString& profile, const QString& permission);
    void editThread(bool deleting);
    void threadHistoryAction(const QString& action);
    void browseHistory(bool archived);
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
    void steerQueued();
    void reviewRecovery();
    void updateQueueActions();
    void updateInputActions();
    void updateQueue(const QJsonArray& queued, bool switched);
    void schedule();
    void render();
    bool current(const QJsonObject& state) const;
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
    QLineEdit* search_ = nullptr;
    QTreeWidget* tree_ = nullptr;
    QAction *renameThread_ = nullptr, *deleteThread_ = nullptr;
    QAction *rename_ = nullptr, *remove_ = nullptr, *create_ = nullptr;
    QAction *archive_ = nullptr, *fork_ = nullptr, *compactThread_ = nullptr;
    QString menuTarget_;
    QWidget *activityPanel_ = nullptr, *sidebar_ = nullptr;
    QPushButton* toggleSidebar_ = nullptr;
    bool narrow_ = false, restoreNavigation_ = false;
    QLabel* activityState_ = nullptr;
    QTextBrowser* activities_ = nullptr;
    QString activityId_, activityText_;
    int runningAgents_ = 0, waitingAgents_ = 0;
    QPushButton* reconnect_ = nullptr;
    QPushButton *earlier_ = nullptr, *latest_ = nullptr, *stop_ = nullptr, *send_ = nullptr, *rea_ = nullptr;
    QPushButton *steer_ = nullptr, *recover_ = nullptr, *removeQueued_ = nullptr;
    QCheckBox* plan_ = nullptr;
    QComboBox* queue_ = nullptr;
    QWidget* queueBar_ = nullptr;
    ChatTranscript *history_ = nullptr, *thinking_ = nullptr;
    RequestPanel* requests_ = nullptr;
    QPlainTextEdit* input_ = nullptr;
    QComboBox *model_ = nullptr, *permission_ = nullptr, *skill_ = nullptr;
    QPointer<ReaAnalysisDialog> preview_;
    QPointer<QDialog> historyDialog_;
    QJsonArray threads_, skills_, queued_, projected_, conversationRows_, summaryRows_;
    QSet<QString> waiting_, collapsed_;
    QString projectId_, threadId_, profileId_, mode_;
    bool projectsChanged_ = true, modelsChanged_ = true, canSend_ = false, compact_ = false;
    bool readOnly_ = false, subAgent_ = false;
    bool projectPending_ = false, canSteer_ = false, queueInput_ = false;
    QString selectedTitle_;
    struct Draft {
        QString text, skillPath, skillName;
        QString steerError;
        QJsonObject recovery;
        int position = 0;
        quint64 revision = 0, sentRevision = 0;
        qint64 receiptBeforeSend = -1;
        void submitted(const QJsonObject& state) {
            receiptBeforeSend = state.value("inputReceipt").toInteger();
            sentRevision = revision;
        }
    };
    QHash<std::pair<QString, QString>, Draft> drafts_;
};
