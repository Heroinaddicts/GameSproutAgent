#pragma once

#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#ifdef Q_OS_WIN
#pragma push_macro("Yield")
#undef Yield
#include "../Shared/ProjectFileAccess.h"
#pragma pop_macro("Yield")
#include <QScopeGuard>
#include <QUuid>
#include <cstring>
#endif

// Atomic, versioned local metadata. Transcript contents are owned by Codex.
namespace AgentApp::StateFile {
inline bool Load(const QString& path, QJsonObject& data, QString& error, int maxVersion = 1) {
    QFile file(path);
    if (!QFileInfo::exists(path)) return true;
    if (!file.open(QIODevice::ReadOnly)) {
        error = file.errorString();
        return false;
    }
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(file.readAll(), &parseError);
    const int version = document.object().value("version").toInt();
    if (file.error() != QFileDevice::NoError || parseError.error != QJsonParseError::NoError ||
        !document.isObject() || version < 1 || version > maxVersion) {
        error = QStringLiteral("无法读取本地项目数据或版本不兼容：%1").arg(path);
        return false;
    }
    data = document.object();
    return true;
}

#ifdef Q_OS_WIN
namespace Detail {
inline DWORD protection(HANDLE file, QByteArray& result) {
    constexpr auto fields = OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    DWORD size = 0;
    if (!GetKernelObjectSecurity(file, fields, nullptr, 0, &size) && GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        return GetLastError();
    result.resize(size);
    if (!GetKernelObjectSecurity(file, fields, result.data(), size, &size)) return GetLastError();
    return ERROR_SUCCESS;
}

inline bool inheritsDacl(PSECURITY_DESCRIPTOR descriptor) {
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision = 0;
    BOOL present = FALSE, defaulted = FALSE;
    PACL acl = nullptr;
    if (!GetSecurityDescriptorControl(descriptor, &control, &revision) || (control & SE_DACL_PROTECTED) ||
        !GetSecurityDescriptorDacl(descriptor, &present, &acl, &defaulted) || !present || !acl || !acl->AceCount)
        return false;
    for (DWORD i = 0; i < acl->AceCount; ++i) {
        void* entry = nullptr;
        if (!GetAce(acl, i, &entry) || !(static_cast<ACE_HEADER*>(entry)->AceFlags & INHERITED_ACE)) return false;
    }
    return true;
}

struct PublishResult {
    const char* stage;
    DWORD code;
};

// Qt's QSaveFile publishes a Win32NonShared handle before closing it. A
// concurrent reader must be able to open the new version even in that gap.
inline PublishResult publish(const QString& path, const QByteArray& bytes) {
    const auto name = ProjectFileAccess::nativeFileName(path).toStdWString();
    if (name.size() >= 32767 || bytes.size() > MAXDWORD) return {"validate", ERROR_INVALID_PARAMETER};
    const auto attrs = GetFileAttributesW(name.c_str());
    const bool existing = attrs != INVALID_FILE_ATTRIBUTES;
    QByteArray security;
    if (!existing) {
        const auto code = GetLastError();
        if (code != ERROR_FILE_NOT_FOUND) return {"target_attributes", code};
    } else {
        if (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_REPARSE_POINT))
            return {"target_attributes", ERROR_ACCESS_DENIED};
        // Verify write access to the file itself, not just its parent directory.
        const auto original = CreateFileW(name.c_str(), FILE_WRITE_DATA | READ_CONTROL,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (original == INVALID_HANDLE_VALUE) return {"target_open", GetLastError()};
        const auto close = qScopeGuard([&] { CloseHandle(original); });
        if (const auto code = protection(original, security)) return {"target_security", code};
    }

    const auto temporary = QFileInfo(path).dir().filePath(
        QStringLiteral(".agent-state-%1.tmp").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    const auto staged = ProjectFileAccess::nativeFileName(temporary).toStdWString();
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), security.data(), FALSE};
    // Passing inherited entries as explicit permissions loses SE_DACL_AUTO_INHERITED.
    // Let the same directory supply them and still check the full descriptor below.
    const bool copyAcl = existing && !inheritsDacl(sa.lpSecurityDescriptor);
    const auto file = CreateFileW(staged.c_str(), GENERIC_WRITE | DELETE,
        FILE_SHARE_READ | FILE_SHARE_DELETE, copyAcl ? &sa : nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {"temp_create", GetLastError()};
    bool published = false;
    const auto cleanup = qScopeGuard([&] {
        if (!published) {
            FILE_DISPOSITION_INFO remove{TRUE};
            SetFileInformationByHandle(file, FileDispositionInfo, &remove, sizeof(remove));
        }
        CloseHandle(file);
    });
    if (existing) {
        QByteArray stagedSecurity;
        if (const auto code = protection(file, stagedSecurity)) return {"temp_security", code};
        if (security != stagedSecurity) return {"security_compare", ERROR_ACCESS_DENIED};
    }
    DWORD written = 0;
    if (!WriteFile(file, bytes.constData(), DWORD(bytes.size()), &written, nullptr))
        return {"temp_write", GetLastError()};
    if (written != DWORD(bytes.size())) return {"temp_write", ERROR_WRITE_FAULT};
    if (!FlushFileBuffers(file)) return {"temp_flush", GetLastError()};

    // Keep readers of the old file on its original bytes. Never delete the
    // destination first or ignore its read-only attribute.
    const auto size = DWORD(name.size() * sizeof(wchar_t));
    QByteArray buffer(sizeof(FILE_RENAME_INFO) + size, '\0');
    auto* rename = std::construct_at(reinterpret_cast<FILE_RENAME_INFO*>(buffer.data()));
    rename->Flags = existing ? FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS : 0;
    rename->FileNameLength = size;
    std::memcpy(rename->FileName, name.data(), size);
    if (!SetFileInformationByHandle(file, FileRenameInfoEx, rename, DWORD(buffer.size())))
        return {"atomic_replace", GetLastError()};
    published = true;
    return {nullptr, ERROR_SUCCESS};
}
} // namespace Detail
#endif

inline bool SaveBytes(const QString& path, const QByteArray& bytes, QString& error) {
#ifdef Q_OS_WIN
    const auto result = Detail::publish(path, bytes);
    if (result.code == ERROR_SUCCESS) return true;
    error = QStringLiteral("保存 %1 失败：%2 [stage=%3 win32=%4]")
                .arg(path, qt_error_string(int(result.code)), QString::fromLatin1(result.stage), QString::number(result.code));
#else
    QSaveFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        if (file.write(bytes) == bytes.size() && file.commit()) return true;
    }
    error = QStringLiteral("保存 %1 失败：%2").arg(path, file.errorString());
#endif
    return false;
}

inline bool Save(const QString& path, QJsonObject data, QString& error, int version = 1) {
    data.insert("version", version);
    return SaveBytes(path, QJsonDocument(data).toJson(QJsonDocument::Indented), error);
}
}
