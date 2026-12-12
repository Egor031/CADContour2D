#pragma once

#include "operation_runner.h"

namespace cadcontour {

// Replaceable application admission profile. Limits cover C1; the adapter owns
// one additional source lease and one directory guard until their handoffs.
density::BuildLimits applicationDensityBuildLimits() noexcept;

// identity, when known, must describe this exact location, not a previous Save
// baseline. The source binding is retained throughout the worker operation.
OperationWork densityBuildWork(std::shared_ptr<const DatasetLocation> location,
    cache::CacheMetadata expected, std::optional<persistence::DatasetFileIdentity> identity,
    QString storageRoot, density::BuildLimits limits = applicationDensityBuildLimits());

} // namespace cadcontour
