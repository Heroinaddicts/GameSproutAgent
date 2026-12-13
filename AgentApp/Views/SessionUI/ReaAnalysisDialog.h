#pragma once

#include <QDialog>
#include <QJsonObject>
#include <atomic>
#include <memory>

class IReaPreview;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSplitter;
class QTextBrowser;

class ReaAnalysisDialog final : public QDialog {
public:
    ReaAnalysisDialog(const QString& projectId, const QString& projectPath, IReaPreview* preview, QWidget* parent);
    ~ReaAnalysisDialog() override;
    QString projectId() const { return projectId_; }
    QString request() const { return request_; }
    void accept() override;
    void done(int result) override;

private:
    void resizeEvent(QResizeEvent* event) override;
    QJsonObject arguments();
    void preview();
    void resetPreview();
    void setBusy(bool busy);
    QString projectId_, root_, request_;
    IReaPreview* preview_ = nullptr;
    std::shared_ptr<std::atomic_bool> running_;
    QSplitter* split_ = nullptr;
    QLineEdit* path_ = nullptr;
    QLineEdit* query_ = nullptr;
    QComboBox* view_ = nullptr;
    QPushButton* inspect_ = nullptr;
    QPushButton* cancel_ = nullptr;
    QTextBrowser* result_ = nullptr;
    QLabel* error_ = nullptr;
};
