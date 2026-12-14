#pragma once

#include "project_manifest.h"

#include <functional>

namespace cadcontour::persistence {

using RecoverySnapshot = std::variant<ProjectSnapshot, ProjectSnapshotV2>;
using RecoveryDatasetId = std::variant<cache::CacheId, DensityMapId>;

struct RecoveryBinding {
    RecoveryDatasetId id;
    QString root;
    QString relativePath;
    bool operator==(const RecoveryBinding &) const = default;
};

struct RecoveryBaseline {
    RecoverySnapshot snapshot;
    QString manifestPath;
    QByteArray manifestDigest;
};

// Storage references are captured together with the logical snapshot. Availability
// is observed at Restore, without mutating these references or publication provenance.
struct RecoveryStateV3 {
    RecoverySnapshot snapshot;
    std::vector<RecoveryBinding> bindings;
    std::optional<RecoveryBaseline> baseline;
};

struct RecoveryRecord;
struct RecoveryLimits;

Result<QByteArray> encodeRecoveryV3(const RecoveryRecord &record, RecoveryLimits limits,
    const std::function<bool()> &cancelled = {});
Result<std::shared_ptr<const RecoveryRecord>> decodeRecoveryV3(const QByteArray &bytes, QUuid session,
    RecoveryLimits limits, const std::function<bool()> &cancelled = {});
Result<QByteArray> encodeRecoverySnapshot(const RecoverySnapshot &snapshot, ManifestLimits limits);
Result<RecoverySnapshot> decodeRecoverySnapshot(const QByteArray &bytes, ManifestLimits limits);
const ProjectSnapshot &recoveryBaseSnapshot(const RecoverySnapshot &snapshot) noexcept;
bool validateRecoveryAbsolutePath(const QString &path);

// Both inputs must have passed the manifest codec. User content includes the
// retained D fingerprint associated with each immutable DensityMapId.
bool matchesRecoveryContent(const RecoverySnapshot &a, const RecoverySnapshot &b);
// Additionally guard against reusing stale physical references or explicit save
// provenance. Compare the record's disposition and requiresSaveAs separately.
bool matchesRecoveryPublication(const RecoveryStateV3 &a, const RecoveryStateV3 &b);

} // namespace cadcontour::persistence
