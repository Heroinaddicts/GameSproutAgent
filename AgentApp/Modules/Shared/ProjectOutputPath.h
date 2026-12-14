#pragma once

#include "TicketPaths.h"
#include <QStringView>

namespace ProjectOutputPath {
inline constexpr QStringView Prefix = u"@output/";

// Reserve even aliases a normal project read might otherwise resolve under cwd.
inline bool isReserved(QStringView path) {
    while (path.startsWith(u"./") || path.startsWith(u".\\")) {
        path = path.sliced(2);
        while (path.startsWith('/') || path.startsWith('\\')) path = path.sliced(1);
    }
    const auto marker = Prefix.chopped(1);
    if (!path.startsWith(marker, Qt::CaseInsensitive)) return false;
    return path.size() == marker.size() || path[marker.size()] == '/' || path[marker.size()] == '\\';
}

// Only the exact @output/ spelling can be authorized for creation.
inline QString relative(const QString& path) {
    if (!path.startsWith(Prefix) || !path.isValidUtf16() || !TicketPaths::safeRelative(path)) return {};
    const auto file = path.mid(Prefix.size());
    if (file == "." || !TicketPaths::safeRelative(file) || !TicketPaths::allowedName(file)) return {};
    return file;
}
}
