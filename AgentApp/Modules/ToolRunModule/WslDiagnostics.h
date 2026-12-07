#pragma once

#include <QByteArrayView>
#include <QStringDecoder>

// Older wsl.exe versions prefix the guest's UTF-8 stderr with their own
// UTF-16LE diagnostic line. Decode only a recognized native prefix.
inline QString WslDiagnostics(QByteArrayView bytes) {
    QString result;
    const QByteArrayView prefix("w\0s\0l\0:\0",8);
    while (bytes.startsWith(prefix) || bytes.startsWith(QByteArrayView("\xff\xfe",2))) {
        qsizetype end = 0;
        while (end+1 < bytes.size()) {
            const bool newline = bytes[end] == '\n' && bytes[end+1] == '\0';
            end += 2;
            if (newline) break;
        }
        QStringDecoder decoder(QStringDecoder::Utf16LE);
        result += decoder.decode(bytes.first(end));
        bytes = bytes.sliced(end);
    }
    return result + QString::fromUtf8(bytes);
}
