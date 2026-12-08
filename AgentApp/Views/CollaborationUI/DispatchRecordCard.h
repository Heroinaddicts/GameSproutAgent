#pragma once

#include "ICollaborationModule.h"
#include "IChangeSetModule.h"
#include <QDialog>
#include <QSet>

class QComboBox;
class QLabel;
class QPlainTextEdit;
class QTabWidget;
class QTextBrowser;

void ShowArchivedFile(QPlainTextEdit& preview, const ChangeSetFile& file);

class DispatchRecordCard final : public QDialog {
public:
    DispatchRecordCard(QWidget* parent, IChangeSetModule& changes);
    void Present(const CollaborationRequest& request, const QString& requester, const QString& responder,
                 const QString& turn, const QString& taskTitle, bool showHistory);
    void UpdateRecord(const CollaborationRequest& request);
    void SetProgress(const QString& progress, const QString& detail);
    qint64 Number() const { return record_.number; }
private:
    QString ActorName(const QString& id) const;
    void RenderOverview();
    void RenderHistory();
    QString Note(const QString& key, const QString& text) const;
    void ShowVersion();
    void ShowFile();
    IChangeSetModule& changes_;
    CollaborationRequest record_;
    QString requester_, responder_, turn_, taskTitle_, detail_, loadedSnapshot_;
    QSet<QString> expanded_;
    QList<ChangeSetFile> files_;
    QLabel *number_, *route_, *status_;
    QTabWidget* tabs_;
    QTextBrowser *overview_, *history_, *deliveryNote_;
    QComboBox *versions_, *paths_;
    QPlainTextEdit* preview_;
};
