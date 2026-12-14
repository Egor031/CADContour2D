#include "operation_runner.h"

#include <QScopedValueRollback>
#include <QDir>
#include <QFileInfo>

#include <bit>
#include <cassert>
#include <exception>
#include <new>
#include <utility>
#include <type_traits>

namespace cadcontour {
namespace {
bool sameBits(double a, double b) noexcept
{
    return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b);
}

bool validImportTransport(const WorkerImportProduct &p)
{
    return p.directory && p.directory->isValid() && p.directory->autoRemove()
        && p.directory->path() == p.ready.storageDirectory
        && p.data.cache.path() == QDir(p.ready.storageDirectory).filePath(p.ready.relativeCachePath)
        && sameCacheMetadata(p.data.cache.metadata(), p.ready.metadata)
        && p.data.source.measurements == p.ready.source.measurements
        && p.data.source.bytesRead == p.ready.source.bytesRead
        && p.data.source.physicalLines == p.ready.source.physicalLines
        && p.data.source.firstNonZeroZ.has_value() == p.ready.source.firstNonZeroZ.has_value();
}

bool validDensityTransport(const WorkerDensityProduct &p, double cell)
{
    const auto &bounds = p.source.bounds;
    const auto &grid = p.data.grid;
    const auto &readyGrid = p.ready.grid;
    const auto &path = p.ready.path;
    return p.directory && p.directory.path() == p.ready.directory
        && !path.isEmpty() && path == p.data.file.path()
        && QFileInfo(path).path() == p.directory.path()
        && p.data.fingerprint == p.ready.fingerprint
        && p.data.cacheId == p.source.id && p.data.pointCount == p.source.pointCount
        && sameCacheMetadata(p.source, p.ready.source)
        && sameBits(grid.minimum().x, bounds.minX) && sameBits(grid.minimum().y, bounds.minY)
        && sameBits(grid.maximum().x, bounds.maxX) && sameBits(grid.maximum().y, bounds.maxY)
        && sameBits(grid.minimum().x, readyGrid.minimum().x) && sameBits(grid.minimum().y, readyGrid.minimum().y)
        && sameBits(grid.maximum().x, readyGrid.maximum().x) && sameBits(grid.maximum().y, readyGrid.maximum().y)
        && sameBits(grid.cell(), cell) && sameBits(readyGrid.cell(), cell)
        && grid.width() == readyGrid.width() && grid.height() == readyGrid.height()
        && p.data.metrics.boundaryComparisons <= p.limits.maxBoundaryComparisons
        && p.limits == p.ready.limits && p.data.metrics == p.ready.metrics;
}

bool discardDensity(WorkerDensityProduct &product, OperationFailure &failure) noexcept
{
    bool warning = false;
    try {
        failure.densityCleanupError = product.data.file.discard();
    } catch (...) {
        // discard relinquishes the file handle even if diagnostics allocation fails.
        warning = true;
    }
    failure.densityDirectoryCleanupError = product.directory.discard();
    return warning || failure.densityCleanupError.has_value()
        || failure.densityDirectoryCleanupError.has_value();
}

static_assert(std::is_nothrow_copy_constructible_v<ImportReadyProduct>);
static_assert(std::is_nothrow_copy_assignable_v<ImportReadyProduct>);
static_assert(std::is_nothrow_copy_assignable_v<std::optional<DensityReadyProduct>>);
} // namespace

bool WorkerControl::cancelled() const noexcept
{
    return context_->cancellation.load(std::memory_order_acquire);
}
void WorkerControl::report(OperationProgress progress) const
{
    // Invalid totals are shown as unknown, never as a fictitious percentage.
    if (progress.total && (*progress.total == 0 || progress.completed > *progress.total))
        progress.total.reset();
    {
        std::lock_guard lock(context_->mutex);
        context_->progress = progress;
        context_->progressDirty = true;
    }
    if (afterProgress_)
        afterProgress_(progress);
}

bool WorkerControl::nonZeroZConfirmationAvailable() const
{
    std::lock_guard lock(context_->mutex);
    return context_->zConsumerAvailable;
}

io::ZDecision WorkerControl::confirmNonZeroZ(io::NonZeroZ z) const
{
    if (beforeZRequest_)
        beforeZRequest_(); // test seam, always outside the decision mutex
    {
        std::lock_guard lock(context_->mutex);
        if (cancelled() || context_->decision != PublicationDecision::Pending
            || context_->ready || !context_->zConsumerAvailable || context_->zRequested)
            return io::ZDecision::Cancel;
        context_->zRequested = true;
        context_->zRequest = NonZeroZRequest{context_->id, context_->zRequestId, z.line, z.value};
        context_->zDirty = true;
    }
    context_->decisionChanged.notify_all();
    if (beforeZWait_)
        beforeZWait_();
    std::unique_lock lock(context_->mutex);
    context_->waitingForZ = true;
    context_->decisionChanged.notify_all();
    context_->decisionChanged.wait(lock, [&] {
        return cancelled() || context_->decision != PublicationDecision::Pending
            || !context_->zConsumerAvailable || !context_->zRequest || context_->zDecision.has_value();
    });
    context_->waitingForZ = false;
    const auto result = !cancelled() && context_->decision == PublicationDecision::Pending
        && context_->zConsumerAvailable && context_->zDecision == io::ZDecision::Continue
        ? io::ZDecision::Continue : io::ZDecision::Cancel;
    if (context_->zRequest) {
        context_->zRequest.reset();
        context_->zDirty = true;
    }
    return result;
}

ReadyProductLease::ReadyProductLease(ReadyProductLease &&other) noexcept
    : context_(std::move(other.context_)) {}
ReadyProductLease::~ReadyProductLease()
{
    if (!context_)
        return;
    {
        std::lock_guard lock(context_->mutex);
        context_->leased = false;
    }
    context_->decisionChanged.notify_all();
}
std::unique_ptr<VerificationProduct> ReadyProductLease::takeProduct() noexcept
{
    // Worker cannot touch outcome while leased. Owner-thread access only.
    return std::move(context_->outcome.product);
}
bool ReadyProductLease::accept(void *candidate, void (*commit)(void *) noexcept) noexcept
{
    if (!context_ || !commit)
        return false;
    {
        std::lock_guard lock(context_->mutex);
        if (context_->decision != PublicationDecision::Pending
            || (context_->kind == OperationKind::BuildDensity && !context_->outcome.density)
            || context_->cancellation.load(std::memory_order_acquire))
            return false;
        commit(candidate);
        context_->decision = PublicationDecision::Accept;
    }
    context_->decisionChanged.notify_all();
    return true;
}

OperationRunner::OperationRunner(QObject *parent) : QObject(parent)
{
    timer_.setInterval(100);
    connect(&timer_, &QTimer::timeout, this, &OperationRunner::poll);
}
OperationRunner::~OperationRunner() { drain(); }

std::optional<OperationFailure> OperationRunner::start(OperationId id, OperationSnapshot snapshot,
                                                       OperationWork work)
{
    assert(QThread::currentThread() == QObject::thread());
    assert(!busy());
    const auto hooks = std::exchange(nextHooks_, {});
    try {
        auto context = std::make_shared<detail::OperationContext>();
        context->id = id;
        context->kind = snapshot.kind;
        context->zRequestId = QUuid::createUuid();
        context->zConsumerAvailable = snapshot.nonZeroZConsumerAvailable;
        if (hooks) {
            context->nativeCompletion.failDuplicate_.store(hooks->failDuplicate);
            context->nativeCompletion.failOpen_.store(hooks->failOpen);
            context->nativeCompletion.failWait_.store(hooks->failNativeWait);
        }
        std::function<void()> entry = [context, snapshot, work = std::move(work), hooks]() mutable {
            execute(context, snapshot, work, hooks);
        };
        auto thread = hooks && hooks->factory ? hooks->factory(std::move(entry))
                                            : std::unique_ptr<QThread>(QThread::create(std::move(entry)));
        if (!thread)
            return OperationFailure::make(FailureReason::PreparationFailed, OperationPhase::Preparing);
        context_ = std::move(context);
        thread_ = std::move(thread);
        id_ = id;
        enteredReported_ = false;
        reportedObservationError_ = 0;
        // QThread::start returns void. No timeout/signal is used as proof of failure.
        if (!(hooks && hooks->skipStart))
            thread_->start();
        timer_.start();
        return std::nullopt;
    } catch (const std::bad_alloc &) {
        if (context_) { shutdown(); timer_.start(); return std::nullopt; }
        return OperationFailure::make(FailureReason::OutOfMemory, OperationPhase::Preparing);
    } catch (const std::exception &error) {
        if (context_) { shutdown(); timer_.start(); return std::nullopt; }
        return OperationFailure::make(FailureReason::PreparationFailed, OperationPhase::Preparing, error.what());
    } catch (...) {
        if (context_) { shutdown(); timer_.start(); return std::nullopt; }
        return OperationFailure::make(FailureReason::PreparationFailed, OperationPhase::Preparing);
    }
}

void OperationRunner::execute(const std::shared_ptr<detail::OperationContext> &context,
                              const OperationSnapshot &snapshot, OperationWork &work,
                              const std::shared_ptr<TestHooks> &hooks) noexcept
{
    context->workerEntered.store(true, std::memory_order_release); // first wrapper action
    WorkerOutcome outcome;
    OperationPhase phase = OperationPhase::Computing;
    const auto reject = [&] (OperationFailure failure) noexcept {
        if (outcome.density && discardDensity(*outcome.density, failure)) {
            std::lock_guard lock(context->mutex);
            context->cleanupWarning = true;
        }
        outcome = WorkerOutcome::failed(std::move(failure));
    };
    try {
        const WorkerControl control(context, hooks ? hooks->beforeZRequest : std::function<void()>{},
                                    hooks ? hooks->beforeZWait : std::function<void()>{},
                                    hooks ? hooks->afterProgress : std::function<void(const OperationProgress &)>{});
        if (!context->nativeCompletion.captureCurrent()) {
            auto failure = OperationFailure::make(FailureReason::NativeObservationFailed,
                OperationPhase::Preparing, "DuplicateHandle failed; operation was not executed");
            failure.systemCode = context->nativeCompletion.error();
            outcome = WorkerOutcome::failed(failure);
        } else {
            outcome = control.cancelled() && snapshot.kind != OperationKind::CloseRecovery
                ? WorkerOutcome::cancelled() : work(snapshot, control);
        }
        const auto saveProducts = int(bool(outcome.save)) + int(bool(outcome.saveV2)) + int(bool(outcome.saveAsOffer));
        const bool recoveryWrite = outcome.recovery && !outcome.restoredCatalog;
        const auto products = int(bool(outcome.product)) + int(bool(outcome.imported)) + saveProducts
            + int(bool(outcome.loaded)) + int(bool(outcome.loadedCatalog)) + int(recoveryWrite) + int(bool(outcome.restored))
            + int(bool(outcome.restoredCatalog)) + int(bool(outcome.discovered)) + int(bool(outcome.density));
        if (outcome.status == WorkerStatus::Succeeded && (products != (snapshot.kind == OperationKind::CloseRecovery ? 0 : 1)
            || (snapshot.kind == OperationKind::Save) != (saveProducts == 1)
            || (snapshot.kind == OperationKind::Open || snapshot.kind == OperationKind::RecheckCache)
                != bool(outcome.loaded || outcome.loadedCatalog)
            || (snapshot.kind == OperationKind::Autosave || snapshot.kind == OperationKind::RejectRecovery) != recoveryWrite
            || (snapshot.kind == OperationKind::RestoreRecovery) != (outcome.restored || outcome.restoredCatalog)
            || (snapshot.kind == OperationKind::DiscoverRecovery) != bool(outcome.discovered)
            || (snapshot.kind == OperationKind::BuildDensity) != bool(outcome.density)
            || (outcome.imported && !validImportTransport(*outcome.imported))
            || (outcome.density && !validDensityTransport(*outcome.density, snapshot.cell))))
            reject(OperationFailure::make(FailureReason::InvalidProduct, phase));
    } catch (const std::bad_alloc &) {
        reject(OperationFailure::make(FailureReason::OutOfMemory, phase));
    } catch (const std::exception &error) {
        reject(OperationFailure::make(FailureReason::StandardException, phase, error.what()));
    } catch (...) {
        reject(OperationFailure::make(FailureReason::UnknownException, phase));
    }
    bool densityWarning = outcome.failure.hasDensityCleanupError();
    if (outcome.status != WorkerStatus::Succeeded && outcome.density) {
        densityWarning = discardDensity(*outcome.density, outcome.failure) || densityWarning;
        outcome.density.reset();
    }
    {
        std::lock_guard lock(context->mutex);
        context->outcome.status = outcome.status;
        context->outcome.failure = outcome.failure;
        context->outcome.product = std::move(outcome.product);
        if (outcome.imported)
            context->outcome.imported = outcome.imported->ready;
        if (outcome.save)
            context->outcome.save = outcome.save->prepared();
        if (outcome.saveV2)
            context->outcome.saveV2 = outcome.saveV2->prepared();
        context->outcome.saveAsOffer = std::move(outcome.saveAsOffer);
        context->outcome.loaded = std::move(outcome.loaded);
        context->outcome.loadedCatalog = std::move(outcome.loadedCatalog);
        if (outcome.recovery) {
            context->outcome.recovery = outcome.recovery->prepared();
            context->outcome.recoveryLease = outcome.recovery->lease();
        }
        context->outcome.restored = std::move(outcome.restored);
        context->outcome.restoredCatalog = std::move(outcome.restoredCatalog);
        context->outcome.discovered = std::move(outcome.discovered);
        if (outcome.density)
            context->outcome.density = outcome.density->ready;
        context->cleanupWarning = context->cleanupWarning || densityWarning
            || (context->outcome.restoredCatalog && context->outcome.restoredCatalog->cleanupWarning);
        context->ready = true;
        if (context->zRequest) { // also clear a request if a test hook/worker threw
            context->zRequest.reset();
            context->zDirty = true;
        }
        // A Discard already supplied by shutdown is deliberately preserved.
    }
    context->decisionChanged.notify_all();
    try {
        if (hooks && hooks->beforeDecisionWait)
            hooks->beforeDecisionWait();
    } catch (...) {
        std::lock_guard lock(context->mutex);
        context->cleanupWarning = true;
    }
    PublicationDecision decision;
    {
        std::unique_lock lock(context->mutex);
        context->waitingForDecision = true;
        context->decisionChanged.notify_all();
        context->decisionChanged.wait(lock, [&] {
            return context->decision != PublicationDecision::Pending && !context->leased
                   && context->nativeCompletion.hasHandle();
        });
        context->waitingForDecision = false;
        decision = context->decision;
    }
    try {
        if (hooks && hooks->beforeOwnershipFinalization)
            hooks->beforeOwnershipFinalization(decision);
    } catch (...) {
        std::lock_guard lock(context->mutex);
        context->cleanupWarning = true;
    }
    if (decision == PublicationDecision::Accept && outcome.imported) {
        // Accept cannot be revoked by shutdown or destruction of the new project.
        // Both guards are finalized here, on their creation thread, before cleanup.
        outcome.imported->directory->setAutoRemove(false);
        outcome.imported->data.cache.releaseToOwner();
    }
    if (outcome.density) {
        if (decision == PublicationDecision::Accept) {
            outcome.density->data.file.releaseToOwner();
            outcome.density->directory.releaseToOwner();
        } else {
            auto failure = OperationFailure::make(FailureReason::DensityBuildFailed, OperationPhase::Cleanup);
            if (discardDensity(*outcome.density, failure)) {
                std::lock_guard lock(context->mutex);
                context->outcome.failure = std::move(failure);
                context->cleanupWarning = true;
            }
        }
        outcome.density.reset();
    }
    if (decision == PublicationDecision::Accept && outcome.save) {
        // Accept is permission only. File I/O runs here, outside the decision mutex.
        const auto receipt = outcome.save->commit();
        std::lock_guard lock(context->mutex);
        context->saveReceipt = receipt;
        context->cleanupWarning = context->cleanupWarning || receipt.cleanupWarning;
        if (receipt.publication != persistence::SavePublication::Persisted) {
            context->outcome.status = WorkerStatus::Failed;
            auto failure = OperationFailure::make(FailureReason::SaveFailed, OperationPhase::Finalizing);
            failure.saveError = receipt.error;
            if (receipt.error) {
                failure.detail = receipt.error->detail;
                failure.systemCode = receipt.error->systemCode;
            }
            context->outcome.failure = failure;
        }
    }
    if (outcome.saveV2) {
        // Even when permission is denied, release staging and locks on this thread.
        auto receipt = outcome.saveV2->commit(decision == PublicationDecision::Accept);
        std::lock_guard lock(context->mutex);
        context->cleanupWarning = context->cleanupWarning || receipt.cleanupWarning;
        if (decision == PublicationDecision::Accept && receipt.publication != persistence::SavePublication::Persisted) {
            context->outcome.status = WorkerStatus::Failed;
            auto failure = OperationFailure::make(FailureReason::SaveFailed, OperationPhase::Finalizing);
            failure.saveErrorV2 = receipt.error;
            if (receipt.error) {
                failure.saveError = receipt.error->error;
                failure.detail = receipt.error->error.detail;
                failure.systemCode = receipt.error->error.systemCode;
            }
            context->outcome.failure = failure;
        }
        context->saveV2Receipt = std::move(receipt);
    }
    if (decision == PublicationDecision::Accept && outcome.recovery) {
        const auto receipt = outcome.recovery->commit();
        std::lock_guard lock(context->mutex);
        context->recoveryReceipt = receipt;
        context->cleanupWarning = context->cleanupWarning || receipt.cleanupWarning;
        if (!receipt.published) {
            context->outcome.status = WorkerStatus::Failed;
            auto failure = OperationFailure::make(FailureReason::RecoveryFailed, OperationPhase::Finalizing);
            failure.recoveryError = receipt.error;
            context->outcome.failure = std::move(failure);
        }
    }
    outcome.recovery.reset();
    outcome.save.reset();
    outcome.saveV2.reset();
    outcome.imported.reset();
    // Product destruction and all scratch/capture cleanup run outside the mutex, on worker.
    context->outcome.product.reset();
    try {
        if (hooks && hooks->afterDecision)
            hooks->afterDecision(decision);
    } catch (...) {
        std::lock_guard lock(context->mutex);
        context->cleanupWarning = true;
    }
    work = {}; // release worker-owned immutable handles before confirming native completion
}

void OperationRunner::cancel() noexcept
{
    if (context_) {
        {
            // The flag used by checkpoints is also a wait predicate: mutate it
            // under the wait mutex, before notifying, to prevent lost wakeups.
            std::lock_guard lock(context_->mutex);
            context_->cancellation.store(true, std::memory_order_release);
            if (context_->zRequest) {
                context_->zRequest.reset();
                context_->zDirty = true;
            }
        }
        context_->decisionChanged.notify_all();
    }
}
void OperationRunner::shutdown() noexcept
{
    cancel();
    if (context_)
        decide(id_, PublicationDecision::Discard); // Pending only, never overwrites Accept
}
bool OperationRunner::decide(OperationId id, PublicationDecision decision) noexcept
{
    if (!context_ || id != id_ || decision == PublicationDecision::Pending
        || (decision == PublicationDecision::Accept && context_->kind == OperationKind::BuildDensity))
        return false;
    bool changed = false;
    {
        std::lock_guard lock(context_->mutex);
        if (context_->decision == PublicationDecision::Pending) {
            context_->decision = decision;
            changed = true;
        }
    }
    context_->decisionChanged.notify_all();
    return changed;
}

std::optional<NonZeroZRequest> OperationRunner::pendingNonZeroZ() const
{
    if (!context_)
        return {};
    std::lock_guard lock(context_->mutex);
    if (context_->cancellation.load(std::memory_order_acquire)
        || context_->decision != PublicationDecision::Pending || context_->ready)
        return {};
    return context_->zRequest;
}

bool OperationRunner::answerNonZeroZ(const NonZeroZRequest &request, io::ZDecision decision) noexcept
{
    if (!context_ || request.operationId != id_
        || (decision != io::ZDecision::Continue && decision != io::ZDecision::Cancel))
        return false;
    {
        std::lock_guard lock(context_->mutex);
        if (!context_->zRequest || context_->zRequest->requestId != request.requestId
            || context_->zDecision || context_->ready || !context_->zConsumerAvailable
            || context_->cancellation.load(std::memory_order_acquire)
            || context_->decision != PublicationDecision::Pending)
            return false;
        context_->zDecision = decision;
        context_->zRequest.reset(); // consume identity before waking the worker
        context_->zDirty = true;
        if (decision == io::ZDecision::Cancel)
            context_->cancellation.store(true, std::memory_order_release);
    }
    context_->decisionChanged.notify_all();
    return true;
}
ReadyProductLease OperationRunner::leaseReady(OperationId id)
{
    if (!context_ || id != id_)
        return {};
    std::lock_guard lock(context_->mutex);
    if (!context_->ready || context_->leased || context_->decision != PublicationDecision::Pending)
        return {};
    context_->leased = true;
    return ReadyProductLease(context_);
}

void OperationRunner::poll()
{
    assert(QThread::currentThread() == QObject::thread());
    if (!context_ || polling_)
        return;
    QScopedValueRollback guard(polling_, true);
    const auto context = context_;
    const auto id = id_;
    if (context->workerEntered.load(std::memory_order_acquire)
        && context->nativeCompletion.captureFromOwner())
        context->decisionChanged.notify_all();
    if (!enteredReported_ && context->workerEntered.load(std::memory_order_acquire)) {
        enteredReported_ = true;
        emit entered(id);
    }
    OperationProgress progress;
    bool dirty, ready, zDirty;
    {
        std::lock_guard lock(context->mutex);
        progress = context->progress;
        dirty = std::exchange(context->progressDirty, false);
        ready = context->ready && context->decision == PublicationDecision::Pending;
        zDirty = std::exchange(context->zDirty, false);
    }
    if (dirty)
        emit progressAvailable(id, progress);
    if (zDirty)
        emit nonZeroZConfirmationChanged(id); // no observers under context mutex
    if (ready)
        emit this->ready(id); // if controller is busy, mailbox remains pending for next poll
    if (context->workerEntered.load(std::memory_order_acquire)
        && !context->nativeCompletion.finished()) {
        const auto error = context->nativeCompletion.error();
        if (error && error != reportedObservationError_) {
            reportedObservationError_ = error;
            emit observationFailed(id, error);
        }
        return;
    }
    if (!thread_->wait(0))
        return; // includes launch not yet confirmed and native cleanup still in progress
    WorkerStatus status;
    OperationFailure failure;
    bool warning;
    {
        std::lock_guard lock(context->mutex);
        status = context->outcome.status;
        failure = context->outcome.failure;
        warning = context->cleanupWarning;
    }
    if (!context->workerEntered.load(std::memory_order_acquire)) {
        status = WorkerStatus::Failed;
        failure = OperationFailure::make(FailureReason::LaunchFailed, OperationPhase::Preparing,
                                        "worker did not enter execution");
    }
    timer_.stop();
    thread_.reset(); // both native completion and Qt join confirmed before destruction
    context_.reset();
    if (context->saveReceipt)
        emit saveFinished(id, context->outcome.save, *context->saveReceipt);
    if (context->saveV2Receipt)
        emit saveV2Finished(id, *context->saveV2Receipt);
    if (context->recoveryReceipt)
        emit recoveryFinished(id, context->outcome.recovery, context->outcome.recoveryLease, *context->recoveryReceipt);
    emit released(id, status, failure, warning);
}

void OperationRunner::drain() noexcept
{
    shutdown(); // Discard -> notify -> wait, even without a running event loop
    timer_.stop();
    disconnect(this, nullptr, nullptr, nullptr);
    if (thread_) {
        // A delayed entry or a failed DuplicateHandle must also be drainable without
        // GUI delivery. Keep Discard posted while retaining a fallback real handle.
        while (!thread_->wait(0)) {
            if (context_->workerEntered.load(std::memory_order_acquire)
                && context_->nativeCompletion.captureFromOwner())
                context_->decisionChanged.notify_all();
            QThread::msleep(10);
        }
        if (context_->workerEntered.load(std::memory_order_acquire)) {
            while (!context_->nativeCompletion.captureFromOwner())
                QThread::msleep(100); // never release unconfirmed live resources
            context_->decisionChanged.notify_all();
            while (!context_->nativeCompletion.wait())
                QThread::msleep(100);
        }
    }
    thread_.reset();
    context_.reset();
}

} // namespace cadcontour
