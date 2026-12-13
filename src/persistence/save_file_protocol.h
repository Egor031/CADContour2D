#pragma once

#include "cache/windows_file_name.h"

#include <QDir>
#include <QLockFile>
#include <QSaveFile>

#include <memory>

namespace cadcontour::persistence::detail {

inline std::unique_ptr<QLockFile> lockSaveDirectory(const QString &root, bool useExtendedPath = false)
{
    auto path = QDir(root).filePath(QStringLiteral(".pc2d-save.lock"));
    if (useExtendedPath) path = QString::fromStdWString(cache::file::nativeWindowsPath(path));
    auto lock = std::make_unique<QLockFile>(path);
    lock->setStaleLockTime(0); // Qt can identify dead local owners, but never steals by age.
    if (!lock->tryLock(0)) return {};
    return lock;
}

inline std::unique_ptr<QSaveFile> stageManifestReplacement(const QString &target)
{
    auto file = std::make_unique<QSaveFile>(target);
    file->setDirectWriteFallback(false);
    if (!file->open(QIODevice::WriteOnly)) return {};
    return file;
}

} // namespace cadcontour::persistence::detail
