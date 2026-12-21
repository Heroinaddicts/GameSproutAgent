#pragma once

#include <QJsonObject>
#include <QPointer>
#include <QWidget>

class ISessionModule;
class QDialog;
class QLabel;
class QPushButton;
class QTextBrowser;

// Holds only what was displayed. The session owns the live server request.
class RequestPanel final : public QWidget {
public:
    explicit RequestPanel(ISessionModule& sessions);
    void display(const QJsonObject& state);
private:
    void decide(bool accept);
    void ask();
    void askService();
    void configureOptions(const QJsonArray& decisions);
    void reply(const QJsonObject& result, const QString& error = {});

    ISessionModule& sessions_;
    QJsonObject shown_;
    QString project_, thread_;
    QLabel* title_;
    QTextBrowser* details_;
    QPushButton *approve_, *decline_, *options_;
    QPointer<QDialog> questions_;
};
