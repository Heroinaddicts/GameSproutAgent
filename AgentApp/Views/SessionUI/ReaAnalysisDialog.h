#pragma once

#include <QDialog>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <atomic>
#include <memory>

struct AgentProject;
class IReaPreview;
class QBoxLayout;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QRadioButton;
class QSplitter;
class QTextBrowser;
class QTimer;

class ReaAnalysisDialog final : public QDialog {
public:
    ReaAnalysisDialog(const AgentProject& project, IReaPreview* preview, QWidget* parent);
    ~ReaAnalysisDialog() override;
    QString projectId() const { return projectId_; }
    QString request() const { return request_; }
    void setMcpStatus(const QString& status, const QString& detail);
    void setDraftEnabled(bool enabled);
    void accept() override;
    void done(int result) override;

private:
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void populateViews();
    void updateFileInputs(const QString& id);
    QString projectTarget(QLineEdit* input, bool directory = false);
    QJsonObject arguments();
    void preview();
    void loadPage();
    QList<int>& offsets() { return method_.isEmpty() ? listOffsets_ : instructionOffsets_; }
    void resetPreview();
    void setBusy(bool busy);
    QString projectId_, root_, request_;
    const QString previewSession_;
    IReaPreview* preview_ = nullptr;
    QLabel* mcpStatus_ = nullptr;
    std::shared_ptr<std::atomic_bool> running_;
    QSplitter* split_ = nullptr;
    QLineEdit* path_ = nullptr;
    QString alternatePath_;
    bool directoryMode_ = false;
    QLineEdit* other_ = nullptr;
    QString materialView_, comparisonPath_;
    QRadioButton* baseTarget_ = nullptr;
    QRadioButton* otherTarget_ = nullptr;
    QLineEdit* query_ = nullptr;
    QLineEdit *typeNames_ = nullptr, *declaringTypes_ = nullptr;
    QComboBox* collection_ = nullptr;
    QCheckBox* availableOnly_ = nullptr;
    QCheckBox* allPlatforms_ = nullptr;
    QTimer* inventorySearch_ = nullptr;
    QSet<QString> inventoryLinks_;
    QBoxLayout* selector_ = nullptr;
    QComboBox* group_ = nullptr;
    QComboBox* view_ = nullptr;
    QComboBox* limit_ = nullptr;
    QPushButton* insert_ = nullptr;
    QPushButton* inspect_ = nullptr;
    QPushButton* cancel_ = nullptr;
    QWidget* pages_ = nullptr;
    QPushButton* back_ = nullptr;
    QPushButton* previous_ = nullptr;
    QPushButton* next_ = nullptr;
    QLabel* page_ = nullptr;
    QString method_, fileSha256_;
    QList<int> listOffsets_{0}, instructionOffsets_{0};
    int nextOffset_ = -1;
    QTextBrowser* result_ = nullptr;
    QLabel* error_ = nullptr;
};
