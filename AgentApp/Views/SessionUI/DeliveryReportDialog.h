#pragma once

class QString;
class QWidget;
struct ChangeSetFile;

void ShowDeliveryReport(QWidget* parent, const QString& title, const ChangeSetFile& file);
void ShowDeliveryNote(QWidget* parent, const QString& title, const QString& note);
