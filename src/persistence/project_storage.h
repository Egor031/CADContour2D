#pragma once

#include "project_manifest.h"

namespace cadcontour::persistence {

QString pointCacheRelativePath(QUuid storageId, const cache::CacheId &cacheId);
QString densityRelativePath(QUuid storageId, DensityMapId id);
Status validateDatasetPath(const QString &relativePath);
// Lexical only; accepts normalized absolute drive paths and UNC shares.
Status validateDatasetRoot(const QString &root);

struct ResolvedDatasetPath {
    QString absolutePath;
    bool exists = false; // availability only; never a content integrity assertion
};
// Existing project directory required. Rejects all descendant reparse points, even
// internal links. Checks existing parents of absent files. No directories are created.
// This is a path observation, not a handle lease: recheck immediately before future I/O.
Result<ResolvedDatasetPath> resolveDatasetPath(const QString &projectDirectory, const QString &relativePath);
// For an already canonical root. Does not follow a new reparse point at the root.
Result<ResolvedDatasetPath> resolveDatasetPathAtCanonicalRoot(const QString &directory, const QString &relativePath);

Error filesystemError(const QString &detail, std::uint32_t systemCode, QString field = {});
bool missingFileError(std::uint32_t systemCode) noexcept;

} // namespace cadcontour::persistence
