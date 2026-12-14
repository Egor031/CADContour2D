#include "project_controller.h"
#include "operation_diagnostics.h"

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QStandardPaths>
#include <QUuid>

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <type_traits>

namespace cadcontour {
namespace {

WorkerOutcome recoveryFailure(const persistence::Error &error);
QUuid densityUuid(DensityMapId id);

// Shared by application readers and publishers. This bounds exact fallback work
// across versions while retaining a separate budget for each individual Build.
constexpr std::uint64_t catalogBoundaryComparisonBudget = 4ULL << 20;

} // namespace

class ProjectController::CommandScope {
public:
    explicit CommandScope(ProjectController &controller)
        : controller_(controller), wasExecuting_(std::exchange(controller.executing_, true)) {}
    ~CommandScope() { if (!wasExecuting_) controller_.finishCommand(); }
private:
    ProjectController &controller_;
    bool wasExecuting_;
};

const ProjectController::Edit *ProjectController::EditHistory::step(bool undo) const noexcept
{
    if (undo ? !canUndo() : !canRedo())
        return nullptr;
    return &entries[undo ? next - 1 : next];
}

CommandResult ProjectController::EditHistory::preparePush()
{
    const auto limit = std::min(static_cast<std::size_t>(std::numeric_limits<int>::max()), entries.max_size());
    if (next == limit)
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::HistoryExhausted);
    if (next == entries.capacity()) {
        try {
            entries.reserve(next + std::min(std::max(std::size_t{1}, next), limit - next));
        } catch (const std::bad_alloc &) {
            return CommandResult::rejected(CommandError::ResourceUnavailable, ErrorDetail::OutOfMemory);
        }
    }
    return CommandResult::applied();
}

void ProjectController::EditHistory::push(Edit edit) noexcept
{
    static_assert(std::is_nothrow_move_constructible_v<Edit>);
    assert(next < entries.capacity());
    entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(next), entries.end());
    entries.push_back(std::move(edit));
    ++next;
}

ProjectController::ProjectController(QObject *parent)
    : ProjectController(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)
                        + QStringLiteral("/projects"), parent) {}

ProjectController::ProjectController(QString storageRoot, QObject *parent)
    : QObject(parent), storageRoot_(QDir::cleanPath(QFileInfo(storageRoot).absoluteFilePath())),
      recoveryRoot_(storageRoot_ + QStringLiteral("/recovery")), runner_(this)
{
    autosaveTimer_.setInterval(60000);
    connect(&autosaveTimer_, &QTimer::timeout, this, [this] { autosave(); });
    autosaveSoon_.setSingleShot(true);
    autosaveSoon_.setInterval(0);
    connect(&autosaveSoon_, &QTimer::timeout, this, [this] { autosave(); });
    autosaveTimer_.start();
    connect(&runner_, &OperationRunner::entered, this, [this](OperationId id) {
        if (id != operation_.id || !operation_.active)
            return;
        if (operation_.status == OperationStatus::Starting)
            operation_.status = OperationStatus::Running;
        operationDiagnostic("worker-entered", operation_, operationClock_.elapsed());
        emit operationChanged();
    });
    connect(&runner_, &OperationRunner::progressAvailable, this, [this](OperationId id, OperationProgress progress) {
        if (id != operation_.id || !operation_.active || operation_.decision != PublicationDecision::Pending)
            return;
        const bool phaseChanged = operation_.progress.phase != progress.phase;
        operation_.progress = progress;
        if (phaseChanged)
            operationDiagnostic("phase", operation_, operationClock_.elapsed());
        emit operationChanged();
    });
    connect(&runner_, &OperationRunner::ready, this, &ProjectController::processReady);
    connect(&runner_, &OperationRunner::nonZeroZConfirmationChanged, this, [this](OperationId id) {
        if (id == operation_.id && operation_.active)
            notifyNonZeroZConfirmation();
    });
    connect(&runner_, &OperationRunner::observationFailed, this, [this](OperationId id, quint32 code) {
        if (id != operation_.id || !operation_.active)
            return;
        operation_.completionObservationError = code;
        operationDiagnostic("native-completion-observation-failed", operation_, operationClock_.elapsed());
        emit operationChanged();
    });
    connect(&runner_, &OperationRunner::released, this, &ProjectController::finishOperation);
    connect(&runner_, &OperationRunner::saveFinished, this, &ProjectController::processSaveReceipt);
    connect(&runner_, &OperationRunner::saveV2Finished, this, &ProjectController::processSaveV2Receipt);
    connect(&runner_, &OperationRunner::recoveryFinished, this, &ProjectController::processRecoveryReceipt);
}

ProjectController::~ProjectController()
{
    disconnect(zConsumerDestroyed_);
    // Drain before history/state/adapters disappear; no event-loop delivery is required.
    shutdown_ = ShutdownState::Closing;
    operation_.publicationRevoked = true;
    runner_.drain();
    // Low-level destruction preserves recovery. Marker I/O still uses the same
    // managed runner, with no GUI delivery and no simultaneous native worker.
    retireRecovery();
    if (!retiredRecoveries_.empty()) {
        auto work = [root = recoveryRoot_, retired = std::move(retiredRecoveries_)]
            (const OperationSnapshot &, const WorkerControl &) {
            for (const auto &r : retired) {
                auto result = persistence::closeRecovery(root, r.id, {}, r.lease, r.discard);
                if (!result) return recoveryFailure(result.error());
            }
            return WorkerOutcome::success(nullptr);
        };
        OperationSnapshot cleanup; cleanup.kind = OperationKind::CloseRecovery;
        runner_.start(lastOperationId_, cleanup, std::move(work));
        runner_.drain();
    }
    session_.reset();
}

const ProjectState *ProjectController::project() const noexcept
{
    return session_ ? &session_->state : nullptr;
}

const std::vector<DensityMapEntry> &ProjectController::densityMaps() const noexcept
{
    static const std::vector<DensityMapEntry> empty;
    return session_ ? session_->state.densityMaps() : empty;
}

std::optional<DensityMapId> ProjectController::activeDensityMapId() const noexcept
{
    return session_ ? session_->state.activeDensityMapId() : std::nullopt;
}

std::shared_ptr<const DensityMapDescription> ProjectController::activeDensityMap() const noexcept
{
    return session_ ? session_->state.activeDensityMap() : nullptr;
}

bool ProjectController::isDirty() const noexcept
{
    if (!session_) return false;
    const auto &s = *session_;
    if (!s.saved || !persistence::matchesSavedContent(s.state, *s.saved)) return true;
    const auto &maps = s.state.densityMaps();
    if (!s.catalogSaved) return !maps.empty();
    const auto &baseline = *s.catalogSaved;
    if (s.state.activeDensityMapId() != baseline.snapshot.activeDensityMapId
        || maps.size() != baseline.snapshot.densityMaps.size() || maps.size() != baseline.density.size()) return true;
    const auto bits = [](double value) { return std::bit_cast<std::uint64_t>(value); };
    for (std::size_t n = 0; n < maps.size(); ++n) {
        const auto &[description, rough] = maps[n];
        const auto &map = *description;
        const auto &saved = baseline.snapshot.densityMaps[n];
        const auto &binding = baseline.density[n].binding;
        if (map.id != saved.id || map.id != baseline.density[n].id || map.source.cacheId != saved.cacheId
            || bits(map.grid.cell()) != bits(saved.cell) || map.grid.width() != saved.width || map.grid.height() != saved.height
            || bits(map.grid.minimum().x) != bits(saved.bounds.minX) || bits(map.grid.minimum().y) != bits(saved.bounds.minY)
            || bits(map.grid.maximum().x) != bits(saved.bounds.maxX) || bits(map.grid.maximum().y) != bits(saved.bounds.maxY)
            || map.method != saved.method || map.tileSide != saved.tileSide
            || map.constructionGroupSide != saved.constructionGroupSide || map.formatVersion != binding.formatVersion
            || map.fingerprint != binding.fingerprint || rough.outerContour != ResultStatus::Missing
            || rough.holes != ResultStatus::Missing || rough.holeGroups != ResultStatus::Missing) return true;
    }
    return false;
}
const persistence::SavedProject *ProjectController::savedProject() const noexcept
{
    return session_ ? session_->saved.get() : nullptr;
}
const persistence::SavedProject *ProjectController::unconfirmedSave() const noexcept
{
    return session_ ? session_->unconfirmed.get() : nullptr;
}

const persistence::CacheAvailability *ProjectController::pointCacheAvailability() const noexcept
{
    return session_ ? session_->availability.get() : nullptr;
}

bool ProjectController::cacheAvailable() const noexcept
{
    return session_ && session_->availability->access == persistence::CacheAccess::AvailableLimited;
}

bool ProjectController::canEditCell() const noexcept
{
    return session_ && (session_->catalogSchema || cacheAvailable());
}

const persistence::DensityAvailability *ProjectController::densityAvailability(DensityMapId id) const noexcept
{
    if (!session_) return nullptr;
    const auto &maps = session_->state.densityMaps();
    for (std::size_t n = 0; n < maps.size(); ++n) {
        if (maps[n].description->id == id) return &session_->densityObservations[n];
    }
    return nullptr;
}

persistence::OpenV2Limits applicationOpenV2Limits(persistence::ManifestLimits manifest,
    cache::ResourceLimits pointCache, std::optional<std::uint64_t> densityGridComparisonBudget) noexcept
{
    const auto build = applicationDensityBuildLimits();
    return {manifest, pointCache, {2 * build.writerIndexBytes, build.writerCodecBytes, build.outputBytes},
        std::min(catalogBoundaryComparisonBudget,
            densityGridComparisonBudget.value_or(catalogBoundaryComparisonBudget))};
}

namespace {
QString pathString(const std::filesystem::path &path)
{
    return QString::fromStdWString(path.generic_wstring());
}

persistence::DensityBinding densityBinding(const DensityMapDescription &map)
{
    const auto location = map.fileLocation();
    return {pathString(location.root), pathString(location.relativePath), map.formatVersion, map.tileSide,
        {map.grid.width(), map.grid.height()}, *map.fingerprint};
}

WorkerOutcome openError(const persistence::Error &error)
{
    auto failure = OperationFailure::make(FailureReason::OpenFailed, OperationPhase::Preparing);
    failure.openError = error;
    failure.category = error.code == persistence::ErrorCode::ResourceExhausted
        || error.code == persistence::ErrorCode::BudgetExceeded ? FailureCategory::ResourceUnavailable
        : error.code == persistence::ErrorCode::FileIO ? FailureCategory::ExecutionFailure : FailureCategory::InvalidInput;
    return WorkerOutcome::failed(std::move(failure));
}

OperationWork openWork(OpenRequest request, std::shared_ptr<const persistence::SavedProject> previous = {})
{
    return [request = std::move(request), previous = std::move(previous)]
        (const OperationSnapshot &, const WorkerControl &control) -> WorkerOutcome {
        control.report({OperationPhase::Preparing, 0, std::nullopt});
        if (previous) {
            auto result = persistence::recheckPointCache(*previous, request.readerLimits,
                [](void *context) noexcept { return static_cast<const WorkerControl *>(context)->cancelled(); },
                const_cast<WorkerControl *>(&control));
            if (control.cancelled()) return WorkerOutcome::cancelled();
            if (!result) return openError(result.error());
            control.report({OperationPhase::Finalizing, 0, std::nullopt});
            return WorkerOutcome::success(std::make_shared<const persistence::LoadedProject>(std::move(result.value())));
        }
        auto result = persistence::loadVersionedProject(request.manifestPath,
            applicationOpenV2Limits(request.limits, request.readerLimits, request.densityGridComparisonBudget),
            [&] { return control.cancelled(); });
        if (control.cancelled()) return WorkerOutcome::cancelled();
        if (!result) return openError(result.error());
        control.report({OperationPhase::Finalizing, 0, std::nullopt});
        if (auto *legacy = std::get_if<persistence::LoadedProject>(&result.value()))
            return WorkerOutcome::success(std::make_shared<const persistence::LoadedProject>(std::move(*legacy)));
        auto outcome = WorkerOutcome::success(nullptr);
        outcome.loadedCatalog = std::make_shared<const persistence::LoadedProjectV2>(
            std::get<persistence::LoadedProjectV2>(std::move(result.value())));
        return outcome;
    };
}
} // namespace

persistence::Result<persistence::DensityReaderOpen> ProjectController::openDensityMapReader(DensityMapId id,
    density::TileBudgets budgets, const density::Cancel &cancel) const
try {
    const auto map = session_ ? session_->state.densityMap(id) : nullptr;
    if (!map || !map->fingerprint)
        return persistence::Error{persistence::ErrorCode::InvalidReference, {}, QStringLiteral("Unknown Density Map binding")};
    return persistence::openDensityReader(densityBinding(*map), budgets, cancel);
} catch (const std::bad_alloc &) {
    return persistence::Error{persistence::ErrorCode::ResourceExhausted, {}, QStringLiteral("Cannot allocate Density Map binding")};
}

CommandResult ProjectController::openProject(OpenRequest request)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected) return entry;
    if (preemptAutosave()) return CommandResult::rejected(CommandError::Busy);
    if ((request.expectedContext && request.expectedContext != importContext())
        || (session_ && !request.replacementConfirmed))
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::ReplacementNotConfirmed);
    if (!QFileInfo(request.manifestPath).isAbsolute() || request.manifestPath.isEmpty()
        || !request.readerLimits.memoryBytes || !request.readerLimits.maxOpenFiles)
        return CommandResult::rejected(CommandError::InvalidValue);
    const auto confirmed = request.replacementConfirmed;
    try { return startWork(openWork(std::move(request)), OperationKind::Open, confirmed); }
    catch (const std::bad_alloc &) {
        return CommandResult::rejected(CommandError::ResourceUnavailable, ErrorDetail::OutOfMemory);
    }
}

CommandResult ProjectController::recheckPointCache(cache::ResourceLimits limits)
{
    return recheckDatasets(applicationOpenV2Limits({4ULL << 20, 4096, 32}, limits));
}

CommandResult ProjectController::recheckDatasets(persistence::OpenV2Limits limits)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected) return entry;
    if (preemptAutosave()) return CommandResult::rejected(CommandError::Busy);
    if (!session_) return CommandResult::rejected(CommandError::NoProject);
    if (session_->unconfirmed) return CommandResult::rejected(CommandError::UnsafeState);
    const auto binding = session_->datasetBinding ? session_->datasetBinding
        : session_->recovery ? session_->recovery->state : nullptr;
    const auto *dataset = session_->state.dataset();
    if (!dataset || !dataset->location || (!session_->catalogSchema
        && (!binding || binding->content.location != dataset->location)))
        return CommandResult::rejected(CommandError::UnsafeState);
    if (!limits.pointCache.memoryBytes || !limits.pointCache.maxOpenFiles)
        return CommandResult::rejected(CommandError::InvalidValue);
    try {
        if (session_->catalogSchema) {
            const auto storage = QUuid(QString::fromStdString(dataset->location->storageId));
            const auto snapshotId = binding ? binding->snapshot.snapshotId : QUuid::createUuid();
            auto snapshot = persistence::captureSnapshotV2(session_->state, storage, snapshotId, limits.manifest);
            if (!snapshot) return CommandResult::rejected(CommandError::ResourceUnavailable);
            persistence::DatasetLocationV2 cache{pathString(dataset->location->storageDirectory),
                pathString(dataset->location->relativeCachePath)};
            std::vector<persistence::DatasetLocationV2> maps;
            maps.reserve(session_->state.densityMaps().size());
            for (const auto &map : session_->state.densityMaps()) {
                const auto location = map.description->fileLocation();
                maps.push_back({pathString(location.root), pathString(location.relativePath)});
            }
            return startWork([snapshot = std::move(snapshot.value()), cache = std::move(cache), maps = std::move(maps), limits]
                (const OperationSnapshot &, const WorkerControl &control) mutable {
                    control.report({OperationPhase::Preparing, 0, std::nullopt});
                    auto checked = persistence::prepareProjectV2(std::move(snapshot), cache, maps, limits,
                        [&] { return control.cancelled(); });
                    if (control.cancelled()) return WorkerOutcome::cancelled();
                    if (!checked) return openError(checked.error());
                    auto outcome = WorkerOutcome::success(nullptr);
                    outcome.loadedCatalog = std::make_shared<const persistence::LoadedProjectV2>(std::move(checked.value()));
                    control.report({OperationPhase::Finalizing, 0, std::nullopt});
                    return outcome;
                }, OperationKind::RecheckCache);
        }
        OpenRequest request;
        request.readerLimits = limits.pointCache;
        return startWork(openWork(std::move(request), binding), OperationKind::RecheckCache);
    } catch (const std::bad_alloc &) {
        return CommandResult::rejected(CommandError::ResourceUnavailable, ErrorDetail::OutOfMemory);
    }
}

CommandResult ProjectController::saveProject(SaveRequest request) { return startSave(std::move(request), false); }
CommandResult ProjectController::saveProjectAs(SaveRequest request) { return startSave(std::move(request), true); }

CommandResult ProjectController::startSave(SaveRequest request, bool saveAs)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected) return entry;
    if (!session_) return CommandResult::rejected(CommandError::NoProject);
    if (preemptAutosave()) return CommandResult::rejected(CommandError::Busy);
    const bool catalogSave = session_->catalogSchema || (!saveAs && bool(session_->catalogSaved));
    if (!catalogSave && !cacheAvailable())
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::DatasetUnavailable);
    if (session_->unconfirmed) return CommandResult::rejected(CommandError::UnsafeState);
    if (session_->recoveryConflict && !saveAs) return CommandResult::rejected(CommandError::UnsafeState);
    if (!session_->state.dataset()) return CommandResult::rejected(CommandError::InvalidValue);
    if (request.manifestPath.isEmpty()) {
        if (saveAs || !session_->saved) return CommandResult::rejected(CommandError::InvalidValue);
        request.manifestPath = session_->saved->manifestPath;
    }
    try {
        session_->partialSaveAs.reset();
        if (catalogSave) return startSaveV2(std::move(request), saveAs);
        auto snapshot = persistence::captureSnapshot(session_->state, QUuid::createUuid(), QUuid::createUuid());
        if (!snapshot) return CommandResult::rejected(CommandError::InvalidValue);
        persistence::SaveInput input{std::move(snapshot.value()), *session_->state.dataset(),
            std::move(request.manifestPath), session_->saved, saveAs, request.limits};
        auto work = [input = std::move(input), prepare = savePrepare_]
            (const OperationSnapshot &, const WorkerControl &control) mutable -> WorkerOutcome {
            control.report({OperationPhase::Preparing, 0, std::nullopt});
            persistence::SaveCallbacks callbacks{[&control] { return control.cancelled(); },
                [&control](std::uint64_t completed, std::uint64_t total) {
                    control.report({OperationPhase::Computing, completed, total});
                }};
            auto result = prepare ? prepare(std::move(input), std::move(callbacks))
                : persistence::SaveTransaction::prepare(std::move(input), std::move(callbacks));
            if (!result) {
                if (result.error().code == persistence::SaveErrorCode::Cancelled) return WorkerOutcome::cancelled();
                auto failure = OperationFailure::make(FailureReason::SaveFailed, OperationPhase::Preparing,
                                                      result.error().detail.data());
                failure.saveError = result.error();
                return WorkerOutcome::failed(failure);
            }
            control.report({OperationPhase::Finalizing, 0, std::nullopt});
            return WorkerOutcome::success(std::move(result.value()));
        };
        return startWork(std::move(work), OperationKind::Save);
    } catch (const std::bad_alloc &) {
        return CommandResult::rejected(CommandError::ResourceUnavailable, ErrorDetail::OutOfMemory);
    }
}

const persistence::SavedProjectV2 *ProjectController::savedProjectV2() const noexcept
{ return session_ ? session_->catalogSaved.get() : nullptr; }

const persistence::SavedProjectV2 *ProjectController::unconfirmedSaveV2() const noexcept
{ return session_ ? session_->catalogUnconfirmed.get() : nullptr; }

std::shared_ptr<const PartialSaveAsRequest> ProjectController::pendingPartialSaveAs() const noexcept
{
    if (shutdown_ != ShutdownState::Open || !session_ || !session_->partialSaveAs) return {};
    const auto &pending = *session_->partialSaveAs;
    return pending.intent == lastImportContextOperation_ && session_->state.accepts(pending.stamp)
        ? pending.offer : nullptr;
}

CommandResult ProjectController::answerPartialSaveAs(QUuid token, bool confirmed)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected) return entry;
    const auto offer = pendingPartialSaveAs();
    if (!offer || offer->token != token) return CommandResult::rejected(CommandError::InvalidValue);
    if (!confirmed) {
        session_->partialSaveAs.reset();
        return CommandResult::noChange();
    }
    if (preemptAutosave()) return CommandResult::rejected(CommandError::Busy);
    auto capture = std::move(session_->partialSaveAs->capture);
    session_->partialSaveAs.reset();
    try { return launchSaveV2(std::move(capture), offer); }
    catch (const std::bad_alloc &) {
        return CommandResult::rejected(CommandError::ResourceUnavailable, ErrorDetail::OutOfMemory);
    }
}

CommandResult ProjectController::startSaveV2(SaveRequest request, bool saveAs)
{
    constexpr auto MiB = std::uint64_t{1} << 20;
    auto limits = request.catalogLimits.value_or(persistence::SaveV2Limits{
        applicationOpenV2Limits(request.limits, {16 * MiB, 0, 4}),
        256 * MiB, std::numeric_limits<std::uint64_t>::max(), 256});
    limits.validation.maxBoundaryComparisons =
        std::min(limits.validation.maxBoundaryComparisons, catalogBoundaryComparisonBudget);
    auto &session = *session_;
    const auto &state = session.state;
    auto snapshot = persistence::captureSnapshotV2(state, QUuid::createUuid(), QUuid::createUuid(),
                                                    limits.validation.manifest);
    if (!snapshot)
        return snapshot.error().code == persistence::ErrorCode::ResourceExhausted
            ? CommandResult::rejected(CommandError::ResourceUnavailable)
            : CommandResult::rejected(CommandError::InvalidValue);
    auto capture = std::make_shared<persistence::SaveInputV2>();
    capture->snapshot = std::move(snapshot.value());
    capture->pointCache = *state.dataset();
    if (session.datasetBinding && session.datasetBinding->content.location == capture->pointCache.location)
        capture->pointCacheIdentity = session.datasetBinding->datasetIdentity;
    if (session.catalogSaved) capture->previous = session.catalogSaved;
    else if (session.saved) capture->previous = session.saved;
    capture->targetPath = std::move(request.manifestPath);
    capture->saveAs = saveAs;
    capture->contextId = QUuid::createUuid();
    capture->limits = limits;
    const auto &maps = state.densityMaps();
    if (session.densityObservations.size() != maps.size())
        return CommandResult::rejected(CommandError::UnsafeState);
    capture->density.reserve(maps.size());
    for (std::size_t i = 0; i < maps.size(); ++i) {
        const auto &map = *maps[i].description;
        const auto location = map.fileLocation();
        persistence::DensityBinding binding{QString::fromStdWString(location.root.generic_wstring()),
            QString::fromStdWString(location.relativePath.generic_wstring()), map.formatVersion, map.tileSide,
            {map.grid.width(), map.grid.height()}, *map.fingerprint};
        capture->density.push_back({map.id, std::move(binding), session.densityObservations[i].identity, {}});
    }
    return launchSaveV2(std::move(capture));
}

namespace {
std::optional<persistence::SaveErrorV2> reusePublishedSlots(persistence::SaveInputV2 &input)
{
    if (input.saveAs) return {};
    const auto reuseCache = [&](const ImportedDataset &published,
                                 const std::optional<persistence::DatasetFileIdentity> &identity) {
        const auto &current = *input.pointCache.location;
        const auto &slot = *published.location;
        if (current.storageDirectory != slot.storageDirectory || current.relativeCachePath != slot.relativeCachePath) {
            input.pointCache.location = published.location;
            input.pointCacheIdentity = identity;
        }
    };
    if (const auto *previousV1 = std::get_if<std::shared_ptr<const persistence::SavedProject>>(&input.previous)) {
        reuseCache((*previousV1)->content, (*previousV1)->datasetIdentity);
    } else if (const auto *previousV2 = std::get_if<std::shared_ptr<const persistence::SavedProjectV2>>(&input.previous)) {
        const auto &saved = **previousV2;
        reuseCache(saved.pointCache, saved.pointCacheIdentity);
        QHash<QUuid, persistence::SaveDensitySource *> byId;
        byId.reserve(static_cast<qsizetype>(input.density.size()));
        for (auto &item : input.density) byId.insert(densityUuid(item.id), &item);
        for (const auto &published : saved.density) {
            auto *working = byId.value(densityUuid(published.id));
            if (!working) {
                persistence::SaveError error{persistence::SaveErrorCode::Conflict, persistence::SavePhase::Source};
                constexpr char detail[] = "The saved catalog contains a map absent from working state. Use Save As.";
                std::memcpy(error.detail.data(), detail, sizeof(detail));
                return persistence::SaveErrorV2{error, published.id, {}};
            }
            if (working->binding.root != published.binding.root
                || working->binding.relativePath != published.binding.relativePath) {
                working->binding.root = published.binding.root;
                working->binding.relativePath = published.binding.relativePath;
                working->identity = published.identity;
            }
        }
    }
    return {};
}
} // namespace

CommandResult ProjectController::launchSaveV2(std::shared_ptr<const persistence::SaveInputV2> capture,
                                             std::shared_ptr<const PartialSaveAsRequest> confirmed)
{
    OperationWork work = [capture, confirmed = std::move(confirmed), prepare = saveV2Prepare_]
        (const OperationSnapshot &, const WorkerControl &control) -> WorkerOutcome {
        control.report({OperationPhase::Preparing, 0, std::nullopt});
        auto input = *capture;
        if (confirmed) input.consent = confirmed->consent;
        persistence::SaveCallbacks callbacks{[&control] { return control.cancelled(); },
            [&control](std::uint64_t completed, std::uint64_t total) {
                control.report({OperationPhase::Computing, completed, total});
            }};
        // A recovered working copy may live elsewhere. Only the exact prior manifest can
        // authorize reuse of an already published slot. The original capture stays with the owner.
        const auto reuseConflict = reusePublishedSlots(input);
        auto result = reuseConflict ? persistence::SavePreparationV2{*reuseConflict}
            : prepare ? prepare(std::move(input), std::move(callbacks))
                      : persistence::SaveTransactionV2::prepare(std::move(input), std::move(callbacks));
        if (const auto *error = std::get_if<persistence::SaveErrorV2>(&result)) {
            if (error->error.code == persistence::SaveErrorCode::Cancelled) return WorkerOutcome::cancelled();
            auto failure = OperationFailure::make(FailureReason::SaveFailed, OperationPhase::Preparing,
                                                  error->error.detail.data());
            if (error->error.code == persistence::SaveErrorCode::ResourceUnavailable)
                failure.category = FailureCategory::ResourceUnavailable;
            failure.saveError = error->error;
            failure.saveErrorV2 = *error;
            failure.systemCode = error->error.systemCode;
            return WorkerOutcome::failed(std::move(failure));
        }
        WorkerOutcome outcome;
        outcome.status = WorkerStatus::Succeeded;
        if (auto *offer = std::get_if<persistence::SaveAsConsentV2>(&result))
            outcome.saveAsOffer = std::make_shared<const persistence::SaveAsConsentV2>(std::move(*offer));
        else
            outcome.saveV2 = std::get<std::unique_ptr<persistence::SaveTransactionV2>>(std::move(result));
        control.report({OperationPhase::Finalizing, 0, std::nullopt});
        return outcome;
    };
    saveV2Capture_ = std::move(capture);
    const auto started = startWork(std::move(work), OperationKind::Save);
    if (started.outcome != CommandOutcome::Applied) saveV2Capture_.reset();
    return started;
}

namespace {
persistence::CacheAccess saveAccess(std::optional<persistence::DatasetOmission> unavailable) noexcept
{
    using persistence::CacheAccess;
    using persistence::DatasetOmission;
    if (!unavailable) return CacheAccess::AvailableLimited;
    switch (*unavailable) {
    case DatasetOmission::Missing: return CacheAccess::Missing;
    case DatasetOmission::Corrupt: return CacheAccess::Corrupt;
    case DatasetOmission::UnsupportedVersion: return CacheAccess::Unsupported;
    case DatasetOmission::Inaccessible: return CacheAccess::FileIO;
    }
    return CacheAccess::FileIO;
}

std::optional<persistence::Error> saveObservationError(const persistence::SaveDatasetObservationV2 &observation)
{
    if (!observation.diagnostic) return {};
    const auto &error = *observation.diagnostic;
    return persistence::filesystemError(QString::fromUtf8(error.detail.data()), error.systemCode);
}
} // namespace

void ProjectController::prepareSaveV2Adoption(const persistence::SavedProjectV2 &prepared)
{
    auto &session = *session_;
    const auto &maps = session.state.densityMaps();
    if (!saveV2Capture_ || session.state.dataset()->location != saveV2Capture_->pointCache.location
        || maps.size() != prepared.density.size() || maps.size() != saveV2Capture_->density.size())
        throw std::invalid_argument("Prepared Save does not match the captured dataset bindings");
    SaveV2Adoption adoption;
    adoption.summary = projectV2Summary(prepared);
    persistence::CacheAvailability cache;
    cache.access = saveAccess(prepared.pointCacheObservation.unavailable);
    cache.pathError = saveObservationError(prepared.pointCacheObservation);
    adoption.cacheAvailability = std::make_shared<const persistence::CacheAvailability>(std::move(cache));
    adoption.maps.reserve(maps.size());
    for (std::size_t i = 0; i < maps.size(); ++i) {
        const auto &previous = maps[i].description;
        const auto &captured = saveV2Capture_->density[i];
        const auto &saved = prepared.density[i];
        if (previous->id != captured.id || previous->id != saved.id
            || QDir(captured.binding.root).filePath(captured.binding.relativePath)
                != QString::fromStdWString(previous->path.generic_wstring()))
            throw std::invalid_argument("Prepared Save does not match a captured Density Map");
        const auto &binding = saved.binding;
        DensityMapLocation location{binding.root.toStdWString(), binding.relativePath.toStdWString()};
        auto path = location.root / location.relativePath;
        auto published = previous;
        if (path != previous->path || !previous->location || previous->location->root != location.root
            || previous->location->relativePath != location.relativePath) {
            auto description = *previous;
            description.path = std::move(path);
            description.location = std::move(location);
            published = std::make_shared<const DensityMapDescription>(std::move(description));
        }
        persistence::DensityAvailability availability;
        availability.access = saveAccess(saved.observation.unavailable);
        availability.identity = saved.identity;
        availability.pathError = saveObservationError(saved.observation);
        adoption.maps.push_back({previous, std::move(published), std::move(availability)});
    }
    saveV2Adoption_ = std::move(adoption);
}

void ProjectController::processSaveV2Receipt(OperationId id, persistence::SaveCommitResultV2 receipt)
{
    static_assert(std::is_nothrow_move_assignable_v<persistence::DensityAvailability>);
    if (id != operation_.id || !operation_.active || operation_.kind != OperationKind::Save) return;
    operation_.saveV2Metrics = receipt.metrics;
    if (operation_.decision != PublicationDecision::Accept || !session_ || !saveV2Adoption_
        || !saveV2Capture_ || snapshot_.contextEpoch != contextEpoch_ || !snapshot_.projectContext
        || snapshot_.projectContext->projectIdentity != session_->state.runtimeIdentity()) return;
    CommandScope guard(*this);
    auto &session = *session_;
    auto &adoption = *saveV2Adoption_;
    if (receipt.publication == persistence::SavePublication::Persisted) {
        assert(receipt.evidence);
        auto &state = session.state;
        const auto active = state.activeDensityMapId();
        if (state.dataset()->location == saveV2Capture_->pointCache.location) {
            state.bindDataset(receipt.evidence->pointCache.location);
            session.datasetBinding = adoption.summary;
            session.availability = std::move(adoption.cacheAvailability);
        }
        for (std::size_t i = 0; i < adoption.maps.size(); ++i) {
            auto &map = adoption.maps[i];
            auto &current = state.densityMaps_[i].description;
            if (current != map.before) continue;
            current = std::move(map.published);
            session.densityObservations[i] = std::move(map.availability);
            if (active == current->id) state.activeDensityMap_ = current;
        }
        session.saved = std::move(adoption.summary);
        session.catalogSaved = std::move(receipt.evidence);
        session.catalogSchema = true;
        if (saveV2Capture_->saveAs) acceptRecoverySaveAs();
        emit stateChanged();
    } else if (receipt.publication == persistence::SavePublication::Uncertain) {
        assert(receipt.evidence);
        session.catalogUnconfirmed = std::move(receipt.evidence);
        session.unconfirmed = std::move(adoption.summary);
    }
}

void ProjectController::processSaveReceipt(OperationId id,
    std::shared_ptr<const persistence::SavedProject> prepared, persistence::SaveCommitResult receipt)
{
    if (id != operation_.id || !operation_.active || operation_.kind != OperationKind::Save
        || operation_.decision != PublicationDecision::Accept || !session_
        || snapshot_.contextEpoch != contextEpoch_ || !snapshot_.projectContext
        || snapshot_.projectContext->projectIdentity != session_->state.runtimeIdentity()) return;
    CommandScope guard(*this);
    if (receipt.publication == persistence::SavePublication::Persisted) {
        // All allocations and path construction were completed before permission.
        session_->state.bindDataset(prepared->content.location);
        session_->datasetBinding = prepared;
        session_->saved = std::move(prepared);
        session_->catalogSaved.reset();
        if (session_->recoveryConflict) acceptRecoverySaveAs();
        emit stateChanged();
    } else if (receipt.publication == persistence::SavePublication::Uncertain) {
        session_->unconfirmed = std::move(prepared);
    }
}

CommandResult ProjectController::checkEntry() const noexcept
{
    if (QThread::currentThread() != thread())
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::WrongThread);
    if (shutdown_ != ShutdownState::Open)
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::ShuttingDown);
    if (executing_)
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::ReentrantCommand);
    if (catalogRestoreAdoption_)
        return CommandResult::rejected(CommandError::Busy);
    return CommandResult::applied();
}

CommandResult ProjectController::newProject()
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected)
        return entry;
    return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::ImportRequired);
}

CommandResult ProjectController::closeProject(bool discardConfirmed)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected)
        return entry;
    if (operation_.active && (operation_.kind == OperationKind::Save || operation_.kind == OperationKind::Autosave)
        && operation_.decision == PublicationDecision::Accept)
        return CommandResult::rejected(CommandError::Busy);
    if (!session_ && (!operation_.active || operation_.decision != PublicationDecision::Pending))
        return CommandResult::noChange();
    if (contextEpoch_ == std::numeric_limits<std::uint64_t>::max())
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::ContextEpochExhausted);
    CommandScope guard(*this);
    retireRecovery(discardConfirmed);
    invalidateOperation();
    verification_.reset();
    previousVerification_.reset();
    session_.reset();
    ++contextEpoch_;
    emit stateChanged();
    QTimer::singleShot(0, this, [this] { finishRecoverySessions(); });
    return CommandResult::applied();
}

CommandResult ProjectController::setCell(double value)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected)
        return entry;
    if (!session_)
        return CommandResult::rejected(CommandError::NoProject);
    return applyCell(value, std::nullopt);
}

CommandResult ProjectController::applyCell(double value, std::optional<bool> undo)
{
    if (!canEditCell())
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::DatasetUnavailable);
    auto &s = *session_;
    const auto result = s.state.checkCellChange(value);
    if (result.outcome != CommandOutcome::Applied)
        return result;
    if (!undo.has_value()) {
        const auto prepared = s.history.preparePush();
        if (prepared.outcome != CommandOutcome::Applied)
            return prepared;
    }
    const CellEdit edit{s.state.cell(), value};
    CommandScope guard(*this);
    s.state.changeCell(value);
    if (undo.has_value())
        s.history.move(*undo);
    else
        s.history.push(edit);
    s.pendingPreciseReset.reset();
    invalidateAfterInputChange(false);
    emit stateChanged();
    return result;
}

CommandResult ProjectController::selectDensityMap(DensityMapId id)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected)
        return entry;
    if (!session_)
        return CommandResult::rejected(CommandError::NoProject);
    return changeDensitySelection(DensitySelectionAction::Select, id);
}

CommandResult ProjectController::undo() { return moveHistory(true); }
CommandResult ProjectController::redo() { return moveHistory(false); }

CommandResult ProjectController::moveHistory(bool undo)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected)
        return entry;
    if (!session_)
        return CommandResult::rejected(CommandError::NoProject);
    const auto *edit = session_->history.step(undo);
    if (!edit)
        return canEditCell() ? CommandResult::noChange()
            : CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::DatasetUnavailable);
    if (const auto *cell = std::get_if<CellEdit>(edit))
        return applyCell(undo ? cell->before : cell->after, undo);
    const auto &selection = std::get<DensitySelectionEdit>(*edit);
    return changeDensitySelection(undo ? DensitySelectionAction::Undo : DensitySelectionAction::Redo,
                                  undo ? selection.before : selection.after);
}

CommandResult ProjectController::changeDensitySelection(DensitySelectionAction action,
    std::optional<DensityMapId> target, bool confirmed)
{
    auto &s = *session_;
    const auto result = s.state.checkDensitySelection(target);
    if (result.outcome != CommandOutcome::Applied)
        return result;
    if (action == DensitySelectionAction::Select) {
        const auto prepared = s.history.preparePush();
        if (prepared.outcome != CommandOutcome::Applied)
            return prepared;
    }
    if (s.precise && !confirmed) {
        PreciseResetRequest request{{}, action, target};
        const auto uuid = QUuid::createUuid().toRfc4122();
        std::memcpy(request.token.data(), uuid.constData(), request.token.size());
        s.pendingPreciseReset = PendingPreciseReset{request, s.state.operationStamp(), s.state.workingInputStamp(),
                                                  s.preciseRevision, s.history.index()};
        return CommandResult::confirmationRequired(request);
    }
    auto description = target ? s.state.densityMapEntry(*target)->description : nullptr;
    const DensitySelectionEdit edit{s.state.activeDensityMapId(), target};
    CommandScope guard(*this);
    s.precise.reset();
    s.state.applyDensitySelection(std::move(description));
    if (action == DensitySelectionAction::Select)
        s.history.push(edit);
    else
        s.history.move(action == DensitySelectionAction::Undo);
    s.pendingPreciseReset.reset();
    invalidateAfterInputChange(true);
    emit stateChanged();
    return result;
}

CommandResult ProjectController::answerPreciseReset(const PreciseResetRequest &request, bool confirmed)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected)
        return entry;
    const auto stale = CommandResult::rejected(CommandError::InvalidValue, ErrorDetail::PreciseResetRequestStale);
    if (!session_ || !session_->pendingPreciseReset || session_->pendingPreciseReset->request != request)
        return stale;
    auto &s = *session_;
    const auto pending = std::exchange(s.pendingPreciseReset, std::nullopt);
    if (pending->project != s.state.operationStamp() || pending->working != s.state.workingInputStamp()
        || pending->preciseRevision != s.preciseRevision || pending->historyIndex != s.history.index()
        || !s.precise)
        return stale;
    if (request.action != DensitySelectionAction::Select) {
        const auto undo = request.action == DensitySelectionAction::Undo;
        const auto *step = s.history.step(undo);
        const auto *selection = step ? std::get_if<DensitySelectionEdit>(step) : nullptr;
        if (!selection || request.target != (undo ? selection->before : selection->after))
            return stale;
    }
    return confirmed ? changeDensitySelection(request.action, request.target, true) : CommandResult::noChange();
}

void ProjectController::invalidateAfterInputChange(bool selection)
{
    if (operation_.kind == OperationKind::Save || operation_.kind == OperationKind::Autosave
        || (operation_.kind == OperationKind::RecheckCache && session_->catalogSchema))
        return;
    if (selection ? operation_.kind != OperationKind::BuildDensity : !usesWorkingDensity(operation_.kind))
        invalidateOperation(!selection); // Keep selection free of synchronous log I/O.
}

CommandResult ProjectController::startOperation(OperationWork work,
                                               std::function<void(VerificationState &)> finalize)
{
    const auto result = startWork(std::move(work), OperationKind::Verification);
    if (result.outcome == CommandOutcome::Applied)
        finalize_ = std::move(finalize);
    return result;
}

CommandResult ProjectController::importAscXyz(ImportRequest request)
{
    return startImport(std::move(request), {});
}

CommandResult ProjectController::startDensityBuild(density::BuildLimits limits)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected) return entry;
    if (preemptAutosave()) return CommandResult::rejected(CommandError::Busy);
    if (!session_) return CommandResult::rejected(CommandError::NoProject);
    const auto *dataset = session_->state.dataset();
    if (!cacheAvailable() || !dataset || !dataset->location)
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::DatasetUnavailable);

    const auto &binding = session_->datasetBinding;
    const auto identity = binding && binding->content.location == dataset->location
        ? binding->datasetIdentity : std::nullopt;
    limits.maxBoundaryComparisons = std::min(limits.maxBoundaryComparisons,
        catalogBoundaryComparisonBudget - session_->catalogBoundaryComparisons);
    try {
        DensityBuildSnapshot input{*dataset, {dataset->cacheId, dataset->pointCount,
            {dataset->minimum.x, dataset->minimum.y, dataset->maximum.x, dataset->maximum.y}, dataset->hasNonZeroZ},
            limits, session_->state.buildRevision_};
        auto work = densityBuildWork(input.dataset.location, input.source, identity, storageRoot_, input.limits);
        if (densityWorkHook_) {
            work = [work = std::move(work), hook = densityWorkHook_]
                (const OperationSnapshot &snapshot, const WorkerControl &control) {
                auto result = work(snapshot, control);
                hook(result, snapshot, control);
                return result;
            };
        }
        return startWork(std::move(work), OperationKind::BuildDensity, false, std::move(input));
    } catch (const std::bad_alloc &) {
        return CommandResult::rejected(CommandError::ResourceUnavailable, ErrorDetail::OutOfMemory);
    }
}

std::optional<ImportContext> ProjectController::importContext() const noexcept
{
    if (checkEntry().outcome == CommandOutcome::Rejected || runner_.busy())
        return {};
    return importSelectionContext();
}

std::optional<ImportContext> ProjectController::importSelectionContext() const noexcept
{
    // Notifications run inside CommandScope. Read-only intent validation must not
    // confuse that scope, or an Autosave lease, with a change of project inputs.
    if (QThread::currentThread() != thread() || shutdown_ != ShutdownState::Open
        || (runner_.busy() && operation_.kind != OperationKind::Autosave)) return {};
    return fileCommandContext();
}

std::optional<ImportContext> ProjectController::fileCommandContext() const noexcept
{
    if (QThread::currentThread() != thread() || shutdown_ != ShutdownState::Open) return {};
    return ImportContext{session_ ? std::optional(session_->state.operationStamp()) : std::nullopt,
                         contextEpoch_, lastImportContextOperation_};
}

CommandResult ProjectController::setNonZeroZConsumer(QObject *consumer)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected)
        return entry;
    if (consumer && consumer->thread() != thread())
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::WrongThread);
    if (consumer == zConsumer_)
        return CommandResult::noChange();
    if (consumer && runner_.busy())
        return CommandResult::rejected(CommandError::Busy);
    CommandScope guard(*this);
    disconnect(zConsumerDestroyed_);
    zConsumer_ = consumer;
    if (consumer) {
        zConsumerDestroyed_ = connect(consumer, &QObject::destroyed, this, [this] {
            zConsumer_.clear();
            if (operation_.kind == OperationKind::Import)
                cancelOperation();
        });
    } else if (operation_.kind == OperationKind::Import) {
        cancelOperation();
    }
    return CommandResult::applied();
}

std::optional<NonZeroZRequest> ProjectController::pendingNonZeroZ() const
{
    if (QThread::currentThread() != thread() || !zConsumer_ || !applicable(operation_.id))
        return {};
    return runner_.pendingNonZeroZ();
}

CommandResult ProjectController::answerNonZeroZ(const NonZeroZRequest &request, io::ZDecision decision)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected)
        return entry;
    if (!zConsumer_ || !applicable(request.operationId)
        || (decision != io::ZDecision::Continue && decision != io::ZDecision::Cancel))
        return CommandResult::rejected(CommandError::InvalidValue);
    CommandScope guard(*this);
    if (!runner_.answerNonZeroZ(request, decision))
        return CommandResult::rejected(CommandError::InvalidValue);
    if (decision == io::ZDecision::Cancel) {
        operation_.publicationRevoked = true;
        operation_.cancellationRequested = true;
        operation_.status = OperationStatus::Cancelling;
        emit operationChanged();
    }
    notifyNonZeroZConfirmation();
    return CommandResult::applied();
}

void ProjectController::notifyNonZeroZConfirmation()
{
    if (executing_)
        confirmationNotificationPending_ = true;
    else
        emit nonZeroZConfirmationChanged();
}

CommandResult ProjectController::startImport(ImportRequest request, io::ZHandler handler)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected)
        return entry;
    if (preemptAutosave())
        return CommandResult::rejected(CommandError::Busy);
    if (request.expectedContext && request.expectedContext != importContext())
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::ReplacementNotConfirmed);
    if (session_ && !request.replacementConfirmed)
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::ReplacementNotConfirmed);
    if (request.sourcePath.isEmpty())
        return CommandResult::rejected(CommandError::InvalidValue);
    const auto confirmed = request.replacementConfirmed;
    QString source;
    OperationWork work;
    try {
        request.sourcePath = QFileInfo(request.sourcePath).absoluteFilePath();
        source = request.sourcePath;
        work = ascXyzImportWork(std::move(request), storageRoot_, std::move(handler));
    } catch (const std::bad_alloc &) {
        return CommandResult::rejected(CommandError::ResourceUnavailable, ErrorDetail::OutOfMemory);
    }
    const auto result = startWork(std::move(work), OperationKind::Import, confirmed);
    if (result.outcome == CommandOutcome::Applied)
        importSourcePath_ = source;
    return result;
}

CommandResult ProjectController::startWork(OperationWork work, OperationKind kind, bool confirmed,
                                           std::optional<DensityBuildSnapshot> densitySnapshot)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected
        && !(kind == OperationKind::CloseRecovery && shutdown_ == ShutdownState::Closing && !executing_))
        return entry;
    if (preemptAutosave())
        return CommandResult::rejected(CommandError::Busy);
    if (kind != OperationKind::Autosave) autosaveSoon_.stop();
    const bool workingDensity = usesWorkingDensity(kind);
    if ((kind == OperationKind::Verification || workingDensity) && !session_)
        return CommandResult::rejected(CommandError::NoProject);
    if ((kind == OperationKind::Verification || kind == OperationKind::Precise) && !cacheAvailable())
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::DatasetUnavailable);
    if (workingDensity && !session_->state.activeDensityMap_)
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::DatasetUnavailable);
    if (lastOperationId_ == std::numeric_limits<OperationId>::max())
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::OperationIdExhausted);
    if (!work)
        return CommandResult::rejected(CommandError::InvalidValue);
    OperationSnapshot snapshot;
    if (session_) {
        snapshot.stamp = session_->state.operationStamp();
        snapshot.cell = session_->state.cell();
        snapshot.projectContext = snapshot.stamp;
        if (workingDensity) {
            snapshot.workingInput = session_->state.workingInputStamp();
            snapshot.cell = session_->state.activeDensityMap_->grid.cell();
            if (kind == OperationKind::Precise)
                snapshot.preciseRevision = session_->preciseRevision;
        }
    }
    snapshot.kind = kind;
    snapshot.contextEpoch = contextEpoch_;
    snapshot.replacementConfirmed = confirmed;
    snapshot.nonZeroZConsumerAvailable = !zConsumer_.isNull();
    CommandScope guard(*this);
    snapshot_ = snapshot;
    densityBuildSnapshot_ = std::move(densitySnapshot);
    operation_ = {};
    operation_.id = ++lastOperationId_;
    if (kind != OperationKind::Autosave) lastImportContextOperation_ = operation_.id;
    operation_.stamp = snapshot.stamp;
    operation_.kind = kind;
    operation_.status = OperationStatus::Starting;
    operation_.active = true;
    finalize_ = {};
    operationClock_.start();
    operationDiagnostic("start", operation_);
    if (const auto failure = runner_.start(operation_.id, snapshot, std::move(work)))
        finishOperation(operation_.id, WorkerStatus::Failed, *failure, false);
    else
        emit operationChanged();
    return CommandResult::applied();
}

void ProjectController::invalidateOperation(bool logInvalidation)
{
    if (!operation_.active || operation_.decision != PublicationDecision::Pending)
        return;
    operation_.publicationRevoked = true;
    runner_.cancel();
    notifyNonZeroZConfirmation();
    operationNotificationPending_ = true;
    if (logInvalidation)
        operationDiagnostic("invalidate", operation_, operationClock_.elapsed());
    // Notification follows settled project state through finishCommand().
}

bool ProjectController::applicable(OperationId id) const noexcept
{
    const auto kind = snapshot_.kind;
    if (shutdown_ != ShutdownState::Open || !operation_.active || id != operation_.id || kind != operation_.kind
        || operation_.decision != PublicationDecision::Pending || operation_.publicationRevoked
        || operation_.cancellationRequested || snapshot_.contextEpoch != contextEpoch_)
        return false;
    const auto *state = project();
    const auto current = state ? std::optional(state->operationStamp()) : std::nullopt;
    if (kind == OperationKind::Save || kind == OperationKind::Autosave || kind == OperationKind::BuildDensity
        || (kind == OperationKind::RecheckCache && session_ && session_->catalogSchema)
        || usesWorkingDensity(kind)) {
        if (!current || !snapshot_.projectContext || current->projectIdentity != snapshot_.projectContext->projectIdentity)
            return false;
        if (kind == OperationKind::BuildDensity)
            return densityBuildSnapshot_ && cacheAvailable() && state->dataset()
                && state->dataset()->location == densityBuildSnapshot_->dataset.location
                && state->buildRevision_ == densityBuildSnapshot_->revision && state->cell() == snapshot_.cell;
        if (usesWorkingDensity(kind))
            return snapshot_.workingInput == state->workingInputStamp()
                && (kind != OperationKind::Precise
                    || (cacheAvailable() && snapshot_.preciseRevision == session_->preciseRevision));
        return true;
    }
    return snapshot_.projectContext == current
        && ((kind != OperationKind::Import && kind != OperationKind::Open && kind != OperationKind::RestoreRecovery)
            || !current || snapshot_.replacementConfirmed);
}

std::unique_ptr<ProjectController::ProjectSession>
ProjectController::prepareImport(const ImportReadyProduct &product)
{
    const auto &m = product.metadata;
    const auto directory = QDir::cleanPath(product.storageDirectory);
    const auto relative = QDir::cleanPath(product.relativeCachePath);
    if (!cache::validateMetadata(m) || m.pointCount == 0
        || m.pointCount != product.source.measurements
        || m.hasNonZeroZ != product.source.firstNonZeroZ.has_value()
        || product.source.bytesRead == 0 || product.source.physicalLines == 0
        || product.sourcePath != importSourcePath_ || QUuid(product.storageId).isNull()
        || !QDir::isAbsolutePath(directory) || QFileInfo(directory).absolutePath() != storageRoot_
        || !QFileInfo(directory).fileName().startsWith(QStringLiteral("project-") + product.storageId + u'-')
        || QDir::isAbsolutePath(relative) || !relative.startsWith(QStringLiteral("datasets/"))
        || relative.mid(9).contains(u'/') || !relative.endsWith(QStringLiteral(".pc2dcache"))
        || !QFileInfo(QDir(directory).filePath(relative)).isFile())
        throw std::invalid_argument("invalid import metadata or missing cache");
    if (lastIdentity_ == std::numeric_limits<std::uint64_t>::max()
        || contextEpoch_ == std::numeric_limits<std::uint64_t>::max())
        throw std::overflow_error("project identity/context exhausted");
    ImportedDataset dataset;
    dataset.cacheId = m.id;
    dataset.location = std::make_shared<const DatasetLocation>(DatasetLocation{
        product.storageId.toStdString(), directory.toStdWString(), relative.toStdWString()});
    dataset.sourcePath = product.sourcePath.toStdWString();
    dataset.sourceBytes = product.source.bytesRead;
    dataset.sourceLines = product.source.physicalLines;
    dataset.pointCount = m.pointCount;
    dataset.minimum = {m.bounds.minX, m.bounds.minY};
    dataset.maximum = {m.bounds.maxX, m.bounds.maxY};
    dataset.hasNonZeroZ = m.hasNonZeroZ;
    ProjectId projectId;
    const auto uuid = QUuid::createUuid().toRfc4122();
    std::memcpy(projectId.bytes.data(), uuid.constData(), projectId.bytes.size());
    auto candidate = std::make_unique<ProjectSession>(
        ProjectState(lastIdentity_ + 1, projectId, std::move(dataset)));
    if (prepareImportHook_)
        prepareImportHook_();
    return candidate;
}

bool ProjectController::acceptDensityBuild(OperationId id, ReadyProductLease &lease)
{
    const auto &product = lease.outcome().density;
    const auto &input = *densityBuildSnapshot_;
    const auto bits = [](double value) { return std::bit_cast<std::uint64_t>(value); };
    // Transport validation ties the grid to the worker-owned file; check its provenance independently.
    if (!product || !sameCacheMetadata(product->source, input.source) || product->limits != input.limits
        || bits(product->grid.cell()) != bits(snapshot_.cell)
        || bits(product->grid.minimum().x) != bits(input.source.bounds.minX)
        || bits(product->grid.minimum().y) != bits(input.source.bounds.minY)
        || bits(product->grid.maximum().x) != bits(input.source.bounds.maxX)
        || bits(product->grid.maximum().y) != bits(input.source.bounds.maxY)
        || !product->grid.width() || !product->grid.height())
        throw std::invalid_argument("density map does not match the build snapshot");

    auto &state = session_->state;
    DensityMapId version;
    const auto uuid = QUuid::createUuid().toRfc4122();
    std::memcpy(version.bytes.data(), uuid.constData(), version.bytes.size());
    if (version.isNull() || state.densityMapEntry(version))
        throw std::runtime_error("density map version identity unavailable");

    DensityMapEntry candidate{std::make_shared<const DensityMapDescription>(DensityMapDescription{
        version, product->path.toStdWString(), product->grid, input.dataset, DensityBuildMethod::C1,
        density::tileFormatVersion, density::tileSide, density::constructionGroupSide, product->fingerprint}), {}};
    auto &maps = state.densityMaps_;
    auto &observations = session_->densityObservations;
    if (maps.size() == maps.capacity()) {
        if (maps.size() == maps.max_size()) throw std::length_error("density map capacity exhausted");
        maps.reserve(maps.size() + std::min(std::max(std::size_t{1}, maps.size()), maps.max_size() - maps.size()));
    }
    observations.reserve(maps.capacity());
    if (prepareDensityHook_) prepareDensityHook_(*product);
    if (!applicable(id)) return false;

    static_assert(std::is_nothrow_move_constructible_v<DensityMapEntry>);
    static_assert(std::is_nothrow_assignable_v<std::optional<density::BuildMetrics> &, const density::BuildMetrics &>);
    struct Commit {
        std::vector<DensityMapEntry> &maps;
        std::vector<persistence::DensityAvailability> &observations;
        bool &catalogSchema;
        std::uint64_t &catalogBoundaryComparisons;
        DensityMapEntry &candidate;
        OperationState &operation;
        const density::BuildMetrics &metrics;
    } commit{maps, observations, session_->catalogSchema, session_->catalogBoundaryComparisons,
        candidate, operation_, product->metrics};
    return lease.accept(&commit, [](void *data) noexcept {
        auto &c = *static_cast<Commit *>(data);
        c.maps.push_back(std::move(c.candidate));
        c.observations.push_back({});
        c.catalogSchema = true;
        c.catalogBoundaryComparisons += c.metrics.boundaryComparisons;
        c.operation.densityBuildMetrics = c.metrics;
        c.operation.decision = PublicationDecision::Accept;
    });
}

std::shared_ptr<const persistence::SavedProject> ProjectController::projectV2Summary(const persistence::SavedProjectV2 &project)
{
    return std::make_shared<const persistence::SavedProject>(persistence::SavedProject{
        project.snapshot.project, project.pointCache, project.manifestPath, project.manifestDigest, project.pointCacheIdentity});
}

namespace {
QUuid densityUuid(DensityMapId id)
{
    return QUuid::fromRfc4122(QByteArrayView(reinterpret_cast<const char *>(id.bytes.data()), id.bytes.size()));
}

std::shared_ptr<const persistence::SavedProjectV2> restoreCatalogBaseline(const persistence::ProjectSnapshotV2 &snapshot,
    const persistence::SavedProject &summary)
{
    const auto root = QFileInfo(summary.manifestPath).absolutePath();
    auto result = std::make_shared<persistence::SavedProjectV2>();
    result->snapshot = snapshot;
    result->manifestPath = summary.manifestPath;
    result->manifestDigest = summary.manifestDigest;
    result->pointCache = summary.content;
    result->pointCacheIdentity = summary.datasetIdentity;
    QHash<QUuid, const persistence::DensityDatasetDescriptor *> descriptors;
    descriptors.reserve(static_cast<qsizetype>(snapshot.densityDatasets.size()));
    for (const auto &d : snapshot.densityDatasets) descriptors.insert(densityUuid(d.id), &d);
    result->density.reserve(snapshot.densityMaps.size());
    for (const auto &map : snapshot.densityMaps) {
        const auto *descriptor = descriptors.value(densityUuid(map.id));
        if (!descriptor || descriptor->fingerprint.envelopeSha256.size() != 32)
            throw std::invalid_argument("invalid saved Density Map descriptor");
        DensityFileFingerprint fingerprint{descriptor->fingerprint.fileSize};
        std::memcpy(fingerprint.envelopeSha256.data(), descriptor->fingerprint.envelopeSha256.constData(),
            fingerprint.envelopeSha256.size());
        result->density.push_back({map.id, {root, descriptor->relativePath, descriptor->formatVersion,
            map.tileSide, {map.width, map.height}, fingerprint}, {}, {}});
    }
    return result;
}

bool sameLocation(const ImportedDataset &a, const ImportedDataset &b)
{
    return a.cacheId == b.cacheId && a.location && b.location
        && a.location->storageDirectory == b.location->storageDirectory
        && a.location->relativeCachePath == b.location->relativeCachePath;
}
} // namespace

bool ProjectController::acceptCatalogOpen(OperationId id, ReadyProductLease &lease,
    const persistence::LoadedProjectV2 &loaded, const persistence::RestoredCatalogRecovery *restored)
{
    auto c1 = std::make_shared<persistence::SavedProject>(persistence::SavedProject{
        loaded.snapshot.project, loaded.pointCache, loaded.manifestPath, loaded.manifestDigest, loaded.pointCacheIdentity});
    auto availability = std::make_shared<const persistence::CacheAvailability>(loaded.pointCacheAvailability);
    std::vector<persistence::DensityAvailability> observations;
    observations.reserve(loaded.densityMaps.size());
    density::IoMetrics reads;
    for (const auto &map : loaded.densityMaps) {
        observations.push_back(map.availability);
        const auto &io = map.availability.reads;
        reads.envelopeBytes += io.envelopeBytes;
        reads.indexBytes += io.indexBytes;
        reads.payloadBytes += io.payloadBytes;
        reads.envelopeCalls += io.envelopeCalls;
        reads.indexCalls += io.indexCalls;
        reads.payloadCalls += io.payloadCalls;
        reads.peakIndexBytes = std::max(reads.peakIndexBytes, io.peakIndexBytes);
        reads.peakBufferBytes = std::max(reads.peakBufferBytes, io.peakBufferBytes);
        reads.storedTiles += io.storedTiles;
    }

    std::unique_ptr<ProjectSession> candidate;
    if (operation_.kind == OperationKind::RecheckCache) {
        const auto &state = session_->state;
        if (!state.dataset() || !sameLocation(*state.dataset(), loaded.pointCache)
            || state.densityMaps().size() != loaded.densityMaps.size()) return false;
        for (std::size_t n = 0; n < loaded.densityMaps.size(); ++n) {
            const auto &map = *state.densityMaps()[n].description;
            const auto &checked = loaded.densityMaps[n];
            const auto location = map.fileLocation();
            if (map.id != checked.id || map.fingerprint != checked.binding.fingerprint
                || pathString(location.root) != checked.binding.root
                || pathString(location.relativePath) != checked.binding.relativePath) return false;
        }
        c1->content.location = state.dataset()->location;
    } else {
        if (lastIdentity_ == std::numeric_limits<std::uint64_t>::max()
            || contextEpoch_ == std::numeric_limits<std::uint64_t>::max())
            throw std::overflow_error("project identity/context exhausted");
        candidate = std::make_unique<ProjectSession>(ProjectState(lastIdentity_ + 1,
            loaded.snapshot.project.projectId, loaded.pointCache, loaded.snapshot.project.cell));
        auto &s = *candidate;
        s.catalogSchema = true;
        s.catalogBoundaryComparisons = loaded.boundaryComparisons;
        s.availability = availability;
        s.datasetBinding = c1;
        s.densityObservations = std::move(observations);
        s.state.densityMaps_.reserve(loaded.densityMaps.size());
        for (std::size_t n = 0; n < loaded.densityMaps.size(); ++n) {
            const auto &map = loaded.densityMaps[n];
            const auto &meta = loaded.snapshot.densityMaps[n];
            const auto &binding = map.binding;
            auto description = std::make_shared<const DensityMapDescription>(DensityMapDescription{
                map.id, QDir(binding.root).filePath(binding.relativePath).toStdWString(), map.grid, loaded.pointCache,
                meta.method, binding.formatVersion, binding.tileSide, meta.constructionGroupSide, binding.fingerprint,
                DensityMapLocation{binding.root.toStdWString(), binding.relativePath.toStdWString()}});
            if (loaded.snapshot.activeDensityMapId == map.id) s.state.activeDensityMap_ = description;
            s.state.densityMaps_.push_back({std::move(description), map.rough});
        }
        if (restored) {
            s.catalogSchema = std::holds_alternative<persistence::ProjectSnapshotV2>(restored->source->catalogState->snapshot);
            s.recoveryId = restored->source->sessionId;
            s.recovery = restored->source;
            s.recoveryLease = restored->lease;
            s.recoveryConflict = restored->conflict;
            if (const auto &baseline = restored->baseline) {
                const auto &base = persistence::recoveryBaseSnapshot(baseline->snapshot);
                auto bound = persistence::bindProjectSnapshot(base, QFileInfo(baseline->manifestPath).absolutePath(),
                    baseline->manifestPath, baseline->manifestDigest);
                if (!bound) throw std::invalid_argument("invalid explicit baseline binding");
                auto summary = std::make_shared<persistence::SavedProject>(*bound.value());
                if (sameLocation(summary->content, loaded.pointCache)) summary->datasetIdentity = loaded.pointCacheIdentity;
                s.saved = std::move(summary);
                if (const auto *v2 = std::get_if<persistence::ProjectSnapshotV2>(&baseline->snapshot))
                    s.catalogSaved = restoreCatalogBaseline(*v2, *s.saved);
            }
        } else {
            s.saved = c1;
            auto baseline = std::make_shared<persistence::SavedProjectV2>();
            baseline->snapshot = loaded.snapshot;
            baseline->manifestPath = loaded.manifestPath;
            baseline->manifestDigest = loaded.manifestDigest;
            baseline->pointCache = loaded.pointCache;
            baseline->pointCacheIdentity = loaded.pointCacheIdentity;
            baseline->density.reserve(loaded.densityMaps.size());
            for (const auto &map : loaded.densityMaps)
                baseline->density.push_back({map.id, map.binding, map.availability.identity, {}});
            s.catalogSaved = std::move(baseline);
        }
        retiredRecoveries_.reserve(retiredRecoveries_.size() + 1);
    }
    if (prepareOpenHook_) prepareOpenHook_();
    if (!applicable(id)) return false;

    const bool waitForReceipt = restored && lease.outcome().recovery;
    struct Commit {
        ProjectController &controller;
        std::unique_ptr<ProjectSession> &candidate;
        std::shared_ptr<persistence::SavedProject> &c1;
        std::shared_ptr<const persistence::CacheAvailability> &availability;
        std::vector<persistence::DensityAvailability> &observations;
        const persistence::LoadedProjectV2 &loaded;
        const density::IoMetrics &reads;
        bool waitForReceipt;
    } commit{*this, candidate, c1, availability, observations, loaded, reads, waitForReceipt};
    const auto accepted = lease.accept(&commit, [](void *data) noexcept {
        auto &c = *static_cast<Commit *>(data);
        auto &owner = c.controller;
        if (c.waitForReceipt) {
            owner.catalogRestoreAdoption_ = std::move(c.candidate);
        } else if (c.candidate) {
            owner.adoptCatalogProject(c.candidate);
        } else {
            owner.session_->datasetBinding = std::move(c.c1);
            owner.session_->availability = std::move(c.availability);
            owner.session_->densityObservations.swap(c.observations);
        }
        owner.operation_.densityProbeReads = c.reads;
        owner.operation_.catalogPeakOpenFiles = c.loaded.peakOpenFiles;
        owner.operation_.catalogBoundaryComparisons = c.loaded.boundaryComparisons;
        owner.operation_.decision = PublicationDecision::Accept;
    });
    if (accepted && !waitForReceipt && operation_.kind != OperationKind::RecheckCache) {
        verification_.reset();
        previousVerification_.reset();
    }
    return accepted;
}

void ProjectController::adoptCatalogProject(std::unique_ptr<ProjectSession> &candidate) noexcept
{
    retireRecovery();
    session_.swap(candidate);
    ++lastIdentity_;
    ++contextEpoch_;
}

void ProjectController::processReady(OperationId id)
{
    if (id != operation_.id || !operation_.active || operation_.decision != PublicationDecision::Pending)
        return;
    if (executing_) {
        completionPending_ = true;
        return; // do not consume Ready while another command owns the guard
    }
    auto lease = runner_.leaseReady(id);
    if (!lease)
        return;
    CommandScope guard(*this);
    // Every path supplies a decision; lease keeps Discard cleanup on the worker.
    struct DecisionGuard {
        OperationRunner &runner;
        OperationId id;
        ~DecisionGuard() { runner.decide(id, PublicationDecision::Discard); }
    } decisionGuard{runner_, id};
    const auto &outcome = lease.outcome();
    const bool filePublication = operation_.kind == OperationKind::Save || operation_.kind == OperationKind::Autosave
        || operation_.kind == OperationKind::RejectRecovery || (outcome.restoredCatalog && outcome.recovery);
    if (!filePublication || outcome.status != WorkerStatus::Succeeded)
        operation_.workerStatus = outcome.status;
    if (outcome.status == WorkerStatus::Failed)
        operation_.failure = outcome.failure;
    bool committed = false;
    const bool preparesCandidate = operation_.kind == OperationKind::BuildDensity || operation_.kind == OperationKind::Import;
    const auto preparationFailure = [this, id](FailureReason reason, const char *detail = nullptr) {
        if (operation_.kind != OperationKind::BuildDensity || applicable(id))
            operation_.failure = OperationFailure::make(reason, OperationPhase::Finalizing, detail);
    };
    if (outcome.status == WorkerStatus::Succeeded && (applicable(id) || operation_.kind == OperationKind::CloseRecovery)) {
        try {
            if (operation_.kind == OperationKind::Autosave || operation_.kind == OperationKind::RejectRecovery) {
                if (!outcome.recovery || !outcome.recoveryLease)
                    throw std::invalid_argument("expected prepared recovery transaction");
                committed = lease.accept(&operation_, [](void *data) noexcept {
                    static_cast<OperationState *>(data)->decision = PublicationDecision::Accept;
                });
            } else if (operation_.kind == OperationKind::DiscoverRecovery || operation_.kind == OperationKind::CloseRecovery) {
                if (operation_.kind == OperationKind::DiscoverRecovery && !outcome.discovered)
                    throw std::invalid_argument("expected recovery discovery result");
                struct Commit { ProjectController &c; const ReadyOutcome &outcome; } commit{*this, outcome};
                committed = lease.accept(&commit, [](void *data) noexcept {
                    auto &c = *static_cast<Commit *>(data);
                    if (c.outcome.discovered) c.c.recoveryCandidates_ = c.outcome.discovered;
                    c.c.operation_.decision = PublicationDecision::Accept;
                });
            } else if (operation_.kind == OperationKind::Save) {
                if (outcome.saveAsOffer) {
                    if (!saveV2Capture_ || !saveV2Capture_->saveAs)
                        throw std::invalid_argument("Unexpected partial Save As offer");
                    saveV2Offer_ = std::make_shared<const PartialSaveAsRequest>(
                        PartialSaveAsRequest{QUuid::createUuid(), *outcome.saveAsOffer});
                } else if (outcome.saveV2) {
                    prepareSaveV2Adoption(*outcome.saveV2);
                } else if (!outcome.save || outcome.imported || outcome.product) {
                    throw std::invalid_argument("expected prepared save transaction");
                }
                if (!outcome.saveAsOffer) {
                    committed = lease.accept(&operation_, [](void *data) noexcept {
                        static_cast<OperationState *>(data)->decision = PublicationDecision::Accept;
                    }); // permission only; baseline and binding await the persisted receipt
                }
            } else if (operation_.kind == OperationKind::BuildDensity) {
                committed = acceptDensityBuild(id, lease);
            } else if (outcome.loadedCatalog || outcome.restoredCatalog) {
                const auto *restored = outcome.restoredCatalog.get();
                committed = acceptCatalogOpen(id, lease, restored ? restored->project : *outcome.loadedCatalog, restored);
            } else if (operation_.kind == OperationKind::Open || operation_.kind == OperationKind::RecheckCache
                       || operation_.kind == OperationKind::RestoreRecovery) {
                const auto *loadedPointer = outcome.restored ? &outcome.restored->project : outcome.loaded.get();
                if (!loadedPointer || !loadedPointer->saved || !loadedPointer->availability
                    || outcome.product || outcome.imported || outcome.save)
                    throw std::invalid_argument("expected loaded project metadata");
                const auto &loaded = *loadedPointer;
                std::unique_ptr<ProjectSession> candidate;
                std::shared_ptr<const persistence::SavedProject> checkedBaseline;
                if (operation_.kind == OperationKind::RecheckCache) {
                    const auto *dataset = session_->state.dataset();
                    if (!dataset || !dataset->location || dataset->location != loaded.saved->content.location)
                        throw std::invalid_argument("recheck does not match the effective dataset binding");
                    const auto &saved = session_->saved;
                    if (saved == session_->datasetBinding) {
                        if (saved) checkedBaseline = loaded.saved;
                    } else if (saved && saved->content.location == dataset->location) {
                        // Restore can have distinct current and explicit saved content on the same binding.
                        auto baseline = std::make_shared<persistence::SavedProject>(*saved);
                        baseline->datasetIdentity = loaded.saved->datasetIdentity;
                        checkedBaseline = std::move(baseline);
                    }
                } else {
                    if (lastIdentity_ == std::numeric_limits<std::uint64_t>::max()
                        || contextEpoch_ == std::numeric_limits<std::uint64_t>::max())
                        throw std::overflow_error("project identity/context exhausted");
                    candidate = std::make_unique<ProjectSession>(ProjectState(lastIdentity_ + 1,
                        loaded.saved->snapshot.projectId, loaded.saved->content, loaded.saved->snapshot.cell));
                    candidate->saved = outcome.restored ? outcome.restored->baseline : loaded.saved;
                    candidate->datasetBinding = loaded.saved;
                    candidate->availability = loaded.availability;
                    if (outcome.restored) {
                        candidate->recoveryId = outcome.restored->source->sessionId;
                        candidate->recovery = outcome.restored->source;
                        candidate->recoveryLease = outcome.restored->lease;
                        candidate->recoveryConflict = outcome.restored->conflict;
                    }
                }
                retiredRecoveries_.reserve(retiredRecoveries_.size() + 1);
                if (prepareOpenHook_) prepareOpenHook_();
                if (applicable(id)) {
                    struct Commit {
                        ProjectController &controller;
                        std::unique_ptr<ProjectSession> &candidate;
                        const persistence::LoadedProject &loaded;
                        std::shared_ptr<const persistence::SavedProject> &checkedBaseline;
                    } commit{*this, candidate, loaded, checkedBaseline};
                    committed = lease.accept(&commit, [](void *data) noexcept {
                        auto &c = *static_cast<Commit *>(data);
                        if (c.candidate) {
                            c.controller.session_.swap(c.candidate);
                            if (c.candidate && c.candidate->recovery)
                                c.controller.retiredRecoveries_.push_back({c.candidate->recoveryId,
                                    std::move(c.candidate->recoveryLease), false});
                            ++c.controller.lastIdentity_;
                            ++c.controller.contextEpoch_;
                        } else {
                            if (c.checkedBaseline) c.controller.session_->saved = std::move(c.checkedBaseline);
                            c.controller.session_->datasetBinding = c.loaded.saved;
                            c.controller.session_->availability = c.loaded.availability;
                        }
                        c.controller.operation_.decision = PublicationDecision::Accept;
                    });
                    if (committed && operation_.kind != OperationKind::RecheckCache) {
                        verification_.reset();
                        previousVerification_.reset();
                    }
                }
            } else if (operation_.kind == OperationKind::Import) {
                if (!outcome.imported || outcome.product)
                    throw std::invalid_argument("expected import product");
                auto candidate = prepareImport(*outcome.imported);
                retiredRecoveries_.reserve(retiredRecoveries_.size() + 1);
                if (applicable(id)) {
                    struct Commit {
                        ProjectController &controller;
                        std::unique_ptr<ProjectSession> &candidate;
                    } commit{*this, candidate};
                    committed = lease.accept(&commit, [](void *data) noexcept {
                        auto &c = *static_cast<Commit *>(data);
                        c.controller.session_.swap(c.candidate);
                        if (c.candidate && c.candidate->recovery)
                            c.controller.retiredRecoveries_.push_back({c.candidate->recoveryId,
                                std::move(c.candidate->recoveryLease), false});
                        ++c.controller.lastIdentity_;
                        ++c.controller.contextEpoch_;
                        c.controller.operation_.decision = PublicationDecision::Accept;
                    });
                    if (committed) {
                        verification_.reset();
                        previousVerification_.reset();
                    }
                }
            } else {
                if (!outcome.product || outcome.imported)
                    throw std::invalid_argument("expected verification product");
                const auto &product = *outcome.product;
                if (product.sourceCell != snapshot_.cell)
                    throw std::invalid_argument("product does not match snapshot cell");
                auto candidate = std::make_unique<VerificationState>();
                if (verification_ && verification_->generation == std::numeric_limits<std::uint64_t>::max())
                    throw std::overflow_error("verification generation exhausted");
                candidate->generation = verification_ ? verification_->generation + 1 : 1;
                candidate->sourceCell = product.sourceCell;
                candidate->value = product.value;
                if (finalize_)
                    finalize_(*candidate); // may fail; receives only the temporary candidate
                if (candidate->sourceCell != product.sourceCell)
                    throw std::invalid_argument("candidate validation failed");
                // No events, dialogs, allocations or throwing history pushes after this check.
                if (applicable(id)) {
                    struct Commit {
                        ProjectController &controller;
                        ReadyProductLease &lease;
                        std::unique_ptr<VerificationState> &candidate;
                    } commit{*this, lease, candidate};
                    committed = lease.accept(&commit, [](void *data) noexcept {
                        auto &c = *static_cast<Commit *>(data);
                        c.candidate->acceptedProduct = c.lease.takeProduct();
                        c.controller.previousVerification_.swap(c.controller.verification_);
                        c.controller.verification_.swap(c.candidate);
                        c.controller.operation_.decision = PublicationDecision::Accept;
                    });
                }
            }
        } catch (const std::bad_alloc &) {
            preparationFailure(FailureReason::OutOfMemory);
        } catch (const std::invalid_argument &error) {
            preparationFailure(preparesCandidate ? FailureReason::InvalidProduct : FailureReason::PublicationFailed,
                               error.what());
        } catch (const std::exception &error) {
            preparationFailure(preparesCandidate ? FailureReason::CandidatePreparationFailed : FailureReason::PublicationFailed,
                               error.what());
        } catch (...) {
            preparationFailure(preparesCandidate ? FailureReason::CandidatePreparationFailed : FailureReason::PublicationFailed);
        }
    }
    if (committed) {
        operationDiagnostic("accept", operation_, operationClock_.elapsed());
        if (operation_.kind == OperationKind::DiscoverRecovery)
            emit recoveryChanged();
        else if (!filePublication && operation_.kind != OperationKind::CloseRecovery)
            emit stateChanged(); // save content/binding only changes on persisted receipt
    }
    if (operation_.decision == PublicationDecision::Pending) {
        operation_.decision = PublicationDecision::Discard;
        runner_.decide(id, PublicationDecision::Discard);
        operationDiagnostic("discard", operation_, operationClock_.elapsed());
    }
    operation_.status = OperationStatus::Finishing;
    emit operationChanged();
}

void ProjectController::finishOperation(OperationId id, WorkerStatus status, OperationFailure failure, bool warning)
{
    if (id != operation_.id || !operation_.active)
        return;
    assert(!runner_.busy()); // Physical release or preparation failure precedes terminal completion.
    CommandScope guard(*this);
    operation_.workerStatus = status;
    if (status == WorkerStatus::Failed && !operation_.failure)
        operation_.failure = failure;
    if (failure.hasDensityCleanupError())
        operation_.cleanupFailure = std::move(failure);
    operation_.cleanupWarning = warning;
    operation_.active = false;
    if (operation_.decision == PublicationDecision::Pending)
        operation_.decision = PublicationDecision::Discard;
    operation_.status = operation_.decision == PublicationDecision::Accept
        && ((operation_.kind != OperationKind::Save && operation_.kind != OperationKind::Autosave
             && operation_.kind != OperationKind::RejectRecovery && operation_.kind != OperationKind::RestoreRecovery)
            || status == WorkerStatus::Succeeded) ? OperationStatus::Succeeded
        : operation_.failure ? OperationStatus::Failed
        : operation_.cancellationRequested || status == WorkerStatus::Cancelled ? OperationStatus::Cancelled
        : OperationStatus::Discarded;
    if (operation_.kind == OperationKind::Save && saveV2Capture_) {
        if (saveV2Offer_ && operation_.status == OperationStatus::Discarded && shutdown_ == ShutdownState::Open
            && session_ && session_->state.accepts(snapshot_.stamp) && snapshot_.contextEpoch == contextEpoch_) {
            session_->partialSaveAs = PendingPartialSaveAs{std::move(saveV2Offer_), std::move(saveV2Capture_),
                                                          snapshot_.stamp, id};
            operation_.status = OperationStatus::ConfirmationRequired;
        } else if (!saveV2Capture_->saveAs && operation_.decision != PublicationDecision::Accept
            && operation_.failure && operation_.failure->saveErrorV2 && operation_.failure->saveErrorV2->unavailable) {
            operation_.saveAsRequired = true;
        }
        saveV2Offer_.reset();
        saveV2Adoption_.reset();
        saveV2Capture_.reset();
    }
    catalogRestoreAdoption_.reset();
    finalize_ = {};
    densityBuildSnapshot_.reset();
    if (operation_.kind == OperationKind::CloseRecovery) recoveryClosing_ = false;
    else if (shutdown_ == ShutdownState::Closing) retireRecovery();
    const bool shutdownReady = shutdown_ == ShutdownState::Closing && retiredRecoveries_.empty();
    if (shutdownReady)
        shutdown_ = ShutdownState::Ready;
    operationDiagnostic("released", operation_, operationClock_.elapsed());
    emit operationChanged();
    if (shutdownReady)
        emit shutdownChanged();
    if (!retiredRecoveries_.empty())
        QTimer::singleShot(0, this, [this] { finishRecoverySessions(); });
    if (shutdown_ == ShutdownState::Open && operation_.status == OperationStatus::Succeeded
        && (operation_.kind == OperationKind::Import || operation_.kind == OperationKind::Save))
        autosaveSoon_.start();
}

CommandResult ProjectController::cancelOperation()
{
    if (QThread::currentThread() != thread())
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::WrongThread);
    if (shutdown_ != ShutdownState::Open)
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::ShuttingDown);
    if (!operation_.active || operation_.decision != PublicationDecision::Pending
        || operation_.cancellationRequested)
        return CommandResult::noChange();
    operation_.publicationRevoked = true;
    operation_.cancellationRequested = true;
    operation_.status = OperationStatus::Cancelling;
    runner_.cancel();
    operationDiagnostic("cancel", operation_, operationClock_.elapsed());
    emit operationChanged();
    notifyNonZeroZConfirmation();
    return CommandResult::applied();
}

CommandResult ProjectController::requestShutdown(bool discardConfirmed)
{
    if (QThread::currentThread() != thread())
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::WrongThread);
    if (shutdown_ != ShutdownState::Open)
        return CommandResult::noChange();
    shutdown_ = ShutdownState::Closing;
    if (session_) session_->discardRecoveryOnShutdown = discardConfirmed;
    autosaveTimer_.stop();
    autosaveSoon_.stop();
    operation_.publicationRevoked = true;
    if (operation_.active && operation_.kind == OperationKind::CloseRecovery) {
        // The worker is retiring earlier sessions. Queue the current one for the next pass.
        retireRecovery();
    } else {
        if (operation_.active && operation_.decision == PublicationDecision::Pending) {
            operation_.cancellationRequested = true;
            operation_.status = OperationStatus::Cancelling;
        }
        runner_.shutdown(); // cancellation, Discard under mutex, unlock, notify before any wait
    }
    operationDiagnostic("shutdown", operation_, operationClock_.isValid() ? operationClock_.elapsed() : 0);
    // Publication receipts arrive after join, before the operation's terminal transition.
    if (!operation_.active && !runner_.busy()) {
        retireRecovery();
        if (retiredRecoveries_.empty()) shutdown_ = ShutdownState::Ready;
        else QTimer::singleShot(0, this, [this] { finishRecoverySessions(); });
    }
    emit operationChanged();
    emit shutdownChanged();
    notifyNonZeroZConfirmation();
    return CommandResult::applied();
}

namespace {
WorkerOutcome recoveryFailure(const persistence::Error &error)
{
    auto failure = OperationFailure::make(FailureReason::RecoveryFailed, OperationPhase::Preparing);
    failure.recoveryError = error;
    failure.category = error.code == persistence::ErrorCode::ResourceExhausted
        || error.code == persistence::ErrorCode::BudgetExceeded
        ? FailureCategory::ResourceUnavailable : error.code == persistence::ErrorCode::FileIO
        ? FailureCategory::ExecutionFailure : FailureCategory::InvalidInput;
    return WorkerOutcome::failed(std::move(failure));
}
} // namespace

bool ProjectController::preemptAutosave()
{
    if (runner_.busy() && operation_.kind == OperationKind::Autosave) cancelOperation();
    return runner_.busy(); // caller retries after native completion; no hidden user-work queue
}

const persistence::RecoveryRecord *ProjectController::recoveryRecord() const noexcept
{ return session_ ? session_->recovery.get() : nullptr; }
bool ProjectController::recoveryRequiresSaveAs() const noexcept
{ return session_ && session_->recoveryConflict; }
void ProjectController::acceptRecoverySaveAs() noexcept
{
    if (!session_->recoveryConflict) return;
    session_->recoverySaveAsSource = session_->recovery;
    session_->recoveryConflict = false;
}
const std::vector<persistence::RecoveryCandidate> &ProjectController::recoveryCandidates() const noexcept
{
    static const std::vector<persistence::RecoveryCandidate> empty;
    return recoveryCandidates_ ? *recoveryCandidates_ : empty;
}

CommandResult ProjectController::autosave()
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected) return entry;
    if (runner_.busy()) return CommandResult::rejected(CommandError::Busy);
    if (!session_ || !session_->state.dataset() || recoveryClosing_) return CommandResult::noChange();
    const auto &s = *session_;
    try {
        const auto &dataset = *s.state.dataset();
        if (!dataset.location || (s.recoveryConflict && !s.recovery))
            return CommandResult::rejected(CommandError::UnsafeState);
        const auto storageId = QUuid(QString::fromStdString(dataset.location->storageId));
        const auto previous = s.recovery;
        const bool sameLifecycle = previous && previous->disposition == persistence::RecoveryDisposition::Open
            && s.recoveryConflict == previous->requiresSaveAs;
        const persistence::RecoveryLimits limits;
        persistence::RecoveryRecord record;
        record.sessionId = s.recoveryId;
        record.digest = previous ? previous->digest : QByteArray{};
        record.requiresSaveAs = s.recoveryConflict;
        if (s.catalogSchema || (previous && previous->catalogState)) {
            std::optional<persistence::RecoveryBaseline> baseline;
            if (s.recoveryConflict) {
                if (previous->catalogState) baseline = previous->catalogState->baseline;
                else if (previous->baseline) baseline = persistence::RecoveryBaseline{previous->baseline->snapshot,
                    previous->baseline->manifestPath, previous->baseline->manifestDigest};
            } else if (s.catalogSaved) {
                baseline = persistence::RecoveryBaseline{s.catalogSaved->snapshot,
                    s.catalogSaved->manifestPath, s.catalogSaved->manifestDigest};
            } else if (s.saved) {
                baseline = persistence::RecoveryBaseline{s.saved->snapshot, s.saved->manifestPath, s.saved->manifestDigest};
            }
            auto captured = persistence::captureCatalogRecovery(s.state, storageId, QUuid::createUuid(),
                s.catalogSchema, limits.manifest, std::move(baseline));
            if (!captured) {
                if (captured.error().code == persistence::ErrorCode::ResourceExhausted
                    || captured.error().code == persistence::ErrorCode::BudgetExceeded)
                    return CommandResult::rejected(CommandError::ResourceUnavailable);
                return CommandResult::rejected(CommandError::InvalidValue);
            }
            if (sameLifecycle && previous->catalogState
                && persistence::matchesRecoveryPublication(captured.value(), *previous->catalogState))
                return CommandResult::noChange();
            if (previous && previous->requiresSaveAs && !s.recoveryConflict) {
                const auto &confirmed = captured.value().baseline;
                if (!confirmed || s.recoverySaveAsSource != previous)
                    return CommandResult::rejected(CommandError::UnsafeState);
                record.saveAsEvidence = std::shared_ptr<const persistence::RecoverySaveAsEvidence>(
                    new persistence::RecoverySaveAsEvidence(s.recoveryId, previous->digest,
                        confirmed->manifestPath, confirmed->manifestDigest));
            }
            record.catalogState = std::make_shared<const persistence::RecoveryStateV3>(std::move(captured.value()));
        } else {
            const auto baseline = s.recoveryConflict ? previous->baseline : s.saved;
            if (sameLifecycle && previous->state && previous->state->content.location
                && dataset.location->storageDirectory == previous->state->content.location->storageDirectory
                && dataset.location->relativeCachePath == previous->state->content.location->relativeCachePath
                && persistence::matchesSavedContent(s.state, *previous->state)
                && ((!baseline && !previous->baseline)
                    || (baseline && previous->baseline && baseline->manifestPath == previous->baseline->manifestPath
                        && baseline->manifestDigest == previous->baseline->manifestDigest)))
                return CommandResult::noChange();
            auto snapshot = persistence::captureSnapshot(s.state, storageId, QUuid::createUuid());
            if (!snapshot) return CommandResult::rejected(CommandError::InvalidValue);
            auto metadata = std::make_shared<persistence::SavedProject>();
            metadata->snapshot = std::move(snapshot.value());
            metadata->content = dataset;
            record.state = std::move(metadata);
            record.baseline = baseline;
        }
        auto work = [root = recoveryRoot_, record = std::move(record), lease = s.recoveryLease,
                     limits, prepare = recoveryPrepare_]
            (const OperationSnapshot &, const WorkerControl &control) mutable {
            auto cancel = [&control] { return control.cancelled(); };
            auto result = prepare ? prepare(root, std::move(record), lease, limits, cancel)
                : persistence::RecoveryTransaction::prepare(root, std::move(record), lease, limits, cancel);
            if (control.cancelled()) return WorkerOutcome::cancelled();
            if (!result) return recoveryFailure(result.error());
            WorkerOutcome outcome; outcome.status = WorkerStatus::Succeeded;
            outcome.recovery = std::move(result.value()); return outcome;
        };
        return startWork(std::move(work), OperationKind::Autosave);
    } catch (const std::bad_alloc &) {
        return CommandResult::rejected(CommandError::ResourceUnavailable, ErrorDetail::OutOfMemory);
    }
}

void ProjectController::processRecoveryReceipt(OperationId id,
    std::shared_ptr<const persistence::RecoveryRecord> record,
    std::shared_ptr<const persistence::RecoveryLease> lease, persistence::RecoveryReceipt receipt)
{
    if (id != operation_.id || !operation_.active || operation_.decision != PublicationDecision::Accept
        || !receipt.published) return;
    CommandScope guard(*this);
    if (operation_.kind == OperationKind::Autosave && session_ && snapshot_.contextEpoch == contextEpoch_
        && snapshot_.projectContext && snapshot_.projectContext->projectIdentity == session_->state.runtimeIdentity()
        && record->sessionId == session_->recoveryId) {
        if (!record->requiresSaveAs) session_->recoverySaveAsSource.reset();
        session_->recovery = std::move(record); session_->recoveryLease = std::move(lease);
    }
    recoveryCandidates_.reset();
    if (operation_.kind == OperationKind::RestoreRecovery && catalogRestoreAdoption_) {
        auto candidate = std::move(catalogRestoreAdoption_);
        candidate->recovery = std::move(record);
        candidate->recoveryLease = std::move(lease);
        adoptCatalogProject(candidate);
        verification_.reset();
        previousVerification_.reset();
        emit stateChanged();
    }
    emit recoveryChanged();
}

CommandResult ProjectController::discoverRecovery(persistence::RecoveryLimits limits)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected) return entry;
    if (preemptAutosave()) return CommandResult::rejected(CommandError::Busy);
    return startWork([root = recoveryRoot_, limits](const OperationSnapshot &, const WorkerControl &control) {
        auto result = persistence::discoverProjectRecovery(root, limits, [&control] { return control.cancelled(); });
        if (control.cancelled()) return WorkerOutcome::cancelled();
        if (!result) return recoveryFailure(result.error());
        WorkerOutcome outcome; outcome.status = WorkerStatus::Succeeded;
        outcome.discovered = std::make_shared<const std::vector<persistence::RecoveryCandidate>>(std::move(result.value()));
        return outcome;
    }, OperationKind::DiscoverRecovery);
}

CommandResult ProjectController::restoreRecovery(RecoveryRequest request)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected) return entry;
    if (preemptAutosave()) return CommandResult::rejected(CommandError::Busy);
    if ((request.expectedContext && request.expectedContext != importContext())
        || (session_ && !request.replacementConfirmed))
        return CommandResult::rejected(CommandError::UnsafeState, ErrorDetail::ReplacementNotConfirmed);
    if (!request.candidate.record || request.candidate.record->sessionId != request.candidate.sessionId
        || !request.readerLimits.memoryBytes || request.readerLimits.maxOpenFiles < 2)
        return CommandResult::rejected(CommandError::InvalidValue);
    const auto confirmed = request.replacementConfirmed;
    return startWork([root = recoveryRoot_, request = std::move(request)]
        (const OperationSnapshot &, const WorkerControl &control) {
        if (request.candidate.record->catalogState) {
            auto result = persistence::prepareCatalogRecovery(root, request.candidate, request.limits,
                applicationOpenV2Limits(request.limits.manifest, request.readerLimits, request.densityGridComparisonBudget),
                [&control] { return control.cancelled(); });
            if (control.cancelled()) return WorkerOutcome::cancelled();
            if (!result) return recoveryFailure(result.error());
            WorkerOutcome outcome; outcome.status = WorkerStatus::Succeeded;
            outcome.restoredCatalog = std::make_shared<const persistence::RestoredCatalogRecovery>(
                std::move(result.value().restored));
            outcome.recovery = std::move(result.value().publication);
            return outcome;
        }
        auto cancel = [](void *context) noexcept { return static_cast<const WorkerControl *>(context)->cancelled(); };
        auto result = persistence::restoreRecovery(root, request.candidate, request.limits, request.readerLimits,
            cancel, const_cast<WorkerControl *>(&control));
        if (control.cancelled()) return WorkerOutcome::cancelled();
        if (!result) return recoveryFailure(result.error());
        WorkerOutcome outcome; outcome.status = WorkerStatus::Succeeded;
        outcome.restored = std::make_shared<const persistence::RestoredRecovery>(std::move(result.value()));
        return outcome;
    }, OperationKind::RestoreRecovery, confirmed);
}

CommandResult ProjectController::rejectRecovery(persistence::RecoveryCandidate candidate, persistence::RecoveryLimits limits)
{
    const auto entry = checkEntry();
    if (entry.outcome == CommandOutcome::Rejected) return entry;
    if (preemptAutosave()) return CommandResult::rejected(CommandError::Busy);
    if (!candidate.record || candidate.record->sessionId != candidate.sessionId)
        return CommandResult::rejected(CommandError::InvalidValue);
    return startWork([root = recoveryRoot_, record = *candidate.record, limits, prepare = recoveryPrepare_]
        (const OperationSnapshot &, const WorkerControl &control) mutable {
        record.disposition = persistence::RecoveryDisposition::Rejected;
        auto cancelled = [&control] { return control.cancelled(); };
        auto transaction = prepare ? prepare(root, std::move(record), {}, limits, cancelled)
            : persistence::RecoveryTransaction::prepare(root, std::move(record), {}, limits, cancelled);
        if (control.cancelled()) return WorkerOutcome::cancelled();
        if (!transaction) return recoveryFailure(transaction.error());
        WorkerOutcome outcome; outcome.status = WorkerStatus::Succeeded;
        outcome.recovery = std::move(transaction.value()); return outcome;
    }, OperationKind::RejectRecovery);
}

void ProjectController::retireRecovery(bool discardConfirmed)
{
    if (!session_ || (!session_->recovery && !(operation_.kind == OperationKind::Autosave
        && operation_.active && operation_.decision == PublicationDecision::Accept))) return;
    const bool discard = discardConfirmed || session_->discardRecoveryOnShutdown;
    for (auto &r : retiredRecoveries_) if (r.id == session_->recoveryId) {
        r.discard = r.discard || discard; return;
    }
    retiredRecoveries_.push_back({session_->recoveryId, std::move(session_->recoveryLease), discard});
}

void ProjectController::finishRecoverySessions()
{
    if (runner_.busy() || executing_ || retiredRecoveries_.empty() || recoveryClosing_) return;
    auto retired = std::make_shared<std::vector<RetiredRecovery>>();
    retired->swap(retiredRecoveries_);
    recoveryClosing_ = true;
    auto work = [root = recoveryRoot_, retired](const OperationSnapshot &, const WorkerControl &) {
        for (const auto &r : *retired) {
            auto result = persistence::closeRecovery(root, r.id, {}, r.lease, r.discard);
            if (!result) return recoveryFailure(result.error());
        }
        return WorkerOutcome::success(nullptr);
    };
    const auto result = startWork(std::move(work), OperationKind::CloseRecovery);
    if (result.outcome != CommandOutcome::Applied) {
        recoveryClosing_ = false;
        retiredRecoveries_.swap(*retired);
    }
}

void ProjectController::finishCommand()
{
    if (std::exchange(operationNotificationPending_, false))
        emit operationChanged();
    executing_ = false;
    if (std::exchange(confirmationNotificationPending_, false))
        QTimer::singleShot(0, this, [this] { notifyNonZeroZConfirmation(); });
    if (std::exchange(completionPending_, false))
        QTimer::singleShot(0, this, [this] { processReady(operation_.id); });
    if (!std::exchange(transitionNotificationPosted_, true)) {
        QTimer::singleShot(0, this, [this] {
            transitionNotificationPosted_ = false;
            if (!executing_) emit commandTransitionFinished();
            // If nested delivery met another guard, its finishCommand posts the next hint.
        });
    }
}

} // namespace cadcontour
