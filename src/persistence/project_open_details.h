#pragma once

#include "project_open.h"

class QFile;

namespace cadcontour::persistence::detail {

ImportedDataset bindPointCache(const ProjectSnapshot &snapshot, const QString &directory,
    const QString &physicalRelativePath = {});
bool pointCacheMetadataMatches(const cache::CacheMetadata &a, const cache::CacheMetadata &b);
Result<LoadedProject> prepareLegacyProject(ProjectSnapshot snapshot, QString root, QString path,
    QByteArray digest, cache::ResourceLimits limits, cache::CacheReader::CancelCheck cancel, void *context);
Result<QString> finalPath(void *handle);
Result<QString> canonicalDirectory(const QString &path);
Result<std::unique_ptr<QFile>> openLeasedFile(const QString &path);
Result<DatasetFileIdentity> verifyBinding(void *handle, const QString &root,
    const QString &relative, const QString &expectedAbsolute, QString *canonicalPath = nullptr,
    std::uint32_t *peakOpenFiles = nullptr);

} // namespace cadcontour::persistence::detail
