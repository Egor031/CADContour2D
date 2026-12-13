#include "persistence/save_transaction_v2_test_access.h"

#include <QCoreApplication>
#include <QFileInfo>

#define NOMINMAX
#include <Windows.h>

using namespace cadcontour::persistence;

int main(int argc, char **argv)
{
    const QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.size() != 4 || (args[1] != u"before" && args[1] != u"after")) return 2;
    const OpenV2Limits validation{{4ULL << 20, 16384, 32}, {4ULL << 20, 0, 4},
        {4ULL << 20, 8ULL << 20, 64ULL << 20}, 1048576};
    auto loaded = loadProjectV2(args[2], validation);
    if (!loaded) return 3;
    auto &source = loaded.value();
    auto saved = std::make_shared<SavedProjectV2>();
    saved->snapshot = source.snapshot;
    saved->manifestPath = source.manifestPath;
    saved->manifestDigest = source.manifestDigest;
    saved->pointCache = source.pointCache;
    saved->pointCacheIdentity = source.pointCacheIdentity;
    for (const auto &map : source.densityMaps)
        saved->density.push_back({map.id, map.binding, map.availability.identity});

    SaveInputV2 input;
    input.snapshot = saved->snapshot;
    input.snapshot.project.cell = 0.875;
    input.pointCache = saved->pointCache;
    input.pointCacheIdentity = saved->pointCacheIdentity;
    input.density = saved->density;
    input.targetPath = args[3];
    input.previous = std::shared_ptr<const SavedProjectV2>(saved);
    input.saveAs = QFileInfo(args[2]).absoluteFilePath() != QFileInfo(args[3]).absoluteFilePath();
    input.contextId = QUuid::createUuid();
    input.limits = {validation, 16ULL << 20, 96ULL << 20, 32};

    const auto crashPhase = args[1] == u"before" ? SavePhase::ManifestCommit : SavePhase::Receipt;
    auto result = SaveTransactionV2TestAccess::prepare(std::move(input), {}, {
        [crashPhase](SavePhase phase) {
            if (phase == crashPhase) TerminateProcess(GetCurrentProcess(), 73);
        }, {}, {}});
    auto *transaction = std::get_if<std::unique_ptr<SaveTransactionV2>>(&result);
    if (!transaction || !*transaction) return 4;
    const auto receipt = (*transaction)->commit(true);
    return receipt.publication == SavePublication::Persisted ? 5 : 6;
}
