#pragma once

#include <QApplication>
#include <QDir>
#include <QFontDatabase>
#include <QFontMetrics>

#ifdef Q_OS_WIN
#include <qt_windows.h>
template<class Check> void installOffscreenFont(Check check) {
    // Qt's offscreen backend has no desktop font collection. Keep this local
    // to the isolated test process and load only from the Windows font folder.
    wchar_t directory[MAX_PATH + 1];
    const auto size = GetWindowsDirectoryW(directory, MAX_PATH + 1);
    check(size > 0 && size <= MAX_PATH, "cannot locate system font directory");
    const QDir fonts(QString::fromWCharArray(directory, size) + "/Fonts");
    for (auto* file : {"msyh.ttc", "simhei.ttf", "simsun.ttc"}) {
        const auto id = QFontDatabase::addApplicationFont(fonts.filePath(file));
        if (id < 0) continue;
        for (const auto& family : QFontDatabase::applicationFontFamilies(id)) {
            QFont font(family);
            font.setPixelSize(14);
            const QFontMetrics metrics(font);
            if (!metrics.inFont(u'会') || !metrics.inFont(u'话') || !metrics.inFont(u'A')) continue;
            if (QString::fromLatin1(file) == "msyh.ttc")
                QFontDatabase::addApplicationFont(fonts.filePath("msyhbd.ttc"));
            QFontDatabase::addApplicationFont(fonts.filePath("consola.ttf"));
            QApplication::setFont(font);
            qApp->setStyleSheet(qApp->styleSheet() + QStringLiteral("\nQWidget { font-family:\"%1\"; }").arg(family));
            return;
        }
    }
    check(false, "no system font covers both Chinese and Latin");
}
#endif
