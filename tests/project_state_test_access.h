#pragma once

#include "core/project_state.h"

namespace cadcontour {

class ProjectStateTestAccess {
public:
    static void setDataset(ProjectState &state, ImportedDataset data) { state.dataset_ = std::move(data); }
    static void setDensityMaps(ProjectState &state, std::vector<DensityMapEntry> entries)
    { state.densityMaps_ = std::move(entries); }
    static void setRevision(ProjectState &state, std::uint64_t value) { state.inputRevision_ = value; }
    static void setWorkingRevision(ProjectState &state, std::uint64_t value) { state.workingRevision_ = value; }
    static void setBuildRevision(ProjectState &state, std::uint64_t value) { state.buildRevision_ = value; }
    static void changeRoughInputs(ProjectState &state) { ++state.workingRevision_; }
};

} // namespace cadcontour
