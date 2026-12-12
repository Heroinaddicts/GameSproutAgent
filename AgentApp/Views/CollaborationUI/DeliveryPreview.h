#pragma once

#include "IChangeSetModule.h"

class QComboBox;
class QPlainTextEdit;

// One pending read per preview. Rapid selection changes retain only the latest target.
class DeliveryPreview final {
public:
    enum class Selection { FirstFile, Explicit };
    void Bind(IChangeSetModule& changes, QComboBox& paths, QPlainTextEdit& preview, Selection selection);
    void Load(const QString& project, const QString& snapshot);
    void Clear();

private:
    void ReadCurrent();
    void ShowFile();
    IChangeSetModule* changes_ = nullptr;
    QComboBox* paths_ = nullptr;
    QPlainTextEdit* preview_ = nullptr;
    Selection selection_ = Selection::FirstFile;
    QString project_, snapshot_;
    QList<ChangeSetFile> files_;
    quint64 generation_ = 0;
    bool reading_ = false;
};
