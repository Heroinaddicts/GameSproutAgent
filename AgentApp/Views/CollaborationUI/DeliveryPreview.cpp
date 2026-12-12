#include "DeliveryPreview.h"

#include <QComboBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QSignalBlocker>

void DeliveryPreview::Bind(IChangeSetModule& changes, QComboBox& paths, QPlainTextEdit& preview, Selection selection) {
    changes_ = &changes;
    paths_ = &paths;
    preview_ = &preview;
    selection_ = selection;
    QObject::connect(paths_, &QComboBox::currentIndexChanged, paths_, [this] { ShowFile(); });
    Clear();
}

void DeliveryPreview::Clear() {
    ++generation_;
    project_.clear();
    snapshot_.clear();
    files_.clear();
    QSignalBlocker guard(paths_);
    paths_->clear();
    paths_->hide();
    preview_->clear();
    preview_->setToolTip({});
    preview_->setPlaceholderText({});
    preview_->hide();
}

void DeliveryPreview::Load(const QString& project, const QString& snapshot) {
    if (!snapshot.isEmpty() && project_ == project && snapshot_ == snapshot) return;
    Clear();
    if (snapshot.isEmpty()) return;
    project_ = project;
    snapshot_ = snapshot;
    preview_->setPlaceholderText(QStringLiteral("正在读取交付快照…"));
    preview_->show();
    if (!reading_) ReadCurrent();
}

void DeliveryPreview::ReadCurrent() {
    reading_ = true;
    changes_->ReadAsync(project_, snapshot_,
        [this, owner = QPointer<QComboBox>(paths_), generation = generation_](
                const QList<ChangeSetFile>& files, const QString& error) {
            if (!owner) return;
            reading_ = false;
            if (generation != generation_) {
                if (!snapshot_.isEmpty()) ReadCurrent();
                return;
            }
            preview_->setPlaceholderText({});
            if (!error.isEmpty()) {
                snapshot_.clear(); // A subsequent selection can retry.
                preview_->setPlainText(QStringLiteral("读取交付快照失败\n") + error);
                return;
            }
            files_ = files;
            {
                QSignalBlocker guard(paths_);
                if (!files_.isEmpty() && selection_ == Selection::Explicit)
                    paths_->addItem(QStringLiteral("选择文件预览"));
                for (const auto& file : files) paths_->addItem(file.path);
            }
            paths_->setVisible(!files_.isEmpty());
            ShowFile();
        });
}

void DeliveryPreview::ShowFile() {
    const int i = paths_->currentIndex() - (selection_ == Selection::Explicit ? 1 : 0);
    const bool selected = i >= 0 && i < files_.size();
    preview_->setVisible(selected);
    if (!selected) {
        preview_->clear();
        preview_->setToolTip({});
        return;
    }
    const auto& file = files_.at(i);
    const auto meta = QStringLiteral("%1 字节 · SHA-256 %2").arg(file.content.size()).arg(file.sha256);
    preview_->setToolTip(meta);
    if (!file.utf8Text) {
        preview_->setPlainText(QStringLiteral("二进制或非 UTF-8 文件\n") + meta);
        return;
    }
    constexpr qsizetype limit = 64 * 1024;
    qsizetype length = qMin(file.content.size(), limit);
    while (length < file.content.size() && length > 0 && (file.content.at(length) & 0xc0) == 0x80) --length;
    auto text = QString::fromUtf8(file.content.constData(), length);
    if (file.content.size() > length) text += QStringLiteral("\n… 预览已截取");
    preview_->setPlainText(text);
}
