#include "ui/project_view_model.h"
#include "ui/application_shutdown.h"
#include "operation_test_support.h"
#include "recovery_test_access.h"
#include "save_test_access.h"

#include <QDir>
#include <QCryptographicHash>
#include <QFile>
#include <QProcess>
#include <QQuickWindow>
#include <QQuickItem>
#include <QQmlApplicationEngine>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <algorithm>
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

class RecoveryGui : public testing::Test {
protected:
    QTemporaryDir area;
    QString storage = area.filePath("imports");
    ProjectController controller{storage};
    ProjectViewModel model{controller};
    QQmlApplicationEngine engine;
    QQuickWindow *window = nullptr;
    std::vector<QString> warnings;

    void settle(ProjectController &owner)
    {
        ASSERT_TRUE(spinUntil([&] {
            OperationTestAccess::poll(owner);
            return RecoveryTestAccess::settled(owner);
        }));
        RecoveryTestAccess::timers(owner);
    }
    void idle()
    {
        ASSERT_TRUE(spinUntil([&] {
            OperationTestAccess::poll(controller);
            return RecoveryTestAccess::settled(controller)
                && (!model.workflowPending() || !model.workflowPrompt().isEmpty());
        }));
        RecoveryTestAccess::timers(controller);
        QCoreApplication::processEvents();
    }
    void load()
    {
        ASSERT_TRUE(area.isValid());
        QQmlEngine::setObjectOwnership(&model, QQmlEngine::CppOwnership);
        QObject::connect(&engine, &QQmlEngine::warnings, &engine, [this](const QList<QQmlError> &errors) {
            for (const auto &error : errors) warnings.push_back(error.toString());
        });
        engine.setInitialProperties({{"project", QVariant::fromValue(&model)}, {"fileDialogEnabled", false}});
        engine.loadFromModule("CADContour2D", "Main");
        ASSERT_EQ(engine.rootObjects().size(), 1);
        window = qobject_cast<QQuickWindow *>(engine.rootObjects().front()); ASSERT_TRUE(window);
        ASSERT_TRUE(spinUntil([&] { return model.hasProject() || model.selectingFile() || model.workflowPrompt() == "recovery"; }));
        idle();
    }
    void TearDown() override
    {
        controller.cancelOperation(); settle(controller);
        for (const auto &warning : warnings) ADD_FAILURE() << warning.toStdString();
    }
    QString source(const char *name = "source.xyz")
    { const auto path = area.filePath(name); write(path, "1 2 0\n3 4 0\n"); return path; }
    void import(ProjectController &owner, const QString &path)
    {
        ASSERT_EQ(owner.importAscXyz({path, {8ULL << 20, 64ULL << 20, 8}, bool(owner.project())}).outcome, CommandOutcome::Applied);
        settle(owner); ASSERT_TRUE(owner.project());
    }
    void autosave(ProjectController &owner)
    {
        // An immediate post-Save tick may already have published this exact content.
        const auto result = owner.autosave();
        ASSERT_NE(result.outcome, CommandOutcome::Rejected);
        settle(owner); ASSERT_TRUE(owner.recoveryRecord());
        EXPECT_TRUE(matchesSavedContent(*owner.project(), *owner.recoveryRecord()->state));
    }
    RecoveryCandidate seed(double cell = .125, bool saved = false)
    {
        ProjectController producer(storage);
        import(producer, source());
        if (saved) {
            EXPECT_EQ(producer.saveProject({area.filePath("saved/project.pc2dproj")}).outcome, CommandOutcome::Applied);
            settle(producer); EXPECT_TRUE(producer.savedProject());
        }
        EXPECT_NE(producer.setCell(cell).outcome, CommandOutcome::Rejected); autosave(producer);
        const auto id = producer.recoveryRecord()->sessionId;
        auto found = discoverRecovery(RecoveryTestAccess::root(producer)); EXPECT_TRUE(found);
        if (found) for (const auto &candidate : found.value()) if (candidate.sessionId == id) return candidate;
        ADD_FAILURE() << "seed candidate missing"; return {};
    }
    QString recordPath(const RecoveryCandidate &c)
    { return QDir(RecoveryTestAccess::root(controller)).filePath(recoveryFileName(c.sessionId)); }
    QObject *control(const char *name)
    {
        const auto target = QString::fromLatin1(name);
        auto *object = window->findChild<QObject *>(target);
        const auto visual = [&](auto &&self, QQuickItem *item) -> QObject * {
            if (item->objectName() == target) return item;
            for (auto *child : item->childItems()) if (auto *found = self(self, child)) return found;
            return nullptr;
        };
        if (!object) object = visual(visual, window->contentItem());
        EXPECT_TRUE(object) << name; return object;
    }
    void invoke(const char *name, const char *method)
    { ASSERT_TRUE(QMetaObject::invokeMethod(control(name), method, Qt::DirectConnection)); }
    void click(const char *name) { invoke(name, "clicked"); }
    void answer(const char *value) { model.answerWorkflow(model.workflowToken(), QString::fromLatin1(value)); }
    void choose(const QString &path)
    {
        ASSERT_TRUE(control("projectFileDialog")->setProperty("selectedFile", QUrl::fromLocalFile(path)));
        invoke("projectFileDialog", "accepted"); idle();
    }
    void select(const RecoveryCandidate &candidate, const char *action = "restore")
    { model.chooseRecovery(model.workflowToken(), candidate.sessionId.toString(QUuid::WithoutBraces), QString::fromLatin1(action)); }
    QVariantMap row(const RecoveryCandidate &candidate)
    {
        for (const auto &value : model.recoveryCandidates()) {
            auto result = value.toMap();
            if (result["sessionId"].toString() == candidate.sessionId.toString(QUuid::WithoutBraces)) return result;
        }
        ADD_FAILURE() << "missing row"; return {};
    }
    void rediscover()
    { answer("refresh"); idle(); ASSERT_EQ(model.workflowPrompt(), "recovery"); }
};

TEST_F(RecoveryGui, EmptyStartupOffersImportOnlyAfterMetadataDiscovery)
{
    load(); EXPECT_TRUE(model.selectingFile()); EXPECT_FALSE(model.workflowPending());
    EXPECT_EQ(controller.operation().kind, OperationKind::DiscoverRecovery);
    EXPECT_EQ(controller.operation().status, OperationStatus::Succeeded);
    EXPECT_FALSE(control("recoveryDialog")->property("visible").toBool());
    invoke("importFileDialog", "rejected"); model.offerStartupImport();
    EXPECT_FALSE(model.selectingFile()); EXPECT_FALSE(model.hasProject());
}

class DeferredRecovery : public RecoveryGui, public testing::WithParamInterface<int> {};
TEST_P(DeferredRecovery, CloseEscapeAndLaterNeverRejectAndMenuCanRestore)
{
    const auto candidate = seed(); const auto before = bytes(recordPath(candidate)); load();
    ASSERT_EQ(model.workflowPrompt(), "recovery"); EXPECT_FALSE(model.selectingFile());
    EXPECT_TRUE(control("recoveryDialog")->property("visible").toBool());
    EXPECT_TRUE(control("importFileDialog")->property("requestToken").toString().isEmpty());
    if (GetParam() == 0) click("deferRecoveryButton");
    else if (GetParam() == 1) invoke("recoveryDialog", "close");
    else answer("cancel"); // same tokenized Escape/closed cancellation contract
    ASSERT_TRUE(spinUntil([&] { return model.selectingFile(); }));
    EXPECT_EQ(bytes(recordPath(candidate)), before);
    invoke("importFileDialog", "rejected"); invoke("recoveryAction", "triggered"); idle();
    EXPECT_TRUE(row(candidate)["eligible"].toBool());
    click("restoreRecoveryButton0"); idle();
    ASSERT_TRUE(model.hasProject()); EXPECT_DOUBLE_EQ(model.cell(), .125);
    EXPECT_EQ(model.cellDraft(), "0.125"); EXPECT_TRUE(model.dirty()); EXPECT_TRUE(model.projectPath().isEmpty());
    EXPECT_FALSE(model.canUndo()); EXPECT_FALSE(model.canRedo()); EXPECT_TRUE(model.cacheAvailable());
    EXPECT_EQ(controller.pointCacheAvailability()->reads.readBytes, 73728);
    EXPECT_EQ(controller.pointCacheAvailability()->reads.pointPages, 0);
    EXPECT_FALSE(model.selectingFile()); EXPECT_FALSE(model.workflowPending());
    EXPECT_TRUE(model.fileMessage().contains(QStringLiteral("восстановлен")));
    EXPECT_EQ(controller.project()->dataset()->cachePath(), candidate.record->state->content.cachePath());
}
INSTANTIATE_TEST_SUITE_P(DeferredDecisions, DeferredRecovery, testing::Range(0, 3));

TEST_F(RecoveryGui, MultipleCandidatesRejectIsExplicitAndDoesNotDeleteDatasets)
{
    const auto a = seed(.125), b = seed(.25); load(); ASSERT_EQ(model.recoveryCandidates().size(), 2);
    const auto before = bytes(recordPath(a)); select(a, "reject"); ASSERT_EQ(model.workflowPrompt(), "rejectRecovery");
    click("cancelRecoveryButton"); QCoreApplication::processEvents();
    EXPECT_EQ(bytes(recordPath(a)), before);
    // Startup continues only after the explicit cancellation, never concurrently with the recovery dialog.
    if (model.selectingFile()) invoke("importFileDialog", "rejected");
    model.showRecovery(); idle(); select(a, "reject"); click("confirmRecoveryButton"); idle();
    EXPECT_FALSE(row(a)["eligible"].toBool()); EXPECT_TRUE(row(a)["description"].toString().contains("Rejected"));
    EXPECT_TRUE(row(b)["eligible"].toBool());
    EXPECT_TRUE(QFile::exists(QString::fromStdWString(a.record->state->content.cachePath().wstring())));
    ProjectController restarted(storage); ASSERT_EQ(restarted.discoverRecovery().outcome, CommandOutcome::Applied); settle(restarted);
    bool rejected = false;
    for (const auto &c : restarted.recoveryCandidates()) if (c.sessionId == a.sessionId) rejected = c.session == RecoverySessionState::Rejected;
    EXPECT_TRUE(rejected); EXPECT_FALSE(controller.project());
}

TEST_F(RecoveryGui, ActiveInvalidAndUnsupportedHaveDiagnosticsAndCppGuards)
{
    auto active = std::make_unique<ProjectController>(storage); import(*active, source()); autosave(*active);
    auto found = discoverRecovery(RecoveryTestAccess::root(controller)); ASSERT_TRUE(found); ASSERT_EQ(found.value().size(), 1);
    const auto live = found.value()[0];
    const auto corrupt = QUuid::createUuid(), unsupported = QUuid::createUuid();
    write(QDir(RecoveryTestAccess::root(controller)).filePath(recoveryFileName(corrupt)), "broken");
    write(QDir(RecoveryTestAccess::root(controller)).filePath(recoveryFileName(unsupported)), "PC2D-RECOVERY 999\n");
    load(); ASSERT_EQ(model.recoveryCandidates().size(), 3);
    EXPECT_FALSE(row(live)["eligible"].toBool()); EXPECT_TRUE(row(live)["description"].toString().contains("Active"));
    const auto operation = controller.operation().id; select(live); EXPECT_EQ(controller.operation().id, operation);
    EXPECT_FALSE(persistence::restoreRecovery(RecoveryTestAccess::root(controller), live, {}, {1ULL << 20, 0, 2}));
    EXPECT_FALSE(persistence::rejectRecovery(RecoveryTestAccess::root(controller), live));
    for (const auto &value : model.recoveryCandidates()) {
        const auto r = value.toMap(); EXPECT_FALSE(r["eligible"].toBool());
        if (r["sessionId"].toString() == unsupported.toString(QUuid::WithoutBraces))
            EXPECT_TRUE(r["description"].toString().contains("Unsupported recovery"));
    }
    active.reset(); rediscover(); EXPECT_TRUE(row(live)["eligible"].toBool());
}

TEST_F(RecoveryGui, DiscoveryFailureRequiresDecisionAndCanBeRetried)
{
    ASSERT_TRUE(QDir().mkpath(storage)); write(RecoveryTestAccess::root(controller), "not a directory"); load();
    EXPECT_EQ(controller.operation().status, OperationStatus::Failed); EXPECT_FALSE(model.selectingFile());
    EXPECT_TRUE(control("recoveryMessageLabel")->property("text").toString().contains("Recovery:"));
    ASSERT_TRUE(QFile::remove(RecoveryTestAccess::root(controller)));
    answer("refresh"); idle(); ASSERT_TRUE(spinUntil([&] { return model.selectingFile(); }));
    EXPECT_FALSE(control("recoveryDialog")->property("visible").toBool());
}

class ExplicitRecovery : public RecoveryGui, public testing::WithParamInterface<bool> {};
TEST_P(ExplicitRecovery, MatchingAndModifiedExplicitStateRestoreCorrectBaseline)
{
    const auto candidate = seed(GetParam() ? .125 : 1, true); load();
    const auto text = row(candidate)["description"].toString();
    EXPECT_TRUE(text.contains(GetParam() ? "Modified" : "MatchesExplicit"));
    select(candidate); idle(); EXPECT_EQ(model.dirty(), GetParam());
    EXPECT_EQ(model.projectPath(), area.filePath("saved/project.pc2dproj")); EXPECT_FALSE(model.recoveryRequiresSaveAs());
    EXPECT_FALSE(model.canUndo()); EXPECT_FALSE(model.canRedo());
}
INSTANTIATE_TEST_SUITE_P(Baselines, ExplicitRecovery, testing::Bool());

TEST_F(RecoveryGui, ConflictRequiresSaveAsThroughFailureCancelAutosaveAndSuccess)
{
    const auto candidate = seed(.125, true); const auto path = area.filePath("saved/project.pc2dproj");
    {
        ProjectController other(area.filePath("other"));
        ASSERT_EQ(other.openProject({path}).outcome, CommandOutcome::Applied); settle(other);
        other.setCell(.25); ASSERT_EQ(other.saveProject().outcome, CommandOutcome::Applied); settle(other);
    }
    const auto explicitBytes = bytes(path); load(); EXPECT_TRUE(row(candidate)["description"].toString().contains("Conflict"));
    select(candidate); idle(); ASSERT_TRUE(model.recoveryRequiresSaveAs()); EXPECT_TRUE(model.dirty());
    EXPECT_TRUE(control("recoveryConflictLabel")->property("visible").toBool());
    EXPECT_EQ(controller.saveProject().outcome, CommandOutcome::Rejected);
    model.save(); ASSERT_EQ(model.workflowPrompt(), "save"); answer("cancel");
    EXPECT_TRUE(model.recoveryRequiresSaveAs());
    SaveTestAccess::configure(controller, {}, [](QIODevice &, const char *, qint64) -> qint64 { return -1; });
    model.save(); choose(area.filePath("failed/project.pc2dproj"));
    EXPECT_EQ(controller.operation().status, OperationStatus::Failed); EXPECT_TRUE(model.recoveryRequiresSaveAs());
    SaveTestAccess::configure(controller, {}); controller.setCell(.0625); autosave(controller);
    EXPECT_TRUE(controller.recoveryRecord()->requiresSaveAs); EXPECT_TRUE(model.recoveryRequiresSaveAs());
    model.save(); choose(area.filePath("resolved/project.pc2dproj"));
    EXPECT_FALSE(model.recoveryRequiresSaveAs()); EXPECT_FALSE(model.dirty()); EXPECT_EQ(bytes(path), explicitBytes);
    EXPECT_EQ(model.projectPath(), area.filePath("resolved/project.pc2dproj"));
    EXPECT_EQ(controller.project()->dataset()->location, controller.savedProject()->content.location);
    controller.setCell(.5); model.save(); idle(); EXPECT_FALSE(model.dirty());
    EXPECT_EQ(bytes(path), explicitBytes);
}

class PartialRecovery : public RecoveryGui, public testing::WithParamInterface<int> {};
TEST_P(PartialRecovery, UnavailableCacheRestoresMetadataAndOnlyExplicitRecheckEnablesCommands)
{
    const auto candidate = seed(); const auto cache = QString::fromStdWString(candidate.record->state->content.cachePath().wstring());
    ASSERT_TRUE(QFile::rename(cache, cache + ".held"));
    if (GetParam() == 1) write(cache, "truncated cache");
    if (GetParam() == 2) {
        auto data = bytes(cache + ".held"); data.replace(8, 4, QByteArray::fromHex("02000000"));
        data.replace(2016, 32, QCryptographicHash::hash(data.first(2016), QCryptographicHash::Sha256)); write(cache, data);
    }
    load(); select(candidate); idle();
    ASSERT_TRUE(model.hasProject()); EXPECT_DOUBLE_EQ(model.cell(), .125); EXPECT_EQ(model.pointCountText(), "2");
    EXPECT_FALSE(model.cacheAvailable()); EXPECT_FALSE(model.canSave()); EXPECT_FALSE(model.canEditCell()); EXPECT_TRUE(model.canRecheck());
    EXPECT_EQ(controller.pointCacheAvailability()->access, GetParam() == 0 ? CacheAccess::Missing
        : GetParam() == 1 ? CacheAccess::Corrupt : CacheAccess::Unsupported);
    EXPECT_FALSE(control("cacheStatusLabel")->property("text").toString().isEmpty());
    EXPECT_EQ(controller.setCell(2).outcome, CommandOutcome::Rejected);
    EXPECT_EQ(controller.saveProject({area.filePath("blocked/project.pc2dproj")}).outcome, CommandOutcome::Rejected);
    EXPECT_EQ(controller.undo().outcome, CommandOutcome::Rejected);
    if (GetParam() != 0) ASSERT_TRUE(QFile::remove(cache));
    ASSERT_TRUE(QFile::rename(cache + ".held", cache)); EXPECT_FALSE(model.cacheAvailable());
    click("recheckCacheButton"); idle(); EXPECT_TRUE(model.cacheAvailable()); EXPECT_TRUE(model.canSave());
    EXPECT_EQ(controller.pointCacheAvailability()->reads.pointPages, 0); EXPECT_EQ(controller.pointCacheAvailability()->reads.readBytes, 73728);
    EXPECT_FALSE(model.canUndo()); EXPECT_FALSE(model.canRedo());
}
INSTANTIATE_TEST_SUITE_P(MissingCorruptUnsupported, PartialRecovery, testing::Range(0, 3));

class RecoveryReplacement : public RecoveryGui, public testing::WithParamInterface<int> {};
TEST_P(RecoveryReplacement, ExistingDraftDirtyReplacementUsesTheFileWorkflow)
{
    const auto candidate = seed(); import(controller, source("current.xyz")); controller.setCell(2);
    // Startup must not offer Import when a project is already open.
    load(); control("cellInput")->setProperty("text", "3");
    const auto identity = model.runtimeIdentity(); model.showRecovery(); idle(); select(candidate);
    ASSERT_EQ(model.workflowPrompt(), "replaceRecovery"); const auto stale = model.workflowToken();
    if (GetParam() == 0) { answer("cancel"); EXPECT_EQ(model.runtimeIdentity(), identity); EXPECT_TRUE(model.hasDraft()); return; }
    answer("confirm"); ASSERT_EQ(model.workflowPrompt(), "draft");
    if (GetParam() == 1) { answer("cancel"); EXPECT_EQ(model.runtimeIdentity(), identity); EXPECT_TRUE(model.hasDraft()); return; }
    answer("apply"); ASSERT_EQ(model.workflowPrompt(), "dirty");
    if (GetParam() == 2) { answer("cancel"); EXPECT_DOUBLE_EQ(model.cell(), 3); EXPECT_EQ(model.runtimeIdentity(), identity); return; }
    if (GetParam() == 3) { answer("save"); choose(area.filePath("current/project.pc2dproj")); }
    else answer("discard");
    idle(); EXPECT_NE(model.runtimeIdentity(), identity); EXPECT_DOUBLE_EQ(model.cell(), .125);
    EXPECT_FALSE(model.canUndo()); EXPECT_FALSE(model.canRedo());
    model.answerWorkflow(stale, "confirm"); EXPECT_FALSE(model.workflowPending());
    if (GetParam() == 3) { QFile file(area.filePath("current/project.pc2dproj")); ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        auto saved = readManifest(file, {4ULL << 20, 4096, 32}); ASSERT_TRUE(saved) << saved.error().detail.toStdString();
        EXPECT_DOUBLE_EQ(saved.value().cell, 3); }
}
INSTANTIATE_TEST_SUITE_P(Decisions, RecoveryReplacement, testing::Range(0, 5));

TEST_F(RecoveryGui, StaleTokensAndChangedRecordNeverReplaceOrRejectOtherState)
{
    const auto candidate = seed(); load(); const auto stale = model.workflowToken(); rediscover();
    model.chooseRecovery(stale, candidate.sessionId.toString(QUuid::WithoutBraces), "reject");
    EXPECT_EQ(model.workflowPrompt(), "recovery");
    const auto old = bytes(recordPath(candidate)); write(recordPath(candidate), "changed externally");
    select(candidate); idle(); EXPECT_FALSE(model.hasProject()); EXPECT_EQ(controller.operation().status, OperationStatus::Failed);
    EXPECT_EQ(model.workflowPrompt(), "recovery"); EXPECT_TRUE(model.fileMessage().contains("Recovery:"));
    EXPECT_EQ(bytes(recordPath(candidate)), "changed externally"); write(recordPath(candidate), old);
    rediscover(); select(candidate, "reject"); const auto confirmation = model.workflowToken();
    import(controller, source("different.xyz"));
    model.answerWorkflow(confirmation, "confirm"); idle();
    EXPECT_TRUE(model.hasProject()); EXPECT_DOUBLE_EQ(model.cell(), 1); EXPECT_EQ(bytes(recordPath(candidate)), old);
}

TEST_F(RecoveryGui, RejectWriteFailurePreservesRecordAndCurrentProject)
{
    const auto candidate = seed(); const auto before = bytes(recordPath(candidate)); load();
    auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->write = [](QIODevice &, const char *, qint64) -> qint64 { return -1; };
    RecoveryTestAccess::configure(controller, hooks); select(candidate, "reject"); answer("confirm"); idle();
    EXPECT_EQ(controller.operation().status, OperationStatus::Failed); EXPECT_EQ(bytes(recordPath(candidate)), before);
    EXPECT_FALSE(model.hasProject()); EXPECT_EQ(model.workflowPrompt(), "recovery");
    EXPECT_TRUE(model.fileMessage().contains("Recovery:"));
}

class RecoveryCrashGui : public RecoveryGui, public testing::WithParamInterface<std::tuple<QString, bool>> {};
TEST_P(RecoveryCrashGui, RealProcessCrashIsDiscoveredAndRestoredOrRejectedInProductionQml)
{
    const auto &[mode, reject] = GetParam();
    const auto marker = area.filePath("ready"); QProcess child;
    child.start(QStringLiteral(RECOVERY_CRASH_PROBE_EXE), {area.path(), mode, marker}); ASSERT_TRUE(child.waitForStarted());
    ASSERT_TRUE(spinUntil([&] { return QFile::exists(marker) || child.state() == QProcess::NotRunning; }));
    ASSERT_TRUE(QFile::exists(marker)) << child.readAllStandardError().constData();
    child.kill(); ASSERT_TRUE(child.waitForFinished(10000));
    ASSERT_TRUE(QFile::remove(area.filePath("source.xyz"))); // restore never reads the source
    load(); ASSERT_EQ(model.recoveryCandidates().size(), 1);
    EXPECT_TRUE(model.recoveryCandidates()[0].toMap()["description"].toString().contains("Interrupted"));
    if (reject) {
        click("rejectRecoveryButton0"); click("confirmRecoveryButton"); idle();
        EXPECT_FALSE(model.hasProject()); EXPECT_FALSE(model.recoveryCandidates()[0].toMap()["eligible"].toBool());
        ProjectController next(storage); ASSERT_EQ(next.discoverRecovery().outcome, CommandOutcome::Applied); settle(next);
        ASSERT_EQ(next.recoveryCandidates().size(), 1); EXPECT_EQ(next.recoveryCandidates()[0].session, RecoverySessionState::Rejected);
        return;
    }
    click("restoreRecoveryButton0"); idle(); ASSERT_TRUE(model.hasProject()); EXPECT_TRUE(model.cacheAvailable());
    EXPECT_DOUBLE_EQ(model.cell(), mode == "published" || mode == "explicit" ? .125 : 1);
    EXPECT_EQ(model.projectPath().isEmpty(), mode != "explicit");
    EXPECT_TRUE(model.dirty()); EXPECT_FALSE(model.canUndo());
    EXPECT_EQ(controller.pointCacheAvailability()->reads.pointPages, 0);
}
INSTANTIATE_TEST_SUITE_P(ProcessTermination, RecoveryCrashGui,
    testing::Combine(testing::Values(QStringLiteral("active"), QStringLiteral("published"), QStringLiteral("explicit")), testing::Bool()));

class RecoveryAdmission : public RecoveryGui, public testing::WithParamInterface<int> {};
TEST_P(RecoveryAdmission, ConfirmedRestoreSurvivesAutosaveButRevalidatesDraftAndContext)
{
    const auto candidate = seed(); import(controller, source("current.xyz")); controller.setCell(2); load();
    model.showRecovery(); idle();
    ControlledWork barrier;
    auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->phase = [&](RecoveryPhase phase) {
        if (phase == RecoveryPhase::BeforeCommit) { barrier.entered.set(); barrier.complete.wait(); }
    };
    RecoveryTestAccess::configure(controller, hooks);
    ASSERT_EQ(controller.autosave().outcome, CommandOutcome::Applied); barrier.entered.wait();
    select(candidate); ASSERT_EQ(model.workflowPrompt(), "replaceRecovery"); answer("confirm");
    ASSERT_EQ(model.workflowPrompt(), "dirty"); const auto token = model.workflowToken(); answer("discard");
    EXPECT_TRUE(model.workflowPending()); EXPECT_EQ(model.cell(), 2);
    if (GetParam() == 1) model.editCell("3");
    if (GetParam() == 2) RecoveryTestAccess::epoch(controller); // ABA guard independent of the input stamp
    // Repeated and nested old answers cannot grant another action.
    QObject observer; int notifications = 0;
    QObject::connect(&model, &ProjectViewModel::workflowChanged, &observer, [&] {
        ++notifications; model.answerWorkflow(token, "discard");
        model.chooseRecovery(token, candidate.sessionId.toString(QUuid::WithoutBraces), "reject");
    });
    barrier.complete.set(); idle();
    if (GetParam() == 1) {
        ASSERT_EQ(model.workflowPrompt(), "draft"); answer("discard"); idle();
    }
    if (GetParam() == 2) { EXPECT_DOUBLE_EQ(model.cell(), 2); EXPECT_FALSE(model.workflowPending()); }
    else { EXPECT_DOUBLE_EQ(model.cell(), .125); EXPECT_FALSE(model.canUndo()); }
    const auto operation = controller.operation().id;
    for (int i = 0; i != 12; ++i) QCoreApplication::processEvents();
    EXPECT_EQ(controller.operation().id, operation); EXPECT_LT(notifications, 60);
}
INSTANTIATE_TEST_SUITE_P(DeferredAdmission, RecoveryAdmission, testing::Range(0, 3));

class RecoveryClosing : public RecoveryGui, public testing::WithParamInterface<int> {
protected:
    ControlledWork barrier;
    std::unique_ptr<ApplicationShutdown> shutdown;
    const bool previousQuit = QGuiApplication::quitOnLastWindowClosed();
    QByteArray datasetBefore;

    void TearDown() override
    {
        // Fatal assertions must also unblock and join a worker before its hook captures die.
        barrier.complete.set();
        RecoveryGui::TearDown();
        shutdown.reset();
        QGuiApplication::setQuitOnLastWindowClosed(previousQuit);
    }
    void prepare(const RecoveryCandidate &candidate)
    {
        datasetBefore = bytes(QString::fromStdWString(candidate.record->state->content.cachePath().wstring()));
        ASSERT_FALSE(datasetBefore.isEmpty());
        OperationRunnerTestAccess::configure(OperationTestAccess::runner(controller), {}, false,
            [this] { barrier.entered.set(); barrier.complete.wait(); });
        if (GetParam() / 3 == 2) answer("refresh");
        else {
            const bool reject = GetParam() / 3 == 1;
            select(candidate, reject ? "reject" : "restore");
            if (reject) answer("confirm");
        }
        barrier.entered.wait();
        ASSERT_TRUE(model.operationActive()); EXPECT_FALSE(model.canEditCell());
        ASSERT_EQ(controller.operation().decision, PublicationDecision::Pending);
        EXPECT_EQ(controller.operation().kind, GetParam() / 3 == 0 ? OperationKind::RestoreRecovery
            : GetParam() / 3 == 1 ? OperationKind::RejectRecovery : OperationKind::DiscoverRecovery);
    }
    void requestClose()
    {
        if (GetParam() % 3 == 0) model.closeProject();
        else if (GetParam() % 3 == 1) EXPECT_FALSE(window->close());
        else {
            if (!shutdown) shutdown = std::make_unique<ApplicationShutdown>(
                *qobject_cast<QGuiApplication *>(QCoreApplication::instance()), controller, *window);
            QCoreApplication::postEvent(QCoreApplication::instance(), new QEvent(QEvent::Quit));
        }
    }
    void closed()
    {
        idle();
        if (GetParam() % 3 != 0) {
            ASSERT_TRUE(spinUntil([&] {
                return controller.shutdownState() == ShutdownState::Ready && !window->isVisible();
            }));
        } else {
            EXPECT_EQ(controller.shutdownState(), ShutdownState::Open);
            EXPECT_TRUE(window->isVisible());
        }
        EXPECT_FALSE(model.operationActive()); EXPECT_FALSE(model.workflowPending());
        EXPECT_FALSE(OperationTestAccess::runner(controller).busy());
    }
    void joined(const std::shared_ptr<detail::OperationContext> &context)
    {
        EXPECT_EQ(controller.operation().id, context->id);
        EXPECT_TRUE(context->nativeCompletion.finished());
        // Runner releases its context only after native completion AND QThread::wait(0).
        EXPECT_FALSE(OperationRunnerTestAccess::context(OperationTestAccess::runner(controller)));
    }
    void persisted(const RecoveryCandidate &candidate, RecoverySessionState expected)
    {
        auto found = discoverRecovery(RecoveryTestAccess::root(controller));
        ASSERT_TRUE(found); ASSERT_EQ(found.value().size(), 1);
        const auto &actual = found.value()[0];
        EXPECT_EQ(actual.sessionId, candidate.sessionId); EXPECT_EQ(actual.session, expected);
        ASSERT_TRUE(actual.record);
        EXPECT_EQ(actual.record->state->snapshot.cell, candidate.record->state->snapshot.cell);
        EXPECT_EQ(actual.record->state->content.cachePath(), candidate.record->state->content.cachePath());
        EXPECT_TRUE(QFile::exists(QString::fromStdWString(actual.record->state->content.cachePath().wstring())));
        EXPECT_EQ(bytes(QString::fromStdWString(actual.record->state->content.cachePath().wstring())), datasetBefore);
    }
};
TEST_P(RecoveryClosing, ProjectCloseWindowCloseAndQuitDrainRecoveryWorkerWithoutImplicitReject)
{
    const auto candidate = seed(); const auto original = bytes(recordPath(candidate)); load();
    prepare(candidate); ASSERT_FALSE(HasFatalFailure());
    const auto prepared = bytes(recordPath(candidate));
    auto context = OperationRunnerTestAccess::context(OperationTestAccess::runner(controller));
    ASSERT_TRUE(context);
    const auto route = GetParam() % 3;
    {
        // Ready alone does not prevent Accept. Hold the existing product lease so GUI
        // polling cannot borrow it while asynchronous Quit reaches the Close workflow.
        auto lease = OperationTestAccess::runner(controller).leaseReady(controller.operation().id);
        ASSERT_TRUE(lease); ASSERT_EQ(lease.outcome().status, WorkerStatus::Succeeded);
        requestClose();
        ASSERT_TRUE(spinUntil([&] { return controller.operation().publicationRevoked; }));
        EXPECT_EQ(controller.operation().decision, PublicationDecision::Pending);
        EXPECT_EQ(controller.shutdownState(), route == 0 ? ShutdownState::Open : ShutdownState::Closing);
        EXPECT_TRUE(window->isVisible()); EXPECT_FALSE(model.hasProject()); EXPECT_FALSE(model.dirty());
        EXPECT_EQ(bytes(recordPath(candidate)), prepared);
        std::lock_guard lock(context->mutex);
        EXPECT_TRUE(context->cancellation.load()); EXPECT_TRUE(context->ready);
        EXPECT_EQ(context->decision, route == 0 ? PublicationDecision::Pending : PublicationDecision::Discard);
    }
    barrier.complete.set(); idle();
    EXPECT_EQ(controller.operation().status, route == 0 ? OperationStatus::Discarded : OperationStatus::Cancelled);
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Discard);
    EXPECT_FALSE(controller.operation().failure); EXPECT_FALSE(controller.operation().cleanupWarning);
    joined(context); context.reset();
    closed(); EXPECT_FALSE(model.hasProject()); EXPECT_FALSE(model.dirty());
    persisted(candidate, GetParam() / 3 == 0 ? RecoverySessionState::Interrupted : RecoverySessionState::Closed);
    if (GetParam() / 3 != 0) EXPECT_EQ(bytes(recordPath(candidate)), original);
}
INSTANTIATE_TEST_SUITE_P(LifecycleRoutes, RecoveryClosing, testing::Range(0, 9));

class PermittedRecoveryClosing : public RecoveryClosing {};
TEST_P(PermittedRecoveryClosing, CloseAfterAcceptFinishesPermittedRecoveryAndRequiresExplicitDirtyDecision)
{
    const auto candidate = seed(); const auto original = bytes(recordPath(candidate)); load();
    prepare(candidate); ASSERT_FALSE(HasFatalFailure());
    auto context = OperationRunnerTestAccess::context(OperationTestAccess::runner(controller));
    ASSERT_TRUE(context);
    OperationTestAccess::poll(controller);
    ASSERT_EQ(controller.operation().decision, PublicationDecision::Accept);
    {
        std::lock_guard lock(context->mutex);
        ASSERT_EQ(context->decision, PublicationDecision::Accept);
    }
    const bool restore = GetParam() / 3 == 0;
    const auto identity = model.runtimeIdentity();
    EXPECT_EQ(model.hasProject(), restore); EXPECT_EQ(model.dirty(), restore);
    if (restore) EXPECT_DOUBLE_EQ(model.cell(), .125);
    else EXPECT_EQ(bytes(recordPath(candidate)), original); // permission is not persisted Reject
    requestClose();
    ASSERT_TRUE(spinUntil([&] {
        return restore ? model.workflowPrompt() == "dirty"
            : GetParam() % 3 == 0 ? !model.workflowPending() : controller.shutdownState() == ShutdownState::Closing;
    }));
    EXPECT_TRUE(model.operationActive()); EXPECT_TRUE(window->isVisible());
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Accept);
    EXPECT_FALSE(context->nativeCompletion.finished());
    if (restore) {
        EXPECT_EQ(controller.shutdownState(), ShutdownState::Open);
        answer("cancel");
        EXPECT_FALSE(model.workflowPending()); EXPECT_TRUE(model.hasProject()); EXPECT_TRUE(model.dirty());
        EXPECT_EQ(model.runtimeIdentity(), identity); EXPECT_TRUE(window->isVisible());
        EXPECT_EQ(controller.shutdownState(), ShutdownState::Open);
    } else EXPECT_EQ(controller.shutdownState(), GetParam() % 3 == 0 ? ShutdownState::Open : ShutdownState::Closing);

    barrier.complete.set(); idle();
    EXPECT_EQ(controller.operation().status, OperationStatus::Succeeded);
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Accept);
    EXPECT_FALSE(controller.operation().failure); EXPECT_FALSE(controller.operation().cleanupWarning);
    joined(context); context.reset();
    if (restore) {
        EXPECT_TRUE(model.hasProject()); EXPECT_TRUE(model.dirty()); EXPECT_TRUE(model.cacheAvailable());
        EXPECT_EQ(model.runtimeIdentity(), identity); EXPECT_DOUBLE_EQ(model.cell(), .125);
        EXPECT_FALSE(model.canUndo()); EXPECT_FALSE(model.canRedo());
        EXPECT_FALSE(model.workflowPending()); EXPECT_TRUE(window->isVisible());
        EXPECT_EQ(controller.shutdownState(), ShutdownState::Open);
        persisted(candidate, RecoverySessionState::Active); // cancelling Close never rejects the recovery
        requestClose();
        ASSERT_TRUE(spinUntil([&] { return model.workflowPrompt() == "dirty"; }));
        EXPECT_EQ(controller.shutdownState(), ShutdownState::Open); EXPECT_TRUE(window->isVisible());
        answer("discard"); // only this explicit decision may persist Rejected for the restored session
    }
    closed(); ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(controller.operation().status, OperationStatus::Succeeded);
    EXPECT_EQ(controller.operation().decision, PublicationDecision::Accept);
    EXPECT_EQ(model.hasProject(), restore && GetParam() % 3 != 0);
    EXPECT_EQ(model.dirty(), restore && GetParam() % 3 != 0);
    persisted(candidate, RecoverySessionState::Rejected);
}
INSTANTIATE_TEST_SUITE_P(PermittedLifecycleRoutes, PermittedRecoveryClosing, testing::Range(0, 6));

class CatalogRestoreExit : public RecoveryGui {
protected:
    enum class Exit { Discard, Preserve, CommitFailure, StalePrompt };

    void seedCatalog(RecoveryCandidate &candidate)
    {
        QUuid id;
        const auto root = RecoveryTestAccess::root(controller);
        {
            ProjectController producer(storage);
            ASSERT_NO_FATAL_FAILURE(import(producer, source("incoming.xyz")));
            ASSERT_EQ(producer.setCell(.125).outcome, CommandOutcome::Applied);
            ASSERT_EQ(producer.startDensityBuild().outcome, CommandOutcome::Applied);
            ASSERT_NO_FATAL_FAILURE(settle(producer));
            ASSERT_EQ(producer.operation().status, OperationStatus::Succeeded);
            ASSERT_EQ(producer.densityMaps().size(), 1);
            ASSERT_EQ(producer.selectDensityMap(producer.densityMaps().front().description->id).outcome,
                CommandOutcome::Applied);
            ASSERT_EQ(producer.autosave().outcome, CommandOutcome::Applied);
            ASSERT_NO_FATAL_FAILURE(settle(producer));
            ASSERT_EQ(producer.operation().status, OperationStatus::Succeeded);
            ASSERT_TRUE(producer.recoveryRecord() && producer.recoveryRecord()->catalogState);
            id = producer.recoveryRecord()->sessionId;
        }
        const auto found = discoverProjectRecovery(root);
        ASSERT_TRUE(found);
        ASSERT_EQ(found.value().size(), 1);
        candidate = found.value().front();
        ASSERT_EQ(candidate.sessionId, id);
        ASSERT_EQ(candidate.session, RecoverySessionState::Closed);
        ASSERT_TRUE(candidate.record && candidate.record->catalogState);
        ASSERT_FALSE(candidate.record->catalogState->baseline);
    }

    void exerciseExit(Exit exit)
    {
        RecoveryCandidate incoming;
        ASSERT_NO_FATAL_FAILURE(seedCatalog(incoming));
        const auto &catalog = *incoming.record->catalogState;
        const auto *snapshot = std::get_if<ProjectSnapshotV2>(&catalog.snapshot);
        ASSERT_TRUE(snapshot && snapshot->activeDensityMapId && catalog.bindings.size() == 2);
        const auto incomingPath = recordPath(incoming);
        const auto closedBytes = bytes(incomingPath);
        ASSERT_FALSE(closedBytes.isEmpty());
        std::vector<std::pair<QString, QByteArray>> datasetDigests;
        for (const auto &binding : catalog.bindings) {
            const auto path = QDir(binding.root).filePath(binding.relativePath);
            const auto data = bytes(path);
            ASSERT_FALSE(data.isEmpty());
            datasetDigests.emplace_back(path, QCryptographicHash::hash(data, QCryptographicHash::Sha256));
        }

        ASSERT_NO_FATAL_FAILURE(import(controller, source("current.xyz")));
        const auto explicitPath = area.filePath("current/project.pc2dproj");
        ASSERT_EQ(controller.saveProject({explicitPath}).outcome, CommandOutcome::Applied);
        ASSERT_NO_FATAL_FAILURE(settle(controller));
        const auto *baseline = controller.savedProject();
        ASSERT_TRUE(baseline);
        const auto explicitBytes = bytes(explicitPath);
        ASSERT_FALSE(explicitBytes.isEmpty());
        ASSERT_EQ(controller.setCell(2).outcome, CommandOutcome::Applied);
        ASSERT_EQ(controller.setCell(3).outcome, CommandOutcome::Applied);
        ASSERT_EQ(controller.undo().outcome, CommandOutcome::Applied);
        ASSERT_NO_FATAL_FAILURE(autosave(controller));
        const auto currentId = controller.recoveryRecord()->sessionId;
        const auto identity = model.runtimeIdentity();
        ASSERT_NE(currentId, incoming.sessionId);
        const auto verifyCurrent = [&] {
            EXPECT_EQ(model.runtimeIdentity(), identity);
            EXPECT_DOUBLE_EQ(model.cell(), 2.);
            EXPECT_TRUE(model.dirty());
            EXPECT_TRUE(model.canUndo());
            EXPECT_TRUE(model.canRedo());
            EXPECT_EQ(controller.savedProject(), baseline);
        };
        verifyCurrent();

        model.showRecovery();
        ASSERT_NO_FATAL_FAILURE(idle());
        ASSERT_EQ(model.workflowPrompt(), "recovery");
        select(incoming);
        ASSERT_EQ(model.workflowPrompt(), "replaceRecovery");
        answer("confirm");
        ASSERT_EQ(model.workflowPrompt(), "dirty");

        struct Barriers {
            Event beforeCommit, commit, afterCommit, join;
            Event retiringOld, releaseOld, retiringRestored, releaseRestored;
        };
        auto barriers = std::make_shared<Barriers>();
        const auto release = qScopeGuard([&] {
            barriers->commit.set();
            barriers->join.set();
            barriers->releaseOld.set();
            barriers->releaseRestored.set();
        });
        auto &runner = OperationTestAccess::runner(controller);
        OperationRunnerTestAccess::configure(runner, {}, false, {}, [barriers](PublicationDecision) {
            barriers->afterCommit.set();
            barriers->join.wait();
        });
        OperationRunnerTestAccess::beforeOwnershipFinalization(runner, [barriers](PublicationDecision) {
            barriers->beforeCommit.set();
            barriers->commit.wait();
        });
        answer("discard"); // replacement decision; Exit will get its own token
        const auto restoreId = controller.operation().id;
        ASSERT_EQ(controller.operation().kind, OperationKind::RestoreRecovery);
        auto context = OperationRunnerTestAccess::context(runner);
        ASSERT_TRUE(context);
        ASSERT_TRUE(spinUntil([&] {
            OperationTestAccess::poll(controller);
            return barriers->beforeCommit.isSet();
        }));
        ASSERT_EQ(controller.operation().decision, PublicationDecision::Accept);
        verifyCurrent();
        EXPECT_EQ(bytes(incomingPath), closedBytes);

        QString staleToken;
        if (exit == Exit::Preserve) {
            ASSERT_EQ(controller.requestShutdown(false).outcome, CommandOutcome::Applied);
        } else {
            ASSERT_FALSE(model.requestClose());
            ASSERT_EQ(model.workflowPrompt(), "dirty");
            verifyCurrent();
            if (exit == Exit::StalePrompt) staleToken = model.workflowToken();
            else answer("discard");
        }
        const auto untilJoin = exit == Exit::StalePrompt ? ShutdownState::Open : ShutdownState::Closing;
        ASSERT_EQ(controller.shutdownState(), untilJoin);
        EXPECT_FALSE(context->nativeCompletion.finished());
        EXPECT_EQ(bytes(incomingPath), closedBytes);

        const bool failCommit = exit == Exit::CommitFailure;
        HANDLE blocker = INVALID_HANDLE_VALUE;
        const auto unblockFile = qScopeGuard([&] { if (blocker != INVALID_HANDLE_VALUE) CloseHandle(blocker); });
        if (failCommit) {
            blocker = CreateFileW(incomingPath.toStdWString().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr, OPEN_EXISTING, 0, nullptr);
            ASSERT_NE(blocker, INVALID_HANDLE_VALUE) << GetLastError();
        }
        int adoptions = 0;
        bool restoreFinished = false;
        std::vector<OperationId> closed;
        QObject observer;
        QObject::connect(&controller, &ProjectController::stateChanged, &observer, [&] {
            if (model.runtimeIdentity() == identity) return;
            ++adoptions;
            EXPECT_TRUE(context && context->nativeCompletion.finished());
            EXPECT_FALSE(runner.busy());
        });
        QObject::connect(&controller, &ProjectController::operationChanged, &observer, [&] {
            const auto &op = controller.operation();
            if (op.active) return;
            if (op.kind == OperationKind::CloseRecovery && (closed.empty() || closed.back() != op.id)) {
                EXPECT_NE(op.id, restoreId);
                EXPECT_EQ(op.status, OperationStatus::Succeeded);
                closed.push_back(op.id);
            } else if (!restoreFinished && op.id == restoreId && op.kind == OperationKind::RestoreRecovery) {
                restoreFinished = true;
                EXPECT_EQ(controller.shutdownState(), untilJoin);
                EXPECT_EQ(op.decision, PublicationDecision::Accept);
                EXPECT_TRUE(context->nativeCompletion.finished());
                if (failCommit) {
                    EXPECT_EQ(op.status, OperationStatus::Failed);
                    ASSERT_TRUE(op.failure && op.failure->recoveryError);
                    EXPECT_EQ(op.failure->recoveryError->code, ErrorCode::FileIO);
                    verifyCurrent();
                } else {
                    EXPECT_EQ(op.status, OperationStatus::Succeeded);
                    EXPECT_NE(model.runtimeIdentity(), identity);
                    EXPECT_DOUBLE_EQ(model.cell(), .125);
                    EXPECT_EQ(controller.activeDensityMapId(), snapshot->activeDensityMapId);
                }
            }
        });

        barriers->commit.set();
        ASSERT_TRUE(spinUntil([&] {
            OperationTestAccess::poll(controller);
            return barriers->afterCommit.isSet();
        }));
        EXPECT_EQ(controller.operation().id, restoreId);
        EXPECT_TRUE(controller.operation().active);
        EXPECT_EQ(controller.shutdownState(), untilJoin);
        EXPECT_FALSE(context->nativeCompletion.finished());
        EXPECT_EQ(adoptions, 0);
        verifyCurrent();
        const auto afterCommitBytes = bytes(incomingPath);
        if (failCommit) EXPECT_EQ(afterCommitBytes, closedBytes);
        else {
            const auto published = decodeRecoveryV3(afterCommitBytes, incoming.sessionId, RecoveryLimits{});
            ASSERT_TRUE(published);
            EXPECT_EQ(published.value()->disposition, RecoveryDisposition::Open);
        }
        if (exit == Exit::StalePrompt) {
            OperationRunnerTestAccess::beforeOwnershipFinalization(runner, [barriers](PublicationDecision) {
                barriers->retiringOld.set();
                barriers->releaseOld.wait();
            });
        }
        barriers->join.set();
        ASSERT_TRUE(spinUntil([&] {
            OperationTestAccess::poll(controller);
            return restoreFinished;
        }));
        if (blocker != INVALID_HANDLE_VALUE) {
            EXPECT_TRUE(CloseHandle(blocker));
            blocker = INVALID_HANDLE_VALUE;
        }
        // The observed worker context can itself retain the candidate's recovery lease.
        context.reset();
        ASSERT_EQ(adoptions, failCommit ? 0 : 1);

        if (exit == Exit::StalePrompt) {
            ASSERT_FALSE(staleToken.isEmpty());
            model.answerWorkflow(staleToken, "discard");
            EXPECT_EQ(controller.shutdownState(), ShutdownState::Open);
            EXPECT_FALSE(model.workflowPending());
            ASSERT_TRUE(spinUntil([&] {
                OperationTestAccess::poll(controller);
                return barriers->retiringOld.isSet();
            }));
            ASSERT_EQ(controller.operation().kind, OperationKind::CloseRecovery);
            ASSERT_TRUE(controller.operation().active);
            ASSERT_EQ(controller.operation().decision, PublicationDecision::Accept);
            const auto oldCloseId = controller.operation().id;
            OperationRunnerTestAccess::beforeOwnershipFinalization(runner, [barriers](PublicationDecision) {
                barriers->retiringRestored.set();
                barriers->releaseRestored.wait();
            });
            ASSERT_FALSE(model.requestClose());
            ASSERT_EQ(model.workflowPrompt(), "dirty");
            EXPECT_NE(model.workflowToken(), staleToken);
            answer("discard");
            ASSERT_EQ(controller.shutdownState(), ShutdownState::Closing);
            ASSERT_EQ(controller.operation().id, oldCloseId);
            ASSERT_EQ(controller.operation().decision, PublicationDecision::Accept);
            barriers->releaseOld.set();
            ASSERT_TRUE(spinUntil([&] {
                OperationTestAccess::poll(controller);
                return barriers->retiringRestored.isSet() || controller.shutdownState() == ShutdownState::Ready;
            }));
            ASSERT_EQ(controller.shutdownState(), ShutdownState::Closing);
            ASSERT_EQ(closed, std::vector<OperationId>{oldCloseId});
            ASSERT_EQ(controller.operation().kind, OperationKind::CloseRecovery);
            ASSERT_TRUE(controller.operation().active);
            ASSERT_NE(controller.operation().id, oldCloseId);
            barriers->releaseRestored.set();
        }
        ASSERT_TRUE(spinUntil([&] {
            OperationTestAccess::poll(controller);
            return controller.shutdownState() == ShutdownState::Ready && RecoveryTestAccess::settled(controller);
        }));
        EXPECT_EQ(closed.size(), exit == Exit::StalePrompt ? 2 : 1);
        EXPECT_EQ(bytes(explicitPath), explicitBytes);
        for (const auto &[path, digest] : datasetDigests)
            EXPECT_EQ(QCryptographicHash::hash(bytes(path), QCryptographicHash::Sha256), digest);

        ProjectController reopened(storage);
        ASSERT_EQ(reopened.discoverRecovery().outcome, CommandOutcome::Applied);
        ASSERT_NO_FATAL_FAILURE(settle(reopened));
        ASSERT_EQ(reopened.operation().status, OperationStatus::Succeeded);
        const auto &candidates = reopened.recoveryCandidates();
        ASSERT_EQ(candidates.size(), 2);
        const auto old = std::ranges::find(candidates, currentId, &RecoveryCandidate::sessionId);
        const auto restored = std::ranges::find(candidates, incoming.sessionId, &RecoveryCandidate::sessionId);
        ASSERT_NE(old, candidates.end());
        ASSERT_NE(restored, candidates.end());
        ASSERT_TRUE(old->record && restored->record && restored->record->catalogState);
        const bool discardOld = exit == Exit::Discard || failCommit;
        EXPECT_EQ(old->session, discardOld ? RecoverySessionState::Rejected : RecoverySessionState::Closed);
        EXPECT_EQ(old->record->disposition, discardOld ? RecoveryDisposition::Rejected : RecoveryDisposition::Closed);
        if (exit == Exit::StalePrompt) {
            EXPECT_EQ(restored->session, RecoverySessionState::Rejected);
            EXPECT_EQ(restored->record->disposition, RecoveryDisposition::Rejected);
            return;
        }
        ASSERT_EQ(restored->session, RecoverySessionState::Closed);
        EXPECT_EQ(restored->record->disposition, RecoveryDisposition::Closed);
        if (failCommit) {
            EXPECT_EQ(bytes(incomingPath), closedBytes);
            EXPECT_EQ(restored->record->digest, incoming.record->digest);
        }
        EXPECT_TRUE(matchesRecoveryPublication(*restored->record->catalogState, catalog));
        ASSERT_EQ(reopened.restoreRecovery({*restored}).outcome, CommandOutcome::Applied);
        ASSERT_NO_FATAL_FAILURE(settle(reopened));
        ASSERT_EQ(reopened.operation().status, OperationStatus::Succeeded);
        ASSERT_TRUE(reopened.project() && reopened.recoveryRecord() && reopened.recoveryRecord()->catalogState);
        EXPECT_DOUBLE_EQ(reopened.project()->cell(), .125);
        ASSERT_EQ(reopened.densityMaps().size(), 1);
        EXPECT_EQ(reopened.activeDensityMapId(), snapshot->activeDensityMapId);
        EXPECT_TRUE(matchesRecoveryPublication(*reopened.recoveryRecord()->catalogState, catalog));
        ASSERT_TRUE(reopened.project()->dataset() && reopened.densityMaps().front().description);
        for (const auto &binding : catalog.bindings) {
            const auto &actual = std::holds_alternative<cache::CacheId>(binding.id)
                ? reopened.project()->dataset()->cachePath() : reopened.densityMaps().front().description->path;
            const auto expected = QDir(binding.root).filePath(binding.relativePath);
            EXPECT_EQ(QDir::cleanPath(QString::fromStdWString(actual.wstring())), QDir::cleanPath(expected));
        }
    }
};

TEST_F(CatalogRestoreExit, DiscardAppliesToSessionVisibleBeforeRestoreReceipt)
{ exerciseExit(Exit::Discard); }

TEST_F(CatalogRestoreExit, ExitWithoutDiscardPreservesBothSessions)
{ exerciseExit(Exit::Preserve); }

TEST_F(CatalogRestoreExit, FailedCommitLeavesCandidateClosedAndDiscardsVisibleSession)
{ exerciseExit(Exit::CommitFailure); }

TEST_F(CatalogRestoreExit, RestoredSessionRequiresFreshExitDiscardToken)
{ exerciseExit(Exit::StalePrompt); }

class FailedRecoveryReplacement : public RecoveryGui, public testing::WithParamInterface<bool> {};
TEST_P(FailedRecoveryReplacement, FailureOrCancellationRetainsTheDirtyCurrentSessionAndHistory)
{
    const auto candidate = seed(); import(controller, source("current.xyz")); controller.setCell(2); load();
    const auto identity = model.runtimeIdentity(); const auto original = bytes(recordPath(candidate));
    model.showRecovery(); idle(); select(candidate); answer("confirm"); ASSERT_EQ(model.workflowPrompt(), "dirty");
    ControlledWork barrier;
    if (GetParam()) OperationRunnerTestAccess::configure(OperationTestAccess::runner(controller), {}, false,
        [&] { barrier.entered.set(); barrier.complete.wait(); });
    else write(recordPath(candidate), "externally changed");
    answer("discard");
    if (GetParam()) { barrier.entered.wait(); model.cancelOperation(); barrier.complete.set(); }
    idle(); EXPECT_EQ(model.runtimeIdentity(), identity); EXPECT_DOUBLE_EQ(model.cell(), 2);
    EXPECT_TRUE(model.dirty()); EXPECT_TRUE(model.canUndo()); EXPECT_TRUE(model.cacheAvailable());
    EXPECT_EQ(model.sourceName(), "current.xyz"); EXPECT_TRUE(model.projectPath().isEmpty());
    EXPECT_EQ(model.workflowPrompt(), "recovery");
    EXPECT_EQ(controller.operation().status, GetParam() ? OperationStatus::Cancelled : OperationStatus::Failed);
    if (!GetParam()) { EXPECT_EQ(bytes(recordPath(candidate)), "externally changed"); write(recordPath(candidate), original); }
}
INSTANTIATE_TEST_SUITE_P(FailureAndCancellation, FailedRecoveryReplacement, testing::Bool());

class RecoveryRestart : public RecoveryGui, public testing::WithParamInterface<int> {};
TEST_P(RecoveryRestart, NewGuiLaunchPreservesRestoreRejectAndDeferredDecisions)
{
    const auto candidate = seed(); load();
    if (GetParam() == 0) { select(candidate); idle(); ASSERT_EQ(controller.closeProject().outcome, CommandOutcome::Applied); idle(); }
    else if (GetParam() == 1) { select(candidate, "reject"); answer("confirm"); idle(); answer("cancel"); }
    else answer("cancel");
    idle();
    ProjectController next(storage); ProjectViewModel nextModel(next); QQmlApplicationEngine nextEngine;
    QQmlEngine::setObjectOwnership(&nextModel, QQmlEngine::CppOwnership);
    nextEngine.setInitialProperties({{"project", QVariant::fromValue(&nextModel)}, {"fileDialogEnabled", false}});
    nextEngine.loadFromModule("CADContour2D", "Main"); ASSERT_EQ(nextEngine.rootObjects().size(), 1);
    ASSERT_TRUE(spinUntil([&] { OperationTestAccess::poll(next); return nextModel.workflowPrompt() == "recovery"; }));
    ASSERT_EQ(nextModel.recoveryCandidates().size(), 1);
    const auto metadata = nextModel.recoveryCandidates()[0].toMap();
    EXPECT_EQ(metadata["eligible"].toBool(), GetParam() != 1);
    EXPECT_TRUE(metadata["description"].toString().contains(GetParam() == 1 ? "Rejected" : "Closed"));
    EXPECT_FALSE(nextModel.selectingFile()); EXPECT_FALSE(nextModel.hasProject());
    nextModel.answerWorkflow(nextModel.workflowToken(), "cancel"); settle(next);
}
INSTANTIATE_TEST_SUITE_P(RestartOutcomes, RecoveryRestart, testing::Range(0, 3));

TEST_F(RecoveryGui, ImportSaveCloseOpenAndSaveAsRoundTripWithoutSource)
{
    load(); const auto cloud = source();
    model.selectImportFile(model.selectionToken(), QUrl::fromLocalFile(cloud)); idle();
    model.editCell("0.25"); model.save(); ASSERT_EQ(model.workflowPrompt(), "draft"); answer("apply");
    ASSERT_EQ(model.workflowPrompt(), "save"); const auto first = area.filePath("first/project.pc2dproj"); choose(first);
    ASSERT_FALSE(model.dirty()); model.saveAs(); const auto second = area.filePath("second/project.pc2dproj"); choose(second);
    ASSERT_EQ(model.projectPath(), second); EXPECT_TRUE(QFile::exists(first));
    const auto owned = controller.project()->dataset()->cachePath(); model.closeProject(); idle();
    ASSERT_FALSE(model.hasProject()); ASSERT_TRUE(QFile::remove(cloud));
    model.open(); choose(second); ASSERT_TRUE(model.hasProject());
    EXPECT_DOUBLE_EQ(model.cell(), .25); EXPECT_FALSE(model.dirty()); EXPECT_FALSE(model.canUndo()); EXPECT_FALSE(model.canRedo());
    EXPECT_EQ(controller.project()->dataset()->cachePath(), owned);
    EXPECT_EQ(controller.pointCacheAvailability()->reads.pointPages, 0); EXPECT_EQ(controller.pointCacheAvailability()->reads.readBytes, 73728);
    EXPECT_EQ(model.densityMapStatusText(), QStringLiteral("Карта плотности отсутствует"));
    SaveTestAccess::configure(controller, [](SavePhase phase) {
        EXPECT_NE(phase, SavePhase::CopyRead); EXPECT_NE(phase, SavePhase::CopyWrite); EXPECT_NE(phase, SavePhase::CopyVerify);
    });
    controller.setCell(.5); model.save(); idle(); EXPECT_FALSE(model.dirty());
    EXPECT_EQ(controller.project()->dataset()->cachePath(), owned);
}

TEST_F(RecoveryGui, StickyCatalogConflictSurvivesPartialSaveCancellationAndResolvesOnPersistedConsent)
{
    const auto explicitPath = area.filePath("explicit/project.pc2dproj");
    QUuid recoveryId;
    DensityMapId availableId, id;
    QString originalMap;
    {
        ProjectController producer(storage);
        ASSERT_NO_FATAL_FAILURE(import(producer, source()));
        for (const double cell : {1., 2.}) {
            ASSERT_NE(producer.setCell(cell).outcome, CommandOutcome::Rejected);
            ASSERT_EQ(producer.startDensityBuild().outcome, CommandOutcome::Applied);
            ASSERT_NO_FATAL_FAILURE(settle(producer));
            ASSERT_EQ(producer.operation().status, OperationStatus::Succeeded);
        }
        ASSERT_EQ(producer.densityMaps().size(), 2);
        availableId = producer.densityMaps().front().description->id;
        id = producer.densityMaps().back().description->id;
        ASSERT_EQ(producer.selectDensityMap(id).outcome, CommandOutcome::Applied);
        ASSERT_EQ(producer.saveProject({explicitPath}).outcome, CommandOutcome::Applied);
        ASSERT_NO_FATAL_FAILURE(settle(producer));
        ASSERT_TRUE(producer.savedProjectV2());
        originalMap = QString::fromStdWString(producer.project()->densityMap(id)->path.wstring());
        ASSERT_EQ(producer.setCell(.5).outcome, CommandOutcome::Applied);
        ASSERT_EQ(producer.autosave().outcome, CommandOutcome::Applied);
        ASSERT_NO_FATAL_FAILURE(settle(producer));
        ASSERT_EQ(producer.operation().status, OperationStatus::Succeeded);
        ASSERT_TRUE(producer.recoveryRecord() && producer.recoveryRecord()->catalogState);
        recoveryId = producer.recoveryRecord()->sessionId;
    }
    {
        ProjectController other(area.filePath("other"));
        ASSERT_EQ(other.openProject({explicitPath}).outcome, CommandOutcome::Applied);
        ASSERT_NO_FATAL_FAILURE(settle(other));
        ASSERT_EQ(other.setCell(.25).outcome, CommandOutcome::Applied);
        ASSERT_EQ(other.saveProject().outcome, CommandOutcome::Applied);
        ASSERT_NO_FATAL_FAILURE(settle(other));
        ASSERT_EQ(other.operation().status, OperationStatus::Succeeded);
    }
    const auto explicitBytes = bytes(explicitPath);
    ASSERT_FALSE(explicitBytes.isEmpty());
    ASSERT_TRUE(QFile::rename(originalMap, originalMap + ".held"));
    ASSERT_NO_FATAL_FAILURE(load());
    const auto found = discoverProjectRecovery(RecoveryTestAccess::root(controller));
    ASSERT_TRUE(found);
    const auto candidate = std::ranges::find(found.value(), recoveryId, &RecoveryCandidate::sessionId);
    ASSERT_NE(candidate, found.value().end());
    ASSERT_EQ(candidate->relation, RecoveryRelation::Conflict);
    ASSERT_EQ(model.workflowPrompt(), "recovery");
    select(*candidate);
    ASSERT_NO_FATAL_FAILURE(idle());
    ASSERT_TRUE(model.recoveryRequiresSaveAs());
    ASSERT_TRUE(control("recoveryConflictLabel")->property("visible").toBool());
    ASSERT_TRUE(controller.densityAvailability(id) && controller.densityAvailability(availableId));
    EXPECT_EQ(controller.densityAvailability(availableId)->access, CacheAccess::AvailableLimited);
    EXPECT_EQ(controller.densityAvailability(id)->access, CacheAccess::Missing);
    EXPECT_EQ(controller.activeDensityMapId(), id);
    EXPECT_TRUE(control("cacheStatusLabel")->property("text").toString().contains(QStringLiteral("Point Cache доступен")));
    const auto rows = model.densityMapRows();
    ASSERT_EQ(rows.size(), 2);
    for (qsizetype index = 0; index < rows.size(); ++index) {
        const auto name = QStringLiteral("densityMap_") + rows.at(index).toMap()["mapId"].toString();
        auto *mapRow = control(name.toLatin1().constData());
        ASSERT_TRUE(mapRow);
        const auto *label = mapRow->findChild<QObject *>(QStringLiteral("densityMapAccess"));
        const auto *title = mapRow->findChild<QObject *>(QStringLiteral("densityMapTitle"));
        ASSERT_TRUE(label && title);
        EXPECT_TRUE(label->property("text").toString().contains(index == 0 ? QStringLiteral("Доступна")
                                                                            : QStringLiteral("отсутствует")));
        EXPECT_EQ(title->property("text").toString().startsWith(QStringLiteral("Рабочая карта")), index == 1);
    }
    EXPECT_DOUBLE_EQ(model.cell(), .5);

    const auto stickyPath = recordPath(*candidate);
    const auto sticky = bytes(stickyPath);
    ASSERT_FALSE(sticky.isEmpty());
    const auto target = area.filePath("partial/project.pc2dproj");
    model.saveAs(); choose(target);
    ASSERT_EQ(model.workflowPrompt(), "partialSaveAs");
    click("cancelPartialSaveAsButton");
    ASSERT_NO_FATAL_FAILURE(idle());
    EXPECT_TRUE(model.recoveryRequiresSaveAs());
    EXPECT_EQ(bytes(stickyPath), sticky);
    EXPECT_EQ(bytes(explicitPath), explicitBytes);
    EXPECT_FALSE(QFile::exists(target));

    model.saveAs(); choose(target);
    ASSERT_EQ(model.workflowPrompt(), "partialSaveAs");
    auto *dialog = control("partialSaveAsDialog");
    ASSERT_TRUE(dialog);
    auto *confirm = dialog->findChild<QObject *>(QStringLiteral("confirmPartialSaveAsButton"));
    ASSERT_TRUE(confirm);
    ASSERT_TRUE(QMetaObject::invokeMethod(confirm, "clicked", Qt::DirectConnection));
    ASSERT_TRUE(controller.operation().active);
    EXPECT_EQ(controller.operation().kind, OperationKind::Save);
    const auto saveId = controller.operation().id;
    const auto finished = finishWithoutEvents(controller);
    RecoveryTestAccess::timers(controller);
    ASSERT_TRUE(finished);
    ASSERT_FALSE(OperationTestAccess::runner(controller).busy());
    EXPECT_EQ(controller.operation().id, saveId);
    EXPECT_EQ(controller.operation().status, OperationStatus::Succeeded);
    EXPECT_FALSE(model.recoveryRequiresSaveAs());
    EXPECT_FALSE(model.dirty());
    EXPECT_EQ(model.projectPath(), target);
    EXPECT_EQ(controller.activeDensityMapId(), id);
    EXPECT_EQ(bytes(explicitPath), explicitBytes);
    const auto accepted = decodeManifestV2(bytes(target), {4ULL << 20, 4096, 32});
    ASSERT_TRUE(accepted);
    EXPECT_DOUBLE_EQ(accepted.value().project.cell, .5);
    ASSERT_EQ(accepted.value().densityDatasets.size(), 2);
    EXPECT_EQ(accepted.value().densityDatasets.front().id, availableId);
    EXPECT_FALSE(accepted.value().densityDatasets.front().omission);
    EXPECT_EQ(accepted.value().densityDatasets.back().id, id);
    EXPECT_EQ(accepted.value().densityDatasets.back().omission, DatasetOmission::Missing);
}

} // namespace
