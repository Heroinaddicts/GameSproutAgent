#pragma once

#include "../Shared/ProjectFileAccess.h"
#include <QSet>
#include <QTemporaryFile>

namespace HistoryFiles {
inline constexpr auto entries = QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot;

// A failed directory listing must not be treated as an empty ledger. Check
// access independently of the health of each record, including on Windows.
inline bool prepare(const QDir& dir) {
    if (!dir.mkpath(".") || !dir.isReadable() || ProjectFileAccess::isLink(QFileInfo(dir.absolutePath()))) return false;
    const ProjectFileAccess::Directory root(dir.absolutePath());
    QTemporaryFile probe(dir.filePath(".write-XXXXXX"));
    return !root.resolved.isEmpty() && probe.open() && probe.write("1", 1) == 1 && probe.flush() && probe.remove();
}

inline bool regular(const QFileInfo& file) {
    return !ProjectFileAccess::isLink(file) && file.isFile();
}

struct Isolation {
    QSet<QString> blocked;
    qsizetype count = 0;
    QStringList examples;

    void add(const QString& id, const QString& prefix = {}) {
        ++count;
        blocked.insert(id.toLower());
        static const QRegularExpression hash(QStringLiteral(R"(\A[0-9a-f]{64}\z)"));
        if (examples.size() < 3 && id.startsWith(prefix) && hash.match(id.mid(prefix.size())).hasMatch())
            examples << id.left(prefix.size() + 12);
    }

    QString location(const QString& directory) const {
        return examples.isEmpty() ? directory : directory + " / " + examples.join(QStringLiteral("、"));
    }
};
}
