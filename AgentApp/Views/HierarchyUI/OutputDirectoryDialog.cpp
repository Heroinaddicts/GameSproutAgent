#include "OutputDirectoryDialog.h"
#include "IProjectSetup.h"
#include "OutputDirectoryField.h"
#include "../../Modules/Shared/ProjectFileAccess.h"

#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QEvent>
#include <QScreen>
#include <QUrl>

namespace {
QString openDirectory(const QString& path) {
    const auto root = path.left(path.indexOf('/') + 1);
    if (root.isEmpty()) return QStringLiteral("请填写本机目录路径。");
#ifdef Q_OS_WIN
    const auto volume = QDir::toNativeSeparators(root);
    const auto type = GetDriveTypeW(reinterpret_cast<LPCWSTR>(volume.utf16()));
    if (type == DRIVE_REMOTE || type == DRIVE_UNKNOWN || type == DRIVE_NO_ROOT_DIR)
        return QStringLiteral("请选择本机可用磁盘上的目录。");
#endif
    const auto resolved = path == root ? root : ProjectFileAccess::resolve(root, path.mid(root.size()));
    if (resolved.isEmpty())
        return QStringLiteral("目录尚不存在、不可访问或路径含链接。首次输出时会创建缺失的目录。");
    // Hold the directory while handing it to the desktop. Never launch a file or a typed URL.
    const ProjectFileAccess::Directory folder(resolved);
    if (folder.resolved.compare(path, Qt::CaseInsensitive) != 0 || !QFileInfo(folder.resolved).isDir())
        return QStringLiteral("请确认路径指向可访问的本机目录。");
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(folder.resolved)))
        return QStringLiteral("无法打开目录，请检查位置和访问权限。");
    return {};
}
}

OutputDirectoryDialog::OutputDirectoryDialog(const AgentProject& project, IProjectSetup& setup, QWidget* parent)
    : QDialog(parent) {
    setObjectName("outputDirectoryDialog");
    setWindowTitle(QStringLiteral("输出目录 · %1").arg(project.name));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(20, 18, 20, 16);
    layout->setSpacing(12);
    auto* field = new OutputDirectoryField("editOutputDirectory", "browseOutputDirectory");
    field->SetRoot(project.path);
    field->edit->setText(QDir::toNativeSeparators(project.outputDirectory));
    layout->addLayout(field);
    auto* controls = new QHBoxLayout;
    auto* open = new QPushButton(QStringLiteral("打开目录"));
    open->setObjectName("openOutputDirectory");
    open->setAutoDefault(false);
    auto* reset = new QPushButton(QStringLiteral("恢复默认"));
    reset->setObjectName("resetOutputDirectory");
    reset->setAutoDefault(false);
    controls->addWidget(open);
    controls->addWidget(reset);
    controls->addStretch();
    layout->addLayout(controls);
    auto* error = new QLabel;
    error->setObjectName("outputDirectoryError");
    error->setTextFormat(Qt::PlainText);
    error->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    error->setWordWrap(true);
    error->setStyleSheet("color: #a53428;");
    error->hide();
    layout->addWidget(error);
    auto* buttons = new QDialogButtonBox;
    buttons->addButton(QStringLiteral("取消"), QDialogButtonBox::RejectRole)->setObjectName("cancelOutputDirectory");
    auto* save = buttons->addButton(QStringLiteral("保存"), QDialogButtonBox::AcceptRole);
    save->setObjectName("saveOutputDirectory");
    save->setDefault(true);
    layout->addWidget(buttons);

    connect(field->edit, &QLineEdit::textChanged, error, &QWidget::hide);
    connect(reset, &QPushButton::clicked, this, [field, error] {
        field->edit->clear();
        field->edit->setFocus();
        error->hide();
    });
    connect(open, &QPushButton::clicked, this, [field, error] {
        const auto message = openDirectory(field->LocalPath());
        error->setText(message);
        error->setVisible(!message.isEmpty());
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, this, [this, &setup, id = project.id, field, error] {
        QString message;
        if (setup.SetOutputDirectory(id, field->edit->text().trimmed(), message)) {
            accept();
            return;
        }
        error->setText(message.isEmpty() ? QStringLiteral("保存输出目录失败。") : message);
        error->show();
    });
    const int width = qMin(568, screen()->availableGeometry().width() - 32);
    resize(width, layout->totalHeightForWidth(width));
}

bool OutputDirectoryDialog::event(QEvent* event) {
    const bool handled = QDialog::event(event);
    // Wrapped hints and errors must leave enough room for the buttons on narrow screens.
    if (event->type() == QEvent::LayoutRequest || event->type() == QEvent::Resize)
        setMinimumHeight(layout()->totalHeightForWidth(width()));
    return handled;
}
