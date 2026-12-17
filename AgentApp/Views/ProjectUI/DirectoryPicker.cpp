#include "DirectoryPicker.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileSystemModel>
#include <QLabel>
#include <QPushButton>
#include <QTreeView>
#include <QVBoxLayout>

namespace {
class DirectoryModel final : public QFileSystemModel {
public:
    DirectoryModel(const QString& root, QStringList& checked, QObject* parent)
        : QFileSystemModel(parent), root_(root), checked_(checked) {
        setOption(QFileSystemModel::DontResolveSymlinks);
        setFilter(QDir::AllDirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::NoSymLinks);
    }
    Qt::ItemFlags flags(const QModelIndex& index) const override {
        return QFileSystemModel::flags(index) | Qt::ItemIsUserCheckable;
    }
    QVariant data(const QModelIndex& index, int role) const override {
        if (index.column() == 0 && role == Qt::CheckStateRole)
            return checked_.contains(root_.relativeFilePath(filePath(index))) ? Qt::Checked : Qt::Unchecked;
        return QFileSystemModel::data(index, role);
    }
    bool setData(const QModelIndex& index, const QVariant& value, int role) override {
        if (index.column() != 0 || role != Qt::CheckStateRole)
            return QFileSystemModel::setData(index, value, role);
        const auto path = root_.relativeFilePath(filePath(index));
        if (value.toInt() == Qt::Checked) {
            if (!checked_.contains(path)) checked_.append(path);
        } else checked_.removeAll(path);
        emit dataChanged(index, index, {role});
        return true;
    }
private:
    QDir root_;
    QStringList& checked_;
};
}

DirectoryPicker::DirectoryPicker(const QString& root, const QStringList& initial, QWidget* parent)
    : QDialog(parent), directories(initial) {
    setObjectName("scopePicker");
    setWindowTitle(QStringLiteral("选择职责目录"));
    resize(500, 480);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(20, 18, 20, 18);
    layout->addWidget(new QLabel(QStringLiteral("勾选此会话负责的目录，首选目录将用作默认工作目录。")));
    auto* rootCheck = new QCheckBox(QStringLiteral("项目根目录（.）"));
    rootCheck->setChecked(directories.contains("."));
    layout->addWidget(rootCheck);
    connect(rootCheck, &QCheckBox::toggled, this, [this](bool checked) {
        if (checked) directories.append(".");
        else directories.removeAll(".");
    });
    auto* tree = new QTreeView;
    tree->setObjectName("scopeTree");
    auto* model = new DirectoryModel(root, directories, tree);
    const auto index = model->setRootPath(root);
    if (index.isValid()) {
        tree->setModel(model);
        tree->setRootIndex(index);
    }
    for (int i = 1; i < model->columnCount(); ++i) tree->hideColumn(i);
    tree->setHeaderHidden(true);
    tree->setUniformRowHeights(true);
    layout->addWidget(tree);
    auto* buttons = new QDialogButtonBox;
    buttons->addButton(QStringLiteral("取消"), QDialogButtonBox::RejectRole);
    buttons->addButton(QStringLiteral("使用所选目录"), QDialogButtonBox::AcceptRole)->setObjectName("acceptScopes");
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
}
