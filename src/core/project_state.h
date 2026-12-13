#pragma once

#include "command_result.h"
#include "imported_dataset.h"
#include "project_id.h"
#include "raster_grid.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace cadcontour {

enum class ResultStatus { Missing, Current, Outdated };

// Compatibility is supplied by the result's provenance contract, not a worker revision.
constexpr ResultStatus resultStatus(bool present, bool compatible) noexcept
{
    return !present ? ResultStatus::Missing
                    : (compatible ? ResultStatus::Current : ResultStatus::Outdated);
}

struct DensityMapId {
    std::array<std::byte, 16> bytes{}; // UUID in RFC 4122 byte order
    bool isNull() const noexcept { return bytes == decltype(bytes){}; }
    bool operator==(const DensityMapId &) const = default;
};

enum class DensityBuildMethod { C1 };

// Immutable description of an accepted dataset. Like DatasetLocation, it
// retains a reference to accepted files without owning their deletion.
struct DensityMapDescription {
    DensityMapId id;
    std::filesystem::path path;
    RasterGrid grid;
    ImportedDataset source;
    DensityBuildMethod method;
    std::uint32_t formatVersion;
    std::uint64_t tileSide;
    std::uint64_t constructionGroupSide;
};

struct DensityRoughState {
    ResultStatus outerContour = ResultStatus::Missing;
    ResultStatus holes = ResultStatus::Missing;
    ResultStatus holeGroups = ResultStatus::Missing;
};

struct DensityMapEntry {
    std::shared_ptr<const DensityMapDescription> description;
    DensityRoughState rough;
};

struct OperationStamp {
    std::uint64_t projectIdentity;
    std::uint64_t inputRevision;
    bool operator==(const OperationStamp &) const = default;
};

class ProjectState {
public:
    explicit ProjectState(std::uint64_t runtimeIdentity);
    ProjectState(std::uint64_t runtimeIdentity, ProjectId projectId, ImportedDataset dataset);
    ProjectState(std::uint64_t runtimeIdentity, ProjectId projectId, ImportedDataset dataset, double savedCell);
    const ImportedDataset *dataset() const noexcept { return dataset_ ? &*dataset_ : nullptr; }
    ProjectId projectId() const noexcept { return projectId_; }
    // Entry references are local to the catalog. Copy an entry or its
    // description to retain it across builds or session replacement.
    const std::vector<DensityMapEntry> &densityMaps() const noexcept { return densityMaps_; }
    DensityRoughState *densityRoughState(DensityMapId id) noexcept;

    double cell() const noexcept { return cell_; }
    std::uint64_t runtimeIdentity() const noexcept { return runtimeIdentity_; }
    std::uint64_t inputRevision() const noexcept { return inputRevision_; }
    OperationStamp operationStamp() const noexcept { return {runtimeIdentity_, inputRevision_}; }
    bool accepts(OperationStamp stamp) const noexcept { return operationStamp() == stamp; }

    static bool isValidCell(double value) noexcept;
    CommandResult checkCellChange(double value) const noexcept;
    CommandResult changeCell(double value) noexcept;
    // Storage relocation preserves domain content, runtime stamps and Undo references.
    void bindDataset(std::shared_ptr<const DatasetLocation> location) noexcept;

private:
    friend class ProjectController; // prepares catalog capacity before the publication gate
    friend class ProjectStateTestAccess;
    std::uint64_t runtimeIdentity_;
    ProjectId projectId_;
    std::uint64_t inputRevision_ = 0;
    double cell_ = 1.0;
    std::optional<ImportedDataset> dataset_;
    std::vector<DensityMapEntry> densityMaps_;
};

} // namespace cadcontour
