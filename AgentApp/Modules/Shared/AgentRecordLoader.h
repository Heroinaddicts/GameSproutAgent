#pragma once

#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#ifdef Q_OS_WIN
#include <QSemaphore>
#include <QThreadPool>
#include <algorithm>
#include <array>
#endif

namespace AgentRecordLoader {
struct Record {
    QJsonObject object;
    QFileDevice::FileError error = QFileDevice::NoError;
};

// Keep the file and any handle checks on one thread through parsing. Even
// on a read error the caller needs the claimed identities for quarantine.
template<class Open, class Consume>
void forEach(const QFileInfoList& files, Open open, Consume consume) {
    const auto read = [open](const QFileInfo& file) {
        QFile input(file.filePath());
        Record record;
        if (open(file, input)) record.object = QJsonDocument::fromJson(input.readAll()).object();
        record.error = input.error();
        return record;
    };
#ifdef Q_OS_WIN
    if (files.size() >= 128) {
        // Overlap cold opens only. Keep oversized originals on the sequential
        // path, and never let a worker touch a module, its indexes or callbacks.
        constexpr qsizetype batch = 16;
        std::array<Record, batch> results;
        QSemaphore ready;
        QThreadPool pool;
        pool.setMaxThreadCount(4);
        for (qsizetype first = 0; first < files.size(); first += batch) {
            const auto count = std::min(batch, files.size() - first);
            const auto begin = files.cbegin() + first;
            if (std::any_of(begin, begin + count, [](const QFileInfo& file) { return file.size() > 1024 * 1024; })) {
                for (auto it = begin; it != begin + count; ++it) consume(*it, read(*it));
                continue;
            }
            for (qsizetype i = 0; i < count; ++i) {
                pool.start([read, file = files.at(first + i), &result = results[i], &ready] {
                    result = read(file);
                    ready.release();
                });
            }
            ready.acquire(int(count));
            for (qsizetype i = 0; i < count; ++i) consume(files.at(first + i), results[i]);
        }
        return;
    }
#endif
    for (const auto& file : files) consume(file, read(file));
}
}
