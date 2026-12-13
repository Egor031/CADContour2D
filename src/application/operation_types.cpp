#include "operation_types.h"

#include <bit>
#include <cstring>
#include <utility>

namespace cadcontour {

bool sameCacheMetadata(const cache::CacheMetadata &a, const cache::CacheMetadata &b) noexcept
{
    const auto bits = [](double value) { return std::bit_cast<std::uint64_t>(value); };
    return a.id == b.id && a.pointCount == b.pointCount && a.hasNonZeroZ == b.hasNonZeroZ
        && bits(a.bounds.minX) == bits(b.bounds.minX) && bits(a.bounds.minY) == bits(b.bounds.minY)
        && bits(a.bounds.maxX) == bits(b.bounds.maxX) && bits(a.bounds.maxY) == bits(b.bounds.maxY);
}

bool OperationFailure::hasDensityCleanupError() const noexcept
{
    return densityCleanupError || densityDirectoryCleanupError
        || (densityError && (densityError->cleanup || densityError->secondaryCleanup
            || (densityError->tileError && densityError->tileError->cleanup)));
}

OperationFailure OperationFailure::make(FailureReason reason, OperationPhase phase,
                                       const char *detail) noexcept
{
    OperationFailure result;
    result.reason = reason;
    result.phase = phase;
    if (reason == FailureReason::OutOfMemory || reason == FailureReason::PreparationFailed
        || reason == FailureReason::LaunchFailed || reason == FailureReason::NativeObservationFailed)
        result.category = FailureCategory::ResourceUnavailable;
    if (reason == FailureReason::InvalidProduct)
        result.category = FailureCategory::InvalidInput;
    if (detail) {
        // Bounded copy also works in the bad_alloc path without allocating.
        std::size_t i = 0;
        for (; i + 1 < result.detail.size() && detail[i]; ++i)
            result.detail[i] = detail[i];
    }
    return result;
}

WorkerOutcome WorkerOutcome::success(std::unique_ptr<VerificationProduct> product) noexcept
{
    WorkerOutcome result;
    result.status = WorkerStatus::Succeeded;
    result.product = std::move(product);
    return result;
}
WorkerOutcome WorkerOutcome::cancelled(OperationFailure failure) noexcept
{
    WorkerOutcome result;
    result.status = WorkerStatus::Cancelled;
    result.failure = std::move(failure);
    return result;
}
WorkerOutcome WorkerOutcome::success(std::unique_ptr<WorkerImportProduct> product) noexcept
{
    WorkerOutcome result;
    result.status = WorkerStatus::Succeeded;
    result.imported = std::move(product);
    return result;
}
WorkerOutcome WorkerOutcome::failed(OperationFailure failure) noexcept
{
    WorkerOutcome result;
    result.failure = failure;
    return result;
}

WorkerOutcome WorkerOutcome::success(std::unique_ptr<persistence::SaveTransaction> product) noexcept
{
    WorkerOutcome result;
    result.status = WorkerStatus::Succeeded;
    result.save = std::move(product);
    return result;
}

WorkerOutcome WorkerOutcome::success(std::shared_ptr<const persistence::LoadedProject> product) noexcept
{
    WorkerOutcome result;
    result.status = WorkerStatus::Succeeded;
    result.loaded = std::move(product);
    return result;
}

WorkerOutcome WorkerOutcome::success(std::unique_ptr<WorkerDensityProduct> product) noexcept
{
    WorkerOutcome result;
    result.status = WorkerStatus::Succeeded;
    result.density = std::move(product);
    return result;
}

} // namespace cadcontour
