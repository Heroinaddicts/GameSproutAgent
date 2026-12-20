#pragma once

#include "IProjectSetup.h"
#include "InputComposition.h"
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QFileDialog>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QVBoxLayout>

// The placeholder follows the project root. Only explicit input is sent to the project module.
class OutputDirectoryField final : public QVBoxLayout {
public:
    OutputDirectoryField(const char* editName, const char* browseName) {
        setSpacing(7);
        edit->setObjectName(editName);
        new InputComposition(edit);
        edit->setClearButtonEnabled(true);
        auto* caption = new QLabel(QStringLiteral("输出目录"));
        caption->setObjectName("setupLabel");
        caption->setBuddy(edit);
        addWidget(caption);
        auto* row = new QHBoxLayout;
        auto* browse = new QPushButton(QStringLiteral("选择目录…"));
        browse->setObjectName(browseName);
        browse->setAutoDefault(false);
        row->addWidget(edit, 1);
        row->addWidget(browse);
        addLayout(row);
        auto* hint = new QLabel(QStringLiteral("留空使用项目下的 Output。相对路径以项目根目录为准，普通会话中指定的位置优先。"
                                             "主、子会话和获授权的工单可在此新建输出文件。")
#ifdef Q_OS_WIN
            + QStringLiteral("支持已映射的网络驱动器。")
#endif
        );
        hint->setObjectName("setupHint");
        hint->setWordWrap(true);
        addWidget(hint);
        connect(browse, &QPushButton::clicked, this, [this] {
            auto initial = LocalPath();
            if (initial.isEmpty()) initial = root_;
            const auto path = QFileDialog::getExistingDirectory(parentWidget(), QStringLiteral("选择输出目录"), initial,
                QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
            if (!path.isEmpty()) edit->setText(QDir::toNativeSeparators(path));
        });
        connect(edit, &QLineEdit::textChanged, this, [this] { UpdateHint(); });
        SetRoot({});
    }

    void SetRoot(const QString& root) {
        root_ = QDir::fromNativeSeparators(root.trimmed());
        const auto path = root_.isEmpty() ? QStringLiteral("项目根目录/Output") : QDir(root_).filePath("Output");
        edit->setPlaceholderText(QDir::toNativeSeparators(path));
        UpdateHint();
    }

    // Lexical preview only. Saving and validation belong to IProjectSetup.
    QString LocalPath() const {
        auto path = QDir::fromNativeSeparators(edit->text().trimmed());
        if (path.isEmpty()) path = QStringLiteral("Output");
        if (QDir::isRelativePath(path)) {
            path = QDir::cleanPath(path);
            if (!QDir::isAbsolutePath(root_) || path.contains(':') || path == ".." || path.startsWith("../")) return {};
            path = QDir(root_).filePath(path);
        }
        if (path.startsWith("//") || path.contains(QChar::Null)) return {};
#ifdef Q_OS_WIN
        if (path.size() < 3 || !path[0].isLetter() || path.mid(1, 2) != ":/" || path.mid(2).contains(':')) return {};
#else
        if (!path.startsWith('/')) return {};
#endif
        return QDir::cleanPath(path);
    }

    QLineEdit* const edit = new QLineEdit;

    // The same pending request owns creation, project edits and the output shortcut.
    // A slow share must not freeze the window or commit after the user cancels.
    void Submit(QDialog* dialog, IProjectSetup& projects, const QString& id, ProjectSetup setup,
                QLabel* error, QPushButton* save, QPushButton* cancel) {
        if (dialog->property("projectSaving").toBool()) return;
        dialog->setProperty("projectSaving", true);
        auto* request = new QObject(dialog);
        connect(dialog, &QDialog::rejected, request, [request] { delete request; });
        error->hide();
        const auto caption = save->text();
        save->setText(QStringLiteral("正在检查目录…"));
        QList<QPointer<QWidget>> controls;
        for (auto* widget : dialog->findChildren<QWidget*>()) {
            if (widget != cancel && widget->isEnabled() && (qobject_cast<QLineEdit*>(widget)
                    || qobject_cast<QAbstractButton*>(widget) || qobject_cast<QComboBox*>(widget))) {
                controls.append(widget);
                widget->setEnabled(false);
            }
        }
        projects.SubmitProject(id, std::move(setup), request,
            [dialog, error, controls, request, save, caption](QString message) {
                request->deleteLater();
                dialog->setProperty("projectSaving", false);
                for (const auto& widget : controls) if (widget) widget->setEnabled(true);
                save->setText(caption);
                if (message.isEmpty()) return dialog->accept();
                error->setText(message);
                error->show();
            });
    }

private:
    void UpdateHint() {
        const auto path = LocalPath();
        const auto display = !path.isEmpty() ? QDir::toNativeSeparators(path)
            : edit->text().isEmpty() ? edit->placeholderText() : edit->text();
        edit->setToolTip(display.toHtmlEscaped());
    }
    QString root_;
};
