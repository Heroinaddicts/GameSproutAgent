#pragma once

#include <QStringList>

// Purely lexical checks. The caller verifies the file when the user opens it.
bool IsReplyTextDocument(const QString& path);
bool IsLocalReplyDocument(const QString& absolutePath);
QStringList ReplyDocumentPaths(const QString& text, const QString& projectRoot);
