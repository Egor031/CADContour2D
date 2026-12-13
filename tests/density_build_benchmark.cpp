#include "cache/cache_writer.h"
#include "density/density_build.h"
#include "persistence/project_open_v2.h"
#include "persistence/project_storage.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>

namespace {

namespace cache = cadcontour::cache;
namespace persistence = cadcontour::persistence;
using namespace cadcontour::density;
using Clock = std::chrono::steady_clock;
using U64 = std::uint64_t;

constexpr U64 MiB = 1024 * 1024;
constexpr U64 pointCount = 262144;
constexpr cache::ResourceLimits prepareLimits{64 * MiB, 96 * MiB, 8};
constexpr BuildLimits limits{
    .memoryBytes = 48 * MiB,
    .readerBytes = 4 * MiB,
    .writerIndexBytes = 8 * MiB,
    .writerCodecBytes = 8 * MiB,
    .scratchBytes = 16 * MiB,
    .outputBytes = 64 * MiB,
    .scratchVolumeBytes = 96 * MiB,
    .outputVolumeBytes = 96 * MiB,
    .maxBoundaryComparisons = 0,
    .maxTemporaryFiles = 2,
    .maxOpenFiles = 3,
    .chunkRecords = 16384
};
constexpr TileBudgets tileBudgets{limits.writerIndexBytes, limits.writerCodecBytes, limits.outputBytes};
constexpr cache::ResourceLimits readLimits{limits.readerBytes, 0, 1};
constexpr persistence::OpenV2Limits openLimits{{MiB, 4096, 32}, {limits.readerBytes, 0, 2},
    {limits.writerIndexBytes, 0, limits.outputBytes}, 0};

void require(bool condition, const char *reason)
{
    if (!condition)
        throw std::runtime_error(reason);
}

template<class T>
T take(cache::Result<T> result)
{
    if (!result)
        throw std::runtime_error(result.error().detail.toStdString());
    return std::move(result.value());
}

template<class T>
T take(Result<T> result)
{
    if (const auto *error = std::get_if<Error>(&result))
        throw std::runtime_error(error->detail.toStdString());
    return std::get<T>(std::move(result));
}

template<class T>
T take(persistence::Result<T> result)
{
    if (!result)
        throw std::runtime_error(result.error().detail.toStdString());
    return std::move(result.value());
}

struct Profile {
    QString name;
    U64 extent, tilesPerAxis, samplesPerTileAxis, stride;

    TileKey key(U64 column, U64 row) const
    {
        return {stride * column / tileSide, stride * row / tileSide};
    }

    TileDimensions shape(TileKey key) const
    {
        return {std::min(tileSide, extent - key.x * tileSide),
                std::min(tileSide, extent - key.y * tileSide)};
    }

    U64 storedTiles() const { return tilesPerAxis * tilesPerAxis; }
};

Profile profileFor(const QString &name)
{
    if (name == QStringLiteral("sparse-small"))
        return {name, 16383, 2, 256, 16383 - 255};
    if (name == QStringLiteral("sparse-large"))
        return {name, 1048575, 2, 256, 1048575 - 255};
    if (name == QStringLiteral("many"))
        return {name, 31 * constructionGroupSide + 15, 32, 16, constructionGroupSide};
    throw std::runtime_error("unknown benchmark profile");
}

QString cachePath(const Profile &profile, const QDir &directory)
{
    return directory.filePath(profile.name + QStringLiteral(".pc2dcache"));
}

QString idPath(const Profile &profile, const QDir &directory)
{
    return directory.filePath(profile.name + QStringLiteral(".id"));
}

cache::CacheMetadata expectedMetadata(const Profile &profile, const QDir &directory)
{
    QFile idFile(idPath(profile, directory));
    require(idFile.open(QIODevice::ReadOnly), "cannot open prepared cache identity");
    auto id = idFile.read(17);
    require(id.size() == 16, "invalid prepared cache identity");
    cache::CacheMetadata metadata{{}, pointCount,
        {0, 0, static_cast<double>(profile.extent), static_cast<double>(profile.extent)}, false};
    for (std::size_t i = 0; i < metadata.id.bytes.size(); ++i)
        metadata.id.bytes[i] = static_cast<std::byte>(id.at(static_cast<qsizetype>(i)));
    require(!metadata.id.isNull(), "null prepared cache identity");
    return metadata;
}

QJsonObject prepare(const Profile &profile, const QDir &directory)
{
    auto writer = take(cache::CacheWriter::create(cachePath(profile, directory), prepareLimits,
                                                  directory.absolutePath()));
    std::vector<cache::Measurement> batch;
    const auto side = profile.samplesPerTileAxis;
    batch.reserve(static_cast<std::size_t>(side * side));
    for (U64 row = 0; row < profile.tilesPerAxis; ++row) {
        for (U64 column = 0; column < profile.tilesPerAxis; ++column) {
            for (U64 y = 0; y < side; ++y) {
                for (U64 x = 0; x < side; ++x) {
                    batch.emplace_back(static_cast<double>(column * profile.stride + x),
                                       static_cast<double>(row * profile.stride + y), 0);
                }
            }
            take(writer->append(batch));
            batch.clear();
        }
    }
    auto pending = take(writer->finish());
    const auto &metadata = pending.metadata();
    const auto &bounds = metadata.bounds;
    const auto expectedMaximum = static_cast<double>(profile.extent);
    require(metadata.pointCount == pointCount && !metadata.hasNonZeroZ && bounds.minX == 0
            && bounds.minY == 0 && bounds.maxX == expectedMaximum && bounds.maxY == expectedMaximum,
            "cache preparation wrote a different workload");
    QFile idFile(idPath(profile, directory));
    require(idFile.open(QIODevice::WriteOnly | QIODevice::NewOnly), "cannot create prepared cache identity");
    const auto *id = reinterpret_cast<const char *>(metadata.id.bytes.data());
    require(idFile.write(id, 16) == 16 && idFile.flush(), "cannot write prepared cache identity");
    pending.releaseToOwner();
    return {{"cacheBytes", static_cast<qint64>(pending.layout().fileSize)},
            {"pointPages", static_cast<qint64>(pending.layout().pointPages)}};
}

using CountsTemplates = std::array<std::vector<U64>, 4>;

std::size_t pattern(U64 column, U64 row, U64 tilesPerAxis)
{
    return (column + 1 == tilesPerAxis ? 1U : 0U) | (row + 1 == tilesPerAxis ? 2U : 0U);
}

CountsTemplates prepareCounts(const Profile &profile)
{
    CountsTemplates output;
    const auto last = profile.tilesPerAxis - 1;
    const auto side = profile.samplesPerTileAxis;
    for (U64 row : {U64{0}, last}) {
        for (U64 column : {U64{0}, last}) {
            const auto key = profile.key(column, row);
            const auto shape = profile.shape(key);
            auto &cells = output[pattern(column, row, profile.tilesPerAxis)];
            cells.resize(static_cast<std::size_t>(shape.width * shape.height));
            for (U64 y = 0; y < side; ++y) {
                for (U64 x = 0; x < side; ++x) {
                    // Exact integer positions with an inclusive dataset maximum.
                    const auto ix = std::min(column * profile.stride + x, profile.extent - 1) - key.x * tileSide;
                    const auto iy = std::min(row * profile.stride + y, profile.extent - 1) - key.y * tileSide;
                    ++cells[static_cast<std::size_t>(iy * shape.width + ix)];
                }
            }
        }
    }
    return output;
}

void verify(const Profile &profile, const CountsTemplates &expected, const QString &path)
{
    auto reader = take(TileReader::open(path, tileBudgets));
    require(reader->dimensions() == TileDimensions{profile.extent, profile.extent}
            && reader->storedTileCount() == profile.storedTiles(), "wrong grid dimensions or tile count");
    U64 total = 0;
    std::size_t ordinal = 0;
    for (U64 row = 0; row < profile.tilesPerAxis; ++row) {
        for (U64 column = 0; column < profile.tilesPerAxis; ++column) {
            const auto key = profile.key(column, row);
            require(reader->storedKey(ordinal++) == key, "wrong occupied tile key");
            const auto tile = take(reader->read(key));
            require(tile.shape == profile.shape(key)
                    && tile.counts == expected[pattern(column, row, profile.tilesPerAxis)],
                    "wrong stored tile shape or cells");
            for (const auto count : tile.counts)
                total += count;
        }
    }
    const TileKey missing{1, 1};
    const auto empty = take(reader->read(missing));
    require(total == pointCount && empty.shape == profile.shape(missing)
            && std::ranges::all_of(empty.counts, [](U64 count) { return count == 0; }),
            "wrong total count or missing tile");
}

U64 ticks(FILETIME time)
{
    return (static_cast<U64>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

struct ProcessCpu { U64 user; U64 kernel; };

ProcessCpu processCpu()
{
    FILETIME creation{}, exit{}, kernel{}, user{};
    require(GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user) != FALSE,
            "cannot query process CPU time");
    return {ticks(user), ticks(kernel)};
}

void addTiming(QJsonObject &report, Clock::duration wall, ProcessCpu start)
{
    const auto end = processCpu();
    PROCESS_MEMORY_COUNTERS memory{};
    memory.cb = sizeof(memory);
    require(K32GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)) != FALSE,
            "cannot query peak process working set");
    report["wallMs"] = std::chrono::duration<double, std::milli>(wall).count();
    report["userMs"] = 0.0001 * static_cast<double>(end.user - start.user);
    report["kernelMs"] = 0.0001 * static_cast<double>(end.kernel - start.kernel);
    report["peakWorkingSetBytes"] = static_cast<qint64>(memory.PeakWorkingSetSize);
}

double ms(Clock::duration duration)
{
    return std::chrono::duration<double, std::milli>(duration).count();
}

QJsonObject cacheIo(const cache::ReadStatistics &s)
{
    return {{"bytes", static_cast<qint64>(s.readBytes)}, {"readCalls", static_cast<qint64>(s.readOperations)},
        {"seekCalls", static_cast<qint64>(s.seekOperations)}, {"indexPages", static_cast<qint64>(s.indexPages)},
        {"pointPages", static_cast<qint64>(s.pointPages)}, {"records", static_cast<qint64>(s.returnedRecords)},
        {"bufferBytes", static_cast<qint64>(s.bufferBytes)}};
}

QJsonObject tileIo(const IoMetrics &io)
{
    const auto rawBytes = io.rawPayloadBytes ? QJsonValue(static_cast<qint64>(*io.rawPayloadBytes)) : QJsonValue();
    return {{"envelopeBytes", static_cast<qint64>(io.envelopeBytes)},
        {"indexBytes", static_cast<qint64>(io.indexBytes)}, {"payloadBytes", static_cast<qint64>(io.payloadBytes)},
        {"envelopeCalls", static_cast<qint64>(io.envelopeCalls)},
        {"indexCalls", static_cast<qint64>(io.indexCalls)}, {"payloadCalls", static_cast<qint64>(io.payloadCalls)},
        {"rawPayloadBytes", rawBytes}, {"storedTiles", static_cast<qint64>(io.storedTiles)},
        {"peakBufferBytes", static_cast<qint64>(io.peakBufferBytes)},
        {"peakIndexBytes", static_cast<qint64>(io.peakIndexBytes)}, {"peakCodecBytes", static_cast<qint64>(io.peakCodecBytes)}};
}

QJsonObject readOnly(const Profile &profile, const QDir &directory)
{
    const auto path = cachePath(profile, directory);
    U64 measuredRecords = 0;
    const cache::CacheReader::Sink count = [&](std::span<const cache::PointRecord> batch) {
        measuredRecords += batch.size();
        return cache::success();
    };
    const auto cpu = processCpu();
    const auto start = Clock::now();
    auto reader = take(cache::CacheReader::open(path, readLimits));
    const auto opened = Clock::now();
    const auto openIo = reader->statistics();
    const auto scan = take(reader->scanAll(count));
    const auto finished = Clock::now();
    QJsonObject report;
    addTiming(report, finished - start, cpu);
    require(reader->metadata().pointCount == pointCount && measuredRecords == pointCount
            && scan.returnedRecords == pointCount && scan.indexPages == 0
            && scan.pointPages == reader->layout().pointPages, "control scan differed from a full sequential scan");
    report["openMs"] = ms(opened - start);
    report["scanMs"] = ms(finished - opened);
    report["openIo"] = cacheIo(openIo);
    report["scanIo"] = cacheIo(scan);
    report["pointPages"] = static_cast<qint64>(reader->layout().pointPages);
    return report;
}

QJsonObject writeOnly(const Profile &profile, const QString &path)
{
    const auto counts = prepareCounts(profile);
    const auto cpu = processCpu();
    const auto start = Clock::now();
    auto writer = take(TileWriter::create(path, {profile.extent, profile.extent}, tileBudgets));
    const auto created = Clock::now();
    for (U64 column = 0; column < profile.tilesPerAxis; ++column) {
        for (U64 row = 0; row < profile.tilesPerAxis; ++row) {
            const auto error = writer->append(profile.key(column, row), counts[pattern(column, row, profile.tilesPerAxis)]);
            if (error)
                throw std::runtime_error(error->detail.toStdString());
        }
    }
    const auto appended = Clock::now();
    const auto pending = take(writer->finish());
    const auto finished = Clock::now();
    QJsonObject report;
    addTiming(report, finished - start, cpu);
    report["createMs"] = ms(created - start);
    report["appendMs"] = ms(appended - created);
    report["finishMs"] = ms(finished - appended);
    report["writerIo"] = tileIo(writer->metrics());
    report["readbackIo"] = tileIo(writer->readbackMetrics());
    report["outputBytes"] = QFileInfo(path).size();
    verify(profile, counts, pending.path());
    return report;
}

QJsonObject build(const Profile &profile, const QDir &directory, const QString &scratch, const QString &path)
{
    const BuildRequest request{cachePath(profile, directory), expectedMetadata(profile, directory),
                               1, scratch, path, limits};
    const auto cpu = processCpu();
    const auto start = Clock::now();
    auto result = buildDensityMap(request);
    const auto finished = Clock::now();
    QJsonObject report;
    addTiming(report, finished - start, cpu);
    const auto *product = std::get_if<BuildProduct>(&result);
    if (!product) {
        const auto &error = std::get<BuildError>(result);
        throw std::runtime_error("density Build failed with code "
            + std::to_string(static_cast<int>(error.code)) + ": " + error.detail.toStdString());
    }
    const auto &m = product->metrics;
    require(product->cacheId == request.expected.id && product->pointCount == pointCount
            && m.acceptedRecords == pointCount && m.replayedRecords == pointCount
            && m.scan.returnedRecords == pointCount && m.scan.indexPages == 0
            && m.scan.pointPages == m.pointPages
            && m.occupiedGroups == profile.storedTiles() && m.visitedGroups == m.occupiedGroups
            && m.storedCount == pointCount && m.writer.storedTiles == profile.storedTiles(), "Build resource or point counters differ from workload");
    const auto phase = [&](BuildPhase id) { return 1e-6 * static_cast<double>(m.phaseNs[static_cast<std::size_t>(id)]); };
    report["prepareMs"] = phase(BuildPhase::Prepare);
    report["scanMs"] = phase(BuildPhase::Scan);
    report["replayMs"] = phase(BuildPhase::Replay);
    report["finalizeMs"] = phase(BuildPhase::Finalize);
    report["handoffMs"] = phase(BuildPhase::Handoff);
    report["appendMs"] = 1e-6 * static_cast<double>(m.appendNs);
    report["openIo"] = cacheIo(m.open);
    report["scanIo"] = cacheIo(m.scan);
    report["writerIo"] = tileIo(m.writer);
    report["readbackIo"] = tileIo(m.readback);
    report["pointPages"] = static_cast<qint64>(m.pointPages);
    report["occupiedGroups"] = static_cast<qint64>(m.occupiedGroups);
    report["visitedGroups"] = static_cast<qint64>(m.visitedGroups);
    report["peakMemoryBytes"] = static_cast<qint64>(m.peakMemoryBytes);
    report["peakScratchBytes"] = static_cast<qint64>(m.peakScratchBytes);
    report["scratchReadBytes"] = static_cast<qint64>(m.scratchReadBytes);
    report["scratchWriteBytes"] = static_cast<qint64>(m.scratchWriteBytes);
    report["scratchReadCalls"] = static_cast<qint64>(m.scratchReadCalls);
    report["scratchWriteCalls"] = static_cast<qint64>(m.scratchWriteCalls);
    report["scratchSeekCalls"] = static_cast<qint64>(m.scratchSeekCalls);
    report["peakTemporaryFiles"] = static_cast<qint64>(m.peakTemporaryFiles);
    report["peakOpenFiles"] = static_cast<qint64>(m.peakOpenFiles);
    report["outputBytes"] = QFileInfo(path).size();
    verify(profile, prepareCounts(profile), product->file.path());
    return report;
}

template<class Id>
Id domainId(const QUuid &uuid)
{
    Id id;
    const auto bytes = uuid.toRfc4122();
    std::memcpy(id.bytes.data(), bytes.constData(), id.bytes.size());
    return id;
}

QJsonArray measureOpen(const Profile &profile, const QString &path, std::size_t mapCount)
{
    QJsonArray trials;
    for (int trial = 0; trial < 4; ++trial) {
        const auto cpu = processCpu();
        const auto start = Clock::now();
        const auto loaded = take(persistence::loadProjectV2(path, openLimits));
        const auto finished = Clock::now();
        QJsonObject timing;
        addTiming(timing, finished - start, cpu);
        const auto &cacheAccess = loaded.pointCacheAvailability;
        require(cacheAccess.access == persistence::CacheAccess::AvailableLimited
                && loaded.pointCacheIdentity && cacheAccess.reads.pointPages == 0
                && cacheAccess.reads.returnedRecords == 0, "Open accessed point pages or lost the cache");
        require(loaded.densityMaps.size() == mapCount && loaded.boundaryComparisons == 0
                && loaded.peakOpenFiles <= openLimits.pointCache.maxOpenFiles,
                "Open changed the catalog size or exceeded its worker budget");
        timing["cacheIo"] = cacheIo(cacheAccess.reads);
        timing["peakOpenFiles"] = static_cast<qint64>(loaded.peakOpenFiles);
        timing["boundaryComparisons"] = static_cast<qint64>(loaded.boundaryComparisons);
        QJsonArray maps;
        U64 peakIndexBytes = 0;
        for (const auto &map : loaded.densityMaps) {
            const auto &available = map.availability;
            const auto &io = available.reads;
            require(available.access == persistence::DatasetAccess::AvailableLimited && available.identity
                    && io.envelopeBytes == 80 && io.envelopeCalls == 1
                    && io.indexBytes == 32 * profile.storedTiles() && io.indexCalls == 1
                    && io.storedTiles == profile.storedTiles() && io.payloadBytes == 0
                    && io.payloadCalls == 0 && io.peakCodecBytes == 0, "Open did more than bounded D metadata I/O");
            peakIndexBytes = std::max(peakIndexBytes, io.peakIndexBytes);
            maps.append(tileIo(io));
        }
        timing["peakDensityIndexBytes"] = static_cast<qint64>(peakIndexBytes);
        timing["densityIo"] = maps;
        trials.append(timing);
    }
    return trials;
}

QJsonObject openProjects(const Profile &profile, const QDir &directory, const QDir &project)
{
    constexpr std::size_t mapCount = 3;
    const auto metadata = expectedMetadata(profile, directory);
    persistence::ProjectSnapshotV2 snapshot;
    auto &base = snapshot.project;
    base.projectId = domainId<cadcontour::ProjectId>(QUuid::createUuid());
    base.storageId = QUuid::createUuid();
    base.snapshotId = QUuid::createUuid();
    base.source = {project.filePath(QStringLiteral("source.xyz")), pointCount * 8, pointCount};
    base.pointCacheId = metadata.id;
    const auto cacheSlot = persistence::pointCacheRelativePath(base.storageId, metadata.id);
    base.datasets.push_back({cacheSlot, metadata});
    const auto projectCache = project.filePath(cacheSlot);
    require(QDir().mkpath(QFileInfo(projectCache).absolutePath())
            && QFile::copy(cachePath(profile, directory), projectCache),
            "cannot place benchmark Point Cache in the project slot");

    QJsonArray buildReadback;
    for (std::size_t ordinal = 0; ordinal < mapCount; ++ordinal) {
        const auto uuid = QUuid::createUuid();
        const auto id = domainId<cadcontour::DensityMapId>(uuid);
        const auto slot = QFileInfo(cacheSlot).path() + u'/' + uuid.toString(QUuid::WithoutBraces)
            + QStringLiteral(".pc2ddensity");
        auto result = buildDensityMap({projectCache, metadata, 1, project.absolutePath(), project.filePath(slot), limits});
        if (const auto *failure = std::get_if<BuildError>(&result))
            throw std::runtime_error(failure->detail.toStdString());
        auto &built = std::get<BuildProduct>(result);
        const auto &fp = built.fingerprint;
        const QByteArray hash(reinterpret_cast<const char *>(fp.envelopeSha256.data()),
                              static_cast<qsizetype>(fp.envelopeSha256.size()));
        snapshot.densityMaps.push_back({id, metadata.id, 1, metadata.bounds, built.grid.width(), built.grid.height(),
            cadcontour::DensityBuildMethod::C1, tileSide, constructionGroupSide});
        snapshot.densityDatasets.push_back({id, slot, tileFormatVersion, {fp.fileSize, hash}, {}});
        built.file.releaseToOwner();
        const auto &io = built.metrics.readback;
        require(io.envelopeBytes == 80 && io.envelopeCalls == 1 && io.indexBytes == 32 * profile.storedTiles()
                && io.payloadBytes == 0 && io.payloadCalls == 0, "Build readback changed its transfer volume");
        buildReadback.append(tileIo(io));
    }
    snapshot.activeDensityMapId = snapshot.densityMaps.front().id;

    auto single = snapshot;
    single.densityMaps.resize(1);
    single.densityDatasets.resize(1);
    single.project.snapshotId = QUuid::createUuid();
    const auto writeManifest = [&](const QString &name, const persistence::ProjectSnapshotV2 &content) {
        const auto bytes = take(persistence::encodeManifestV2(content, openLimits.manifest));
        const auto path = project.filePath(name);
        QFile manifest(path);
        require(manifest.open(QIODevice::WriteOnly | QIODevice::NewOnly)
                && manifest.write(bytes) == bytes.size() && manifest.flush(), "cannot write benchmark manifest");
        return path;
    };
    const auto singlePath = writeManifest(QStringLiteral("single.pc2dproj"), single);
    const auto multiPath = writeManifest(QStringLiteral("catalog.pc2dproj"), snapshot);
    QJsonObject report;
    report["single"] = measureOpen(profile, singlePath, 1);
    report["catalog"] = measureOpen(profile, multiPath, mapCount);
    report["buildReadbackIo"] = buildReadback;
    const auto counts = prepareCounts(profile);
    for (const auto &dataset : snapshot.densityDatasets)
        verify(profile, counts, project.filePath(dataset.relativePath));
    return report;
}

} // namespace

int main(int argc, char **argv)
{
    const QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.size() != 4 || !QFileInfo(args[3]).isDir()) {
        std::cerr << "Usage: density_build_benchmark <prepare|build|read|write|open> "
                     "<sparse-small|sparse-large|many> <existing-work-directory>\n";
        return 2;
    }
    try {
        const auto mode = args[1];
        const auto profile = profileFor(args[2]);
        const QDir directory(args[3]);
        QJsonObject report;
        if (mode == QStringLiteral("prepare")) {
            report = prepare(profile, directory);
        } else {
            QTemporaryDir run(directory.filePath(QStringLiteral("cadcontour-0631-XXXXXX")));
            require(run.isValid(), "cannot create benchmark trial directory");
            if (mode == QStringLiteral("build")) {
                report = build(profile, directory, run.path(), run.filePath(QStringLiteral("counts.dct")));
            } else if (mode == QStringLiteral("read")) {
                report = readOnly(profile, directory);
            } else if (mode == QStringLiteral("write")) {
                report = writeOnly(profile, run.filePath(QStringLiteral("counts.dct")));
            } else if (mode == QStringLiteral("open")) {
                report = openProjects(profile, directory, QDir(run.path()));
            } else {
                throw std::runtime_error("unknown benchmark mode");
            }
        }
        report["mode"] = mode;
        report["profile"] = profile.name;
        report["extent"] = static_cast<qint64>(profile.extent);
        report["points"] = static_cast<qint64>(pointCount);
        report["msvcFullVersion"] = _MSC_FULL_VER;
        report["qtVersion"] = QString::fromLatin1(qVersion());
        std::cout << QJsonDocument(report).toJson(QJsonDocument::Compact).constData();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
