#pragma once

#include <functional>

class QString;
class QWidget;
namespace AgentApp { class BackgroundQueue; }

void HandleReplyDocument(QWidget* parent, const QString& absolutePath, const QString& action,
                         AgentApp::BackgroundQueue& queue, std::function<bool()> current);
