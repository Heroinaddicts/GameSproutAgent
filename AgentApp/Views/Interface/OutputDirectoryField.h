#pragma once

#include <QDir>
#include <QFileDialog>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>

// The placeholder follows the project root. Only explicit input is sent to the project module.
class OutputDirectoryField final : public QVBoxLayout {
public:
    OutputDirectoryField(const char* editName, const char* browseName) {
        setSpacing(7);
        edit->setObjectName(editName);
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
        auto* hint = new QLabel(QStringLiteral("留空使用根目录下的 Output。相对路径以项目根目录为准。本轮指定位置优先。"));
        hint->setObjectName("setupHint");
        hint->setWordWrap(true);
        addWidget(hint);
        connect(browse, &QPushButton::clicked, this, [this] {
            auto initial = LocalPath();
            if (initial.isEmpty() || !QDir(initial).exists()) initial = root_;
            const auto path = QFileDialog::getExistingDirectory(parentWidget(), QStringLiteral("选择输出目录"), initial);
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

private:
    void UpdateHint() {
        const auto path = LocalPath();
        const auto display = !path.isEmpty() ? QDir::toNativeSeparators(path)
            : edit->text().isEmpty() ? edit->placeholderText() : edit->text();
        edit->setToolTip(display.toHtmlEscaped());
    }
    QString root_;
};
