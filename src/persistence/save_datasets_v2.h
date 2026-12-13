#pragma once

#include "save_transaction_v2.h"

namespace cadcontour::persistence::detail {

struct SaveDatasetSpec {
    QString root;
    QString relativePath;
    std::variant<cache::CacheMetadata, DensityBinding> expected;
    std::optional<DatasetFileIdentity> identity;
};

struct DatasetAttempt {
    std::optional<DatasetOmission> unavailable;
    std::optional<SaveError> unavailableError;
    std::optional<DatasetFileIdentity> identity;
    std::unique_ptr<QFile> lease;
    std::optional<cache::PublishedFile> staged;

    std::uint32_t retainedHandles() const noexcept { return (lease ? 1U : 0U) + (staged ? 1U : 0U); }
};

struct DatasetTransferContext {
    const SaveV2Limits &limits;
    SaveV2Metrics &metrics;
    const SaveCallbacks &callbacks;
    std::function<void(SavePhase)> step;
    std::uint32_t liveHandles = 0;
    std::uint64_t retainedWorkingBytes = 0;
    std::uint64_t stagedBytes = 0;
    std::vector<std::byte> copyBuffer;
    cache::StagedFile::Write write;
    std::function<qint64(SavePhase, QIODevice &, char *, qint64)> read;
    std::function<std::uint64_t(std::uint64_t)> availableBytes;
};

SaveResult<DatasetAttempt> probeSaveDataset(const SaveDatasetSpec &spec, DatasetTransferContext &context);
SaveResult<DatasetAttempt> stageSaveDataset(const SaveDatasetSpec &spec, const QString &stagingPath,
    DatasetTransferContext &context);
SaveResult<DatasetAttempt> adoptSaveDataset(const SaveDatasetSpec &source, const SaveDatasetSpec &target,
    DatasetTransferContext &context);
SaveResult<std::monostate> publishSaveDataset(DatasetAttempt &attempt, const SaveDatasetSpec &target,
    DatasetTransferContext &context);
SaveResult<std::monostate> checkSaveDataset(const DatasetAttempt &attempt, const SaveDatasetSpec &target,
    DatasetTransferContext &context);

} // namespace cadcontour::persistence::detail
