#include "persistence/recovery_store.h"
#include "recovery_test_access.h"

#include <QCoreApplication>
#include <QFile>

#define NOMINMAX
#include <Windows.h>

#include <cstdio>

namespace {

using namespace cadcontour::persistence;
constexpr OpenV2Limits openLimits{{1ULL << 20, 4096, 32}, {4ULL << 20, 0, 4},
    {4ULL << 20, 4ULL << 20, 64ULL << 20}, 0};

int failure(const Error &error)
{
    std::fprintf(stderr, "%s: %s\n", qPrintable(error.field), qPrintable(error.detail));
    return 3;
}

void crash()
{
    // Terminate while the worker still owns its transaction/lease. No C++ cleanup runs.
    TerminateProcess(GetCurrentProcess(), 78);
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.size() != 5) return 2;
    const auto action = args[1];
    const auto root = args[2];
    const auto session = QUuid(args[3]);
    const auto current = discoverCatalogRecovery(root);
    if (!current) return failure(current.error());
    if (current.value().size() > 1 || session.isNull()) return 4;
    const RecoveryCandidate *prior = current.value().empty() ? nullptr : &current.value().front();
    if (prior && (!prior->record || prior->sessionId != session)) return 5;

    if (action == u"reopen") {
        if (!prior || prior->session != RecoverySessionState::Closed) return 6;
        const auto restored = restoreCatalogRecovery(root, *prior, {}, openLimits);
        if (!restored) return failure(restored.error());
        if (restored.value().source->disposition != RecoveryDisposition::Open) return 7;
        crash();
    }

    if (action != u"before" && action != u"after") return 8;
    QFile seed(args[4]);
    if (!seed.open(QIODevice::ReadOnly)) return 9;
    const auto decoded = decodeRecoveryV3(seed.readAll(), session, {});
    if (!decoded) return failure(decoded.error());
    seed.close();
    auto record = *decoded.value();
    record.digest = prior ? prior->record->digest : QByteArray{};
    const auto point = action == u"before" ? RecoveryPhase::BeforeCommit : RecoveryPhase::Published;
    auto hooks = std::make_shared<RecoveryTransactionTestAccess::Hooks>();
    hooks->phase = [point](RecoveryPhase phase) { if (phase == point) crash(); };
    auto ready = RecoveryTransactionTestAccess::prepare(root, std::move(record), {}, {}, {}, std::move(hooks));
    if (!ready) return failure(ready.error());
    ready.value()->commit();
    return 10; // The requested phase must terminate the process.
}
