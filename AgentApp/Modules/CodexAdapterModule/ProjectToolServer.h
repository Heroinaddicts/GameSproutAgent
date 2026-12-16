#pragma once

#include "IToolRunModule.h"
#include "../Shared/DocumentLimits.h"

// Native dynamic function schemas and input limits shared by persistent and isolated threads.
namespace NativeProjectTools {
QJsonArray Definitions(const QJsonArray& tools);
}
