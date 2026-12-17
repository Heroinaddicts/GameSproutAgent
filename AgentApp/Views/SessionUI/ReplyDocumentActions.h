#pragma once

#include <functional>

class QString;
class QWidget;
struct AgentProject;
namespace AgentApp { class BackgroundQueue; }

void HandleReplyDocument(QWidget* parent, const AgentProject& project, const QString& absolutePath, const QString& action,
                         AgentApp::BackgroundQueue& queue, std::function<bool()> current);
