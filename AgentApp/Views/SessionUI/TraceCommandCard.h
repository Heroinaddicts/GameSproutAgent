#pragma once

#include "CommandPresentation.h"

class QTextCursor;
class QTextTable;

namespace TraceCommandCard {
QTextTable* insert(QTextCursor& cursor, const CommandPresentation::Details& command, const QString& time,
                   const QString& copyLink, qint64 event, bool expanded);
void updateResult(QTextTable& table, const CommandPresentation::Details& command, qint64 event, bool expanded);
}
