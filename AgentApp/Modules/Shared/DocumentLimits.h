#pragma once

#include <QStringView>

// Text lengths count UTF-16 code units. Wire limits count UTF-8 bytes.
namespace DocumentLimits {
#define DOCUMENT_LIMIT(name, value) inline constexpr int name = value;
#include "DocumentLimits.def"
#undef DOCUMENT_LIMIT

static_assert(MaxParts > 0 && PartUnits > 0 && DocumentUnits >= PartUnits);
static_assert(DocumentUnits <= MaxParts * PartUnits);
static_assert(CallBytes > 0 && PartCallBytes >= CallBytes && PartCallBytes >= 6 * PartUnits);
static_assert(NoteUnits > 0 && CommandUnits > 0 && ExportInputs > 0 && WorkspaceBatch > 0);

inline bool validText(QStringView text) {
    if (!text.isValidUtf16()) return false;
    for (const auto c : text)
        if (c.unicode() < 32 && c != '\n' && c != '\r' && c != '\t' && c != '\f') return false;
    return true;
}

inline bool validCommand(QStringView command) {
    return command.size() <= CommandUnits && !command.trimmed().isEmpty() &&
           !command.contains(QChar::Null) && command.isValidUtf16();
}
}
