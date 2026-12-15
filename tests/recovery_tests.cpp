#include "operation_test_support.h"
#include "recovery_test_access.h"
#include "save_test_access.h"

#include <QCryptographicHash>
#include <QDirIterator>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSaveFile>
#include <QScopeGuard>
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <tuple>

#define NOMINMAX
#include <Windows.h>

using namespace cadcontour;
using namespace cadcontour::test;
using namespace cadcontour::persistence;
namespace {
QByteArray bytes(const QString &path)
{ QFile file(path); if (!file.open(QIODevice::ReadOnly)) return {}; return file.readAll(); }
void write(const QString &path, const QByteArray &data)
{ QFile file(path); ASSERT_TRUE(file.open(QIODevice::WriteOnly)); ASSERT_EQ(file.write(data), data.size()); }

class FileGuard {
public:
    FileGuard(const std::filesystem::path &path, DWORD sharing)
        : handle_(CreateFileW(path.c_str(), GENERIC_READ, sharing, nullptr, OPEN_EXISTING, 0, nullptr)) {}
    ~FileGuard() { if (valid()) CloseHandle(handle_); }
    bool valid() const { return handle_ != INVALID_HANDLE_VALUE; }
    FileGuard(const FileGuard &) = delete;
    FileGuard &operator=(const FileGuard &) = delete;
private:
    HANDLE handle_;
};

QMetaObject::Connection suppressAutosave(ProjectController &project)
{
    RecoveryTestAccess::timers(project);
    // The controller arms the immediate timer in its earlier released handler.
    return QObject::connect(&OperationTestAccess::runner(project), &OperationRunner::released, &project,
        [&project] { RecoveryTestAccess::timers(project); });
}

void completeOperation(ProjectController &project, const CommandResult &started, OperationKind kind,
                       OperationStatus expected = OperationStatus::Succeeded)
{
    ASSERT_EQ(started.outcome, CommandOutcome::Applied);
    ASSERT_TRUE(project.operation().active);
    ASSERT_EQ(project.operation().kind, kind);
    const auto id = project.operation().id;
    ASSERT_TRUE(finishWithoutEvents(project));
    const auto &operation = project.operation();
    ASSERT_EQ(operation.id, id);
    ASSERT_EQ(operation.kind, kind);
    ASSERT_EQ(operation.status, expected)
        << (operation.failure && operation.failure->recoveryError
            ? operation.failure->recoveryError->detail.toStdString() : "no recovery diagnostic");
    ASSERT_FALSE(OperationTestAccess::runner(project).busy());
}

class Recovery : public testing::Test {
protected:
    QTemporaryDir area;
    std::unique_ptr<ProjectController> controller;
    QMetaObject::Connection autosaveSuppression;
    QString source, savedPath;
    QString root() const { return area.path() + QStringLiteral("/imports/recovery"); }
    QString recordPath() const { return QDir(root()).filePath(recoveryFileName(controller->recoveryRecord()->sessionId)); }
    void SetUp() override
    {
        ASSERT_TRUE(area.isValid());
        source = area.path() + QStringLiteral("/source.xyz"); savedPath = area.path() + QStringLiteral("/saved/project.pc2dproj");
        write(source, "1 2 0\n3 4 0\n");
        restart();
        ASSERT_NO_FATAL_FAILURE(completeOperation(*controller,
            controller->importAscXyz({source, {8ULL << 20, 64ULL << 20, 8}}), OperationKind::Import));
    }
    void autosave()
    {
        ASSERT_NO_FATAL_FAILURE(completeOperation(*controller, controller->autosave(), OperationKind::Autosave));
    }
    void save()
    {
        ASSERT_NO_FATAL_FAILURE(completeOperation(*controller, controller->saveProject({savedPath}), OperationKind::Save));
    }
    void waitForAutomaticAutosave(OperationId previousId)
    {
        ASSERT_TRUE(spinUntil([&] {
            OperationTestAccess::poll(*controller);
            const auto &operation = controller->operation();
            return operation.id > previousId && operation.kind == OperationKind::Autosave && !operation.active;
        }));
        ASSERT_EQ(controller->operation().status, OperationStatus::Succeeded);
        ASSERT_FALSE(OperationTestAccess::runner(*controller).busy());
    }
    RecoveryCandidate candidate()
    {
        auto found = discoverRecovery(root());
        EXPECT_TRUE(found); if (!found || found.value().size() != 1) return {};
        return found.value()[0];
    }
    void restart()
    {
        controller.reset();
        controller = std::make_unique<ProjectController>(area.path() + QStringLiteral("/imports"));
        autosaveSuppression = suppressAutosave(*controller);
    }
    void restore(RecoveryCandidate c)
    {
        ASSERT_NO_FATAL_FAILURE(completeOperation(*controller, controller->restoreRecovery({std::move(c)}),
            OperationKind::RestoreRecovery));
    }
    void fault(std::shared_ptr<RecoveryTransactionTestAccess::Hooks> hooks)
    { RecoveryTestAccess::configure(*controller, std::move(hooks)); }
    void buildMap()
    {
        ASSERT_NO_FATAL_FAILURE(completeOperation(*controller, controller->startDensityBuild(), OperationKind::BuildDensity));
    }
    void discoverProjects()
    {
        ASSERT_NO_FATAL_FAILURE(completeOperation(*controller, controller->discoverRecovery(), OperationKind::DiscoverRecovery));
    }
};

TEST_F(Recovery, FirstImportAutomaticallyPublishesAfterNativeCompletion)
{
    restart();
    ASSERT_TRUE(QObject::disconnect(autosaveSuppression));
    ASSERT_NO_FATAL_FAILURE(completeOperation(*controller,
        controller->importAscXyz({source, {8ULL << 20, 64ULL << 20, 8}}), OperationKind::Import));
    ASSERT_FALSE(controller->recoveryRecord());
    ASSERT_NO_FATAL_FAILURE(waitForAutomaticAutosave(controller->operation().id));
    ASSERT_TRUE(controller->recoveryRecord());
    EXPECT_TRUE(controller->isDirty()); EXPECT_FALSE(controller->savedProject());
    EXPECT_EQ(candidate().session, RecoverySessionState::Active);
}
TEST_F(Recovery, ExactCellUnsavedRestoreWithNewRuntimeAndEmptyHistory)
{
    const auto id = controller->project()->projectId();
    const auto cell = std::nextafter(0.1, 1.0);
    controller->setCell(cell); autosave();
    const auto cachePath = controller->project()->dataset()->cachePath();
    restart(); const auto found = candidate();
    EXPECT_EQ(found.session, RecoverySessionState::Closed); EXPECT_EQ(found.relation, RecoveryRelation::Unsaved);
    restore(found);
    EXPECT_EQ(controller->project()->projectId(), id);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(controller->project()->cell()), std::bit_cast<std::uint64_t>(cell));
    EXPECT_EQ(controller->project()->inputRevision(), 0); EXPECT_FALSE(controller->canUndo()); EXPECT_FALSE(controller->canRedo());
    EXPECT_TRUE(controller->isDirty()); EXPECT_FALSE(controller->savedProject());
    EXPECT_EQ(controller->project()->dataset()->cachePath(), cachePath);
    EXPECT_EQ(controller->pointCacheAvailability()->access, CacheAccess::AvailableLimited);
    EXPECT_EQ(controller->pointCacheAvailability()->reads.pointPages, 0);
    EXPECT_EQ(controller->pointCacheAvailability()->reads.readBytes, 73728);
    RecordProperty("limitedRecoveryReadBytes", 73728);
}
TEST_F(Recovery, NoRewriteForUnchangedPersistentContentOrUndoBackToRecovery)
{
    autosave(); const auto path = recordPath(); const auto before = bytes(path);
    const auto id = controller->operation().id;
    EXPECT_EQ(controller->autosave().outcome, CommandOutcome::NoChange);
    controller->setCell(.5); controller->undo();
    EXPECT_GT(controller->project()->inputRevision(), 0);
    EXPECT_EQ(controller->autosave().outcome, CommandOutcome::NoChange);
    EXPECT_EQ(bytes(path), before); EXPECT_EQ(controller->operation().id, id);
}
TEST_F(Recovery, PeriodicTimerSavesChangedAppliedState)
{
    ASSERT_NO_FATAL_FAILURE(autosave());
    ASSERT_EQ(controller->setCell(.125).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(QObject::disconnect(autosaveSuppression));
    RecoveryTestAccess::timers(*controller, 5);
    ASSERT_NO_FATAL_FAILURE(waitForAutomaticAutosave(controller->operation().id));
    RecoveryTestAccess::timers(*controller);
    ASSERT_TRUE(controller->recoveryRecord() && controller->recoveryRecord()->state);
    EXPECT_DOUBLE_EQ(controller->recoveryRecord()->state->snapshot.cell, .125);
}
TEST_F(Recovery, UndoToOlderSnapshotAfterNewAutosaveIsSaved)
{
    autosave(); controller->setCell(.5); autosave(); controller->undo(); autosave();
    EXPECT_DOUBLE_EQ(controller->recoveryRecord()->state->snapshot.cell, 1);
}
TEST_F(Recovery, CellChangeDuringWritePublishesCapturedStateAndKeepsLaterEdit)
{
    autosave(); controller->setCell(.5);
    Event entered, release;
    auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->phase = [&](RecoveryPhase phase) { if (phase == RecoveryPhase::BeforeCommit) { entered.set(); release.wait(); } };
    fault(hooks); controller->autosave(); entered.wait();
    controller->setCell(.25); release.set(); ASSERT_TRUE(finish(*controller));
    EXPECT_EQ(controller->operation().status, OperationStatus::Succeeded);
    EXPECT_DOUBLE_EQ(controller->recoveryRecord()->state->snapshot.cell, .5);
    EXPECT_DOUBLE_EQ(controller->project()->cell(), .25); EXPECT_TRUE(controller->isDirty());
    fault({}); autosave(); EXPECT_DOUBLE_EQ(controller->recoveryRecord()->state->snapshot.cell, .25);
}
TEST_F(Recovery, BusyTickDoesNotQueueSnapshot)
{
    autosave(); controller->setCell(.5); const auto before = bytes(recordPath());
    ControlledWork work;
    ASSERT_EQ(OperationTestAccess::start(*controller, work.function()).outcome, CommandOutcome::Applied); work.entered.wait();
    EXPECT_EQ(controller->autosave().failure->category, CommandError::Busy);
    work.complete.set(); ASSERT_TRUE(finish(*controller)); QCoreApplication::processEvents();
    EXPECT_FALSE(controller->operation().active); EXPECT_EQ(bytes(recordPath()), before);
}
TEST_F(Recovery, AutosaveDoesNotChangeExplicitBaselineDirtyOrUndo)
{
    save(); const auto digest = controller->savedProject()->manifestDigest;
    controller->setCell(.5); autosave();
    EXPECT_TRUE(controller->isDirty()); EXPECT_EQ(controller->savedProject()->manifestDigest, digest);
    controller->undo(); EXPECT_FALSE(controller->isDirty()); autosave();
    EXPECT_FALSE(controller->isDirty()); EXPECT_TRUE(controller->canRedo());
}
TEST_F(Recovery, ExistingSaveRestoresDirtyRelativeToOriginalBaselineAndCanSave)
{
    save(); controller->setCell(.5); autosave(); restart();
    EXPECT_EQ(candidate().relation, RecoveryRelation::Modified); restore(candidate());
    EXPECT_TRUE(controller->isDirty()); ASSERT_TRUE(controller->savedProject());
    EXPECT_DOUBLE_EQ(controller->savedProject()->snapshot.cell, 1);
    ASSERT_EQ(controller->saveProject().outcome, CommandOutcome::Applied); ASSERT_TRUE(finish(*controller));
    EXPECT_EQ(controller->operation().status, OperationStatus::Succeeded); EXPECT_FALSE(controller->isDirty());
}
TEST_F(Recovery, MatchingExplicitRecoveryRestoresClean)
{
    save(); autosave(); restart(); EXPECT_EQ(candidate().relation, RecoveryRelation::MatchesExplicit);
    restore(candidate()); EXPECT_FALSE(controller->isDirty()); EXPECT_FALSE(controller->recoveryRequiresSaveAs());
}
TEST_F(Recovery, ExplicitSaveReconcilesRecoveryWithoutDestroyingOldRecord)
{
    ASSERT_NO_FATAL_FAILURE(autosave());
    const auto path = recordPath();
    const auto old = bytes(path);
    ASSERT_FALSE(old.isEmpty());
    ASSERT_EQ(controller->setCell(.5).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(QObject::disconnect(autosaveSuppression));
    ASSERT_NO_FATAL_FAILURE(save());
    const auto saveId = controller->operation().id;
    const auto manifest = bytes(savedPath);
    ASSERT_FALSE(manifest.isEmpty());
    const auto digest = QCryptographicHash::hash(manifest, QCryptographicHash::Sha256);
    ASSERT_TRUE(controller->savedProject());
    EXPECT_EQ(controller->savedProject()->manifestDigest, digest);
    EXPECT_EQ(bytes(path), old);
    ASSERT_NO_FATAL_FAILURE(waitForAutomaticAutosave(saveId));
    const auto found = candidate();
    ASSERT_TRUE(found.record && found.record->baseline && found.record->state);
    EXPECT_EQ(found.relation, RecoveryRelation::MatchesExplicit);
    EXPECT_EQ(found.record->baseline->manifestPath, savedPath);
    EXPECT_EQ(found.record->baseline->manifestDigest, digest);
    EXPECT_DOUBLE_EQ(found.record->state->snapshot.cell, .5);
    EXPECT_NE(bytes(path), old);
    EXPECT_FALSE(controller->isDirty());
}
TEST_F(Recovery, FailedExplicitSaveKeepsRecoveryAndBaseline)
{
    save(); autosave(); const auto old = bytes(recordPath()); controller->setCell(.5);
    SaveTestAccess::configure(*controller, {}, {}, [](QSaveFile &) { return false; });
    controller->saveProject(); ASSERT_TRUE(finish(*controller));
    EXPECT_EQ(controller->operation().status, OperationStatus::Failed); EXPECT_EQ(bytes(recordPath()), old);
    EXPECT_DOUBLE_EQ(controller->savedProject()->snapshot.cell, 1); EXPECT_TRUE(controller->isDirty());
}
TEST_F(Recovery, IndependentExplicitChangeRestoresDetachedAndRequiresSaveAs)
{
    save(); controller->setCell(.5); autosave(); restart();
    ProjectController other(area.path() + QStringLiteral("/other"));
    suppressAutosave(other);
    ASSERT_NO_FATAL_FAILURE(completeOperation(other, other.openProject({savedPath}), OperationKind::Open));
    ASSERT_EQ(other.setCell(.25).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(completeOperation(other, other.saveProject(), OperationKind::Save));
    const auto explicitBytes = bytes(savedPath);
    EXPECT_EQ(candidate().relation, RecoveryRelation::Conflict); restore(candidate());
    EXPECT_TRUE(controller->recoveryRequiresSaveAs()); EXPECT_TRUE(controller->isDirty()); EXPECT_FALSE(controller->savedProject());
    EXPECT_EQ(controller->saveProject().outcome, CommandOutcome::Rejected);
    EXPECT_EQ(controller->saveProject({savedPath}).outcome, CommandOutcome::Rejected);
    ASSERT_EQ(controller->saveProjectAs({area.path() + "/separate/project.pc2dproj"}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller)); EXPECT_EQ(controller->operation().status, OperationStatus::Succeeded);
    EXPECT_EQ(bytes(savedPath), explicitBytes); EXPECT_FALSE(controller->recoveryRequiresSaveAs());
}
TEST_F(Recovery, MissingExplicitSaveIsConflict)
{
    save(); controller->setCell(.5); autosave(); restart(); ASSERT_TRUE(QFile::remove(savedPath));
    EXPECT_EQ(candidate().relation, RecoveryRelation::Conflict); restore(candidate());
    EXPECT_TRUE(controller->recoveryRequiresSaveAs());
}
TEST_F(Recovery, ConflictSurvivesAutosaveRestartUndoAndFailedSaveAs)
{
    save(); controller->setCell(.5); autosave(); restart();
    ProjectController other(area.path() + "/other");
    suppressAutosave(other);
    ASSERT_NO_FATAL_FAILURE(completeOperation(other, other.openProject({savedPath}), OperationKind::Open));
    ASSERT_EQ(other.setCell(.25).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(completeOperation(other, other.saveProject(), OperationKind::Save));
    const auto explicitBytes = bytes(savedPath);
    restore(candidate());
    ASSERT_TRUE(controller->recoveryRequiresSaveAs());
    controller->setCell(.125); autosave(); restart(); restore(candidate());
    EXPECT_TRUE(controller->recoveryRequiresSaveAs());
    EXPECT_TRUE(controller->isDirty()); EXPECT_FALSE(controller->savedProject());
    EXPECT_EQ(controller->saveProject().outcome, CommandOutcome::Rejected);
    EXPECT_EQ(controller->saveProject({savedPath}).outcome, CommandOutcome::Rejected);
    controller->setCell(.0625); autosave(); controller->undo(); autosave(); restart(); restore(candidate());
    EXPECT_TRUE(controller->recoveryRequiresSaveAs()); EXPECT_DOUBLE_EQ(controller->project()->cell(), .125);
    // Even matching the independently saved content does not resolve an established conflict.
    controller->setCell(.25); autosave(); restart(); restore(candidate());
    EXPECT_TRUE(controller->recoveryRequiresSaveAs()); EXPECT_FALSE(controller->savedProject());
    const auto destination = area.path() + "/resolved/project.pc2dproj";
    SaveTestAccess::configure(*controller, {}, [](QIODevice &, const char *, qint64) { return qint64(-1); });
    ASSERT_EQ(controller->saveProjectAs({area.path() + "/failed/project.pc2dproj"}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller));
    EXPECT_EQ(controller->operation().status, OperationStatus::Failed);
    EXPECT_TRUE(controller->recoveryRequiresSaveAs()); EXPECT_FALSE(controller->savedProject());
    controller->setCell(.125); autosave(); restart(); restore(candidate());
    EXPECT_TRUE(controller->recoveryRequiresSaveAs());
    ASSERT_NO_FATAL_FAILURE(completeOperation(*controller, controller->saveProjectAs({destination}), OperationKind::Save));
    EXPECT_FALSE(controller->recoveryRequiresSaveAs()); EXPECT_FALSE(controller->isDirty());
    ASSERT_TRUE(controller->savedProject()); EXPECT_EQ(controller->savedProject()->manifestPath, destination);
    EXPECT_EQ(controller->project()->dataset()->location, controller->savedProject()->content.location);
    autosave(); restart(); restore(candidate());
    EXPECT_FALSE(controller->recoveryRequiresSaveAs()); EXPECT_FALSE(controller->isDirty());
    controller->setCell(.5); autosave(); restart(); restore(candidate());
    EXPECT_FALSE(controller->recoveryRequiresSaveAs()); EXPECT_TRUE(controller->isDirty());
    ASSERT_EQ(controller->saveProject().outcome, CommandOutcome::Applied); ASSERT_TRUE(finish(*controller));
    EXPECT_EQ(controller->operation().status, OperationStatus::Succeeded); EXPECT_FALSE(controller->isDirty());
    EXPECT_EQ(bytes(savedPath), explicitBytes);
}

class RecoveryLegacy : public Recovery, public testing::WithParamInterface<int> {};
TEST_P(RecoveryLegacy, ReadsVersionOneAndUpgradesWithoutLosingBaseline)
{
    if (GetParam() != 0) save();
    controller->setCell(.5); autosave();
    const auto path = recordPath(); restart();
    auto parts = bytes(path).split('\n');
    parts[0] = "PC2D-RECOVERY 1"; parts.removeAt(9);
    parts.removeLast(); parts.removeLast();
    auto legacy = parts.join('\n') + '\n';
    legacy += QCryptographicHash::hash(legacy, QCryptographicHash::Sha256).toHex() + '\n';
    write(path, legacy);
    if (GetParam() == 2) ASSERT_TRUE(QFile::remove(savedPath));
    const auto c = candidate();
    EXPECT_EQ(c.relation, GetParam() == 0 ? RecoveryRelation::Unsaved
        : GetParam() == 1 ? RecoveryRelation::Modified : RecoveryRelation::Conflict);
    EXPECT_EQ(bytes(path), legacy); // discovery does not migrate or rewrite
    restore(c);
    EXPECT_TRUE(bytes(path).startsWith("PC2D-RECOVERY 2\n"));
    EXPECT_DOUBLE_EQ(controller->project()->cell(), .5);
    EXPECT_EQ(controller->recoveryRequiresSaveAs(), GetParam() == 2);
    EXPECT_EQ(bool(controller->savedProject()), GetParam() == 1);
    controller->setCell(.125); autosave(); restart(); restore(candidate());
    EXPECT_EQ(controller->recoveryRequiresSaveAs(), GetParam() == 2);
    EXPECT_EQ(bool(controller->savedProject()), GetParam() == 1);
}
INSTANTIATE_TEST_SUITE_P(UnsavedModifiedConflict, RecoveryLegacy, testing::Range(0, 3));

class RecoveryDensityManifest : public Recovery, public testing::WithParamInterface<std::tuple<bool, bool>> {};
TEST_P(RecoveryDensityManifest, RejectsDensityManifestV2BeforeRestore)
{
    const auto [legacyEnvelope, baselineSlot] = GetParam();
    save();
    ASSERT_EQ(controller->setCell(.5).outcome, CommandOutcome::Applied);
    autosave();
    const auto path = recordPath();
    restart();
    auto parts = bytes(path).split('\n');
    ASSERT_EQ(parts.size(), 12);
    ASSERT_EQ(parts[0], "PC2D-RECOVERY 2");
    parts.removeLast();
    parts.removeLast();
    if (legacyEnvelope) {
        parts[0] = "PC2D-RECOVERY 1";
        parts.removeAt(9);
    }
    const auto envelope = [](const QList<QByteArray> &lines) {
        const auto payload = lines.join('\n') + '\n';
        return payload + QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex() + '\n';
    };
    const auto legacy = envelope(parts);
    write(path, legacy);
    const auto previous = candidate();
    ASSERT_EQ(previous.session, RecoverySessionState::Closed);
    ASSERT_EQ(previous.relation, RecoveryRelation::Modified);
    ASSERT_TRUE(previous.record);

    const auto document = QJsonDocument::fromJson(
        bytes(QStringLiteral(MANIFEST_TEST_FIXTURES "/manifest-v2-catalog.pc2dproj")));
    ASSERT_TRUE(document.isObject());
    auto object = document.object();
    const auto slot = baselineSlot ? 7 : 5;
    const auto replaced = QJsonDocument::fromJson(QByteArray::fromBase64(parts[slot])).object();
    object["projectId"] = replaced["projectId"];
    const auto density = QJsonDocument(object).toJson(QJsonDocument::Compact);
    const auto decoded = decodeManifestV2(density, RecoveryLimits{}.manifest);
    ASSERT_TRUE(decoded) << decoded.error().detail.toStdString();
    parts[slot] = density.toBase64();
    if (baselineSlot) parts[8] = QCryptographicHash::hash(density, QCryptographicHash::Sha256).toHex();
    const auto unsupported = envelope(parts);
    write(path, unsupported);

    const auto found = candidate();
    EXPECT_EQ(found.session, RecoverySessionState::Invalid);
    ASSERT_TRUE(found.error);
    EXPECT_EQ(found.error->code, ErrorCode::UnsupportedVersion);
    EXPECT_EQ(found.error->field, QStringLiteral("version"));
    EXPECT_FALSE(found.record);
    // The previously valid candidate still reaches the worker, which must reread the envelope.
    ASSERT_EQ(controller->restoreRecovery({previous}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller));
    ASSERT_EQ(controller->operation().status, OperationStatus::Failed);
    ASSERT_TRUE(controller->operation().failure);
    ASSERT_TRUE(controller->operation().failure->recoveryError);
    EXPECT_EQ(controller->operation().failure->recoveryError->code, ErrorCode::UnsupportedVersion);
    EXPECT_FALSE(controller->project());
    EXPECT_EQ(bytes(path), unsupported);

    write(path, legacy);
    restore(candidate());
    ASSERT_TRUE(controller->project());
    EXPECT_DOUBLE_EQ(controller->project()->cell(), .5);
    ASSERT_TRUE(controller->savedProject());
    EXPECT_EQ(controller->savedProject()->manifestPath, savedPath);
}
INSTANTIATE_TEST_SUITE_P(EnvelopeVersionsAndSlots, RecoveryDensityManifest,
    testing::Combine(testing::Bool(), testing::Bool()));

TEST_F(Recovery, RejectIsDurableAndRetainsUnprovenDatasetOwnership)
{
    autosave(); const auto cachePath = QString::fromStdWString(controller->project()->dataset()->cachePath().wstring());
    restart(); const auto c = candidate();
    controller->rejectRecovery(c); ASSERT_TRUE(finish(*controller)); EXPECT_EQ(controller->operation().status, OperationStatus::Succeeded);
    restart(); EXPECT_EQ(candidate().session, RecoverySessionState::Rejected); EXPECT_TRUE(QFile::exists(cachePath));
    controller->restoreRecovery({candidate()}); ASSERT_TRUE(finish(*controller));
    EXPECT_EQ(controller->operation().status, OperationStatus::Failed); EXPECT_FALSE(controller->project());
}
TEST_F(Recovery, ActiveSessionCannotBeRestoredOrRejected)
{
    autosave(); const auto c = candidate(); EXPECT_EQ(c.session, RecoverySessionState::Active);
    EXPECT_FALSE(persistence::restoreRecovery(root(), c, {}, {1ULL << 20, 0, 2}));
    EXPECT_FALSE(persistence::rejectRecovery(root(), c)); EXPECT_TRUE(controller->project());
}
TEST_F(Recovery, DiscoveryUsesControllerWorkerAndDoesNotReplaceProject)
{
    autosave(); const auto state = controller->project();
    ASSERT_EQ(controller->discoverRecovery().outcome, CommandOutcome::Applied); ASSERT_TRUE(finish(*controller));
    ASSERT_EQ(controller->recoveryCandidates().size(), 1); EXPECT_EQ(controller->project(), state);
}

class RecoveryPartial : public Recovery, public testing::WithParamInterface<bool> {};
TEST_P(RecoveryPartial, UnavailableCacheRestoresMetadataAndCanRecheck)
{
    controller->setCell(.125); autosave();
    const auto cachePath = QString::fromStdWString(controller->project()->dataset()->cachePath().wstring());
    const auto original = bytes(cachePath); restart();
    if (GetParam()) write(cachePath, "broken"); else ASSERT_TRUE(QFile::remove(cachePath));
    restore(candidate()); EXPECT_DOUBLE_EQ(controller->project()->cell(), .125); EXPECT_TRUE(controller->isDirty());
    EXPECT_EQ(controller->pointCacheAvailability()->access, GetParam() ? CacheAccess::Corrupt : CacheAccess::Missing);
    EXPECT_EQ(controller->setCell(.5).outcome, CommandOutcome::Rejected);
    write(cachePath, original);
    ASSERT_EQ(controller->recheckPointCache().outcome, CommandOutcome::Applied); ASSERT_TRUE(finish(*controller));
    EXPECT_EQ(controller->pointCacheAvailability()->access, CacheAccess::AvailableLimited);
    EXPECT_TRUE(controller->isDirty()); EXPECT_FALSE(controller->savedProject());
}
INSTANTIATE_TEST_SUITE_P(MissingAndCorrupt, RecoveryPartial, testing::Bool());

class RecoveryFault : public Recovery, public testing::WithParamInterface<int> {};
TEST_P(RecoveryFault, FailedUpdatePreservesPreviousRecordAndAllDatasets)
{
    ASSERT_NO_FATAL_FAILURE(save());
    ASSERT_NO_FATAL_FAILURE(autosave());
    const auto before = bytes(recordPath()), explicitBytes = bytes(savedPath);
    const auto cachePath = QString::fromStdWString(controller->project()->dataset()->cachePath().wstring());
    controller->setCell(.5); auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    const auto faultId = GetParam();
    if (faultId < 2) hooks->phase = [faultId](RecoveryPhase p) {
        if (p == (faultId == 0 ? RecoveryPhase::Target : RecoveryPhase::Open))
            throw Error{ErrorCode::FileIO, {}, QStringLiteral("Injected open/target failure")};
    };
    if (faultId == 2) hooks->write = [](QIODevice &, const char *, qint64) { return qint64(-1); };
    if (faultId == 3) hooks->write = [](QIODevice &f, const char *b, qint64 n) { return f.write(b, n / 2); };
    if (faultId == 4) hooks->flush = [](QFileDevice &) { return false; };
    if (faultId == 5) hooks->commit = [](QSaveFile &) { return false; };
    if (faultId == 6) hooks->write = [](QIODevice &, const char *, qint64) { SetLastError(ERROR_DISK_FULL); return qint64(-1); };
    fault(hooks);
    ASSERT_NO_FATAL_FAILURE(completeOperation(*controller, controller->autosave(), OperationKind::Autosave,
        OperationStatus::Failed));
    ASSERT_TRUE(controller->operation().failure);
    EXPECT_TRUE(controller->operation().failure->recoveryError);
    EXPECT_EQ(bytes(recordPath()), before); EXPECT_EQ(bytes(savedPath), explicitBytes); EXPECT_TRUE(QFile::exists(cachePath));
}
INSTANTIATE_TEST_SUITE_P(FileFailures, RecoveryFault, testing::Range(0, 7));

TEST_F(Recovery, RealExclusiveRecordLockPreservesOldRecordOnPublicationFailure)
{
    autosave(); const auto path = recordPath(); const auto before = bytes(path);
    const auto native = QDir::toNativeSeparators(path).toStdWString();
    HANDLE handle = CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE);
    controller->setCell(.5); controller->autosave(); const auto finished = finish(*controller); CloseHandle(handle);
    ASSERT_TRUE(finished); EXPECT_EQ(controller->operation().status, OperationStatus::Failed); EXPECT_EQ(bytes(path), before);
}
TEST_F(Recovery, CleanupFailureAfterPublicationIsWarningAndKeepsNewSnapshot)
{
    autosave(); controller->setCell(.5); auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->phase = [](RecoveryPhase p) { if (p == RecoveryPhase::Cleanup) throw std::runtime_error("cleanup fault"); };
    fault(hooks); autosave(); EXPECT_TRUE(controller->operation().cleanupWarning);
    EXPECT_DOUBLE_EQ(candidate().record->state->snapshot.cell, .5);
}
TEST_F(Recovery, CancellationBeforePermissionKeepsOldSnapshot)
{
    autosave(); const auto before = bytes(recordPath()); controller->setCell(.5);
    Event entered, release; auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->phase = [&](RecoveryPhase p) { if (p == RecoveryPhase::BeforeCommit) { entered.set(); release.wait(); } };
    fault(hooks); controller->autosave(); entered.wait(); EXPECT_EQ(controller->cancelOperation().outcome, CommandOutcome::Applied);
    release.set(); ASSERT_TRUE(finish(*controller)); EXPECT_EQ(controller->operation().status, OperationStatus::Cancelled);
    EXPECT_EQ(bytes(recordPath()), before);
}
TEST_F(Recovery, UserSavePreemptsAutosaveBeforePermissionAndRetriesAfterJoin)
{
    autosave(); controller->setCell(.5); Event entered, release;
    auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->phase = [&](RecoveryPhase p) { if (p == RecoveryPhase::BeforeCommit) { entered.set(); release.wait(); } };
    fault(hooks); controller->autosave(); entered.wait();
    EXPECT_EQ(controller->saveProject({savedPath}).failure->category, CommandError::Busy);
    EXPECT_TRUE(controller->operation().cancellationRequested); release.set(); ASSERT_TRUE(finish(*controller));
    save(); EXPECT_FALSE(controller->isDirty());
}
TEST_F(Recovery, StaleSessionResultCannotPublishOrReplaceNewState)
{
    autosave(); const auto before = bytes(recordPath()); controller->setCell(.5);
    Event entered, release; auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->phase = [&](RecoveryPhase p) { if (p == RecoveryPhase::BeforeCommit) { entered.set(); release.wait(); } };
    fault(hooks); controller->autosave(); entered.wait(); RecoveryTestAccess::epoch(*controller);
    release.set(); ASSERT_TRUE(finish(*controller)); EXPECT_EQ(controller->operation().status, OperationStatus::Discarded);
    EXPECT_EQ(bytes(recordPath()), before); EXPECT_DOUBLE_EQ(controller->project()->cell(), .5);
}
TEST_F(Recovery, ReentrantRecoveryNotificationsRejectCommands)
{
    CommandResult result = CommandResult::noChange();
    QObject::connect(controller.get(), &ProjectController::recoveryChanged, controller.get(), [&] { result = controller->autosave(); });
    autosave(); EXPECT_EQ(result.failure->detail, ErrorDetail::ReentrantCommand);
    EXPECT_EQ(controller->autosave().outcome, CommandOutcome::NoChange);
}
TEST_F(Recovery, LowLevelShutdownKeepsUnsavedRecoveryAndMarksClosed)
{
    autosave(); controller->requestShutdown();
    ASSERT_TRUE(spinUntil([&] { OperationTestAccess::poll(*controller); return controller->shutdownState() == ShutdownState::Ready; }));
    EXPECT_EQ(candidate().session, RecoverySessionState::Closed); EXPECT_NE(candidate().session, RecoverySessionState::Rejected);
}
TEST_F(Recovery, ConfirmedDiscardIsDurable)
{
    autosave(); controller->requestShutdown(true);
    ASSERT_TRUE(spinUntil([&] { OperationTestAccess::poll(*controller); return controller->shutdownState() == ShutdownState::Ready; }));
    EXPECT_EQ(candidate().session, RecoverySessionState::Rejected);
}
TEST_F(Recovery, ConfirmedShutdownDiscardAppliesToFirstPermittedAutosave)
{
    ASSERT_FALSE(controller->recoveryRecord());
    auto entered = std::make_shared<Event>();
    auto proceed = std::make_shared<Event>();
    const auto unblock = qScopeGuard([&] { proceed->set(); });
    OperationRunnerTestAccess::beforeOwnershipFinalization(OperationTestAccess::runner(*controller),
        [entered, proceed](PublicationDecision) { entered->set(); proceed->wait(); });

    ASSERT_EQ(controller->autosave().outcome, CommandOutcome::Applied);
    const auto autosaveId = controller->operation().id;
    ASSERT_TRUE(spinUntil([&] { OperationTestAccess::poll(*controller); return entered->isSet(); }));
    ASSERT_EQ(controller->operation().decision, PublicationDecision::Accept);
    ASSERT_FALSE(controller->recoveryRecord());
    auto before = discoverRecovery(root());
    ASSERT_TRUE(before);
    EXPECT_TRUE(before.value().empty());

    std::optional<OperationStatus> autosaveStatus;
    const auto observeAutosave = QObject::connect(controller.get(), &ProjectController::operationChanged,
        controller.get(), [&] {
            const auto &operation = controller->operation();
            if (operation.id == autosaveId && !operation.active) {
                autosaveStatus = operation.status;
                EXPECT_EQ(controller->shutdownState(), ShutdownState::Closing);
            }
        });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(observeAutosave); });
    ASSERT_EQ(controller->requestShutdown(true).outcome, CommandOutcome::Applied);
    EXPECT_EQ(controller->shutdownState(), ShutdownState::Closing);
    proceed->set();
    ASSERT_TRUE(spinUntil([&] {
        OperationTestAccess::poll(*controller);
        return controller->shutdownState() == ShutdownState::Ready;
    }));
    EXPECT_EQ(autosaveStatus, OperationStatus::Succeeded);
    EXPECT_EQ(controller->operation().kind, OperationKind::CloseRecovery);
    EXPECT_EQ(controller->operation().status, OperationStatus::Succeeded);
    ASSERT_TRUE(controller->recoveryRecord());
    const auto rejected = candidate();
    EXPECT_EQ(rejected.sessionId, controller->recoveryRecord()->sessionId);
    EXPECT_EQ(rejected.session, RecoverySessionState::Rejected);
}
TEST_F(Recovery, ShutdownDuringWriteCancelsNewSnapshotAndPreservesPrevious)
{
    autosave(); const auto oldCell = controller->recoveryRecord()->state->snapshot.cell; controller->setCell(.5);
    Event entered, release; auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->phase = [&](RecoveryPhase p) { if (p == RecoveryPhase::Write) { entered.set(); release.wait(); } };
    fault(hooks); controller->autosave(); entered.wait(); controller->requestShutdown();
    EXPECT_EQ(controller->shutdownState(), ShutdownState::Closing); release.set();
    ASSERT_TRUE(spinUntil([&] { OperationTestAccess::poll(*controller); return controller->shutdownState() == ShutdownState::Ready; }));
    EXPECT_DOUBLE_EQ(candidate().record->state->snapshot.cell, oldCell);
}
TEST_F(Recovery, ShutdownAfterPublicationWaitsForReceiptAndKeepsCapturedSnapshot)
{
    autosave(); controller->setCell(.5); Event entered, release;
    auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->phase = [&](RecoveryPhase p) { if (p == RecoveryPhase::Published) { entered.set(); release.wait(); } };
    fault(hooks); controller->autosave();
    ASSERT_TRUE(spinUntil([&] { OperationTestAccess::poll(*controller); return entered.isSet(); }));
    EXPECT_EQ(controller->cancelOperation().outcome, CommandOutcome::NoChange);
    controller->requestShutdown(); EXPECT_EQ(controller->shutdownState(), ShutdownState::Closing); release.set();
    ASSERT_TRUE(spinUntil([&] { OperationTestAccess::poll(*controller); return controller->shutdownState() == ShutdownState::Ready; }));
    EXPECT_DOUBLE_EQ(candidate().record->state->snapshot.cell, .5); EXPECT_EQ(candidate().session, RecoverySessionState::Closed);
}
TEST_F(Recovery, DestructorAfterPublicationWithoutReceiptPreservesSnapshot)
{
    autosave(); controller->setCell(.5); Event entered, release;
    auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->phase = [&](RecoveryPhase p) { if (p == RecoveryPhase::Published) { entered.set(); release.wait(); } };
    fault(hooks); controller->autosave();
    ASSERT_TRUE(spinUntil([&] { OperationTestAccess::poll(*controller); return entered.isSet(); }));
    release.set(); restart();
    EXPECT_DOUBLE_EQ(candidate().record->state->snapshot.cell, .5); EXPECT_EQ(candidate().session, RecoverySessionState::Closed);
}
TEST_F(Recovery, ClosePreservesRecoveryAndConfirmedCloseDiscards)
{
    autosave(); const auto id = controller->project()->projectId();
    controller->closeProject();
    ASSERT_TRUE(spinUntil([&] { OperationTestAccess::poll(*controller);
        return !controller->operation().active && candidate().session == RecoverySessionState::Closed; }));
    EXPECT_FALSE(controller->project()); restore(candidate()); EXPECT_EQ(controller->project()->projectId(), id);
    controller->closeProject(true);
    ASSERT_TRUE(spinUntil([&] { OperationTestAccess::poll(*controller);
        return !controller->operation().active && candidate().session == RecoverySessionState::Rejected; }));
}
TEST_F(Recovery, FailedRejectKeepsRecoverableRecord)
{
    autosave(); restart(); const auto c = candidate(); const auto before = c.record->digest;
    auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->commit = [](QSaveFile &) { return false; }; fault(hooks);
    controller->rejectRecovery(c); ASSERT_TRUE(finish(*controller)); EXPECT_EQ(controller->operation().status, OperationStatus::Failed);
    EXPECT_EQ(candidate().record->digest, before); EXPECT_NE(candidate().session, RecoverySessionState::Rejected);
    fault({}); restore(candidate()); EXPECT_TRUE(controller->project());
}
TEST_F(Recovery, CancelledAcceptanceKeepsPreviousProjectAndRecovery)
{
    autosave(); restart(); const auto c = candidate();
    ASSERT_EQ(controller->importAscXyz({source, {8ULL << 20, 64ULL << 20, 8}}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller)); RecoveryTestAccess::timers(*controller);
    controller->setCell(.25); const auto *before = controller->project();
    RecoveryTestAccess::acceptance(*controller, [&] { controller->cancelOperation(); });
    RecoveryRequest request{c}; request.replacementConfirmed = true;
    controller->restoreRecovery(request); ASSERT_TRUE(finish(*controller));
    EXPECT_EQ(controller->operation().status, OperationStatus::Cancelled); EXPECT_EQ(controller->project(), before);
    EXPECT_DOUBLE_EQ(controller->project()->cell(), .25); EXPECT_TRUE(controller->canUndo());
    auto found = discoverRecovery(root()); ASSERT_TRUE(found); ASSERT_EQ(found.value().size(), 1);
    EXPECT_NE(found.value()[0].session, RecoverySessionState::Rejected);
}
TEST_F(Recovery, RestoreFailureKeepsExistingProjectAndUndo)
{
    autosave(); auto c = candidate(); controller->setCell(.5); const auto state = controller->project();
    RecoveryRequest request{c}; EXPECT_EQ(controller->restoreRecovery(request).outcome, CommandOutcome::Rejected);
    request.replacementConfirmed = true; controller->restoreRecovery(request); ASSERT_TRUE(finish(*controller));
    EXPECT_EQ(controller->operation().status, OperationStatus::Failed); EXPECT_EQ(controller->project(), state); EXPECT_TRUE(controller->canUndo());
}
TEST_F(Recovery, StaleCandidateCannotRejectUpdatedRecord)
{
    autosave(); const auto stale = candidate(); controller->setCell(.5); autosave(); restart();
    EXPECT_FALSE(persistence::rejectRecovery(root(), stale)); EXPECT_DOUBLE_EQ(candidate().record->state->snapshot.cell, .5);
}
TEST_F(Recovery, AutosaveAndDiscoveryDoNotOpenCacheOrSourceOrCopyDatasets)
{
    const auto path = QString::fromStdWString(controller->project()->dataset()->cachePath().wstring());
    const auto native = QDir::toNativeSeparators(path).toStdWString();
    HANDLE handle = CreateFileW(native.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE); ASSERT_TRUE(QFile::remove(source));
    controller->setCell(.125); const auto started = controller->autosave(); const auto finished = finish(*controller);
    auto found = discoverRecovery(root()); CloseHandle(handle);
    ASSERT_EQ(started.outcome, CommandOutcome::Applied); ASSERT_TRUE(finished);
    EXPECT_EQ(controller->operation().status, OperationStatus::Succeeded); ASSERT_TRUE(found); ASSERT_EQ(found.value().size(), 1);
    EXPECT_DOUBLE_EQ(found.value()[0].record->state->snapshot.cell, .125);
    RecordProperty("unsavedRecordBytes", int(bytes(recordPath()).size()));
    int caches = 0; QDirIterator it(area.path(), {"*.pc2dcache"}, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) { it.next(); ++caches; } EXPECT_EQ(caches, 1);
}

TEST_F(Recovery, CatalogRecoveryKeepsLegacyExplicitBaselineAndWorkingFiles)
{
    ASSERT_NO_FATAL_FAILURE(save());
    const auto legacyDigest = controller->savedProject()->manifestDigest;
    const auto cachePath = controller->project()->dataset()->cachePath();
    const auto cacheBytes = bytes(QString::fromStdWString(cachePath.wstring()));
    ASSERT_NO_FATAL_FAILURE(buildMap());
    ASSERT_NO_FATAL_FAILURE(buildMap());
    ASSERT_EQ(controller->densityMaps().size(), 2);
    const auto a = controller->densityMaps()[0].description;
    const auto b = controller->densityMaps()[1].description;
    ASSERT_NE(a->id, b->id);
    ASSERT_EQ(controller->selectDensityMap(b->id).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(QFile::remove(source));
    QString path;
    {
        FileGuard cache(cachePath, 0), densityA(a->path, 0), densityB(b->path, 0);
        ASSERT_TRUE(cache.valid() && densityA.valid() && densityB.valid());
        ASSERT_NO_FATAL_FAILURE(autosave());
        path = recordPath();
        EXPECT_TRUE(bytes(path).startsWith("PC2D-RECOVERY 3\n"));
        EXPECT_EQ(controller->autosave().outcome, CommandOutcome::NoChange);
        ASSERT_TRUE(controller->isDirty());
        EXPECT_EQ(controller->savedProject()->manifestDigest, legacyDigest);
        ASSERT_NO_FATAL_FAILURE(discoverProjects());
        ASSERT_EQ(controller->recoveryCandidates().size(), 1);
        const auto &active = controller->recoveryCandidates().front();
        EXPECT_EQ(active.session, RecoverySessionState::Active);
        EXPECT_EQ(active.relation, RecoveryRelation::Modified);
        ASSERT_TRUE(active.record && active.record->catalogState && active.record->catalogState->baseline);
        const auto &snapshot = *active.record->catalogState;
        EXPECT_EQ(snapshot.bindings.size(), 3);
        EXPECT_TRUE(std::holds_alternative<ProjectSnapshot>(snapshot.baseline->snapshot));
        EXPECT_EQ(snapshot.baseline->manifestDigest, legacyDigest);
    }
    restart();
    ASSERT_NO_FATAL_FAILURE(discoverProjects());
    ASSERT_EQ(controller->recoveryCandidates().size(), 1);
    const auto closed = controller->recoveryCandidates().front();
    EXPECT_EQ(closed.session, RecoverySessionState::Closed);
    ASSERT_NO_FATAL_FAILURE(restore(closed));
    EXPECT_EQ(controller->recoveryRecord()->disposition, RecoveryDisposition::Open);
    EXPECT_EQ(controller->project()->dataset()->cachePath(), cachePath);
    EXPECT_EQ(controller->pointCacheAvailability()->reads.pointPages, 0);
    ASSERT_EQ(controller->densityMaps().size(), 2);
    EXPECT_EQ(controller->densityMaps()[0].description->id, a->id);
    EXPECT_EQ(controller->densityMaps()[0].description->path, a->path);
    EXPECT_EQ(controller->densityMaps()[1].description->id, b->id);
    EXPECT_EQ(controller->densityMaps()[1].description->path, b->path);
    EXPECT_EQ(controller->activeDensityMapId(), b->id);
    EXPECT_FALSE(controller->canUndo());
    EXPECT_TRUE(controller->isDirty());
    ASSERT_TRUE(controller->savedProject());
    EXPECT_EQ(controller->savedProject()->manifestDigest, legacyDigest);
    ASSERT_EQ(controller->saveProject().outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller));
    ASSERT_EQ(controller->operation().status, OperationStatus::Succeeded);
    RecoveryTestAccess::timers(*controller);
    EXPECT_FALSE(controller->isDirty());
    EXPECT_EQ(controller->project()->dataset()->cachePath(), cachePath);
    EXPECT_EQ(bytes(QString::fromStdWString(cachePath.wstring())), cacheBytes);
    auto explicitV2 = decodeManifestV2(bytes(savedPath), RecoveryLimits{}.manifest);
    ASSERT_TRUE(explicitV2) << explicitV2.error().detail.toStdString();
    EXPECT_EQ(explicitV2.value().densityMaps.size(), 2);
    EXPECT_EQ(explicitV2.value().activeDensityMapId, b->id);
}

TEST_F(Recovery, CatalogRestorePublishesClosedLifecycleOnlyAfterOwnerPermission)
{
    ASSERT_NO_FATAL_FAILURE(buildMap());
    const auto a = controller->densityMaps().front().description->id;
    ASSERT_EQ(controller->selectDensityMap(a).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(save());
    ASSERT_NO_FATAL_FAILURE(buildMap());
    const auto b = controller->densityMaps().back().description->id;
    ASSERT_EQ(controller->selectDensityMap(b).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(autosave());
    const auto path = recordPath();
    restart();
    ASSERT_NO_FATAL_FAILURE(discoverProjects());
    ASSERT_EQ(controller->recoveryCandidates().size(), 1);
    const auto closed = controller->recoveryCandidates().front();
    ASSERT_EQ(closed.session, RecoverySessionState::Closed);
    ASSERT_TRUE(closed.record && closed.record->catalogState);
    const auto recoveryBefore = bytes(path), explicitBefore = bytes(savedPath);
    ASSERT_FALSE(recoveryBefore.isEmpty());
    ASSERT_FALSE(explicitBefore.isEmpty());
    ASSERT_EQ(controller->openProject({savedPath}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller));
    ASSERT_EQ(controller->operation().status, OperationStatus::Succeeded);
    ASSERT_EQ(controller->setCell(.5).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->setCell(.25).outcome, CommandOutcome::Applied);
    ASSERT_EQ(controller->undo().outcome, CommandOutcome::Applied);
    const auto *oldProject = controller->project();
    const auto *oldBaseline = controller->savedProjectV2();
    const auto oldBinding = controller->densityMaps().front().description;
    ASSERT_TRUE(oldBaseline && controller->isDirty() && controller->canUndo() && controller->canRedo());

    RecoveryRequest request{closed};
    request.replacementConfirmed = true;
    auto verifyRetained = [&] {
        EXPECT_EQ(bytes(path), recoveryBefore);
        EXPECT_EQ(bytes(savedPath), explicitBefore);
        EXPECT_EQ(controller->project(), oldProject);
        EXPECT_EQ(controller->savedProjectV2(), oldBaseline);
        ASSERT_EQ(controller->densityMaps().size(), 1);
        EXPECT_EQ(controller->densityMaps().front().description, oldBinding);
        EXPECT_EQ(controller->activeDensityMapId(), a);
        EXPECT_TRUE(controller->isDirty() && controller->canUndo() && controller->canRedo());
        const auto found = discoverCatalogRecovery(root());
        ASSERT_TRUE(found);
        ASSERT_EQ(found.value().size(), 1);
        EXPECT_EQ(found.value().front().session, RecoverySessionState::Closed);
        ASSERT_TRUE(found.value().front().record);
        EXPECT_EQ(found.value().front().record->digest, closed.record->digest);
    };

    RecoveryTestAccess::acceptance(*controller, [&] {
        EXPECT_EQ(bytes(path), recoveryBefore);
        EXPECT_EQ(controller->cancelOperation().outcome, CommandOutcome::Applied);
    });
    ASSERT_EQ(controller->restoreRecovery(request).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller));
    EXPECT_EQ(controller->operation().status, OperationStatus::Cancelled);
    ASSERT_NO_FATAL_FAILURE(verifyRetained());

    {
        std::optional<FileGuard> blocker;
        RecoveryTestAccess::acceptance(*controller, [&] {
            blocker.emplace(std::filesystem::path(path.toStdWString()), FILE_SHARE_READ);
            EXPECT_TRUE(blocker->valid());
        });
        ASSERT_EQ(controller->restoreRecovery(request).outcome, CommandOutcome::Applied);
        ASSERT_TRUE(finish(*controller));
        EXPECT_EQ(controller->operation().decision, PublicationDecision::Accept);
        EXPECT_EQ(controller->operation().status, OperationStatus::Failed);
        ASSERT_TRUE(controller->operation().failure && controller->operation().failure->recoveryError);
        EXPECT_EQ(controller->operation().failure->recoveryError->code, ErrorCode::FileIO);
    }
    ASSERT_NO_FATAL_FAILURE(verifyRetained());

    RecoveryTestAccess::acceptance(*controller, {});
    ASSERT_EQ(controller->restoreRecovery(request).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller));
    ASSERT_EQ(controller->operation().status, OperationStatus::Succeeded);
    ASSERT_TRUE(controller->recoveryRecord());
    EXPECT_EQ(controller->recoveryRecord()->disposition, RecoveryDisposition::Open);
    EXPECT_NE(controller->recoveryRecord()->digest, closed.record->digest);
    ASSERT_EQ(controller->densityMaps().size(), 2);
    EXPECT_EQ(controller->densityMaps()[0].description->id, a);
    EXPECT_EQ(controller->densityMaps()[1].description->id, b);
    EXPECT_EQ(controller->activeDensityMapId(), b);
    EXPECT_FALSE(controller->canUndo() || controller->canRedo());
    EXPECT_EQ(bytes(savedPath), explicitBefore);
}

TEST_F(Recovery, CatalogRestoreWithoutReceiptSurvivesDiscardShutdownAndDestruction)
{
    ASSERT_EQ(controller->setCell(.125).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(buildMap());
    ASSERT_EQ(controller->densityMaps().size(), 1);
    const auto selected = controller->densityMaps().front().description;
    ASSERT_EQ(controller->selectDensityMap(selected->id).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(autosave());
    ASSERT_TRUE(controller->recoveryRecord());
    const auto incomingPath = recordPath();
    const auto incomingCache = controller->project()->dataset()->cachePath();
    const auto incomingProjectId = controller->project()->projectId();
    restart();
    ASSERT_NO_FATAL_FAILURE(discoverProjects());
    ASSERT_EQ(controller->recoveryCandidates().size(), 1);
    const auto incoming = controller->recoveryCandidates().front();
    ASSERT_EQ(incoming.session, RecoverySessionState::Closed);
    ASSERT_TRUE(incoming.record && incoming.record->catalogState);
    const auto closedBytes = bytes(incomingPath);
    ASSERT_FALSE(closedBytes.isEmpty());

    ASSERT_EQ(controller->importAscXyz({source, {8ULL << 20, 64ULL << 20, 8}}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller));
    ASSERT_EQ(controller->operation().status, OperationStatus::Succeeded);
    RecoveryTestAccess::timers(*controller);
    ASSERT_EQ(controller->setCell(.5).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(autosave());
    ASSERT_TRUE(controller->recoveryRecord());
    const auto visibleId = controller->recoveryRecord()->sessionId;
    ASSERT_NE(visibleId, incoming.sessionId);
    const auto *visible = controller->project();

    auto published = std::make_shared<Event>();
    auto proceed = std::make_shared<Event>();
    const auto unblock = qScopeGuard([&] { proceed->set(); });
    OperationRunnerTestAccess::configure(OperationTestAccess::runner(*controller), {}, false, {},
        [published, proceed](PublicationDecision) { published->set(); proceed->wait(); });
    RecoveryRequest request{incoming};
    request.replacementConfirmed = true;
    ASSERT_EQ(controller->restoreRecovery(std::move(request)).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(spinUntil([&] { OperationTestAccess::poll(*controller); return published->isSet(); }));
    ASSERT_EQ(controller->operation().decision, PublicationDecision::Accept);
    ASSERT_TRUE(controller->operation().active);
    EXPECT_EQ(controller->project(), visible);
    const auto openBytes = bytes(incomingPath);
    ASSERT_FALSE(openBytes.isEmpty());
    ASSERT_NE(openBytes, closedBytes);
    auto duringCommit = discoverCatalogRecovery(root());
    ASSERT_TRUE(duringCommit);
    const auto pending = std::ranges::find(duringCommit.value(), incoming.sessionId, &RecoveryCandidate::sessionId);
    ASSERT_NE(pending, duringCommit.value().end());
    ASSERT_TRUE(pending->record);
    EXPECT_EQ(pending->record->disposition, RecoveryDisposition::Open);

    ASSERT_EQ(controller->requestShutdown(true).outcome, CommandOutcome::Applied);
    EXPECT_EQ(controller->shutdownState(), ShutdownState::Closing);
    EXPECT_EQ(controller->project(), visible);
    // Destroy before polling the Restore receipt after native completion.
    proceed->set();
    restart();

    ASSERT_NO_FATAL_FAILURE(discoverProjects());
    const auto found = controller->recoveryCandidates();
    ASSERT_EQ(found.size(), 2);
    const auto rejected = std::ranges::find(found, visibleId, &RecoveryCandidate::sessionId);
    const auto interrupted = std::ranges::find(found, incoming.sessionId, &RecoveryCandidate::sessionId);
    ASSERT_NE(rejected, found.end());
    ASSERT_NE(interrupted, found.end());
    EXPECT_EQ(rejected->session, RecoverySessionState::Rejected);
    EXPECT_EQ(interrupted->session, RecoverySessionState::Interrupted);
    EXPECT_EQ(bytes(incomingPath), openBytes);
    ASSERT_NO_FATAL_FAILURE(restore(*interrupted));
    EXPECT_EQ(controller->project()->projectId(), incomingProjectId);
    EXPECT_DOUBLE_EQ(controller->project()->cell(), .125);
    EXPECT_EQ(controller->project()->dataset()->cachePath(), incomingCache);
    EXPECT_EQ(controller->activeDensityMapId(), selected->id);
    ASSERT_EQ(controller->densityMaps().size(), 1);
    EXPECT_EQ(controller->densityMaps().front().description->path, selected->path);
}

TEST_F(Recovery, CatalogStickySaveAsRetainsOldRecordThroughCommitFailure)
{
    ASSERT_NO_FATAL_FAILURE(buildMap());
    ASSERT_NO_FATAL_FAILURE(save());
    ASSERT_NO_FATAL_FAILURE(buildMap());
    const auto active = controller->densityMaps().back().description->id;
    ASSERT_EQ(controller->selectDensityMap(active).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(autosave());
    const auto path = recordPath();
    restart();
    ProjectController other(area.path() + QStringLiteral("/other"));
    suppressAutosave(other);
    ASSERT_NO_FATAL_FAILURE(completeOperation(other, other.openProject({savedPath}), OperationKind::Open));
    ASSERT_EQ(other.setCell(.25).outcome, CommandOutcome::Applied);
    ASSERT_NO_FATAL_FAILURE(completeOperation(other, other.saveProject(), OperationKind::Save));
    const auto independent = bytes(savedPath);
    ASSERT_FALSE(independent.isEmpty());
    ASSERT_NO_FATAL_FAILURE(discoverProjects());
    ASSERT_EQ(controller->recoveryCandidates().size(), 1);
    EXPECT_EQ(controller->recoveryCandidates().front().relation, RecoveryRelation::Conflict);
    ASSERT_NO_FATAL_FAILURE(restore(controller->recoveryCandidates().front()));
    ASSERT_TRUE(controller->recoveryRequiresSaveAs());
    EXPECT_FALSE(controller->savedProject());
    EXPECT_EQ(controller->activeDensityMapId(), active);
    EXPECT_EQ(controller->saveProject().outcome, CommandOutcome::Rejected);
    const auto originalSticky = bytes(path);
    ASSERT_FALSE(originalSticky.isEmpty());
    const auto target = area.path() + QStringLiteral("/new explicit/копия.pc2dproj");
    ASSERT_NO_FATAL_FAILURE(completeOperation(*controller, controller->saveProjectAs({target}), OperationKind::Save));
    EXPECT_FALSE(controller->recoveryRequiresSaveAs());
    EXPECT_FALSE(controller->isDirty());
    ASSERT_TRUE(controller->savedProject());
    const auto exactTarget = bytes(target);
    ASSERT_FALSE(exactTarget.isEmpty());
    const auto targetDigest = QCryptographicHash::hash(exactTarget, QCryptographicHash::Sha256);
    EXPECT_EQ(controller->savedProject()->manifestPath, target);
    EXPECT_EQ(controller->savedProject()->manifestDigest, targetDigest);
    ASSERT_TRUE(controller->recoveryRecord());
    EXPECT_TRUE(controller->recoveryRecord()->requiresSaveAs);
    EXPECT_EQ(bytes(path), originalSticky);
    EXPECT_EQ(bytes(savedPath), independent);
    ASSERT_EQ(controller->setCell(.5).outcome, CommandOutcome::Applied);
    {
        FileGuard locked(std::filesystem::path(path.toStdWString()), FILE_SHARE_READ);
        ASSERT_TRUE(locked.valid());
        ASSERT_NO_FATAL_FAILURE(completeOperation(*controller, controller->autosave(), OperationKind::Autosave,
            OperationStatus::Failed));
        const auto &operation = controller->operation();
        EXPECT_EQ(operation.decision, PublicationDecision::Accept);
        ASSERT_TRUE(operation.failure && operation.failure->recoveryError);
        EXPECT_EQ(operation.failure->reason, FailureReason::RecoveryFailed);
        EXPECT_EQ(operation.failure->phase, OperationPhase::Finalizing);
        EXPECT_EQ(operation.failure->recoveryError->code, ErrorCode::FileIO);
    }
    ASSERT_TRUE(controller->recoveryRecord() && controller->recoveryRecord()->requiresSaveAs);
    EXPECT_EQ(bytes(path), originalSticky);
    EXPECT_EQ(bytes(target), exactTarget);
    EXPECT_EQ(bytes(savedPath), independent);
    ASSERT_NO_FATAL_FAILURE(autosave());
    const auto *record = controller->recoveryRecord();
    ASSERT_TRUE(record && record->catalogState && record->catalogState->baseline);
    EXPECT_FALSE(record->requiresSaveAs);
    EXPECT_NE(bytes(path), originalSticky);
    EXPECT_EQ(record->catalogState->baseline->manifestDigest, targetDigest);
    EXPECT_EQ(record->catalogState->baseline->manifestPath, target);
    EXPECT_DOUBLE_EQ(recoveryBaseSnapshot(record->catalogState->snapshot).cell, .5);
    EXPECT_TRUE(controller->isDirty());
    EXPECT_TRUE(controller->canUndo());
    restart();
    ASSERT_NO_FATAL_FAILURE(discoverProjects());
    ASSERT_EQ(controller->recoveryCandidates().size(), 1);
    ASSERT_NO_FATAL_FAILURE(restore(controller->recoveryCandidates().front()));
    EXPECT_FALSE(controller->recoveryRequiresSaveAs());
    EXPECT_TRUE(controller->isDirty());
    EXPECT_EQ(controller->activeDensityMapId(), active);
    ASSERT_NO_FATAL_FAILURE(completeOperation(*controller, controller->saveProject(), OperationKind::Save));
    EXPECT_FALSE(controller->isDirty());
    EXPECT_EQ(bytes(savedPath), independent);
}

TEST_F(Recovery, CatalogRestoreKeepsIndependentBindingsWhenOneMapIsCorrupt)
{
    ASSERT_NO_FATAL_FAILURE(buildMap());
    ASSERT_NO_FATAL_FAILURE(save());
    ASSERT_NO_FATAL_FAILURE(buildMap());
    ASSERT_EQ(controller->densityMaps().size(), 2);
    const auto a = controller->densityMaps()[0].description;
    const auto b = controller->densityMaps()[1].description;
    ASSERT_EQ(controller->selectDensityMap(b->id).outcome, CommandOutcome::Applied);
    const auto explicitCache = controller->project()->dataset()->cachePath();
    ASSERT_NE(a->path.parent_path(), b->path.parent_path());
    ASSERT_NO_FATAL_FAILURE(autosave());
    const auto recordFile = recordPath();
    restart();
    const auto workingRoot = area.path() + QStringLiteral("/independent C1");
    ASSERT_TRUE(QDir().mkpath(workingRoot));
    const auto cacheLeaf = QString::fromStdWString(explicitCache.filename().wstring());
    const auto workingCache = QDir(workingRoot).filePath(cacheLeaf);
    ASSERT_TRUE(QFile::copy(QString::fromStdWString(explicitCache.wstring()), workingCache));
    const auto workingMapRoot = area.path() + QStringLiteral("/independent D A");
    ASSERT_TRUE(QDir().mkpath(workingMapRoot));
    const auto aLeaf = QString::fromStdWString(a->path.filename().wstring());
    const auto explicitA = QString::fromStdWString(a->path.wstring());
    const auto workingA = QDir(workingMapRoot).filePath(aLeaf);
    ASSERT_TRUE(QFile::copy(explicitA, workingA));
    const auto aBytes = bytes(workingA);
    const auto cacheBytes = bytes(workingCache);
    ASSERT_FALSE(aBytes.isEmpty());
    ASSERT_FALSE(cacheBytes.isEmpty());
    ASSERT_NO_FATAL_FAILURE(discoverProjects());
    ASSERT_EQ(controller->recoveryCandidates().size(), 1);
    {
        auto record = *controller->recoveryCandidates().front().record;
        ASSERT_TRUE(record.catalogState);
        auto state = std::make_shared<RecoveryStateV3>(*record.catalogState);
        const auto binding = std::ranges::find_if(state->bindings, [](const auto &item) {
            return std::holds_alternative<cache::CacheId>(item.id);
        });
        ASSERT_NE(binding, state->bindings.end());
        binding->root = workingRoot;
        binding->relativePath = cacheLeaf;
        const auto firstMap = std::ranges::find_if(state->bindings, [&](const auto &item) {
            const auto *id = std::get_if<DensityMapId>(&item.id);
            return id && *id == a->id;
        });
        ASSERT_NE(firstMap, state->bindings.end());
        firstMap->root = workingMapRoot;
        firstMap->relativePath = aLeaf;
        record.catalogState = std::move(state);
        auto rebound = RecoveryTransaction::prepare(root(), std::move(record), {}, {});
        ASSERT_TRUE(rebound) << rebound.error().detail.toStdString();
        ASSERT_TRUE(rebound.value()->commit().published);
    }
    const auto badPath = QString::fromStdWString(b->path.wstring());
    const auto original = bytes(badPath);
    ASSERT_FALSE(original.isEmpty());
    auto invalid = original;
    invalid[0] = '!';
    ASSERT_NO_FATAL_FAILURE(write(badPath, invalid));
    ASSERT_NO_FATAL_FAILURE(discoverProjects());
    ASSERT_EQ(controller->recoveryCandidates().size(), 1);
    const auto closed = controller->recoveryCandidates().front();
    EXPECT_EQ(closed.session, RecoverySessionState::Closed);
    ASSERT_TRUE(closed.record && closed.record->catalogState && closed.record->catalogState->baseline);
    EXPECT_TRUE(std::holds_alternative<ProjectSnapshotV2>(closed.record->catalogState->baseline->snapshot));

    const auto closedBytes = bytes(recordFile);
    ASSERT_FALSE(closedBytes.isEmpty());
    RecoveryTestAccess::acceptance(*controller, [&] { controller->cancelOperation(); });
    ASSERT_EQ(controller->restoreRecovery({closed}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller));
    EXPECT_EQ(controller->operation().status, OperationStatus::Cancelled);
    EXPECT_FALSE(controller->project());
    RecoveryTestAccess::acceptance(*controller, {});
    ASSERT_NO_FATAL_FAILURE(discoverProjects());
    ASSERT_EQ(controller->recoveryCandidates().size(), 1);
    const auto retry = controller->recoveryCandidates().front();
    ASSERT_TRUE(retry.record && retry.record->catalogState);
    EXPECT_EQ(retry.session, RecoverySessionState::Closed);
    EXPECT_EQ(retry.record->digest, closed.record->digest);
    EXPECT_EQ(bytes(recordFile), closedBytes);
    EXPECT_TRUE(matchesRecoveryPublication(*closed.record->catalogState, *retry.record->catalogState));
    ASSERT_NO_FATAL_FAILURE(restore(retry));
    ASSERT_TRUE(controller->recoveryRecord());
    EXPECT_EQ(controller->recoveryRecord()->disposition, RecoveryDisposition::Open);
    EXPECT_NE(controller->recoveryRecord()->digest, closed.record->digest);
    ASSERT_EQ(controller->densityMaps().size(), 2);
    EXPECT_EQ(controller->activeDensityMapId(), b->id);
    EXPECT_EQ(controller->project()->dataset()->cachePath(), std::filesystem::path(workingCache.toStdWString()));
    ASSERT_TRUE(controller->savedProject());
    EXPECT_EQ(controller->savedProject()->content.cachePath(), explicitCache);
    EXPECT_EQ(controller->densityMaps()[0].description->path, std::filesystem::path(workingA.toStdWString()));
    EXPECT_EQ(controller->densityMaps()[1].description->path, b->path);
    ASSERT_TRUE(controller->densityAvailability(a->id));
    ASSERT_TRUE(controller->densityAvailability(b->id));
    EXPECT_EQ(controller->densityAvailability(a->id)->access, CacheAccess::AvailableLimited);
    EXPECT_NE(controller->densityAvailability(b->id)->access, CacheAccess::AvailableLimited);
    EXPECT_EQ(controller->pointCacheAvailability()->reads.pointPages, 0);
    ASSERT_NO_FATAL_FAILURE(write(badPath, original));
    ASSERT_EQ(controller->recheckPointCache().outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller));
    ASSERT_EQ(controller->operation().status, OperationStatus::Succeeded);
    EXPECT_EQ(controller->densityAvailability(b->id)->access, CacheAccess::AvailableLimited);
    EXPECT_EQ(controller->activeDensityMapId(), b->id);
    EXPECT_TRUE(controller->isDirty());

    ASSERT_EQ(controller->saveProject().outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(*controller));
    ASSERT_EQ(controller->operation().status, OperationStatus::Succeeded);
    RecoveryTestAccess::timers(*controller);
    ASSERT_TRUE(controller->operation().saveV2Metrics);
    EXPECT_EQ(controller->operation().saveV2Metrics->pointCache.copies, 0u);
    EXPECT_EQ(controller->operation().saveV2Metrics->density.copies, 1u);
    EXPECT_FALSE(controller->isDirty());
    EXPECT_EQ(controller->activeDensityMapId(), b->id);
    EXPECT_EQ(controller->project()->dataset()->cachePath(), explicitCache);
    EXPECT_EQ(controller->densityMaps()[0].description->path, a->path);
    EXPECT_NE(controller->densityMaps()[1].description->path, b->path);
    EXPECT_EQ(bytes(QString::fromStdWString(controller->densityMaps()[1].description->path.wstring())), original);
    EXPECT_EQ(bytes(explicitA), aBytes);
    EXPECT_EQ(bytes(workingA), aBytes);
    EXPECT_EQ(bytes(QString::fromStdWString(explicitCache.wstring())), cacheBytes);
    EXPECT_EQ(bytes(workingCache), cacheBytes);

    ASSERT_EQ(controller->closeProject(true).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(spinUntil([&] { OperationTestAccess::poll(*controller); return RecoveryTestAccess::settled(*controller); }));
    ASSERT_NO_FATAL_FAILURE(discoverProjects());
    ASSERT_EQ(controller->recoveryCandidates().size(), 1);
    EXPECT_EQ(controller->recoveryCandidates().front().session, RecoverySessionState::Rejected);
    EXPECT_TRUE(bytes(recordFile).startsWith("PC2D-RECOVERY 3\n"));
    EXPECT_EQ(bytes(badPath), original);
}

class RecoveryInvalid : public Recovery, public testing::WithParamInterface<int> {};
TEST_P(RecoveryInvalid, InvalidRecordsAreReportedWithoutMutation)
{
    autosave(); const auto path = recordPath(); auto content = bytes(path); restart();
    auto parts = content.split('\n');
    if (GetParam() == 0) { content.chop(20); }
    else if (GetParam() == 1) { parts[0] = "PC2D-RECOVERY 99"; }
    else if (GetParam() == 2) { parts[4] = QByteArray("../escape.pc2dcache").toBase64(); }
    else if (GetParam() == 3) { parts[3] = QByteArray("D:/root/../escape").toBase64(); }
    else if (GetParam() == 4) { parts[4] = QByteArray("datasets/CON.pc2dcache").toBase64(); }
    else if (GetParam() == 5) { parts[5] = QByteArray("{}").toBase64(); }
    else if (GetParam() == 6) { parts[8] = "bad"; parts[6] = QByteArray("D:/project.pc2dproj").toBase64(); }
    else { parts[9] = GetParam() == 7 ? "2" : "1"; } // invalid flag / absent conflict provenance
    if (GetParam() != 0) {
        parts.removeLast(); parts.removeLast();
        content = parts.join('\n') + '\n';
        content += QCryptographicHash::hash(content, QCryptographicHash::Sha256).toHex() + '\n';
    }
    write(path, content); const auto c = candidate(); EXPECT_EQ(c.session, RecoverySessionState::Invalid); EXPECT_TRUE(c.error);
    EXPECT_EQ(bytes(path), content); EXPECT_FALSE(controller->project());
}
INSTANTIATE_TEST_SUITE_P(SchemaAndPaths, RecoveryInvalid, testing::Range(0, 9));
TEST_F(Recovery, DiscoveryResourceBudgetsAreEnforced)
{
    autosave(); RecoveryLimits limits; limits.maxRecords = 0; EXPECT_FALSE(discoverRecovery(root(), limits));
    limits = {}; limits.maxRecordBytes = 32; auto found = discoverRecovery(root(), limits);
    ASSERT_TRUE(found); ASSERT_EQ(found.value().size(), 1); EXPECT_EQ(found.value()[0].error->code, ErrorCode::ResourceExhausted);
    limits = {}; limits.maxDiscoveryBytes = 1; EXPECT_FALSE(discoverRecovery(root(), limits));
    EXPECT_FALSE(discoverRecovery(root(), {}, [](void *) noexcept { return true; }));
    auto invalid = *controller->recoveryRecord();
    auto state = std::make_shared<SavedProject>(*invalid.state); state->content.location.reset(); invalid.state = state;
    EXPECT_FALSE(RecoveryTransaction::prepare(root(), invalid, RecoveryTestAccess::lease(*controller), {}));
}

class RecoveryCrash : public testing::TestWithParam<QString> {};
TEST_P(RecoveryCrash, ProcessTerminationPreservesOnlyCompletePublishedSnapshot)
{
    QTemporaryDir area; ASSERT_TRUE(area.isValid()); const auto marker = area.path() + "/ready";
    QProcess child; child.start(QStringLiteral(RECOVERY_CRASH_PROBE_EXE), {area.path(), GetParam(), marker});
    ASSERT_TRUE(child.waitForStarted());
    ASSERT_TRUE(spinUntil([&] { return QFile::exists(marker) || child.state() == QProcess::NotRunning; }));
    ASSERT_TRUE(QFile::exists(marker)) << child.readAllStandardError().constData();
    const auto root = area.path() + "/imports/recovery";
    const bool catalog = GetParam().startsWith(QStringLiteral("catalog-"));
    auto live = discoverProjectRecovery(root); ASSERT_TRUE(live); ASSERT_EQ(live.value().size(), 1);
    EXPECT_EQ(live.value()[0].session, RecoverySessionState::Active);
    ProjectController controller(area.path() + "/imports");
    ASSERT_EQ(controller.restoreRecovery({live.value()[0]}).outcome, CommandOutcome::Applied);
    ASSERT_TRUE(finish(controller));
    EXPECT_EQ(controller.operation().status, OperationStatus::Failed);
    child.kill(); ASSERT_TRUE(child.waitForFinished(10000));
    auto found = discoverProjectRecovery(root); ASSERT_TRUE(found); ASSERT_EQ(found.value().size(), 1);
    EXPECT_EQ(found.value()[0].session, RecoverySessionState::Interrupted);
    controller.restoreRecovery({found.value()[0]}); ASSERT_TRUE(finish(controller));
    ASSERT_EQ(controller.operation().status, OperationStatus::Succeeded);
    EXPECT_DOUBLE_EQ(controller.project()->cell(), GetParam().endsWith(QStringLiteral("published")) ? .125 : 1);
    EXPECT_EQ(controller.pointCacheAvailability()->access, CacheAccess::AvailableLimited);
    EXPECT_EQ(controller.pointCacheAvailability()->reads.pointPages, 0);
    if (catalog) {
        ASSERT_TRUE(controller.recoveryRecord()->catalogState);
        ASSERT_EQ(controller.densityMaps().size(), 2);
        EXPECT_EQ(controller.activeDensityMapId(), controller.densityMaps().back().description->id);
    }
}
INSTANTIATE_TEST_SUITE_P(Phases, RecoveryCrash, testing::Values(QStringLiteral("before"), QStringLiteral("write"),
    QStringLiteral("published"), QStringLiteral("active"), QStringLiteral("catalog-before"),
    QStringLiteral("catalog-write"), QStringLiteral("catalog-published")));
TEST(RecoveryCrash, CrashAfterAcceptBeforeNextSnapshotRetainsSourceRecordAndDatasets)
{
    QTemporaryDir area; ASSERT_TRUE(area.isValid()); const auto marker = area.path() + "/ready";
    auto run = [&](const QString &mode) {
        QProcess child; child.start(QStringLiteral(RECOVERY_CRASH_PROBE_EXE), {area.path(), mode, marker});
        EXPECT_TRUE(child.waitForStarted());
        EXPECT_TRUE(spinUntil([&] { return QFile::exists(marker) || child.state() == QProcess::NotRunning; }));
        EXPECT_TRUE(QFile::exists(marker)); child.kill(); EXPECT_TRUE(child.waitForFinished(10000)); QFile::remove(marker);
    };
    run(QStringLiteral("published")); auto before = discoverRecovery(area.path() + "/imports/recovery");
    ASSERT_TRUE(before); ASSERT_EQ(before.value().size(), 1); const auto digest = before.value()[0].record->digest;
    run(QStringLiteral("restore")); auto after = discoverRecovery(area.path() + "/imports/recovery");
    ASSERT_TRUE(after); ASSERT_EQ(after.value().size(), 1); EXPECT_EQ(after.value()[0].record->digest, digest);
    ProjectController controller(area.path() + "/imports"); controller.restoreRecovery({after.value()[0]}); ASSERT_TRUE(finish(controller));
    ASSERT_EQ(controller.operation().status, OperationStatus::Succeeded); EXPECT_DOUBLE_EQ(controller.project()->cell(), .125);
    EXPECT_EQ(controller.pointCacheAvailability()->access, CacheAccess::AvailableLimited);
}
TEST(RecoveryCrash, CrashBeforeFirstPublicationNeverExposesAnIncompleteRecord)
{
    QTemporaryDir area; ASSERT_TRUE(area.isValid()); const auto marker = area.path() + "/ready";
    QProcess child; child.start(QStringLiteral(RECOVERY_CRASH_PROBE_EXE), {area.path(), QStringLiteral("first"), marker});
    ASSERT_TRUE(child.waitForStarted());
    ASSERT_TRUE(spinUntil([&] { return QFile::exists(marker) || child.state() == QProcess::NotRunning; }));
    ASSERT_TRUE(QFile::exists(marker)); child.kill(); ASSERT_TRUE(child.waitForFinished(10000));
    auto found = discoverRecovery(area.path() + "/imports/recovery"); ASSERT_TRUE(found); EXPECT_TRUE(found.value().empty());
    QDirIterator files(area.path() + "/imports", {"*.pc2dcache"}, QDir::Files, QDirIterator::Subdirectories);
    ASSERT_TRUE(files.hasNext()); const auto cachePath = files.next(); EXPECT_FALSE(files.hasNext());
    auto reader = cache::CacheReader::open(cachePath, {1ULL << 20, 0, 2}); ASSERT_TRUE(reader);
    EXPECT_EQ(reader.value()->metadata().pointCount, 2); EXPECT_EQ(reader.value()->statistics().pointPages, 0);
}
TEST_F(Recovery, CrashAfterAcceptingClosedRecoveryIsDetectedAndPreservesSource)
{
    controller->setCell(.125); autosave(); restart(); ASSERT_EQ(candidate().session, RecoverySessionState::Closed);
    const auto marker = area.path() + "/ready";
    QProcess child; child.start(QStringLiteral(RECOVERY_CRASH_PROBE_EXE), {area.path(), QStringLiteral("restore"), marker});
    ASSERT_TRUE(child.waitForStarted());
    ASSERT_TRUE(spinUntil([&] { return QFile::exists(marker) || child.state() == QProcess::NotRunning; }));
    ASSERT_TRUE(QFile::exists(marker)); EXPECT_EQ(candidate().session, RecoverySessionState::Active);
    child.kill(); ASSERT_TRUE(child.waitForFinished(10000)); EXPECT_EQ(candidate().session, RecoverySessionState::Interrupted);
    restore(candidate()); EXPECT_DOUBLE_EQ(controller->project()->cell(), .125);
}
} // namespace
