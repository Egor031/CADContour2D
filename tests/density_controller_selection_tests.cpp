#include "operation_test_support.h"
#include "project_test_access.h"
#include "recovery_test_access.h"

#include <QCryptographicHash>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <limits>
#include <optional>
#include <thread>
#include <tuple>
#include <vector>

namespace {

using namespace cadcontour;
using namespace cadcontour::density;
using namespace cadcontour::test;
using Access = ProjectControllerTestAccess;

constexpr cache::ResourceLimits importLimits{8ULL << 20, 64ULL << 20, 8};
constexpr TileBudgets readBudgets{8ULL << 20, 8ULL << 20, 64ULL << 20};

QString pathOf(const DensityMapDescription &description)
{
    return QString::fromStdWString(description.path.native());
}

QByteArray digest(const QString &path)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file)) {
        ADD_FAILURE() << path.toStdString() << " (" << file.errorString().toStdString() << ")";
        return {};
    }
    return hash.result();
}

void checkCounts(const DensityMapDescription &description, TileDimensions dimensions,
                 const std::vector<std::uint64_t> &expected)
{
    auto opened = TileReader::open(pathOf(description), readBudgets);
    const auto *reader = std::get_if<std::unique_ptr<TileReader>>(&opened);
    ASSERT_NE(reader, nullptr);
    EXPECT_EQ((*reader)->dimensions(), dimensions);
    EXPECT_EQ((*reader)->storedTileCount(), 1u);
    const auto read = (*reader)->read({0, 0});
    const auto *tile = std::get_if<TileCounts>(&read);
    ASSERT_NE(tile, nullptr);
    EXPECT_EQ(tile->shape, dimensions);
    EXPECT_EQ(tile->counts, expected);
}

void expectRejected(const CommandResult &result, CommandError category,
                    std::optional<ErrorDetail> detail = {})
{
    EXPECT_EQ(result.outcome, CommandOutcome::Rejected);
    ASSERT_TRUE(result.failure);
    EXPECT_EQ(result.failure->category, category);
    if (detail) EXPECT_EQ(result.failure->detail, detail);
    EXPECT_FALSE(result.confirmation);
}

void expectRequest(const CommandResult &result, DensitySelectionAction action, std::optional<DensityMapId> target)
{
    ASSERT_EQ(result.outcome, CommandOutcome::ConfirmationRequired);
    EXPECT_FALSE(result.failure);
    ASSERT_TRUE(result.confirmation);
    EXPECT_EQ(result.confirmation->action, action);
    EXPECT_EQ(result.confirmation->target, target);
}

void expectStale(const CommandResult &result)
{
    expectRejected(result, CommandError::InvalidValue, ErrorDetail::PreciseResetRequestStale);
}

class DensityControllerSelection : public testing::Test {
protected:
    QTemporaryDir area;
    QString source = area.filePath(QStringLiteral("input.xyz"));
    QString manifest = area.filePath(QStringLiteral("project.pc2dproj"));
    ProjectController controller{area.filePath(QStringLiteral("storage"))};
    std::shared_ptr<const DensityMapDescription> a;
    std::shared_ptr<const DensityMapDescription> b;
    QByteArray hashA, hashB, cacheHash;
    QString cachePath;

    void SetUp() override
    {
        ASSERT_TRUE(area.isValid());
        QFile fixture(source);
        const QByteArray points = "0 0 0\n0 0 0\n1 0 0\n2.5 1.5 0\n";
        ASSERT_TRUE(fixture.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        ASSERT_EQ(fixture.write(points), points.size());
        ASSERT_TRUE(fixture.flush());
        RecoveryTestAccess::timers(controller);
    }

    void importInitial()
    {
        ASSERT_EQ(controller.importAscXyz({source, importLimits}).outcome, CommandOutcome::Applied);
        ASSERT_TRUE(finish(controller));
        ASSERT_EQ(controller.operation().status, OperationStatus::Succeeded);
        RecoveryTestAccess::timers(controller);
        ASSERT_NE(controller.project(), nullptr);
        ASSERT_NE(controller.project()->dataset(), nullptr);
        cachePath = QString::fromStdWString(controller.project()->dataset()->cachePath().native());
        cacheHash = digest(cachePath);
        ASSERT_EQ(cacheHash.size(), 32);
    }

    void build()
    {
        const auto size = controller.densityMaps().size();
        ASSERT_EQ(controller.startDensityBuild().outcome, CommandOutcome::Applied);
        ASSERT_TRUE(finish(controller));
        ASSERT_EQ(controller.operation().status, OperationStatus::Succeeded);
        ASSERT_EQ(controller.operation().decision, PublicationDecision::Accept);
        ASSERT_EQ(controller.densityMaps().size(), size + 1);
        ASSERT_TRUE(controller.densityMaps().back().description);
    }

    void twoMaps()
    {
        ASSERT_NO_FATAL_FAILURE(importInitial());
        ASSERT_NO_FATAL_FAILURE(build());
        a = controller.densityMaps().back().description;
        EXPECT_FALSE(controller.activeDensityMapId());
        EXPECT_FALSE(controller.activeDensityMap());
        EXPECT_FALSE(controller.canUndo());

        ASSERT_EQ(controller.setCell(2).outcome, CommandOutcome::Applied);
        ASSERT_NO_FATAL_FAILURE(build());
        b = controller.densityMaps().back().description;
        EXPECT_NE(a->id, b->id);
        EXPECT_FALSE(controller.activeDensityMapId());
        EXPECT_FALSE(controller.activeDensityMap());
        auto *roughA = OperationTestAccess::densityRoughState(controller, a->id);
        auto *roughB = OperationTestAccess::densityRoughState(controller, b->id);
        ASSERT_NE(roughA, nullptr);
        ASSERT_NE(roughB, nullptr);
        *roughA = {ResultStatus::Current, ResultStatus::Outdated, ResultStatus::Missing};
        *roughB = {ResultStatus::Missing, ResultStatus::Current, ResultStatus::Outdated};
        hashA = digest(pathOf(*a));
        hashB = digest(pathOf(*b));
        ASSERT_EQ(hashA.size(), 32);
        ASSERT_EQ(hashB.size(), 32);
        ASSERT_NO_FATAL_FAILURE(checkMaps());
        ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
        EXPECT_DOUBLE_EQ(controller.project()->cell(), 1.0);
    }

    void checkMaps()
    {
        ASSERT_GE(controller.densityMaps().size(), 2u);
        EXPECT_EQ(controller.densityMaps()[0].description, a);
        EXPECT_EQ(controller.densityMaps()[1].description, b);
        const auto *roughA = controller.project()->densityRoughState(a->id);
        const auto *roughB = controller.project()->densityRoughState(b->id);
        ASSERT_NE(roughA, nullptr);
        ASSERT_NE(roughB, nullptr);
        EXPECT_EQ(roughA->outerContour, ResultStatus::Current);
        EXPECT_EQ(roughA->holes, ResultStatus::Outdated);
        EXPECT_EQ(roughA->holeGroups, ResultStatus::Missing);
        EXPECT_EQ(roughB->outerContour, ResultStatus::Missing);
        EXPECT_EQ(roughB->holes, ResultStatus::Current);
        EXPECT_EQ(roughB->holeGroups, ResultStatus::Outdated);
        checkCounts(*a, {3, 2}, {2, 1, 0, 0, 0, 1});
        checkCounts(*b, {2, 1}, {3, 1});
        EXPECT_EQ(digest(pathOf(*a)), hashA);
        EXPECT_EQ(digest(pathOf(*b)), hashB);
        EXPECT_EQ(digest(cachePath), cacheHash);
    }

    void expectSelection(const std::shared_ptr<const DensityMapDescription> &description, double cell,
                         int index, int count) const
    {
        EXPECT_EQ(controller.activeDensityMap(), description);
        EXPECT_EQ(controller.activeDensityMapId(), description ? std::optional(description->id) : std::nullopt);
        if (description) {
            const auto *selected = controller.project()->densityRoughState(description->id);
            ASSERT_NE(selected, nullptr);
            EXPECT_EQ(selected->outerContour, description == a ? ResultStatus::Current : ResultStatus::Missing);
            EXPECT_DOUBLE_EQ(description->grid.cell(), description == a ? 1.0 : 2.0);
        }
        EXPECT_DOUBLE_EQ(controller.project()->cell(), cell);
        EXPECT_EQ(Access::index(controller), index);
        EXPECT_EQ(Access::count(controller), count);
        EXPECT_EQ(controller.canUndo(), index > 0);
        EXPECT_EQ(controller.canRedo(), index < count);
    }

    void holdWorkingReady(OperationKind kind, ControlledWork &work, std::uint64_t value)
    {
        auto &runner = OperationTestAccess::runner(controller);
        ASSERT_EQ(OperationTestAccess::startWorking(controller, kind, work.function(value)).outcome,
                  CommandOutcome::Applied);
        work.entered.wait();
        ASSERT_TRUE(work.snapshot.workingInput);
        EXPECT_EQ(work.snapshot.workingInput->densityMap, controller.activeDensityMapId());
        work.complete.set();
        const auto context = OperationRunnerTestAccess::context(runner);
        ASSERT_TRUE(context);
        ASSERT_TRUE(waitContext(context, false));
        std::lock_guard lock(context->mutex);
        EXPECT_EQ(context->decision, PublicationDecision::Pending);
        ASSERT_EQ(context->outcome.status, WorkerStatus::Succeeded);
        ASSERT_TRUE(context->outcome.product);
        EXPECT_EQ(context->outcome.product->value, value);
    }

    void expectReadyDiscarded()
    {
        const auto id = controller.operation().id;
        OperationTestAccess::ready(controller, id);
        EXPECT_EQ(controller.operation().decision, PublicationDecision::Discard);
        ASSERT_TRUE(finish(controller));
        EXPECT_EQ(controller.operation().workerStatus, WorkerStatus::Succeeded);
        EXPECT_EQ(controller.operation().decision, PublicationDecision::Discard);
        EXPECT_EQ(controller.operation().status, OperationStatus::Discarded);
        OperationTestAccess::ready(controller, id);
        EXPECT_EQ(controller.operation().decision, PublicationDecision::Discard);
        EXPECT_FALSE(controller.operation().active);
    }
};

TEST_F(DensityControllerSelection, ExplicitSelectionRemainsAfterBuildAndMixesWithCellHistory)
{
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    expectSelection(a, 1, 1, 1);
    ASSERT_EQ(controller.setCell(0.5).outcome, CommandOutcome::Applied);
    expectSelection(a, 0.5, 2, 2);
    ASSERT_EQ(controller.selectDensityMap(b->id).outcome, CommandOutcome::Applied);
    expectSelection(b, 0.5, 3, 3);

    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    expectSelection(a, 0.5, 2, 3);
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    expectSelection(a, 1, 1, 3);
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    expectSelection({}, 1, 0, 3);
    ASSERT_EQ(controller.redo().outcome, CommandOutcome::Applied);
    expectSelection(a, 1, 1, 3);
    ASSERT_EQ(controller.redo().outcome, CommandOutcome::Applied);
    expectSelection(a, 0.5, 2, 3);
    ASSERT_EQ(controller.redo().outcome, CommandOutcome::Applied);
    expectSelection(b, 0.5, 3, 3);

    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    expectSelection(a, 1, 1, 3);
    ASSERT_EQ(controller.selectDensityMap(b->id).outcome, CommandOutcome::Applied);
    EXPECT_EQ(controller.redo().outcome, CommandOutcome::NoChange);
    expectSelection(b, 1, 2, 2);
    ASSERT_NO_FATAL_FAILURE(checkMaps());

    const auto retained = controller.activeDensityMap();
    ASSERT_EQ(retained, b);
    const auto formerCapacity = controller.densityMaps().capacity();
    while (controller.densityMaps().size() <= formerCapacity)
        ASSERT_NO_FATAL_FAILURE(build());
    expectSelection(b, 1, 2, 2);
    ASSERT_NO_FATAL_FAILURE(checkMaps());

    ASSERT_EQ(controller.closeProject(true).outcome, CommandOutcome::Applied);
    EXPECT_FALSE(controller.activeDensityMapId());
    EXPECT_FALSE(controller.activeDensityMap());
    EXPECT_FALSE(controller.canUndo());
    EXPECT_FALSE(controller.canRedo());
    checkCounts(*retained, {2, 1}, {3, 1});
    EXPECT_EQ(digest(pathOf(*retained)), hashB);
}

TEST_F(DensityControllerSelection, InvalidNoOpAndRevisionExhaustedPreserveRedo)
{
    expectRejected(controller.selectDensityMap({}), CommandError::NoProject);
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.selectDensityMap(b->id).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    expectSelection(a, 1, 1, 2);

    ProjectController other{area.filePath(QStringLiteral("other-storage"))};
    RecoveryTestAccess::timers(other);
    ASSERT_EQ(other.importAscXyz({source, importLimits}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(other));
    RecoveryTestAccess::timers(other);
    ASSERT_EQ(other.startDensityBuild().outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(other));
    ASSERT_EQ(other.densityMaps().size(), 1u);
    auto foreign = other.densityMaps().front().description->id;

    const auto connection = QObject::connect(&controller, &ProjectController::stateChanged, &controller,
                                             [] { ADD_FAILURE() << "rejected command changed state"; });
    const auto stamp = controller.project()->operationStamp();
    EXPECT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::NoChange);
    expectRejected(controller.selectDensityMap({}), CommandError::InvalidValue, ErrorDetail::UnknownDensityMap);
    expectRejected(controller.selectDensityMap(foreign), CommandError::InvalidValue, ErrorDetail::UnknownDensityMap);
    EXPECT_EQ(controller.project()->operationStamp(), stamp);
    auto wrong = CommandResult::noChange();
    std::thread thread([&] { wrong = controller.selectDensityMap(b->id); });
    thread.join();
    expectRejected(wrong, CommandError::UnsafeState, ErrorDetail::WrongThread);
    expectSelection(a, 1, 1, 2);

    constexpr auto maxRevision = std::numeric_limits<std::uint64_t>::max();
    Access::beginPrecise(controller);
    Access::setRevision(controller, maxRevision);
    expectRejected(controller.selectDensityMap(b->id), CommandError::UnsafeState, ErrorDetail::RevisionExhausted);
    expectRejected(controller.undo(), CommandError::UnsafeState, ErrorDetail::RevisionExhausted);
    expectRejected(controller.redo(), CommandError::UnsafeState, ErrorDetail::RevisionExhausted);
    EXPECT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::NoChange);
    EXPECT_EQ(controller.project()->inputRevision(), maxRevision);
    Access::setRevision(controller, stamp.inputRevision);
    Access::setWorkingRevision(controller, maxRevision);
    expectRejected(controller.selectDensityMap(b->id), CommandError::UnsafeState, ErrorDetail::RevisionExhausted);
    expectRejected(controller.undo(), CommandError::UnsafeState, ErrorDetail::RevisionExhausted);
    expectRejected(controller.redo(), CommandError::UnsafeState, ErrorDetail::RevisionExhausted);
    EXPECT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::NoChange);
    expectSelection(a, 1, 1, 2);
    EXPECT_TRUE(Access::preciseStarted(controller));
    QObject::disconnect(connection);
    ASSERT_NO_FATAL_FAILURE(checkMaps());
}

TEST_F(DensityControllerSelection, StateNotificationExposesSettledSelectionAndRejectsReentry)
{
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    using Observation = std::tuple<std::optional<DensityMapId>, bool, bool>;
    std::vector<Observation> observations;
    const auto connection = QObject::connect(&controller, &ProjectController::stateChanged, &controller, [&] {
        observations.emplace_back(controller.activeDensityMapId(), controller.canUndo(), controller.canRedo());
        auto description = controller.activeDensityMap();
        EXPECT_EQ(description ? std::optional(description->id) : std::nullopt, controller.activeDensityMapId());
        expectRejected(controller.selectDensityMap(b->id), CommandError::UnsafeState, ErrorDetail::ReentrantCommand);
        expectRejected(controller.undo(), CommandError::UnsafeState, ErrorDetail::ReentrantCommand);
        expectRejected(controller.redo(), CommandError::UnsafeState, ErrorDetail::ReentrantCommand);
    });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(connection); });
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.redo().outcome, CommandOutcome::Applied);
    const std::vector<Observation> expected{{a->id, true, false}, {std::nullopt, false, true}, {a->id, true, false}};
    EXPECT_EQ(observations, expected);
}

TEST_F(DensityControllerSelection, DirectResetIsOneShotAndClearsPreciseBeforeNotification)
{
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    auto data = std::make_shared<const int>(101);
    auto history = std::make_shared<const int>(202);
    const std::weak_ptr<const int> ownedData = data;
    const std::weak_ptr<const int> ownedHistory = history;
    Access::beginPrecise(controller, std::move(data), std::move(history));
    ASSERT_TRUE(Access::preciseStarted(controller));

    EXPECT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::NoChange);
    ASSERT_EQ(controller.setCell(0.125).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.redo().outcome, CommandOutcome::Applied);
    expectSelection(a, 0.125, 2, 2);
    EXPECT_TRUE(Access::preciseStarted(controller));

    int notifications = 0;
    {
        const auto connection = QObject::connect(&controller, &ProjectController::stateChanged, &controller, [&] {
            ++notifications;
            EXPECT_FALSE(Access::preciseStarted(controller));
            EXPECT_TRUE(ownedData.expired());
            EXPECT_TRUE(ownedHistory.expired());
            expectSelection(b, 0.125, 3, 3);
            expectRejected(controller.selectDensityMap(a->id), CommandError::UnsafeState, ErrorDetail::ReentrantCommand);
        });
        const auto disconnect = qScopeGuard([&] { QObject::disconnect(connection); });
        const auto stamp = controller.project()->operationStamp();
        const auto first = controller.selectDensityMap(b->id);
        ASSERT_NO_FATAL_FAILURE(expectRequest(first, DensitySelectionAction::Select, b->id));
        expectSelection(a, 0.125, 2, 2);
        EXPECT_EQ(controller.answerPreciseReset(*first.confirmation, false).outcome, CommandOutcome::NoChange);
        expectStale(controller.answerPreciseReset(*first.confirmation, true));
        EXPECT_EQ(controller.project()->operationStamp(), stamp);
        EXPECT_EQ(notifications, 0);
        EXPECT_FALSE(ownedData.expired());
        EXPECT_FALSE(ownedHistory.expired());

        const auto second = controller.selectDensityMap(b->id);
        ASSERT_NO_FATAL_FAILURE(expectRequest(second, DensitySelectionAction::Select, b->id));
        EXPECT_NE(first.confirmation->token, second.confirmation->token);
        expectStale(controller.answerPreciseReset(*first.confirmation, false));
        EXPECT_EQ(controller.answerPreciseReset(*second.confirmation, true).outcome, CommandOutcome::Applied);
        expectStale(controller.answerPreciseReset(*second.confirmation, true));
        EXPECT_EQ(notifications, 1);
    }

    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    expectSelection(a, 0.125, 2, 3);
    EXPECT_FALSE(Access::preciseStarted(controller));
    EXPECT_TRUE(ownedData.expired());
    EXPECT_TRUE(ownedHistory.expired());
    ASSERT_NO_FATAL_FAILURE(checkMaps());
}

TEST_F(DensityControllerSelection, UndoFirstSelectionAndRedoBothGuardBeforeMovingHistory)
{
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    const auto exercise = [&](auto command, DensitySelectionAction action,
                              const std::shared_ptr<const DensityMapDescription> &before,
                              const std::shared_ptr<const DensityMapDescription> &after, int beforeIndex) {
        const auto target = after ? std::optional(after->id) : std::nullopt;
        Access::beginPrecise(controller); // Started without completed geometry.
        const auto stamp = controller.project()->operationStamp();
        int notifications = 0;
        const auto connection = QObject::connect(&controller, &ProjectController::stateChanged, &controller, [&] {
            ++notifications;
            EXPECT_FALSE(Access::preciseStarted(controller));
            expectSelection(after, 1, 1 - beforeIndex, 1);
        });
        const auto disconnect = qScopeGuard([&] { QObject::disconnect(connection); });
        const auto first = (controller.*command)();
        ASSERT_NO_FATAL_FAILURE(expectRequest(first, action, target));
        expectSelection(before, 1, beforeIndex, 1);
        EXPECT_EQ(controller.answerPreciseReset(*first.confirmation, false).outcome, CommandOutcome::NoChange);
        expectStale(controller.answerPreciseReset(*first.confirmation, true));
        EXPECT_EQ(controller.project()->operationStamp(), stamp);
        EXPECT_TRUE(Access::preciseStarted(controller));
        EXPECT_EQ(notifications, 0);
        expectSelection(before, 1, beforeIndex, 1);

        const auto second = (controller.*command)();
        ASSERT_NO_FATAL_FAILURE(expectRequest(second, action, target));
        ASSERT_EQ(controller.answerPreciseReset(*second.confirmation, true).outcome, CommandOutcome::Applied);
        expectStale(controller.answerPreciseReset(*second.confirmation, false));
        EXPECT_EQ(notifications, 1);
        EXPECT_FALSE(Access::preciseStarted(controller));
        expectSelection(after, 1, 1 - beforeIndex, 1);
    };
    ASSERT_NO_FATAL_FAILURE(exercise(&ProjectController::undo, DensitySelectionAction::Undo, a, {}, 1));
    ASSERT_NO_FATAL_FAILURE(exercise(&ProjectController::redo, DensitySelectionAction::Redo, {}, a, 0));
    ASSERT_NO_FATAL_FAILURE(checkMaps());
}

TEST_F(DensityControllerSelection, StaleResponsesCannotChangeTargetOrDirection)
{
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    Access::beginPrecise(controller);
    const auto selectB = controller.selectDensityMap(b->id);
    ASSERT_NO_FATAL_FAILURE(expectRequest(selectB, DensitySelectionAction::Select, b->id));
    const auto undoA = controller.undo();
    ASSERT_NO_FATAL_FAILURE(expectRequest(undoA, DensitySelectionAction::Undo, std::nullopt));
    EXPECT_NE(selectB.confirmation->token, undoA.confirmation->token);
    expectStale(controller.answerPreciseReset(*selectB.confirmation, true));

    auto tampered = *undoA.confirmation;
    tampered.target = b->id;
    expectStale(controller.answerPreciseReset(tampered, true));
    tampered = *undoA.confirmation;
    tampered.action = DensitySelectionAction::Redo;
    expectStale(controller.answerPreciseReset(tampered, false));
    expectSelection(a, 1, 1, 1);
    EXPECT_TRUE(Access::preciseStarted(controller));
    ASSERT_EQ(controller.answerPreciseReset(*undoA.confirmation, true).outcome, CommandOutcome::Applied);
    expectSelection({}, 1, 0, 1);
}

TEST_F(DensityControllerSelection, RelevantInputsAndInterveningHistoryInvalidateConfirmation)
{
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    Access::beginPrecise(controller);
    const auto exercise = [&](auto changeInputs) {
        const auto request = controller.selectDensityMap(b->id);
        ASSERT_NO_FATAL_FAILURE(expectRequest(request, DensitySelectionAction::Select, b->id));
        changeInputs(controller);
        expectStale(controller.answerPreciseReset(*request.confirmation, true));
        expectSelection(a, 1, 1, 1);
        EXPECT_TRUE(Access::preciseStarted(controller));
    };
    ASSERT_NO_FATAL_FAILURE(exercise(Access::changeRoughInputs));
    ASSERT_NO_FATAL_FAILURE(exercise(Access::changePreciseInputs));

    const auto history = controller.undo();
    ASSERT_NO_FATAL_FAILURE(expectRequest(history, DensitySelectionAction::Undo, std::nullopt));
    ASSERT_EQ(controller.setCell(0.5).outcome, CommandOutcome::Applied);
    expectStale(controller.answerPreciseReset(*history.confirmation, true));
    expectSelection(a, 0.5, 2, 2);
    EXPECT_TRUE(Access::preciseStarted(controller));

    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    const auto next = controller.undo();
    ASSERT_NO_FATAL_FAILURE(expectRequest(next, DensitySelectionAction::Undo, std::nullopt));
    ASSERT_EQ(controller.answerPreciseReset(*next.confirmation, true).outcome, CommandOutcome::Applied);
    expectSelection({}, 1, 0, 2);
}

TEST_F(DensityControllerSelection, ConfirmationCannotSurviveSelectionABA)
{
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    Access::beginPrecise(controller);
    const auto first = controller.selectDensityMap(b->id);
    ASSERT_NO_FATAL_FAILURE(expectRequest(first, DensitySelectionAction::Select, b->id));
    ASSERT_EQ(controller.answerPreciseReset(*first.confirmation, true).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    expectSelection(a, 1, 1, 2);

    Access::beginPrecise(controller);
    const auto next = controller.selectDensityMap(b->id);
    ASSERT_NO_FATAL_FAILURE(expectRequest(next, DensitySelectionAction::Select, b->id));
    EXPECT_NE(first.confirmation->token, next.confirmation->token);
    expectStale(controller.answerPreciseReset(*first.confirmation, true));
    expectStale(controller.answerPreciseReset(*first.confirmation, false));
    expectSelection(a, 1, 1, 2);
    EXPECT_TRUE(Access::preciseStarted(controller));
    ASSERT_EQ(controller.answerPreciseReset(*next.confirmation, true).outcome, CommandOutcome::Applied);
    expectSelection(b, 1, 2, 2);
    EXPECT_FALSE(Access::preciseStarted(controller));
}

TEST_F(DensityControllerSelection, OpeningSameProjectIdReplacesSessionAndInvalidatesConfirmation)
{
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    const auto retained = controller.activeDensityMap();
    const auto oldId = controller.project()->projectId();
    const auto oldSession = controller.project()->runtimeIdentity();
    *OperationTestAccess::densityRoughState(controller, a->id) = {};
    *OperationTestAccess::densityRoughState(controller, b->id) = {};
    ASSERT_EQ(controller.saveProject({manifest}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(controller));
    ASSERT_EQ(controller.operation().status, OperationStatus::Succeeded);
    RecoveryTestAccess::timers(controller);

    Access::beginPrecise(controller);
    const auto pending = controller.selectDensityMap(b->id);
    ASSERT_NO_FATAL_FAILURE(expectRequest(pending, DensitySelectionAction::Select, b->id));
    OpenRequest replacement{manifest};
    replacement.replacementConfirmed = true;
    ASSERT_EQ(controller.openProject(replacement).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(controller));
    ASSERT_EQ(controller.operation().status, OperationStatus::Succeeded);
    EXPECT_EQ(controller.project()->projectId(), oldId);
    EXPECT_NE(controller.project()->runtimeIdentity(), oldSession);
    ASSERT_EQ(controller.densityMaps().size(), 2u);
    EXPECT_EQ(controller.activeDensityMapId(), a->id);
    EXPECT_EQ(controller.densityMaps()[1].description->id, b->id);
    EXPECT_FALSE(controller.canUndo());
    EXPECT_FALSE(controller.canRedo());
    EXPECT_DOUBLE_EQ(controller.project()->cell(), 1);
    EXPECT_FALSE(Access::preciseStarted(controller));
    expectStale(controller.answerPreciseReset(*pending.confirmation, true));
    ASSERT_EQ(retained, a);
    checkCounts(*retained, {3, 2}, {2, 1, 0, 0, 0, 1});
    EXPECT_EQ(digest(pathOf(*retained)), hashA);
    EXPECT_EQ(digest(cachePath), cacheHash);
}

TEST_F(DensityControllerSelection, CloseAndShutdownRejectOutstandingConfirmation)
{
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    Access::beginPrecise(controller);
    const auto closing = controller.selectDensityMap(b->id);
    ASSERT_NO_FATAL_FAILURE(expectRequest(closing, DensitySelectionAction::Select, b->id));
    ASSERT_EQ(controller.closeProject(true).outcome, CommandOutcome::Applied);
    expectStale(controller.answerPreciseReset(*closing.confirmation, true));
    EXPECT_EQ(controller.project(), nullptr);
    EXPECT_FALSE(controller.canUndo());

    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    Access::beginPrecise(controller);
    const auto terminating = controller.selectDensityMap(b->id);
    ASSERT_NO_FATAL_FAILURE(expectRequest(terminating, DensitySelectionAction::Select, b->id));
    ASSERT_EQ(controller.requestShutdown(true).outcome, CommandOutcome::Applied);
    expectRejected(controller.answerPreciseReset(*terminating.confirmation, true),
                   CommandError::UnsafeState, ErrorDetail::ShuttingDown);
    expectSelection(a, 1, 1, 1);
}

TEST_F(DensityControllerSelection, WorkingReadyUsesExactRevisionEvenWhenSelectionMatches)
{
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.setCell(0.125).outcome, CommandOutcome::Applied);
    ControlledWork valid;
    ASSERT_NO_FATAL_FAILURE(holdWorkingReady(OperationKind::Rough, valid, 11));
    ASSERT_EQ(controller.setCell(0.25).outcome, CommandOutcome::Applied);
    EXPECT_DOUBLE_EQ(valid.snapshot.cell, a->grid.cell());
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.redo().outcome, CommandOutcome::Applied);
    EXPECT_FALSE(controller.operation().publicationRevoked);
    ASSERT_TRUE(finish(controller));
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Accept);
    EXPECT_EQ(controller.operation().status, OperationStatus::Succeeded);
    EXPECT_EQ(OperationTestAccess::value(controller), 11u);

    ControlledWork stale;
    ASSERT_NO_FATAL_FAILURE(holdWorkingReady(OperationKind::Rough, stale, 22));
    const auto oldInput = *stale.snapshot.workingInput;
    Access::changeRoughInputs(controller);
    EXPECT_EQ(controller.activeDensityMapId(), oldInput.densityMap);
    EXPECT_NE(controller.project()->workingInputStamp(), oldInput);
    EXPECT_FALSE(controller.operation().publicationRevoked);
    ASSERT_NO_FATAL_FAILURE(expectReadyDiscarded());
    EXPECT_EQ(OperationTestAccess::value(controller), 11u);
    expectSelection(a, 0.25, 3, 3);
}

TEST_F(DensityControllerSelection, SuccessfulRoughReadyCannotPublishAfterSelectionABA)
{
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    ControlledWork work;
    ASSERT_NO_FATAL_FAILURE(holdWorkingReady(OperationKind::Rough, work, 22));
    const auto oldInput = *work.snapshot.workingInput;
    ASSERT_EQ(controller.selectDensityMap(b->id).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
    expectSelection(a, 1, 1, 2);
    EXPECT_EQ(controller.activeDensityMapId(), oldInput.densityMap);
    EXPECT_NE(controller.project()->workingInputStamp(), oldInput);
    EXPECT_TRUE(controller.operation().publicationRevoked);
    ASSERT_NO_FATAL_FAILURE(expectReadyDiscarded());
    ASSERT_NO_FATAL_FAILURE(checkMaps());
}

TEST_F(DensityControllerSelection, PreciseReadyRemainsApplicableUntilConfirmedReset)
{
    ASSERT_NO_FATAL_FAILURE(twoMaps());
    ASSERT_EQ(controller.selectDensityMap(a->id).outcome, CommandOutcome::Applied);
    auto product = std::make_shared<const int>(101);
    const std::weak_ptr<const int> owned = product;
    Access::beginPrecise(controller, std::move(product));
    ControlledWork work;
    ASSERT_NO_FATAL_FAILURE(holdWorkingReady(OperationKind::Precise, work, 22));
    const auto id = controller.operation().id;
    const auto oldInput = *work.snapshot.workingInput;

    const auto declined = controller.selectDensityMap(b->id);
    ASSERT_NO_FATAL_FAILURE(expectRequest(declined, DensitySelectionAction::Select, b->id));
    EXPECT_EQ(controller.answerPreciseReset(*declined.confirmation, false).outcome, CommandOutcome::NoChange);
    const auto approved = controller.selectDensityMap(b->id);
    ASSERT_NO_FATAL_FAILURE(expectRequest(approved, DensitySelectionAction::Select, b->id));
    EXPECT_EQ(controller.operation().id, id);
    EXPECT_TRUE(controller.operation().active);
    EXPECT_FALSE(controller.operation().publicationRevoked);
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Pending);
    EXPECT_EQ(controller.project()->workingInputStamp(), oldInput);
    EXPECT_FALSE(owned.expired());
    expectSelection(a, 1, 1, 1);

    int observations = 0;
    const auto connection = QObject::connect(&controller, &ProjectController::stateChanged, &controller, [&] {
        ++observations;
        EXPECT_EQ(controller.operation().id, id);
        EXPECT_TRUE(controller.operation().publicationRevoked);
        EXPECT_NE(controller.project()->workingInputStamp(), oldInput);
        EXPECT_FALSE(Access::preciseStarted(controller));
        EXPECT_TRUE(owned.expired());
        expectSelection(b, 1, 2, 2);
    });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(connection); });
    ASSERT_EQ(controller.answerPreciseReset(*approved.confirmation, true).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(expectReadyDiscarded());
    EXPECT_EQ(observations, 1);
    ASSERT_NO_FATAL_FAILURE(checkMaps());
}

} // namespace
