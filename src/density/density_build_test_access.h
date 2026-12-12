#pragma once

#include "density_build.h"

namespace cadcontour::density {

using ScratchIoHook = std::function<cache::Status(cache::Operation, const QString &)>;

// Test seam immediately before each scratch read, write or removal.
BuildResult buildDensityMapForTest(const BuildRequest &request, const BuildCallbacks &callbacks,
                                  const ScratchIoHook &scratchHook);

} // namespace cadcontour::density
