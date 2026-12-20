#pragma once

#include "InputComposition.h"
#include <QDir>
#include <QFileDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QVBoxLayout>

// Keep the project root separate. Path validation, including mapped drives, runs on submission.
class AdditionalDirectoriesField final : public QVBoxLayout {
public:
    explicit AdditionalDirectoriesField(QLineEdit* root, const QStringList& initial = {}) {
        setSpacing(7);
        auto* caption = new QLabel(QStringLiteral("附加工作目录（可选）"));
        caption->setObjectName("setupLabel");
        caption->setBuddy(input_);
        addWidget(caption);

        input_->setObjectName("additionalDirectoryInput");
        input_->setClearButtonEnabled(true);
#ifdef Q_OS_WIN
        input_->setPlaceholderText(QStringLiteral("输入现有目录的绝对路径，支持映射盘"));
#else
        input_->setPlaceholderText(QStringLiteral("输入现有目录的绝对路径"));
#endif
        input_->installEventFilter(this);
        new InputComposition(input_);
        auto* browse = new QPushButton(QStringLiteral("浏览添加…"));
        browse->setObjectName("browseProjectAdditionalDirectory");
        browse->setAutoDefault(false);
        auto* add = new QPushButton(QStringLiteral("添加"));
        add->setObjectName("addAdditionalDirectory");
        add->setAutoDefault(false);
        add->setEnabled(false);
        auto* row = new QHBoxLayout;
        row->addWidget(input_, 1);
        row->addWidget(browse);
        row->addWidget(add);
        addLayout(row);

        list_->setObjectName("additionalDirectoryList");
        list_->setAccessibleName(QStringLiteral("附加工作目录"));
        list_->setSelectionMode(QAbstractItemView::ExtendedSelection);
        list_->setTextElideMode(Qt::ElideMiddle);
        list_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        list_->setFixedHeight(64);
        remove_->setObjectName("removeAdditionalDirectory");
        remove_->setAutoDefault(false);
        remove_->setEnabled(false);
        auto* entries = new QHBoxLayout;
        entries->addWidget(list_, 1);
        entries->addWidget(remove_, 0, Qt::AlignTop);
        addLayout(entries);
        for (const auto& path : initial) Append(path);
        if (initial.isEmpty()) {
            list_->hide();
            remove_->hide();
        }
        auto* hint = new QLabel(QStringLiteral("主会话下一轮起按当前权限使用这些目录。移除不删除文件，输出目录单独设置。"));
        hint->setObjectName("setupHint");
        hint->setWordWrap(true);
        addWidget(hint);

        connect(input_, &QLineEdit::textChanged, this, [add](const QString& text) {
            add->setEnabled(!text.trimmed().isEmpty());
        });
        connect(add, &QPushButton::clicked, this, &AdditionalDirectoriesField::AddInput);
        connect(browse, &QPushButton::clicked, this, [this, root] {
            const auto path = QFileDialog::getExistingDirectory(parentWidget(), QStringLiteral("选择附加工作目录"),
                input_->text().isEmpty() ? root->text() : input_->text(),
                QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
            if (path.isEmpty()) return;
            input_->setText(QDir::toNativeSeparators(path));
            AddInput();
        });
        connect(list_, &QListWidget::itemSelectionChanged, this, [this] {
            remove_->setEnabled(!list_->selectedItems().isEmpty());
        });
        connect(remove_, &QPushButton::clicked, this, [this] {
            for (auto* item : list_->selectedItems()) delete item;
            if (!list_->count()) {
                list_->hide();
                remove_->hide();
                input_->setFocus();
            }
        });
    }

    void ClearErrorOnChange(QLabel* error) {
        connect(input_, &QLineEdit::textChanged, error, &QWidget::hide);
        connect(list_->model(), &QAbstractItemModel::rowsRemoved, error, &QWidget::hide);
    }

    QStringList Directories() const {
        QStringList paths;
        for (int i = 0; i < list_->count(); ++i) paths.append(list_->item(i)->text());
        // Saving directly after pasting a path should also submit that directory.
        const auto pending = input_->text().trimmed();
        if (!pending.isEmpty()) paths.append(pending);
        return paths;
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (watched == input_) {
            if (event->type() == QEvent::EnabledChange) list_->setEnabled(input_->isEnabled());
            if (event->type() == QEvent::KeyPress && !input_->text().trimmed().isEmpty()) {
                const auto key = static_cast<QKeyEvent*>(event)->key();
                if (key == Qt::Key_Return || key == Qt::Key_Enter) {
                    AddInput();
                    return true;
                }
            }
        }
        return QVBoxLayout::eventFilter(watched, event);
    }

private:
    void Append(const QString& path) {
        auto* item = new QListWidgetItem(QDir::toNativeSeparators(path), list_);
        item->setToolTip(item->text());
    }

    void AddInput() {
        const auto path = input_->text().trimmed();
        if (path.isEmpty()) return;
        Append(path);
        list_->show();
        remove_->show();
        list_->setCurrentRow(list_->count() - 1, QItemSelectionModel::ClearAndSelect);
        input_->clear();
        input_->setFocus();
    }

    QLineEdit* const input_ = new QLineEdit;
    QListWidget* const list_ = new QListWidget;
    QPushButton* const remove_ = new QPushButton(QStringLiteral("移除"));
};
