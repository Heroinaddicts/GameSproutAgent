#include "ModelCredentials.h"
#include "../Shared/ProjectFileAccess.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QTemporaryFile>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <dpapi.h>
#endif

namespace {
#ifdef Q_OS_WIN
bool protect(QByteArray& bytes, bool encrypt) {
    DATA_BLOB input{static_cast<DWORD>(bytes.size()), reinterpret_cast<BYTE*>(bytes.data())};
    DATA_BLOB output{};
    const BOOL ok = encrypt
        ? CryptProtectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)
        : CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output);
    if (!ok) return false;
    SecureZeroMemory(bytes.data(), static_cast<size_t>(bytes.size()));
    bytes = QByteArray(reinterpret_cast<const char*>(output.pbData), output.cbData);
    SecureZeroMemory(output.pbData, output.cbData);
    LocalFree(output.pbData);
    return true;
}
#endif
}

bool ModelCredentials::Read(const QString& directory, const QString& filename, QJsonObject& keys, QString& error) {
    static const QRegularExpression valid(QStringLiteral(R"(\Amodel-credentials-[A-Za-z0-9]{6}\z)"));
    if (!valid.match(filename).hasMatch()) {
        error = QStringLiteral("模型凭据文件名无效，请在模型设置中重新填写 API Key。");
        return false;
    }
    QFile file(QDir(directory).filePath(filename));
    const QFileInfo info(file);
    if (!ProjectFileAccess::isLink(info) && info.isFile() && file.open(QIODevice::ReadOnly)) {
        auto bytes = file.readAll();
        bool ok = file.error() == QFileDevice::NoError;
#ifdef Q_OS_WIN
        ok = ok && protect(bytes, false);
#endif
        if (ok) {
            const auto document = QJsonDocument::fromJson(bytes);
            if (document.isObject() && !document.object().isEmpty()) {
                keys = document.object();
                return true;
            }
        }
    }
    error = QStringLiteral("无法读取当前账户保存的 API Key，请在模型设置中重新填写。");
    return false;
}

bool ModelCredentials::Write(QTemporaryFile& file, const QJsonObject& keys, QString& error) {
    auto bytes = QJsonDocument(keys).toJson(QJsonDocument::Compact);
#ifdef Q_OS_WIN
    if (!protect(bytes, true)) {
        error = QStringLiteral("Windows 无法为当前账户加密 API Key。");
        return false;
    }
#endif
    if (!file.open() || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
            || file.write(bytes) != bytes.size() || !file.flush()) {
        error = QStringLiteral("无法保存当前账户的模型凭据。");
        return false;
    }
    file.close();
    return true;
}
