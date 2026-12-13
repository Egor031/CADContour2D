#pragma once

#include "save_transaction_v2.h"

namespace cadcontour::persistence {

class SaveTransactionV2TestAccess {
public:
    struct Hooks {
        std::function<void(SavePhase)> phase;
        std::function<qint64(QIODevice &, const char *, qint64)> write;
        std::function<bool(QSaveFile &)> commit;
        std::function<qint64(SavePhase, QIODevice &, char *, qint64)> read;
        std::function<std::uint64_t(std::uint64_t)> availableBytes;
    };

    static SavePreparationV2 prepare(SaveInputV2 input, SaveCallbacks callbacks, Hooks hooks);
};

} // namespace cadcontour::persistence
