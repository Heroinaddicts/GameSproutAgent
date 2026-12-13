#pragma once

#include "ICollaborationModule.h"
#include "DeliveryPreview.h"
#include <QDialog>
#include <QSet>

class QComboBox;
class QLabel;
class QPushButton;
class QTabWidget;
class QTextBrowser;

class DispatchRecordCard final : public QDialog {
public:
    DispatchRecordCard(QWidget* parent, IChangeSetModule& changes);
    void Present(const CollaborationRequest& request, const QString& requester, const QString& responder,
                 const QString& turn, const QString& taskTitle, bool showHistory);
    void UpdateRecord(const CollaborationRequest& request);
    void SetProgress(const QString& progress, const QString& detail);
    qint64 Number() const { return record_.number; }
    const CollaborationRequest& Record() const { return record_; }
    QPushButton* WorkflowButton() const { return workflowButton_; }
private:
    QString ActorName(const QString& id) const;
    void RenderOverview();
    void RenderHistory();
    QString Note(const QString& key, const QString& text) const;
    void ShowVersion();
    void hideEvent(QHideEvent* event) override;
    CollaborationRequest record_;
    QString requester_, responder_, turn_, taskTitle_, detail_;
    QSet<QString> expanded_;
    DeliveryPreview preview_;
    QLabel *number_, *route_, *status_;
    QTabWidget* tabs_;
    QTextBrowser *overview_, *history_, *deliveryNote_;
    QComboBox* versions_;
    QPushButton* workflowButton_;
};
