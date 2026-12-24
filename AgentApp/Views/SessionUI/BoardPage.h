#pragma once
#include <QJsonObject>
#include <QWidget>

class SessionTools;
class QLineEdit;
class QLabel;
class QListWidget;
class QPlainTextEdit;
class QPushButton;

class BoardPage final : public QWidget {
public:
    explicit BoardPage(SessionTools& tools);
    void setAvailable(bool available);
    void activate();
private:
    void load(const QString& operation, QJsonObject arguments, bool more = false);
    void openSelected();
    void selectRow();
    void readBody(bool next);
    void actions();
    QJsonObject selected() const;
    SessionTools& tools_;
    QLineEdit* query_;
    QPushButton *home_, *search_, *back_, *more_, *open_, *nextPart_;
    QListWidget* rows_;
    QPlainTextEdit* body_;
    QLabel *context_, *status_;
    QString operation_, cursor_, channel_;
    QJsonObject arguments_;
    qint64 offset_ = 0, total_ = 0;
    bool available_ = false, busy_ = false, opened_ = false;
    quint64 revision_ = 0;
};
