#include "project_state.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace cadcontour {

ProjectState::ProjectState(std::uint64_t runtimeIdentity) : runtimeIdentity_(runtimeIdentity)
{
    if (runtimeIdentity == 0)
        throw std::invalid_argument("Project runtime identity must be nonzero");
}

ProjectState::ProjectState(std::uint64_t runtimeIdentity, ProjectId projectId, ImportedDataset dataset)
    : ProjectState(runtimeIdentity)
{
    if (projectId.isNull())
        throw std::invalid_argument("Project persistent identity must be nonzero");
    projectId_ = projectId;
    dataset_.emplace(std::move(dataset));
}

bool ProjectState::isValidCell(double value) noexcept
{
    return std::isfinite(value) && value > 0.0;
}

ProjectState::ProjectState(std::uint64_t runtimeIdentity, ProjectId projectId,
                           ImportedDataset dataset, double savedCell)
    : ProjectState(runtimeIdentity, projectId, std::move(dataset))
{
    if (!isValidCell(savedCell))
        throw std::invalid_argument("Saved cell must be finite and positive");
    cell_ = savedCell;
}

void ProjectState::bindDataset(std::shared_ptr<const DatasetLocation> location) noexcept
{
    if (dataset_) dataset_->location = std::move(location);
}

const DensityMapEntry *ProjectState::densityMapEntry(DensityMapId id) const noexcept
{
    const auto entry = std::ranges::find_if(densityMaps_, [id](const DensityMapEntry &map) {
        return map.description->id == id;
    });
    return entry == densityMaps_.end() ? nullptr : &*entry;
}

std::shared_ptr<const DensityMapDescription> ProjectState::densityMap(DensityMapId id) const noexcept
{
    const auto *entry = densityMapEntry(id);
    return entry ? entry->description : nullptr;
}

const DensityRoughState *ProjectState::densityRoughState(DensityMapId id) const noexcept
{
    const auto *entry = densityMapEntry(id);
    return entry ? &entry->rough : nullptr;
}

DensityRoughState *ProjectState::densityRoughState(DensityMapId id) noexcept
{
    return const_cast<DensityRoughState *>(std::as_const(*this).densityRoughState(id));
}

CommandResult ProjectState::checkDensitySelection(std::optional<DensityMapId> id) const noexcept
{
    if (id == activeDensityMapId())
        return CommandResult::noChange();
    if (id && (id->isNull() || !densityMapEntry(*id)))
        return CommandResult::rejected(CommandError::InvalidValue, ErrorDetail::UnknownDensityMap);
    constexpr auto maxRevision = std::numeric_limits<std::uint64_t>::max();
    if (inputRevision_ == maxRevision || workingRevision_ == maxRevision)
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::RevisionExhausted);
    return CommandResult::applied();
}

void ProjectState::applyDensitySelection(std::shared_ptr<const DensityMapDescription> description) noexcept
{
    activeDensityMap_ = std::move(description);
    ++inputRevision_;
    ++workingRevision_;
}

CommandResult ProjectState::checkCellChange(double value) const noexcept
{
    if (!isValidCell(value))
        return CommandResult::rejected(CommandError::InvalidValue,
                                       ErrorDetail::CellMustBeFiniteAndPositive, value);
    // Exact equality is intentional for a parameter assignment, not a geometric decision.
    if (value == cell_)
        return CommandResult::noChange();
    if (inputRevision_ == std::numeric_limits<std::uint64_t>::max()
        || buildRevision_ == std::numeric_limits<std::uint64_t>::max())
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::RevisionExhausted);
    return CommandResult::applied();
}

CommandResult ProjectState::changeCell(double value) noexcept
{
    const auto result = checkCellChange(value);
    if (result.outcome == CommandOutcome::Applied) {
        cell_ = value;
        ++inputRevision_;
        ++buildRevision_;
    }
    return result;
}

} // namespace cadcontour
