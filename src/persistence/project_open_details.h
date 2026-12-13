#pragma once

#include "project_open.h"

namespace cadcontour::persistence::detail {

ImportedDataset bindPointCache(const ProjectSnapshot &snapshot, const QString &directory);
bool pointCacheMetadataMatches(const cache::CacheMetadata &a, const cache::CacheMetadata &b);

} // namespace cadcontour::persistence::detail
