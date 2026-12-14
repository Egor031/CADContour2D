#include "project_manifest.h"
#include "project_storage.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>

namespace cadcontour::persistence {
namespace {
[[noreturn]] void fail(ErrorCode code, QString field, QString detail)
{
    throw Error{code, std::move(field), std::move(detail)};
}
Error resource()
{
    return {ErrorCode::ResourceExhausted, {}, QStringLiteral("Manifest admission budget exhausted"), 0, true};
}
Error allocationFailure()
{
    return {ErrorCode::ResourceExhausted, {}, QStringLiteral("Manifest allocation failed")};
}
QString uuidText(const auto &id)
{
    return QUuid::fromRfc4122(QByteArrayView(reinterpret_cast<const char *>(id.bytes.data()), 16))
        .toString(QUuid::WithoutBraces);
}
QUuid uuid(const QString &text, const QString &field)
{
    const QUuid value(text);
    if (value.isNull() || value.toString(QUuid::WithoutBraces) != text)
        fail(ErrorCode::InvalidValue, field, QStringLiteral("Expected a nonzero canonical lowercase UUID"));
    return value;
}
template<class Id> Id idValue(QUuid value)
{
    Id id;
    const auto bytes = value.toRfc4122();
    std::memcpy(id.bytes.data(), bytes.constData(), id.bytes.size());
    return id;
}
bool validText(const QString &text)
{
    for (qsizetype i = 0; i < text.size(); ++i) {
        if (text[i].unicode() == 0) return false;
        if (text[i].isHighSurrogate()) {
            if (++i >= text.size() || !text[i].isLowSurrogate()) return false;
        } else if (text[i].isLowSurrogate()) return false;
    }
    return true;
}
QString decimal(double value)
{
    std::array<char, 64> buffer{};
    const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value,
                                      std::chars_format::general, std::numeric_limits<double>::max_digits10);
    if (result.ec != std::errc{}) fail(ErrorCode::NumericRange, {}, QStringLiteral("Binary64 encoding failed"));
    return QString::fromLatin1(buffer.data(), static_cast<qsizetype>(result.ptr - buffer.data()));
}
bool digit(char c) { return c >= '0' && c <= '9'; }
bool numericStart(char c) { return digit(c) || c == '-' || c == '+' || c == '.'; }
bool decimalSyntax(const QByteArray &s, bool integer)
{
    qsizetype i = 0;
    if (!integer && i < s.size() && s[i] == '-') ++i;
    if (i == s.size() || !digit(s[i])) return false;
    if (s[i++] != '0') while (i < s.size() && digit(s[i])) ++i;
    if (!integer && i < s.size() && s[i] == '.') {
        const auto start = ++i;
        while (i < s.size() && digit(s[i])) ++i;
        if (i == start) return false;
    }
    if (!integer && i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
        const auto start = i;
        while (i < s.size() && digit(s[i])) ++i;
        if (i == start) return false;
    }
    return i == s.size();
}
template<class T> T number(const QString &text, const QString &field)
{
    const auto s = text.toLatin1();
    if (!decimalSyntax(s, std::is_integral_v<T>))
        fail(ErrorCode::InvalidValue, field, QStringLiteral("Expected a complete decimal string"));
    T value{};
    const auto converted = [&] {
        if constexpr (std::is_integral_v<T>) return std::from_chars(s.data(), s.data() + s.size(), value);
        else return std::from_chars(s.data(), s.data() + s.size(), value, std::chars_format::general);
    }();
    if (converted.ec == std::errc::result_out_of_range)
        fail(ErrorCode::NumericRange, field, QStringLiteral("Decimal outside representable range"));
    if (converted.ec != std::errc{} || converted.ptr != s.data() + s.size())
        fail(ErrorCode::InvalidValue, field, QStringLiteral("Invalid decimal value"));
    if constexpr (!std::is_integral_v<T>) {
        if (!std::isfinite(value)) fail(ErrorCode::NumericRange, field, QStringLiteral("Nonfinite binary64"));
    }
    return value;
}
QJsonValue required(const QJsonObject &object, const char *name, QJsonValue::Type type)
{
    const auto field = QString::fromLatin1(name);
    if (!object.contains(field)) fail(ErrorCode::MissingField, field, QStringLiteral("Required field is absent"));
    const auto value = object.value(field);
    if (value.type() != type) fail(ErrorCode::InvalidType, field, QStringLiteral("Unexpected JSON type"));
    return value;
}
QString string(const QJsonObject &o, const char *name)
{
    auto s = required(o, name, QJsonValue::String).toString();
    if (!validText(s)) fail(ErrorCode::InvalidValue, QString::fromLatin1(name), QStringLiteral("Invalid Unicode string"));
    return s;
}
QJsonObject object(const QJsonObject &o, const char *name)
{
    return required(o, name, QJsonValue::Object).toObject();
}
void fields(const QJsonObject &o, std::initializer_list<const char *> names)
{
    for (auto i = o.begin(); i != o.end(); ++i) {
        bool known = false;
        for (auto name : names) known |= i.key() == QLatin1StringView(name);
        if (!known) fail(ErrorCode::UnsupportedFormat, i.key(), QStringLiteral("Unknown semantic field"));
    }
}
std::uint32_t versionNumber(const QJsonObject &o, const char *name)
{
    const auto v = required(o, name, QJsonValue::Double).toDouble();
    if (!std::isfinite(v) || v < 0 || std::floor(v) != v || v > std::numeric_limits<std::uint32_t>::max())
        fail(ErrorCode::NumericRange, QString::fromLatin1(name), QStringLiteral("Expected uint32 version"));
    return static_cast<std::uint32_t>(v);
}

void version(const QJsonObject &o, const char *name, std::uint32_t expected)
{
    if (versionNumber(o, name) != expected)
        fail(ErrorCode::UnsupportedVersion, QString::fromLatin1(name),
             QStringLiteral("Only version %1 is supported").arg(expected));
}

unsigned unicodeEscape(const QByteArray &bytes, qsizetype &position)
{
    if (bytes.size() - position < 4)
        fail(ErrorCode::InvalidJson, {}, QStringLiteral("Truncated Unicode escape"));
    unsigned value = 0;
    for (int n = 0; n < 4; ++n) {
        const auto c = bytes[position++];
        unsigned hex;
        if (digit(c)) hex = c - '0';
        else if (c >= 'a' && c <= 'f') hex = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') hex = c - 'A' + 10;
        else fail(ErrorCode::InvalidJson, {}, QStringLiteral("Invalid Unicode escape digit"));
        value = (value << 4) | hex;
    }
    return value;
}
qsizetype stringEnd(const QByteArray &bytes, qsizetype start)
{
    auto position = start + 1;
    while (position < bytes.size()) {
        const auto c = static_cast<unsigned char>(bytes[position++]);
        if (c == '"') return position;
        if (c < 0x20) fail(ErrorCode::InvalidJson, {}, QStringLiteral("Unescaped JSON control character"));
        if (c != '\\') continue;
        if (position == bytes.size())
            fail(ErrorCode::InvalidJson, {}, QStringLiteral("Truncated JSON escape"));
        switch (bytes[position++]) {
        case '"': case '\\': case '/': case 'b': case 'f': case 'n': case 'r': case 't': break;
        case 'u': {
            const auto unit = unicodeEscape(bytes, position);
            if (unit >= 0xd800 && unit <= 0xdbff) {
                if (bytes.size() - position < 2 || bytes[position] != '\\' || bytes[position + 1] != 'u')
                    fail(ErrorCode::InvalidJson, {}, QStringLiteral("Missing low surrogate escape"));
                position += 2;
                const auto low = unicodeEscape(bytes, position);
                if (low < 0xdc00 || low > 0xdfff)
                    fail(ErrorCode::InvalidJson, {}, QStringLiteral("Invalid low surrogate escape"));
            } else if (unit >= 0xdc00 && unit <= 0xdfff) {
                fail(ErrorCode::InvalidJson, {}, QStringLiteral("Unpaired low surrogate escape"));
            }
            break;
        }
        default: fail(ErrorCode::InvalidJson, {}, QStringLiteral("Invalid JSON string escape"));
        }
    }
    fail(ErrorCode::InvalidJson, {}, QStringLiteral("Unterminated JSON string"));
}

// Runs before Qt builds a DOM. Qt remains the JSON grammar parser; this pass bounds
// structure and rejects permissive string/number parsing and duplicate decoded keys.
void preflight(const QByteArray &bytes, ManifestLimits limits)
{
    if (!limits.maxBytes || !limits.maxTokens || !limits.maxDepth
        || static_cast<std::uint64_t>(bytes.size()) > limits.maxBytes) throw resource();
    if (!bytes.isValidUtf8()) fail(ErrorCode::InvalidJson, {}, QStringLiteral("Invalid UTF-8"));
    struct Frame { char kind; QSet<QString> keys; };
    std::vector<Frame> stack;
    std::uint64_t tokens = 0;
    auto token = [&] { if (tokens == limits.maxTokens) throw resource(); ++tokens; };
    auto white = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    for (qsizetype i = 0; i < bytes.size();) {
        const auto c = bytes[i];
        if (white(c) || c == ':' || c == ',') { ++i; continue; }
        if (c == '{' || c == '[') {
            token();
            if (stack.size() >= limits.maxDepth) throw resource();
            stack.push_back({c, {}}); ++i;
        } else if (c == '}' || c == ']') {
            if (stack.empty() || stack.back().kind != (c == '}' ? '{' : '['))
                fail(ErrorCode::InvalidJson, {}, QStringLiteral("Unbalanced JSON containers"));
            stack.pop_back(); ++i;
        } else if (c == '"') {
            token();
            const auto start = i;
            i = stringEnd(bytes, start);
            auto next = i;
            while (next < bytes.size() && white(bytes[next])) ++next;
            if (next < bytes.size() && bytes[next] == ':' && !stack.empty() && stack.back().kind == '{') {
                QJsonParseError parse;
                const auto keyDoc = QJsonDocument::fromJson('[' + bytes.mid(start, i - start) + ']', &parse);
                if (parse.error != QJsonParseError::NoError)
                    fail(ErrorCode::InvalidJson, {}, parse.errorString());
                const auto key = keyDoc.array().at(0).toString();
                if (stack.back().keys.contains(key))
                    fail(ErrorCode::InvalidJson, key, QStringLiteral("Duplicate JSON property"));
                stack.back().keys.insert(key);
                // Qt converts JSON numbers to binary64. Inspect version tokens before
                // that conversion can round a fractional/future value to integer 1.
                if (key == u"version" || key == u"formatVersion") {
                    auto startValue = next + 1;
                    while (startValue < bytes.size() && white(bytes[startValue])) ++startValue;
                    auto endValue = startValue;
                    while (endValue < bytes.size() && !white(bytes[endValue]) && bytes[endValue] != ','
                           && bytes[endValue] != '}' && bytes[endValue] != ']') ++endValue;
                    const auto raw = bytes.mid(startValue, endValue - startValue);
                    if (!raw.isEmpty() && numericStart(raw.front())) {
                        if (!decimalSyntax(raw, false))
                            fail(ErrorCode::InvalidJson, key, QStringLiteral("Malformed JSON number token"));
                        if (!decimalSyntax(raw, true))
                            fail(ErrorCode::NumericRange, key, QStringLiteral("Version requires an unsigned integer token"));
                        std::uint32_t value = 0;
                        const auto converted = std::from_chars(raw.data(), raw.data() + raw.size(), value);
                        if (converted.ec == std::errc::result_out_of_range)
                            fail(ErrorCode::NumericRange, key, QStringLiteral("Version outside uint32 range"));
                    }
                }
            }
        } else {
            const auto start = i;
            token(); ++i;
            while (i < bytes.size() && !white(bytes[i]) && bytes[i] != ',' && bytes[i] != ']'
                   && bytes[i] != '}' && bytes[i] != ':' && bytes[i] != '"'
                   && bytes[i] != '[' && bytes[i] != '{') ++i;
            if (numericStart(c) && !decimalSyntax(bytes.mid(start, i - start), false))
                fail(ErrorCode::InvalidJson, {}, QStringLiteral("Malformed JSON number token"));
        }
    }
    if (!stack.empty()) fail(ErrorCode::InvalidJson, {}, QStringLiteral("Unclosed JSON container"));
}
void validate(const ProjectSnapshot &s)
{
    if (s.projectId.isNull() || s.storageId.isNull() || s.snapshotId.isNull())
        fail(ErrorCode::InvalidValue, QStringLiteral("identity"), QStringLiteral("Null identity"));
    if (!ProjectState::isValidCell(s.cell))
        fail(ErrorCode::InvalidValue, QStringLiteral("cell"), QStringLiteral("Cell must be finite and positive"));
    if (s.source.path.isEmpty() || !validText(s.source.path) || !s.source.bytes || !s.source.lines)
        fail(ErrorCode::InconsistentState, QStringLiteral("source"), QStringLiteral("Invalid imported source metadata"));
    // v1 has exactly one imported point cache. No placeholder future dataset kinds.
    if (s.datasets.size() != 1 || s.pointCacheId.isNull())
        fail(ErrorCode::InconsistentState, QStringLiteral("datasets"), QStringLiteral("Expected one referenced point cache"));
    const auto &d = s.datasets.front();
    if (auto status = cache::validateMetadata(d.metadata); !status)
        fail(ErrorCode::InvalidValue, QStringLiteral("metadata"), status.error().detail);
    if (d.metadata.pointCount == 0 || d.metadata.pointCount > s.source.lines
        || s.source.lines > s.source.bytes || d.metadata.id != s.pointCacheId)
        fail(ErrorCode::InconsistentState, QStringLiteral("pointCacheId"), QStringLiteral("Inconsistent source/cache reference"));
    // Check representability of the complete v1 packed layout, without opening a file.
    auto pages = *cache::checked::pageCount(d.metadata.pointCount, cache::format::pointCapacity);
    std::uint64_t indexPages = 0;
    do {
        pages = *cache::checked::pageCount(pages, cache::format::indexCapacity);
        const auto sum = cache::checked::add(indexPages, pages);
        if (!sum) fail(ErrorCode::NumericRange, QStringLiteral("pointCount"), QStringLiteral("Cache layout overflow"));
        indexPages = *sum;
    } while (pages > 1);
    if (!cache::calculateLayout(d.metadata.pointCount, indexPages))
        fail(ErrorCode::NumericRange, QStringLiteral("pointCount"), QStringLiteral("Cache layout exceeds file range"));
    if (auto status = validateDatasetPath(d.relativePath); !status) throw status.error();
    if (d.relativePath != pointCacheRelativePath(s.storageId, d.metadata.id))
        fail(ErrorCode::InvalidReference, QStringLiteral("path"), QStringLiteral("Dataset path does not match storage/cache identities"));
}
cache::CacheMetadata cacheMetadata(const ImportedDataset &d)
{
    return {d.cacheId, d.pointCount, {d.minimum.x, d.minimum.y, d.maximum.x, d.maximum.y}, d.hasNonZeroZ};
}
QJsonObject boundsJson(const cache::BoundingBox &b)
{
    return {{"minX", decimal(b.minX)}, {"minY", decimal(b.minY)},
            {"maxX", decimal(b.maxX)}, {"maxY", decimal(b.maxY)}};
}
cache::BoundingBox readBounds(const QJsonObject &o)
{
    const auto b = object(o, "bounds");
    fields(b, {"minX", "minY", "maxX", "maxY"});
    return {number<double>(string(b, "minX"), QStringLiteral("minX")),
            number<double>(string(b, "minY"), QStringLiteral("minY")),
            number<double>(string(b, "maxX"), QStringLiteral("maxX")),
            number<double>(string(b, "maxY"), QStringLiteral("maxY"))};
}
QJsonObject cacheJson(const DatasetDescriptor &d)
{
    const auto &m = d.metadata;
    return {{"kind", "pointCache"}, {"formatVersion", 1}, {"cacheId", uuidText(m.id)}, {"path", d.relativePath},
            {"pointCount", QString::number(m.pointCount)}, {"hasNonZeroZ", m.hasNonZeroZ}, {"bounds", boundsJson(m.bounds)}};
}
DatasetDescriptor readCache(const QJsonObject &d)
{
    if (string(d, "kind") != u"pointCache")
        fail(ErrorCode::UnsupportedFormat, QStringLiteral("kind"), QStringLiteral("Unknown dataset kind"));
    version(d, "formatVersion", 1);
    return {string(d, "path"),
            {idValue<cache::CacheId>(uuid(string(d, "cacheId"), QStringLiteral("cacheId"))),
             number<std::uint64_t>(string(d, "pointCount"), QStringLiteral("pointCount")), readBounds(d),
             required(d, "hasNonZeroZ", QJsonValue::Bool).toBool()}};
}
QJsonObject manifestJson(const ProjectSnapshot &s, int schemaVersion, const QJsonObject &state,
                         const QJsonArray &datasets)
{
    return {{"format", "CADContour2D"}, {"version", schemaVersion}, {"projectId", uuidText(s.projectId)},
        {"storageId", s.storageId.toString(QUuid::WithoutBraces)},
        {"snapshotId", s.snapshotId.toString(QUuid::WithoutBraces)}, {"units", "mm"},
        {"parameters", QJsonObject{{"cell", decimal(s.cell)}}},
        {"source", QJsonObject{{"path", s.source.path}, {"bytes", QString::number(s.source.bytes)},
                                {"lines", QString::number(s.source.lines)}}},
        {"state", state}, {"datasets", datasets}};
}

QJsonObject manifestRoot(const QByteArray &utf8, ManifestLimits limits)
{
    preflight(utf8, limits);
    QJsonParseError parse;
    const auto document = QJsonDocument::fromJson(utf8, &parse);
    if (parse.error != QJsonParseError::NoError) fail(ErrorCode::InvalidJson, {}, parse.errorString());
    if (!document.isObject()) fail(ErrorCode::InvalidType, {}, QStringLiteral("Expected manifest object"));
    const auto root = document.object();
    if (string(root, "format") != u"CADContour2D")
        fail(ErrorCode::UnsupportedFormat, QStringLiteral("format"), QStringLiteral("Invalid format signature"));
    return root;
}

void validateManifestRoot(const QJsonObject &root)
{
    fields(root, {"format", "version", "projectId", "storageId", "snapshotId", "units", "parameters", "source", "state", "datasets"});
    if (string(root, "units") != u"mm")
        fail(ErrorCode::UnsupportedFormat, QStringLiteral("units"), QStringLiteral("Only millimetres are supported"));
}
ProjectSnapshot readProject(const QJsonObject &root, const QJsonObject &state)
{
    ProjectSnapshot s;
    s.projectId = idValue<ProjectId>(uuid(string(root, "projectId"), QStringLiteral("projectId")));
    s.storageId = uuid(string(root, "storageId"), QStringLiteral("storageId"));
    s.snapshotId = uuid(string(root, "snapshotId"), QStringLiteral("snapshotId"));
    const auto parameters = object(root, "parameters");
    fields(parameters, {"cell"});
    s.cell = number<double>(string(parameters, "cell"), QStringLiteral("cell"));
    const auto source = object(root, "source");
    fields(source, {"path", "bytes", "lines"});
    s.source = {string(source, "path"), number<std::uint64_t>(string(source, "bytes"), QStringLiteral("bytes")),
                number<std::uint64_t>(string(source, "lines"), QStringLiteral("lines"))};
    s.pointCacheId = idValue<cache::CacheId>(uuid(string(state, "pointCacheId"), QStringLiteral("pointCacheId")));
    return s;
}

QJsonObject arrayObject(const QJsonValue &value, const QString &field)
{
    if (!value.isObject()) fail(ErrorCode::InvalidType, field, QStringLiteral("Expected object in array"));
    return value.toObject();
}

// The v2 wire profile is independent of defaults used by later builders and writers.
constexpr auto mapping = QLatin1StringView("rasterGrid06.1");
constexpr std::uint32_t densityFormatV1 = 1;
constexpr std::uint64_t densityHeaderBytesV1 = 80;
constexpr std::uint64_t densityTileSideV1 = 256;
constexpr std::uint64_t c1GroupSideV2 = 512;

DensityMapId densityId(const QJsonObject &o)
{
    return idValue<DensityMapId>(uuid(string(o, "densityMapId"), QStringLiteral("densityMapId")));
}
QJsonValue omissionJson(std::optional<DatasetOmission> reason)
{
    if (!reason) return QJsonValue::Null;
    switch (*reason) {
    case DatasetOmission::Missing: return QStringLiteral("missing");
    case DatasetOmission::Corrupt: return QStringLiteral("corrupt");
    case DatasetOmission::Inaccessible: return QStringLiteral("inaccessible");
    case DatasetOmission::UnsupportedVersion: return QStringLiteral("unsupportedVersion");
    }
    fail(ErrorCode::InvalidValue, QStringLiteral("omission"), QStringLiteral("Unknown publication omission"));
}
std::optional<DatasetOmission> readOmission(const QJsonObject &o)
{
    if (o.value("omission").isNull()) return std::nullopt;
    const auto reason = string(o, "omission");
    if (reason == u"missing") return DatasetOmission::Missing;
    if (reason == u"corrupt") return DatasetOmission::Corrupt;
    if (reason == u"inaccessible") return DatasetOmission::Inaccessible;
    if (reason == u"unsupportedVersion") return DatasetOmission::UnsupportedVersion;
    fail(ErrorCode::InvalidValue, QStringLiteral("omission"), QStringLiteral("Unknown publication omission"));
}
bool sameBounds(const cache::BoundingBox &a, const cache::BoundingBox &b)
{
    const auto bits = [](double value) { return std::bit_cast<std::uint64_t>(value); };
    return bits(a.minX) == bits(b.minX) && bits(a.minY) == bits(b.minY)
        && bits(a.maxX) == bits(b.maxX) && bits(a.maxY) == bits(b.maxY);
}
void validateAxis(double lo, double hi, double cell, std::uint64_t n, const QString &field)
{
    if (!n || n > RasterGrid::maxAxisSize)
        fail(ErrorCode::NumericRange, field, QStringLiteral("Expected a grid axis size in [1, 2^53]"));
    if (!RasterGrid::matchesAxisSize(lo, hi, cell, n))
        fail(ErrorCode::InconsistentState, field, QStringLiteral("Axis size does not match the saved bounds and cell"));
}
void validate(const ProjectSnapshotV2 &s)
{
    validate(s.project);
    const auto &cache = s.project.datasets.front().metadata;
    if (s.densityMaps.size() != s.densityDatasets.size())
        fail(ErrorCode::InvalidReference, QStringLiteral("datasets"), QStringLiteral("Expected one descriptor per map"));

    QSet<QByteArrayView> remaining;
    const auto key = [](const DensityMapId &id) {
        return QByteArrayView(reinterpret_cast<const char *>(id.bytes.data()), id.bytes.size());
    };
    for (const auto &map : s.densityMaps) {
        if (map.id.isNull() || remaining.contains(key(map.id)))
            fail(ErrorCode::InvalidReference, QStringLiteral("densityMapId"), QStringLiteral("Null or duplicate map identity"));
        remaining.insert(key(map.id));
        if (map.cacheId != cache.id)
            fail(ErrorCode::InvalidReference, QStringLiteral("cacheId"), QStringLiteral("Map refers to a different point cache"));
        if (!sameBounds(map.bounds, cache.bounds))
            fail(ErrorCode::InvalidReference, QStringLiteral("bounds"), QStringLiteral("Grid bounds differ from the point cache"));
        if (!ProjectState::isValidCell(map.cell))
            fail(ErrorCode::InvalidValue, QStringLiteral("cell"), QStringLiteral("Cell must be finite and positive"));
        validateAxis(map.bounds.minX, map.bounds.maxX, map.cell, map.width, QStringLiteral("width"));
        validateAxis(map.bounds.minY, map.bounds.maxY, map.cell, map.height, QStringLiteral("height"));
        if (map.method != DensityBuildMethod::C1)
            fail(ErrorCode::UnsupportedFormat, QStringLiteral("method"), QStringLiteral("Unknown density construction method"));
        if (map.tileSide != densityTileSideV1)
            fail(ErrorCode::UnsupportedFormat, QStringLiteral("tileSide"), QStringLiteral("Unsupported density tile side"));
        if (map.constructionGroupSide != c1GroupSideV2)
            fail(ErrorCode::UnsupportedFormat, QStringLiteral("constructionGroupSide"), QStringLiteral("Unsupported C1 group side"));
    }
    if (s.activeDensityMapId && !remaining.contains(key(*s.activeDensityMapId)))
        fail(ErrorCode::InvalidReference, QStringLiteral("activeDensityMapId"), QStringLiteral("Selected map is absent"));

    for (const auto &d : s.densityDatasets) {
        if (!remaining.remove(key(d.id)))
            fail(ErrorCode::InvalidReference, QStringLiteral("densityMapId"), QStringLiteral("Foreign or duplicate density descriptor"));
        if (auto status = validateDatasetPath(d.relativePath); !status) throw status.error();
        if (d.relativePath != densityRelativePath(s.project.storageId, d.id))
            fail(ErrorCode::InvalidReference, QStringLiteral("path"), QStringLiteral("Dataset path does not match storage/map identities"));
        if (d.formatVersion != densityFormatV1)
            fail(ErrorCode::UnsupportedVersion, QStringLiteral("formatVersion"), QStringLiteral("Unsupported density dataset version"));
        if (d.fingerprint.fileSize < densityHeaderBytesV1
            || d.fingerprint.fileSize > static_cast<std::uint64_t>(std::numeric_limits<qint64>::max()))
            fail(ErrorCode::NumericRange, QStringLiteral("fileSize"), QStringLiteral("Density size outside the supported file range"));
        if (d.fingerprint.envelopeSha256.size() != 32)
            fail(ErrorCode::InvalidValue, QStringLiteral("envelopeSha256"), QStringLiteral("Expected a 32-byte SHA-256"));
    }
}

// Exact token/depth costs of the fixed schema plus a lower bound on UTF-8 bytes.
// The emitted text is checked again for its exact byte size and to cover escaping.
std::uint64_t admitV2Shape(std::size_t mapCount, std::size_t descriptorCount, ManifestLimits limits)
{
    constexpr std::uint64_t baseTokens = 60, mapTokens = 31, descriptorTokens = 17;
    const auto budget = std::min(limits.maxBytes, limits.maxTokens);
    if (limits.maxDepth < (mapCount ? 5u : 4u) || budget < baseTokens
        || mapCount > (budget - baseTokens) / mapTokens)
        throw resource();
    const auto mapCost = mapCount * mapTokens;
    if (descriptorCount > (budget - baseTokens - mapCost) / descriptorTokens) throw resource();
    return limits.maxBytes - baseTokens - mapCost - descriptorCount * descriptorTokens;
}
void admitText(std::uint64_t &remaining, std::uint64_t length)
{
    if (length > remaining) throw resource();
    remaining -= length;
}

QJsonObject json(const ProjectSnapshotV2 &s)
{
    auto cache = cacheJson(s.project.datasets.front());
    cache.insert("omission", omissionJson(s.pointCacheOmission));
    QJsonArray datasets{cache};
    for (const auto &d : s.densityDatasets) {
        datasets.append(QJsonObject{
            {"kind", "densityCount"}, {"formatVersion", static_cast<int>(d.formatVersion)},
            {"densityMapId", uuidText(d.id)}, {"path", d.relativePath}, {"omission", omissionJson(d.omission)},
            {"fingerprint", QJsonObject{{"fileSize", QString::number(d.fingerprint.fileSize)},
                {"envelopeSha256", QString::fromLatin1(d.fingerprint.envelopeSha256.toHex())}}}});
    }
    QJsonArray maps;
    for (const auto &m : s.densityMaps) {
        maps.append(QJsonObject{
            {"densityMapId", uuidText(m.id)}, {"cacheId", uuidText(m.cacheId)}, {"cell", decimal(m.cell)},
            {"bounds", boundsJson(m.bounds)}, {"width", QString::number(m.width)}, {"height", QString::number(m.height)},
            {"mapping", mapping.toString()}, {"method", "C1"}, {"tileSide", QString::number(m.tileSide)},
            {"constructionGroupSide", QString::number(m.constructionGroupSide)}, {"rough", QJsonObject{}}});
    }
    return manifestJson(s.project, 2,
        {{"pointCacheId", uuidText(s.project.pointCacheId)},
         {"activeDensityMapId", s.activeDensityMapId ? QJsonValue(uuidText(*s.activeDensityMapId)) : QJsonValue::Null},
         {"densityMaps", maps}}, datasets);
}
DensityMapMetadata readDensityMap(const QJsonObject &o)
{
    fields(o, {"densityMapId", "cacheId", "cell", "bounds", "width", "height", "mapping", "method",
               "tileSide", "constructionGroupSide", "rough"});
    if (string(o, "mapping") != mapping)
        fail(ErrorCode::UnsupportedFormat, QStringLiteral("mapping"), QStringLiteral("Unknown density grid mapping"));
    if (string(o, "method") != u"C1")
        fail(ErrorCode::UnsupportedFormat, QStringLiteral("method"), QStringLiteral("Unknown density construction method"));
    if (!object(o, "rough").isEmpty())
        fail(ErrorCode::UnsupportedFormat, QStringLiteral("rough"), QStringLiteral("Only empty Rough state is supported"));
    return {densityId(o), idValue<cache::CacheId>(uuid(string(o, "cacheId"), QStringLiteral("cacheId"))),
            number<double>(string(o, "cell"), QStringLiteral("cell")), readBounds(o),
            number<std::uint64_t>(string(o, "width"), QStringLiteral("width")),
            number<std::uint64_t>(string(o, "height"), QStringLiteral("height")),
            DensityBuildMethod::C1, number<std::uint64_t>(string(o, "tileSide"), QStringLiteral("tileSide")),
            number<std::uint64_t>(string(o, "constructionGroupSide"), QStringLiteral("constructionGroupSide"))};
}
DensityDatasetDescriptor readDensityDataset(const QJsonObject &d)
{
    fields(d, {"kind", "formatVersion", "densityMapId", "path", "fingerprint", "omission"});
    version(d, "formatVersion", densityFormatV1);
    const auto f = object(d, "fingerprint");
    fields(f, {"fileSize", "envelopeSha256"});
    const auto hex = string(f, "envelopeSha256").toLatin1();
    if (hex.size() != 64 || !std::all_of(hex.begin(), hex.end(), [](char c) {
            return digit(c) || (c >= 'a' && c <= 'f');
        }))
        fail(ErrorCode::InvalidValue, QStringLiteral("envelopeSha256"), QStringLiteral("Expected 64 lowercase hex characters"));
    return {densityId(d), string(d, "path"), densityFormatV1,
            {number<std::uint64_t>(string(f, "fileSize"), QStringLiteral("fileSize")), QByteArray::fromHex(hex)},
            readOmission(d)};
}
} // namespace

Result<ProjectSnapshot> captureSnapshot(const ProjectState &state, QUuid storageId, QUuid snapshotId)
{
    try {
        if (!state.dataset()) return Error{ErrorCode::InconsistentState, {}, QStringLiteral("No imported dataset")};
        const auto &d = *state.dataset();
        ProjectSnapshot s{state.projectId(), storageId, snapshotId, state.cell(),
            {QString::fromStdWString(d.sourcePath.wstring()), d.sourceBytes, d.sourceLines}, d.cacheId,
            {{pointCacheRelativePath(storageId, d.cacheId), cacheMetadata(d)}}};
        validate(s);
        return s;
    } catch (const Error &error) { return error; }
      catch (const std::bad_alloc &) { return allocationFailure(); }
}

Result<QByteArray> encodeManifest(const ProjectSnapshot &snapshot, ManifestLimits limits)
{
    try {
        validate(snapshot);
        // v1 contains a fixed number of fields. Bound its only unbounded informational
        // string before converting to UTF-8/building a DOM; final admission uses actual bytes.
        if (static_cast<std::uint64_t>(snapshot.source.path.size()) > limits.maxBytes) throw resource();
        auto bytes = QJsonDocument(manifestJson(snapshot, 1, {{"pointCacheId", uuidText(snapshot.pointCacheId)}},
            {cacheJson(snapshot.datasets.front())})).toJson(QJsonDocument::Indented);
        preflight(bytes, limits);
        return bytes;
    } catch (const Error &error) { return error; }
      catch (const std::bad_alloc &) { return allocationFailure(); }
}

namespace {
ProjectSnapshot decodeV1(const QJsonObject &root)
{
    const auto state = object(root, "state");
    fields(state, {"pointCacheId"});
    auto s = readProject(root, state);
    const auto datasets = required(root, "datasets", QJsonValue::Array).toArray();
    if (datasets.size() != 1)
        fail(ErrorCode::InconsistentState, QStringLiteral("datasets"), QStringLiteral("Expected exactly one point cache"));
    const auto d = arrayObject(datasets.at(0), QStringLiteral("datasets"));
    fields(d, {"kind", "formatVersion", "cacheId", "path", "pointCount", "hasNonZeroZ", "bounds"});
    s.datasets.push_back(readCache(d));
    validate(s);
    return s;
}
} // namespace

Result<ProjectSnapshot> decodeManifest(const QByteArray &utf8, ManifestLimits limits)
{
    try {
        const auto root = manifestRoot(utf8, limits);
        version(root, "version", 1);
        validateManifestRoot(root);
        return decodeV1(root);
    } catch (const Error &error) { return error; }
      catch (const std::bad_alloc &) { return allocationFailure(); }
}

namespace {

Result<ProjectSnapshotV2> captureDensityCatalog(const ProjectState &state, QUuid storageId, QUuid snapshotId,
    std::optional<std::span<const DensityMapFingerprint>> fingerprints, ManifestLimits limits)
{
    try {
        const auto &catalog = state.densityMaps();
        if (fingerprints && catalog.size() != fingerprints->size())
            fail(ErrorCode::InvalidReference, QStringLiteral("fingerprint"), QStringLiteral("Expected a fingerprint for every map"));
        auto remaining = admitV2Shape(catalog.size(), catalog.size(), limits);
        if (state.dataset()) admitText(remaining, state.dataset()->sourcePath.native().size());
        auto project = captureSnapshot(state, storageId, snapshotId);
        if (!project) return project.error();
        ProjectSnapshotV2 s;
        s.project = std::move(project.value());
        s.activeDensityMapId = state.activeDensityMapId();
        if (catalog.size() > s.densityMaps.max_size() || catalog.size() > s.densityDatasets.max_size()) throw resource();
        s.densityMaps.reserve(catalog.size());
        s.densityDatasets.reserve(catalog.size());
        for (std::size_t i = 0; i < catalog.size(); ++i) {
            const auto &[description, rough] = catalog[i];
            if (!description || (fingerprints && description->id != (*fingerprints)[i].id))
                fail(ErrorCode::InvalidReference, QStringLiteral("fingerprint"), QStringLiteral("Fingerprint does not identify this map"));
            if (rough.outerContour != ResultStatus::Missing || rough.holes != ResultStatus::Missing
                || rough.holeGroups != ResultStatus::Missing)
                fail(ErrorCode::UnsupportedFormat, QStringLiteral("rough"), QStringLiteral("Only empty Rough state is supported"));

            const auto &d = *description;
            const auto &current = *state.dataset();
            const auto &source = d.source;
            if (source.sourcePath.native() != current.sourcePath.native()
                || source.sourceBytes != current.sourceBytes || source.sourceLines != current.sourceLines
                || source.cacheId != current.cacheId || source.pointCount != current.pointCount
                || source.hasNonZeroZ != current.hasNonZeroZ || !sameBounds(cacheMetadata(source).bounds, cacheMetadata(current).bounds))
                fail(ErrorCode::InvalidReference, QStringLiteral("cacheId"), QStringLiteral("Map provenance differs from the imported source"));
            const auto lo = d.grid.minimum();
            const auto hi = d.grid.maximum();
            DensityFingerprint fingerprint;
            if (fingerprints) {
                fingerprint = (*fingerprints)[i].fingerprint;
            } else if (d.fingerprint) {
                const auto &observed = *d.fingerprint;
                const auto digest = QByteArray(reinterpret_cast<const char *>(observed.envelopeSha256.data()),
                                               static_cast<qsizetype>(observed.envelopeSha256.size()));
                fingerprint = {observed.fileSize, digest};
            } else {
                fail(ErrorCode::InvalidReference, QStringLiteral("fingerprint"), QStringLiteral("Map has no retained fingerprint"));
            }
            s.densityMaps.push_back({d.id, source.cacheId, d.grid.cell(), {lo.x, lo.y, hi.x, hi.y},
                                     d.grid.width(), d.grid.height(), d.method, d.tileSide, d.constructionGroupSide});
            s.densityDatasets.push_back({d.id, densityRelativePath(storageId, d.id), d.formatVersion, std::move(fingerprint), {}});
        }
        validate(s);
        return s;
    } catch (const Error &error) { return error; }
      catch (const std::bad_alloc &) { return allocationFailure(); }
}

} // namespace

Result<ProjectSnapshotV2> captureSnapshotV2(const ProjectState &state, QUuid storageId, QUuid snapshotId,
    ManifestLimits limits)
{
    return captureDensityCatalog(state, storageId, snapshotId, std::nullopt, limits);
}

Result<ProjectSnapshotV2> captureSnapshotV2(const ProjectState &state, QUuid storageId, QUuid snapshotId,
    std::span<const DensityMapFingerprint> fingerprints, ManifestLimits limits)
{
    return captureDensityCatalog(state, storageId, snapshotId, fingerprints, limits);
}

Result<QByteArray> encodeManifestV2(const ProjectSnapshotV2 &snapshot, ManifestLimits limits)
{
    try {
        auto remaining = admitV2Shape(snapshot.densityMaps.size(), snapshot.densityDatasets.size(), limits);
        admitText(remaining, snapshot.project.source.path.size());
        if (snapshot.project.datasets.size() == 1) admitText(remaining, snapshot.project.datasets.front().relativePath.size());
        for (const auto &descriptor : snapshot.densityDatasets) {
            admitText(remaining, descriptor.relativePath.size());
            admitText(remaining, 64); // digest hex
        }
        validate(snapshot);
        auto bytes = QJsonDocument(json(snapshot)).toJson(QJsonDocument::Indented);
        preflight(bytes, limits);
        return bytes;
    } catch (const Error &error) { return error; }
      catch (const std::bad_alloc &) { return allocationFailure(); }
}

namespace {
ProjectSnapshotV2 decodeV2(const QJsonObject &root)
{
    const auto state = object(root, "state");
    fields(state, {"pointCacheId", "activeDensityMapId", "densityMaps"});
    ProjectSnapshotV2 s;
    s.project = readProject(root, state);
    if (!state.value("activeDensityMapId").isNull())
        s.activeDensityMapId = idValue<DensityMapId>(
            uuid(string(state, "activeDensityMapId"), QStringLiteral("activeDensityMapId")));

    const auto maps = required(state, "densityMaps", QJsonValue::Array).toArray();
    const auto datasets = required(root, "datasets", QJsonValue::Array).toArray();
    if (!datasets.size() || datasets.size() - 1 != maps.size())
        fail(ErrorCode::InvalidReference, QStringLiteral("datasets"), QStringLiteral("Expected a cache and one descriptor per map"));
    if (static_cast<std::size_t>(maps.size()) > s.densityMaps.max_size()
        || static_cast<std::size_t>(maps.size()) > s.densityDatasets.max_size()) throw resource();
    s.densityMaps.reserve(static_cast<std::size_t>(maps.size()));
    s.densityDatasets.reserve(static_cast<std::size_t>(maps.size()));
    for (const auto &value : maps)
        s.densityMaps.push_back(readDensityMap(arrayObject(value, QStringLiteral("densityMaps"))));
    for (const auto &value : datasets) {
        const auto d = arrayObject(value, QStringLiteral("datasets"));
        const auto kind = string(d, "kind");
        if (kind == u"pointCache") {
            if (!s.project.datasets.empty())
                fail(ErrorCode::InvalidReference, QStringLiteral("datasets"), QStringLiteral("Duplicate point cache descriptor"));
            fields(d, {"kind", "formatVersion", "cacheId", "path", "pointCount", "hasNonZeroZ", "bounds", "omission"});
            s.project.datasets.push_back(readCache(d));
            s.pointCacheOmission = readOmission(d);
        } else if (kind == u"densityCount") {
            if (s.densityDatasets.size() == static_cast<std::size_t>(maps.size()))
                fail(ErrorCode::InvalidReference, QStringLiteral("datasets"), QStringLiteral("Expected a point cache descriptor"));
            s.densityDatasets.push_back(readDensityDataset(d));
        } else {
            fail(ErrorCode::UnsupportedFormat, QStringLiteral("kind"), QStringLiteral("Unknown dataset kind"));
        }
    }
    validate(s);
    return s;
}

Result<VersionedProjectSnapshot> decodeVersioned(const QByteArray &utf8, ManifestLimits limits)
{
    try {
        const auto root = manifestRoot(utf8, limits);
        const auto schema = versionNumber(root, "version");
        if (schema != 1 && schema != 2)
            fail(ErrorCode::UnsupportedVersion, QStringLiteral("version"), QStringLiteral("Only versions 1 and 2 are supported"));
        validateManifestRoot(root);
        if (schema == 1) return VersionedProjectSnapshot{decodeV1(root)};
        return VersionedProjectSnapshot{decodeV2(root)};
    } catch (const Error &error) { return error; }
      catch (const std::bad_alloc &) { return allocationFailure(); }
}
} // namespace

Result<ProjectSnapshotV2> decodeManifestV2(const QByteArray &utf8, ManifestLimits limits)
{
    try {
        const auto root = manifestRoot(utf8, limits);
        version(root, "version", 2);
        validateManifestRoot(root);
        return decodeV2(root);
    } catch (const Error &error) { return error; }
      catch (const std::bad_alloc &) { return allocationFailure(); }
}

namespace {
template<class T>
Result<T> readManifestAs(QIODevice &device, ManifestLimits limits, QByteArray *digest,
                        Result<T> (*decode)(const QByteArray &, ManifestLimits))
{
    try {
        if (!limits.maxBytes || !limits.maxTokens || !limits.maxDepth) return resource();
        if (!device.isReadable() || device.isSequential() || device.pos() != 0 || device.isTextModeEnabled())
            return Error{ErrorCode::FileIO, {}, QStringLiteral("Expected readable nonsequential binary device at position zero")};
        const auto size = device.size();
        if (size < 0) return Error{ErrorCode::FileIO, {}, QStringLiteral("Cannot determine manifest size")};
        if (static_cast<std::uint64_t>(size) > limits.maxBytes
            || size > std::numeric_limits<qsizetype>::max() - 1) return resource();
        QByteArray bytes;
        std::array<char, 16384> chunk;
        while (true) {
            const auto remaining = limits.maxBytes - static_cast<std::uint64_t>(bytes.size());
            const auto request = remaining >= chunk.size() ? chunk.size() : static_cast<std::size_t>(remaining) + 1;
            const auto count = device.read(chunk.data(), static_cast<qint64>(request));
            if (count < 0) return Error{ErrorCode::FileIO, {}, device.errorString().left(256)};
            if (count == 0) break;
            if (static_cast<std::uint64_t>(count) > remaining
                || count > std::numeric_limits<qsizetype>::max() - bytes.size()) return resource();
            bytes.append(chunk.data(), static_cast<qsizetype>(count));
        }
        if (bytes.size() != size || device.size() != size)
            return Error{ErrorCode::FileIO, {}, QStringLiteral("Manifest changed while reading")};
        auto result = decode(bytes, limits);
        if (result && digest) *digest = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
        return result;
    } catch (const std::bad_alloc &) { return allocationFailure(); }
}
} // namespace

Result<ProjectSnapshot> readManifest(QIODevice &device, ManifestLimits limits)
{
    return readManifest(device, limits, nullptr);
}
Result<ProjectSnapshot> readManifest(QIODevice &device, ManifestLimits limits, QByteArray *digest)
{
    return readManifestAs(device, limits, digest, decodeManifest);
}
Result<ProjectSnapshotV2> readManifestV2(QIODevice &device, ManifestLimits limits, QByteArray *digest)
{
    return readManifestAs(device, limits, digest, decodeManifestV2);
}
Result<VersionedProjectSnapshot> readVersionedManifest(QIODevice &device, ManifestLimits limits, QByteArray *digest)
{
    return readManifestAs(device, limits, digest, decodeVersioned);
}

} // namespace cadcontour::persistence
