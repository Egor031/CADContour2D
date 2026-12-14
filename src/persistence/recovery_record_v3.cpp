#include "recovery_record_v3.h"

#include "project_open_details.h"
#include "project_storage.h"
#include "recovery_store.h"

#include <QCryptographicHash>
#include <QHash>
#include <QSet>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <limits>

namespace cadcontour::persistence {
namespace {

constexpr QByteArrayView signature("PC2D-RECOVERY 3");
constexpr qsizetype maxPathUnits = 32767;
constexpr std::uint64_t maxPathUtf8Bytes = 3 * maxPathUnits;
constexpr qsizetype checksumLineBytes = 65;

Error recordError(ErrorCode code, QString detail)
{
    return {code, QStringLiteral("recovery"), std::move(detail)};
}

[[noreturn]] void budgetExhausted()
{
    auto error = recordError(ErrorCode::ResourceExhausted, QStringLiteral("Recovery record admission budget exhausted"));
    error.admissionBudgetExceeded = true;
    throw error;
}

Error allocationFailure()
{
    return recordError(ErrorCode::ResourceExhausted, QStringLiteral("Recovery record allocation failed"));
}

void checkpoint(const std::function<bool()> &cancelled)
{
    if (cancelled && cancelled())
        throw recordError(ErrorCode::Cancelled, QStringLiteral("Recovery record processing cancelled"));
}

void checkRecordBudget(std::uint64_t limit)
{
    if (!limit || limit >= std::uint64_t(std::numeric_limits<qsizetype>::max())) budgetExhausted();
}

QByteArray hash(QByteArrayView bytes)
{
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
}

QByteArrayView idBytes(const auto &id)
{
    return {reinterpret_cast<const char *>(id.bytes.data()), qsizetype(id.bytes.size())};
}

QByteArray uuidText(QUuid id)
{
    return id.toString(QUuid::WithoutBraces).toLatin1();
}

template<class Id> Id parseId(QByteArrayView text)
{
    const auto uuid = text.size() == 36 ? QUuid::fromString(QString::fromLatin1(text)) : QUuid{};
    if (uuid.isNull() || uuidText(uuid) != text)
        throw recordError(ErrorCode::InvalidReference, QStringLiteral("Invalid recovery dataset identity"));
    Id id;
    const auto bytes = uuid.toRfc4122();
    std::memcpy(id.bytes.data(), bytes.constData(), id.bytes.size());
    return id;
}

QByteArrayView nextField(QByteArrayView &remaining, char separator)
{
    const auto end = remaining.indexOf(separator);
    if (end < 0) throw recordError(ErrorCode::InvalidValue, QStringLiteral("Incomplete recovery record framing"));
    const auto value = remaining.first(end);
    remaining = remaining.sliced(end + 1);
    return value;
}

QByteArray canonicalBase64(QByteArrayView line, std::uint64_t maxBytes)
{
    if (line.isEmpty()) return {};
    if (line.size() % 4)
        throw recordError(ErrorCode::InvalidValue, QStringLiteral("Invalid recovery base64 length"));
    const auto padding = line.endsWith("==") ? 2 : line.endsWith('=') ? 1 : 0;
    if (std::uint64_t(line.size() / 4 * 3 - padding) > maxBytes) budgetExhausted();
    const auto wire = QByteArray::fromRawData(line.data(), line.size());
    auto decoded = QByteArray::fromBase64Encoding(wire, QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || decoded.decoded.toBase64() != line)
        throw recordError(ErrorCode::InvalidValue, QStringLiteral("Invalid canonical recovery base64"));
    return std::move(decoded.decoded);
}

QString pathText(QByteArrayView line)
{
    const auto utf8 = canonicalBase64(line, maxPathUtf8Bytes);
    const auto path = QString::fromUtf8(utf8);
    if (path.size() > maxPathUnits || path.toUtf8() != utf8)
        throw recordError(ErrorCode::InvalidReference, QStringLiteral("Invalid UTF-8 recovery path"));
    return path;
}

void checkBaseline(const RecoveryStateV3 &state, bool requiresSaveAs)
{
    if (!state.baseline) {
        if (requiresSaveAs)
            throw recordError(ErrorCode::InvalidValue, QStringLiteral("Missing recovery conflict provenance"));
        return;
    }
    const auto &baseline = *state.baseline;
    if (!validateRecoveryAbsolutePath(baseline.manifestPath)
        || (baseline.manifestPath.startsWith(u"//") && baseline.manifestPath.count(u'/') == 3)
        || !baseline.manifestPath.endsWith(u".pc2dproj", Qt::CaseInsensitive))
        throw recordError(ErrorCode::InvalidReference, QStringLiteral("Invalid explicit recovery baseline path"));
    if (baseline.manifestDigest.size() != 32
        || recoveryBaseSnapshot(baseline.snapshot).projectId != recoveryBaseSnapshot(state.snapshot).projectId)
        throw recordError(ErrorCode::InvalidValue, QStringLiteral("Invalid explicit recovery baseline identity or digest"));
}

std::size_t bindingCount(const RecoverySnapshot &snapshot)
{
    const auto *v2 = std::get_if<ProjectSnapshotV2>(&snapshot);
    return v2 ? v2->densityMaps.size() + 1 : 1;
}

void checkBindings(const RecoveryStateV3 &state, std::uint64_t remainingBytes,
    const std::function<bool()> &cancelled)
{
    if (state.bindings.size() != bindingCount(state.snapshot))
        throw recordError(ErrorCode::InvalidReference, QStringLiteral("Expected exactly one recovery binding per dataset"));
    QSet<QByteArrayView> densityIds;
    if (const auto *v2 = std::get_if<ProjectSnapshotV2>(&state.snapshot)) {
        for (const auto &map : v2->densityMaps) densityIds.insert(idBytes(map.id));
    }
    bool cacheSeen = false;
    QSet<QString> absoluteNames;
    for (const auto &binding : state.bindings) {
        checkpoint(cancelled);
        // UTF-8 and its base64 representation cannot be shorter than the source
        // code units. Bound the total path data before keeping the duplicate check.
        const auto rootUnits = std::uint64_t(binding.root.size());
        const auto relativeUnits = std::uint64_t(binding.relativePath.size());
        if (rootUnits > remainingBytes || relativeUnits > remainingBytes - rootUnits) budgetExhausted();
        remainingBytes -= rootUnits + relativeUnits;
        if (const auto *id = std::get_if<cache::CacheId>(&binding.id)) {
            if (cacheSeen || *id != recoveryBaseSnapshot(state.snapshot).pointCacheId)
                throw recordError(ErrorCode::InvalidReference, QStringLiteral("Foreign or duplicate C1 recovery binding"));
            cacheSeen = true;
        } else if (!densityIds.remove(idBytes(std::get<DensityMapId>(binding.id)))) {
            throw recordError(ErrorCode::InvalidReference, QStringLiteral("Foreign or duplicate D recovery binding"));
        }
        if (auto status = validateDatasetRoot(binding.root); !status) throw status.error();
        const auto separator = binding.root.endsWith(u'/') ? QString{} : QStringLiteral("/");
        if (binding.relativePath.size() > maxPathUnits - binding.root.size() - separator.size())
            throw recordError(ErrorCode::InvalidReference, QStringLiteral("Recovery dataset path is too long"));
        if (auto status = validateDatasetPath(binding.relativePath); !status) throw status.error();
        const auto name = (binding.root + separator + binding.relativePath).toCaseFolded();
        if (absoluteNames.contains(name))
            throw recordError(ErrorCode::InvalidReference, QStringLiteral("Duplicate physical recovery dataset name"));
        absoluteNames.insert(name);
    }
}

RecoverySnapshot decodeSnapshot(QByteArrayView line, ManifestLimits limits)
{
    auto result = decodeRecoverySnapshot(canonicalBase64(line, limits.maxBytes), limits);
    if (!result) throw result.error();
    return std::move(result.value());
}

RecoveryBinding decodeBinding(QByteArrayView line)
{
    const auto kind = nextField(line, ' ');
    const auto uuid = nextField(line, ' ');
    const auto root = nextField(line, ' ');
    RecoveryDatasetId id;
    if (kind == "C1") id = parseId<cache::CacheId>(uuid);
    else if (kind == "D") id = parseId<DensityMapId>(uuid);
    else throw recordError(ErrorCode::InvalidReference, QStringLiteral("Unknown recovery dataset type"));
    return {id, pathText(root), pathText(line)};
}

QByteArray encodeBinding(const RecoveryBinding &binding)
{
    const QByteArrayView bytes = std::visit([](const auto &id) { return idBytes(id); }, binding.id);
    return QByteArray(std::holds_alternative<cache::CacheId>(binding.id) ? "C1 " : "D ")
        + uuidText(QUuid::fromRfc4122(bytes)) + ' ' + binding.root.toUtf8().toBase64()
        + ' ' + binding.relativePath.toUtf8().toBase64();
}

std::size_t readBindingCount(QByteArrayView value)
{
    if (value.empty() || value.front() == '0')
        throw recordError(ErrorCode::InvalidValue, QStringLiteral("Invalid recovery binding count"));
    std::size_t count = 0;
    const auto result = std::from_chars(value.begin(), value.end(), count);
    if (result.ec != std::errc{} || result.ptr != value.end())
        throw recordError(ErrorCode::InvalidValue, QStringLiteral("Invalid recovery binding count"));
    return count;
}

bool sameBits(double a, double b)
{
    return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b);
}

bool sameMap(const DensityMapMetadata &a, const DensityMapMetadata &b)
{
    return a.id == b.id && a.cacheId == b.cacheId && sameBits(a.cell, b.cell)
        && sameBits(a.bounds.minX, b.bounds.minX) && sameBits(a.bounds.minY, b.bounds.minY)
        && sameBits(a.bounds.maxX, b.bounds.maxX) && sameBits(a.bounds.maxY, b.bounds.maxY)
        && a.width == b.width && a.height == b.height && a.method == b.method
        && a.tileSide == b.tileSide && a.constructionGroupSide == b.constructionGroupSide;
}

// Binding and descriptor arrays are sets by typed ID. The common same-order case
// needs no map allocation. Hash keys borrow from arrays held for the whole call.
template<class Entry, class Key, class Equal>
bool sameById(const std::vector<Entry> &a, const std::vector<Entry> &b, Key key, Equal equal)
{
    if (a.size() != b.size()) return false;
    const auto ordered = [&](const Entry &left, const Entry &right) {
        return key(left) == key(right) && equal(left, right);
    };
    if (std::equal(a.begin(), a.end(), b.begin(), ordered)) return true;
    QHash<decltype(key(b.front())), const Entry *> index;
    index.reserve(qsizetype(b.size()));
    for (const auto &entry : b) index.insert(key(entry), &entry);
    for (const auto &entry : a) {
        const auto *other = index.value(key(entry), nullptr);
        if (!other || !equal(entry, *other)) return false;
    }
    return true;
}

} // namespace

Result<QByteArray> encodeRecoverySnapshot(const RecoverySnapshot &snapshot, ManifestLimits limits)
{
    if (const auto *v1 = std::get_if<ProjectSnapshot>(&snapshot)) return encodeManifest(*v1, limits);
    return encodeManifestV2(std::get<ProjectSnapshotV2>(snapshot), limits);
}

Result<RecoverySnapshot> decodeRecoverySnapshot(const QByteArray &bytes, ManifestLimits limits)
{
    auto v1 = decodeManifest(bytes, limits);
    if (v1) return RecoverySnapshot(std::move(v1.value()));
    if (v1.error().code != ErrorCode::UnsupportedVersion || v1.error().field != u"version") return v1.error();
    auto v2 = decodeManifestV2(bytes, limits);
    if (!v2) return v2.error();
    return RecoverySnapshot(std::move(v2.value()));
}

const ProjectSnapshot &recoveryBaseSnapshot(const RecoverySnapshot &snapshot) noexcept
{
    if (const auto *v1 = std::get_if<ProjectSnapshot>(&snapshot)) return *v1;
    return std::get<ProjectSnapshotV2>(snapshot).project;
}

bool validateRecoveryAbsolutePath(const QString &path)
{
    return bool(validateDatasetRoot(path));
}

Result<QByteArray> encodeRecoveryV3(const RecoveryRecord &record, RecoveryLimits limits,
    const std::function<bool()> &cancelled)
{
    try {
        checkRecordBudget(limits.maxRecordBytes);
        checkpoint(cancelled);
        if (record.sessionId.isNull() || !record.catalogState || record.state || record.baseline)
            throw recordError(ErrorCode::InvalidValue, QStringLiteral("Invalid recovery v3 record state"));
        const auto &state = *record.catalogState;
        checkBaseline(state, record.requiresSaveAs);

        QByteArray bytes;
        const auto append = [&](QByteArrayView line) {
            if (std::uint64_t(line.size()) >= limits.maxRecordBytes - std::uint64_t(bytes.size())) budgetExhausted();
            bytes.append(line);
            bytes += '\n';
        };
        const auto appendSnapshot = [&](const RecoverySnapshot &snapshot) {
            auto manifest = limits.manifest;
            const auto remaining = limits.maxRecordBytes - std::uint64_t(bytes.size());
            if (!remaining) budgetExhausted();
            manifest.maxBytes = (std::min)(manifest.maxBytes, (remaining - 1) / 4 * 3);
            auto encoded = encodeRecoverySnapshot(snapshot, manifest);
            if (!encoded) throw encoded.error();
            append(encoded.value().toBase64());
            checkpoint(cancelled);
        };
        append(signature);
        append(uuidText(record.sessionId));
        switch (record.disposition) {
        case RecoveryDisposition::Open: append("open"); break;
        case RecoveryDisposition::Closed: append("closed"); break;
        case RecoveryDisposition::Rejected: append("rejected"); break;
        default: throw recordError(ErrorCode::InvalidValue, QStringLiteral("Unknown recovery disposition"));
        }
        appendSnapshot(state.snapshot);
        if (state.baseline) {
            append(state.baseline->manifestPath.toUtf8().toBase64());
            appendSnapshot(state.baseline->snapshot);
            append(state.baseline->manifestDigest.toHex());
        } else {
            append({});
            append({});
            append({});
        }
        append(record.requiresSaveAs ? "1" : "0");
        checkBindings(state, limits.maxRecordBytes - std::uint64_t(bytes.size()), cancelled);
        append(QByteArray::number(qulonglong(state.bindings.size())));
        for (const auto &binding : state.bindings) {
            checkpoint(cancelled);
            append(encodeBinding(binding));
        }
        append(hash(bytes).toHex());
        checkpoint(cancelled);
        return bytes;
    } catch (const Error &error) { return error; }
      catch (const std::bad_alloc &) { return allocationFailure(); }
}

Result<std::shared_ptr<const RecoveryRecord>> decodeRecoveryV3(const QByteArray &bytes, QUuid session,
    RecoveryLimits limits, const std::function<bool()> &cancelled)
{
    try {
        checkRecordBudget(limits.maxRecordBytes);
        checkpoint(cancelled);
        if (std::uint64_t(bytes.size()) > limits.maxRecordBytes) budgetExhausted();
        if (bytes.size() <= checksumLineBytes || !bytes.endsWith('\n'))
            throw recordError(ErrorCode::InvalidValue, QStringLiteral("Incomplete recovery record checksum"));
        auto fields = QByteArrayView(bytes).chopped(checksumLineBytes);
        const auto checksum = QByteArrayView(bytes).last(checksumLineBytes).first(checksumLineBytes - 1);
        if (hash(fields).toHex() != checksum)
            throw recordError(ErrorCode::InvalidValue, QStringLiteral("Recovery record checksum mismatch"));
        const auto line = [&] { return nextField(fields, '\n'); };
        if (line() != signature)
            throw recordError(ErrorCode::UnsupportedVersion, QStringLiteral("Unsupported recovery format/version"));
        if (session.isNull() || line() != uuidText(session))
            throw recordError(ErrorCode::InvalidValue, QStringLiteral("Recovery record identity mismatch"));
        auto record = std::make_shared<RecoveryRecord>();
        record->sessionId = session;
        const auto disposition = line();
        if (disposition == "open") record->disposition = RecoveryDisposition::Open;
        else if (disposition == "closed") record->disposition = RecoveryDisposition::Closed;
        else if (disposition == "rejected") record->disposition = RecoveryDisposition::Rejected;
        else throw recordError(ErrorCode::InvalidValue, QStringLiteral("Unknown recovery disposition"));

        auto state = std::make_shared<RecoveryStateV3>();
        state->snapshot = decodeSnapshot(line(), limits.manifest);
        checkpoint(cancelled);
        const auto baselinePath = line();
        const auto baselineSnapshot = line();
        const auto baselineHex = line();
        if (!baselinePath.isEmpty()) {
            if (baselineHex.size() != 64)
                throw recordError(ErrorCode::InvalidValue, QStringLiteral("Invalid explicit recovery digest length"));
            const auto digest = QByteArray::fromHex(QByteArray::fromRawData(baselineHex.data(), baselineHex.size()));
            if (digest.toHex() != baselineHex)
                throw recordError(ErrorCode::InvalidValue, QStringLiteral("Invalid explicit recovery digest"));
            state->baseline = RecoveryBaseline{decodeSnapshot(baselineSnapshot, limits.manifest), pathText(baselinePath), digest};
        } else if (!baselineSnapshot.isEmpty() || !baselineHex.isEmpty()) {
            throw recordError(ErrorCode::InvalidValue, QStringLiteral("Incomplete explicit recovery baseline"));
        }
        checkpoint(cancelled);
        const auto sticky = line();
        if (sticky != "0" && sticky != "1")
            throw recordError(ErrorCode::InvalidValue, QStringLiteral("Invalid recovery conflict flag"));
        record->requiresSaveAs = sticky == "1";
        checkBaseline(*state, record->requiresSaveAs);
        const auto count = readBindingCount(line());
        if (count != bindingCount(state->snapshot) || count > std::size_t(fields.size() / 40))
            throw recordError(ErrorCode::InvalidReference, QStringLiteral("Invalid recovery binding table size"));
        state->bindings.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            checkpoint(cancelled);
            state->bindings.push_back(decodeBinding(line()));
        }
        if (!fields.isEmpty())
            throw recordError(ErrorCode::InvalidValue, QStringLiteral("Trailing recovery record data"));
        checkBindings(*state, std::uint64_t(bytes.size()), cancelled);
        record->catalogState = std::move(state);
        record->digest = hash(bytes);
        checkpoint(cancelled);
        return std::shared_ptr<const RecoveryRecord>(std::move(record));
    } catch (const Error &error) { return error; }
      catch (const std::bad_alloc &) { return allocationFailure(); }
}

bool matchesRecoveryContent(const RecoverySnapshot &a, const RecoverySnapshot &b)
{
    const auto &left = recoveryBaseSnapshot(a);
    const auto &right = recoveryBaseSnapshot(b);
    if (left.projectId != right.projectId || !sameBits(left.cell, right.cell) || left.pointCacheId != right.pointCacheId
        || left.source.bytes != right.source.bytes || left.source.lines != right.source.lines
        || (left.source.path != right.source.path
            && std::filesystem::path(left.source.path.toStdWString()) != std::filesystem::path(right.source.path.toStdWString()))
        || left.datasets.size() != 1 || right.datasets.size() != 1
        || !detail::pointCacheMetadataMatches(left.datasets.front().metadata, right.datasets.front().metadata)) return false;

    const auto *v2a = std::get_if<ProjectSnapshotV2>(&a);
    const auto *v2b = std::get_if<ProjectSnapshotV2>(&b);
    const auto empty = [](const ProjectSnapshotV2 *v2) {
        return !v2 || (v2->densityMaps.empty() && v2->densityDatasets.empty() && !v2->activeDensityMapId);
    };
    if (empty(v2a) || empty(v2b)) return empty(v2a) && empty(v2b);
    // Both codecs require the fixed raster mapping and the only supported Rough
    // state, empty. Descriptors may arrive in a different order than the catalog.
    return v2a->activeDensityMapId == v2b->activeDensityMapId
        && std::equal(v2a->densityMaps.begin(), v2a->densityMaps.end(),
                      v2b->densityMaps.begin(), v2b->densityMaps.end(), sameMap)
        && sameById(v2a->densityDatasets, v2b->densityDatasets,
            [](const DensityDatasetDescriptor &d) { return idBytes(d.id); },
            [](const DensityDatasetDescriptor &l, const DensityDatasetDescriptor &r) {
                return l.formatVersion == r.formatVersion && l.fingerprint.fileSize == r.fingerprint.fileSize
                    && l.fingerprint.envelopeSha256 == r.fingerprint.envelopeSha256;
            });
}

bool matchesRecoveryPublication(const RecoveryStateV3 &a, const RecoveryStateV3 &b)
{
    if (a.snapshot.index() != b.snapshot.index() || a.baseline.has_value() != b.baseline.has_value()) return false;
    if (a.baseline && (a.baseline->snapshot.index() != b.baseline->snapshot.index()
        || a.baseline->manifestPath != b.baseline->manifestPath || a.baseline->manifestDigest != b.baseline->manifestDigest
        || !matchesRecoveryContent(a.baseline->snapshot, b.baseline->snapshot))) return false;
    return matchesRecoveryContent(a.snapshot, b.snapshot)
        && sameById(a.bindings, b.bindings, [](const RecoveryBinding &binding) {
            return std::pair{binding.id.index(), std::visit([](const auto &id) { return idBytes(id); }, binding.id)};
        }, std::equal_to<>{});
}

} // namespace cadcontour::persistence
