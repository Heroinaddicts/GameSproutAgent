#pragma once

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>

class IProjectRequirements;
class IRequirementResume;
class ISessionModule;
class QLabel;
class QListWidget;
class QPlainTextEdit;
class QProcess;
class QProgressBar;
class QPushButton;
class QSplitter;
class QTextBrowser;
class QTimer;

class ProjectRequirementsDialog final : public QDialog {
public:
    ProjectRequirementsDialog(IProjectRequirements& requirements, ISessionModule* sessions, const QString& projectId,
                              const QString& projectName, QWidget* parent);
    ~ProjectRequirementsDialog() override;
    void QueueRefresh();

private:
    QWidget* TrackingPage();
    QWidget* SpecPage();
    QWidget* CapabilityPage();
    void ShowCapabilities();
    void DisplayCapabilities(const QJsonObject& data);
    void ProbeCapabilities();
    void StopProbe();
    void resizeEvent(QResizeEvent* event) override;
    void LoadPage(int offset, bool automatic = false);
    void ShowRequirement(const QJsonObject& confirmed = {});
    void CheckWorkspace(const QJsonObject& item, const QJsonArray& checkedCriteria = {});
    void SyncConfirmation(const QString& id, const QJsonObject& result);
    void DisplayWorkspace(const QJsonObject& item, const QJsonObject& result, bool confirmationFailed = false);
    bool HasCriteria(const QJsonObject& item) const;
    void UpdateConfirmation();
    void Resume();
    void Confirm();
    QJsonObject SpecValues() const;
    void LoadSpec();
    void DisplaySpec(const QJsonObject& spec);
    void SaveSpec();
    void UpdateEditor();

    IProjectRequirements& requirements_;
    IRequirementResume* recovery_;
    const QString projectId_;
    QHash<QString, QString> sessionNames_;
    QTimer* refresh_ = nullptr;
    QSplitter* panes_ = nullptr;
    QListWidget* list_ = nullptr;
    QListWidget* checks_ = nullptr;
    QPushButton* confirm_ = nullptr;
    QTextBrowser* details_ = nullptr;
    QLabel *pageLabel_ = nullptr, *notice_ = nullptr;
    QLabel* workspace_ = nullptr;
    QPushButton* recheck_ = nullptr;
    quint64 workspaceGeneration_ = 0;
    QSet<QPair<QString, QString>> pendingConfirmations_;
    QPushButton *previous_ = nullptr, *next_ = nullptr, *resume_ = nullptr;
    QJsonArray items_;
    int offset_ = 0;

    QLabel *revisionLabel_ = nullptr, *specNotice_ = nullptr;
    QPlainTextEdit *text_ = nullptr, *criteria_ = nullptr, *plan_ = nullptr;
    QPushButton *save_ = nullptr, *reload_ = nullptr;
    int revision_ = -1;
    bool conflict_ = false;
    QJsonObject baseline_;
    QTextBrowser* capabilities_ = nullptr;
    QLabel* capabilityNote_ = nullptr;
    QPushButton *probeButton_ = nullptr, *queryButton_ = nullptr;
    QProgressBar* probeProgress_ = nullptr;
    QProcess* probe_ = nullptr;
};
