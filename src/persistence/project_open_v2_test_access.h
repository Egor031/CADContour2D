#pragma once

#include "project_open_v2.h"

namespace cadcontour::persistence {

enum class DensityCheckPoint { BeforeOpen, BeforeIdentity, BeforeRecheck };

struct ProjectOpenV2TestAccess {
    // At a native observation boundary, either mutate the disposable fixture or
    // return a simulated Win32 failure code. Zero proceeds with the actual call.
    using Hook = std::function<std::uint32_t(DensityCheckPoint, const QString &)>;
    static Result<LoadedProjectV2> loadProject(const QString &path, OpenV2Limits limits,
        const density::Cancel &cancel, const Hook &hook);
    static Result<DensityReaderOpen> openReader(const DensityBinding &binding, density::TileBudgets budgets,
        const density::Cancel &cancel, const Hook &hook);
};

} // namespace cadcontour::persistence
