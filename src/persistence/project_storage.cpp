#include "project_storage.h"

#include "cache/windows_file_name.h"

#include <QDir>
#include <QFileInfo>

#define NOMINMAX
#include <Windows.h>

namespace cadcontour::persistence {
namespace {
Error invalid(QString detail)
{
    return {ErrorCode::InvalidReference, QStringLiteral("path"), std::move(detail)};
}
QString cacheUuid(const cache::CacheId &id)
{
    return QUuid::fromRfc4122(QByteArrayView(reinterpret_cast<const char *>(id.bytes.data()), 16))
        .toString(QUuid::WithoutBraces);
}
} // namespace

Error filesystemError(const QString &detail, std::uint32_t systemCode, QString field)
{
    const bool resource = systemCode == ERROR_NOT_ENOUGH_MEMORY || systemCode == ERROR_OUTOFMEMORY
        || systemCode == ERROR_NO_SYSTEM_RESOURCES || systemCode == ERROR_NOT_ENOUGH_QUOTA
        || systemCode == ERROR_COMMITMENT_LIMIT || systemCode == ERROR_TOO_MANY_OPEN_FILES
        || systemCode == ERROR_NONPAGED_SYSTEM_RESOURCES || systemCode == ERROR_PAGED_SYSTEM_RESOURCES
        || systemCode == ERROR_WORKING_SET_QUOTA || systemCode == ERROR_PAGEFILE_QUOTA;
    return {resource ? ErrorCode::ResourceExhausted : ErrorCode::FileIO, std::move(field),
        QStringLiteral("%1 (Win32 %2)").arg(detail).arg(systemCode), systemCode};
}

bool missingFileError(std::uint32_t systemCode) noexcept
{
    return systemCode == ERROR_FILE_NOT_FOUND || systemCode == ERROR_PATH_NOT_FOUND;
}

QString pointCacheRelativePath(QUuid storageId, const cache::CacheId &cacheId)
{
    return QStringLiteral("data/") + storageId.toString(QUuid::WithoutBraces)
        + QStringLiteral("/datasets/") + cacheUuid(cacheId) + QStringLiteral(".pc2dcache");
}

QString densityRelativePath(QUuid storageId, DensityMapId id)
{
    const auto uuid = QUuid::fromRfc4122(QByteArrayView(reinterpret_cast<const char *>(id.bytes.data()), id.bytes.size()));
    return QStringLiteral("data/%1/datasets/%2.pc2ddensity")
        .arg(storageId.toString(QUuid::WithoutBraces), uuid.toString(QUuid::WithoutBraces));
}

Status validateDatasetPath(const QString &path)
{
    if (path.isEmpty() || path.startsWith(u'/') || path.contains(u'\\') || path.contains(u':'))
        return invalid(QStringLiteral("Expected a portable relative path using forward slashes"));
    const auto components = path.split(u'/');
    for (const auto &part : components) {
        auto detail = cache::file::windowsFileNameError(part);
        if (!detail.isEmpty()) return invalid(std::move(detail));
    }
    return std::monostate{};
}

Status validateDatasetRoot(const QString &root)
{
    if (root.size() < 3 || root.size() > 32767 || QDir::cleanPath(root) != root)
        return invalid(QStringLiteral("Expected an absolute canonical dataset root"));
    if (root.startsWith(u"//")) {
        const auto share = root.indexOf(u'/', 2);
        if (share <= 2 || share == root.size() - 1)
            return invalid(QStringLiteral("Expected both server and share in the dataset root"));
        return validateDatasetPath(root.sliced(2));
    }
    const auto drive = root[0].unicode();
    if (!((drive >= 'A' && drive <= 'Z') || (drive >= 'a' && drive <= 'z'))
        || root[1] != u':' || root[2] != u'/')
        return invalid(QStringLiteral("Expected an absolute drive or UNC dataset root"));
    return root.size() == 3 ? Status(std::monostate{}) : validateDatasetPath(root.sliced(3));
}

namespace {
Result<ResolvedDatasetPath> inspectDescendants(QString current, const QString &relative, bool extended)
{
    const auto parts = relative.split(u'/');
    bool exists = true;
    for (qsizetype i = 0; i < parts.size(); ++i) {
        if (!current.endsWith(u'/')) current += u'/';
        current += parts[i];
        const auto native = extended ? cache::file::nativeWindowsPath(current) : QDir::toNativeSeparators(current).toStdWString();
        const DWORD attributes = GetFileAttributesW(native.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const auto code = GetLastError();
            if (!missingFileError(code)) {
                auto error = filesystemError(QStringLiteral("Cannot inspect dataset path"), code, QStringLiteral("path"));
                if (!extended) error.code = ErrorCode::FileIO; // preserve the v1 resolver contract
                return error;
            }
            exists = false;
            continue; // Still inspect the remaining prefix; no path is created.
        }
        if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
            return invalid(QStringLiteral("Dataset path crosses a reparse point"));
        const bool isDirectory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (isDirectory != (i + 1 < parts.size()))
            return invalid(QStringLiteral("Expected parent directories and a final regular file"));
    }
    return ResolvedDatasetPath{current, exists};
}
} // namespace

Result<ResolvedDatasetPath> resolveDatasetPath(const QString &directory, const QString &relative)
{
    if (auto s = validateDatasetPath(relative); !s) return s.error();
    const QFileInfo root(directory);
    const auto canonical = root.canonicalFilePath();
    if (!root.isAbsolute() || !root.isDir() || canonical.isEmpty())
        return invalid(QStringLiteral("Project root must be an accessible absolute directory"));
    return inspectDescendants(canonical, relative, false);
}

Result<ResolvedDatasetPath> resolveDatasetPathAtCanonicalRoot(const QString &directory, const QString &relative)
{
    if (auto s = validateDatasetPath(relative); !s) return s.error();
    if (!QDir::isAbsolutePath(directory) || QDir::cleanPath(directory) != directory || directory.contains(u'\0'))
        return invalid(QStringLiteral("Expected an absolute canonical dataset root"));
    // Win32 attribute queries require a path below an SMB share root. Its
    // descendants and the opened file's normalized name are still checked.
    const bool shareRoot = directory.startsWith(u"//") && directory.count(u'/') == 3;
    if (!shareRoot) {
        const auto rootName = cache::file::nativeWindowsPath(directory);
        const auto attributes = GetFileAttributesW(rootName.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const auto code = GetLastError();
            return filesystemError(QStringLiteral("Cannot inspect dataset root"), code, QStringLiteral("path"));
        }
        if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
            return invalid(QStringLiteral("Dataset root must be a regular directory"));
    }
    return inspectDescendants(directory, relative, true);
}

} // namespace cadcontour::persistence
