#pragma once

#include <QDialog>
#include <QStringList>

class DirectoryPicker final : public QDialog {
public:
    DirectoryPicker(const QString& root, const QStringList& initial, QWidget* parent);
    QStringList directories;
};
