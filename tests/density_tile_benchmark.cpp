#include "density/density_tile_store.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtEndian>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace cadcontour::density;
using U64 = std::uint64_t;
using Clock = std::chrono::steady_clock;

static_assert(tileSide == 256);
constexpr U64 seed = 6001;
constexpr U64 MiB = 1024 * 1024;
constexpr TileBudgets budgets{8 * MiB, 8 * MiB, 64 * MiB};

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

[[noreturn]] void checkError(const Error &error) {
    throw std::runtime_error("Density D error " + std::to_string(static_cast<int>(error.code))
        + " at phase " + std::to_string(static_cast<int>(error.phase)) + ": "
        + error.detail.toStdString());
}

template <typename T>
T take(Result<T> &&result) {
    if (const auto *error = std::get_if<Error>(&result)) checkError(*error);
    return std::get<T>(std::move(result));
}

struct Workload {
    const char *name;
    TileDimensions dimensions;
    bool entropy;

    U64 columns() const { return (dimensions.width + tileSide - 1) / tileSide; }
    U64 rows() const { return (dimensions.height + tileSide - 1) / tileSide; }
    U64 occupiedCount() const { return entropy ? columns() * rows() : 4; }
    TileKey occupied(U64 index) const {
        if (entropy) return {index % columns(), index / columns()};
        return {(index & 1) ? columns() - 1 : 0, (index & 2) ? rows() - 1 : 0};
    }
    TileDimensions shape(TileKey key) const {
        return {std::min(tileSide, dimensions.width - key.x * tileSide),
                std::min(tileSide, dimensions.height - key.y * tileSide)};
    }
};

U64 randomWord(U64 value) {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

std::vector<U64> sourceCounts(const Workload &workload, TileKey key) {
    const auto shape = workload.shape(key);
    std::vector<U64> counts(static_cast<std::size_t>(shape.width * shape.height));
    if (workload.entropy) {
        // The 06.0A/06.0B entropy formula and seed, independent of the D codec.
        const auto startX = key.x * tileSide;
        const auto startY = key.y * tileSide;
        for (U64 y = 0; y < shape.height; ++y) {
            const auto row = seed ^ randomWord(startY + y + 123);
            for (U64 x = 0; x < shape.width; ++x) {
                counts[y * shape.width + x] = randomWord(row ^ randomWord(startX + x)) & 0xffffffffULL;
            }
        }
        return counts;
    }

    const bool isCorner = (key.x == 0 || key.x == workload.columns() - 1)
        && (key.y == 0 || key.y == workload.rows() - 1);
    if (isCorner) {
        for (std::size_t i = 0; i < counts.size(); ++i) {
            if (randomWord(seed + i) % 31 == 0) counts[i] = 7;
        }
        // Same four payloads for both extents, with one wide tile.
        counts.front() = key.x && key.y ? 0x100000001ULL : 1;
    }
    return counts;
}

std::vector<TileKey> randomKeys(const Workload &workload) {
    std::vector<TileKey> keys;
    keys.reserve(128);
    U64 state = seed;
    for (unsigned i = 0; i < 128; ++i) {
        if (!workload.entropy && i % 2 == 0) {
            keys.push_back({1, 1});
        } else {
            state = state * 6364136223846793005ULL + 1442695040888963407ULL;
            keys.push_back(workload.occupied(state % workload.occupiedCount()));
        }
    }
    return keys;
}

struct LogicalIo {
    U64 envelopeBytes;
    U64 indexBytes;
    U64 payloadBytes;
    U64 envelopeCalls;
    U64 indexCalls;
    U64 payloadCalls;

    bool operator==(const LogicalIo &) const = default;
};

LogicalIo ioDelta(const IoMetrics &after, const IoMetrics &before = {}) {
    return {after.envelopeBytes - before.envelopeBytes,
            after.indexBytes - before.indexBytes, after.payloadBytes - before.payloadBytes,
            after.envelopeCalls - before.envelopeCalls,
            after.indexCalls - before.indexCalls, after.payloadCalls - before.payloadCalls};
}

struct Sample {
    const char *phase;
    Clock::duration elapsed;
    LogicalIo io;
};

void print(const Workload &workload, unsigned repetition, const Sample &sample) {
    std::cout << workload.name << ',' << repetition << ',' << sample.phase << ',' << std::fixed
              << std::setprecision(6) << std::chrono::duration<double, std::milli>(sample.elapsed).count()
              << ',' << sample.io.envelopeBytes << ',' << sample.io.indexBytes << ',' << sample.io.payloadBytes
              << ',' << sample.io.envelopeCalls << ',' << sample.io.indexCalls << ',' << sample.io.payloadCalls << '\n';
}

template <typename KeyAt>
Sample readPhase(TileReader &reader, const char *name, std::size_t count, KeyAt keyAt) {
    const auto baseline = reader.metrics();
    const auto start = Clock::now();
    for (std::size_t i = 0; i < count; ++i) {
        auto result = reader.read(keyAt(i));
        if (const auto *error = std::get_if<Error>(&result)) checkError(*error);
    }
    const auto elapsed = Clock::now() - start;
    return {name, elapsed, ioDelta(reader.metrics(), baseline)};
}

void verifyTile(const Workload &workload, TileKey key, const TileCounts &tile) {
    require(tile.shape == workload.shape(key), "read tile differs from the reference shape");
    require(tile.counts == sourceCounts(workload, key), "read tile differs from the reference counts");
}

void hashInput(QCryptographicHash &hash, TileKey key, const TileCounts &tile) {
    // Historical 06.0A input tile encoding, unrelated to the stored D tile format.
    constexpr qsizetype headerBytes = 32;
    QByteArray bytes(headerBytes + 8 * static_cast<qsizetype>(tile.counts.size()), Qt::Uninitialized);
    auto *data = bytes.data();
    std::copy_n("D06AIN01", 8, data);
    qToLittleEndian<U64>(key.x, data + 8);
    qToLittleEndian<U64>(key.y, data + 16);
    qToLittleEndian<std::uint32_t>(static_cast<std::uint32_t>(tile.shape.width), data + 24);
    qToLittleEndian<std::uint32_t>(static_cast<std::uint32_t>(tile.shape.height), data + 28);
    for (std::size_t i = 0; i < tile.counts.size(); ++i) {
        qToLittleEndian<U64>(tile.counts[i], data + headerBytes + 8 * i);
    }
    hash.addData(bytes);
}

std::vector<LogicalIo> verifyStored(const Workload &workload, TileReader &reader) {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayLiteral("{\"countBits\":32,\"height\":\"3463\",\"inputSchema\":\"density-input-06.0A-v1\","
        "\"name\":\"entropy\",\"seed\":\"6001\",\"tileSide\":\"256\",\"width\":\"3465\"}"));
    const auto count = reader.storedTileCount();
    require(count == workload.occupiedCount(), "wrong number of stored tiles");
    std::vector<LogicalIo> perTile;
    perTile.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto key = reader.storedKey(i);
        const auto expected = workload.occupied(i);
        require(key && *key == expected, "unexpected occupied key");
        const auto baseline = reader.metrics();
        auto tile = take(reader.read(*key));
        const auto io = ioDelta(reader.metrics(), baseline);
        require(io.envelopeBytes == 0 && io.envelopeCalls == 0 && io.indexBytes == 0
            && io.indexCalls == 0 && io.payloadBytes > 0 && io.payloadCalls == 1,
            "occupied lookup did not read exactly one payload");
        perTile.push_back(io);
        verifyTile(workload, *key, tile);
        if (workload.entropy) hashInput(hash, *key, tile);
    }
    if (workload.entropy) {
        require(hash.result().toHex() == "b6626b543977930168281de2cf16935f85e5bddfbfa65f5ffdd8e85b53aaaa5f",
            "entropy fingerprint differs from the 06.0B input");
    } else {
        verifyTile(workload, {1, 1}, take(reader.read({1, 1})));
    }
    return perTile;
}

LogicalIo expectedRead(const Workload &workload, std::span<const TileKey> keys,
                       std::span<const LogicalIo> perTile) {
    LogicalIo total{};
    for (const auto key : keys) {
        if (!workload.entropy && key.x == 1 && key.y == 1) continue;
        const auto ordinal = workload.entropy ? key.y * workload.columns() + key.x
            : (key.x ? 1ULL : 0ULL) + (key.y ? 2ULL : 0ULL);
        total.payloadBytes += perTile[ordinal].payloadBytes;
        total.payloadCalls += perTile[ordinal].payloadCalls;
    }
    return total;
}

std::vector<LogicalIo> trial(const Workload &workload, const QString &base, unsigned repetition) {
    QTemporaryDir directory(QDir(base).filePath(QStringLiteral("cadcontour-06.2-XXXXXX")));
    require(directory.isValid(), "cannot create a temporary benchmark directory");
    const auto path = directory.filePath(QStringLiteral("counts.dct"));

    auto start = Clock::now();
    auto writer = take(TileWriter::create(path, workload.dimensions, budgets));
    const Sample create{"create", Clock::now() - start, ioDelta(writer->metrics())};
    Clock::duration appendElapsed{};
    const auto appendBaseline = writer->metrics();
    for (U64 i = 0; i < workload.occupiedCount(); ++i) {
        const auto key = workload.occupied(i);
        const auto counts = sourceCounts(workload, key);
        start = Clock::now();
        const auto error = writer->append(key, counts);
        appendElapsed += Clock::now() - start;
        if (error) checkError(*error);
    }
    const Sample append{"append", appendElapsed, ioDelta(writer->metrics(), appendBaseline)};
    const auto finishBaseline = writer->metrics();
    start = Clock::now();
    const auto published = take(writer->finish());
    const Sample finish{"finish", Clock::now() - start, ioDelta(writer->metrics(), finishBaseline)};
    const auto readbackIo = ioDelta(writer->readbackMetrics());

    start = Clock::now();
    auto reader = take(TileReader::open(published.path(), budgets));
    const Sample open{"open", Clock::now() - start, ioDelta(reader->metrics())};
    const auto readOpen = reader->metrics();
    require(reader->dimensions() == workload.dimensions, "dataset dimensions changed");
    require(open.io.payloadBytes == 0 && open.io.payloadCalls == 0 && readbackIo == open.io,
        "open and seal readback must read only the validated index and envelope");

    const std::array hit{workload.occupied(0)};
    const std::array miss{TileKey{1, 1}};
    const std::array pair{workload.occupied(workload.occupiedCount() - 1), hit.front()};
    const auto keys = randomKeys(workload);
    const auto lookup = [&](const char *name, std::span<const TileKey> requested) {
        return readPhase(*reader, name, requested.size(), [&](std::size_t i) { return requested[i]; });
    };
    const auto hitSample = lookup("hit-1", hit);
    const auto pairOrMissSample = workload.entropy ? lookup("tiles-2", pair) : lookup("miss-1", miss);
    const auto randomSample = lookup("random-128", keys);
    const auto scan = readPhase(*reader, "scan", reader->storedTileCount(), [&](std::size_t i) {
        const auto key = reader->storedKey(i);
        require(key.has_value(), "indexed traversal returned no key");
        return *key;
    });
    const auto readMeasured = reader->metrics();

    const auto perTile = verifyStored(workload, *reader);
    const U64 fileBytes = static_cast<U64>(QFileInfo(path).size());
    require(hitSample.io == expectedRead(workload, hit, perTile)
            && pairOrMissSample.io == (workload.entropy ? expectedRead(workload, pair, perTile) : LogicalIo{})
            && randomSample.io == expectedRead(workload, keys, perTile)
            && scan.io == LogicalIo{0, 0, append.io.payloadBytes, 0, 0, workload.occupiedCount()},
        "measured lookup/scan read a different payload region than expected");
    require(fileBytes == open.io.envelopeBytes + open.io.indexBytes + append.io.payloadBytes
            && open.io.indexBytes == finish.io.indexBytes,
        "logical I/O did not cover the expected file regions");

    std::cout << "# file," << workload.name << ',' << repetition << ',' << fileBytes << ','
              << open.io.indexBytes << ',' << append.io.payloadBytes << '\n';
    std::cout << "# peaks," << workload.name << ',' << repetition << ','
              << writer->metrics().peakIndexBytes << ',' << writer->metrics().peakCodecBytes << ','
              << writer->readbackMetrics().peakIndexBytes << ',' << writer->readbackMetrics().peakCodecBytes << ','
              << readOpen.peakIndexBytes << ',' << readOpen.peakCodecBytes << ','
              << readMeasured.peakIndexBytes << ',' << readMeasured.peakCodecBytes << '\n';
    std::cout << "# readback," << workload.name << ',' << repetition << ','
              << readbackIo.envelopeBytes << ',' << readbackIo.indexBytes << ',' << readbackIo.payloadBytes << ','
              << readbackIo.envelopeCalls << ',' << readbackIo.indexCalls << ',' << readbackIo.payloadCalls << '\n';
    std::vector<LogicalIo> logicalIo;
    const std::array samples{create, append, finish, open, hitSample, pairOrMissSample, randomSample, scan};
    for (const auto &sample : samples) {
        print(workload, repetition, sample);
        logicalIo.push_back(sample.io);
    }
    return logicalIo;
}

} // namespace

int main(int argc, char **argv) {
    const QCoreApplication app(argc, argv);
    const auto arguments = app.arguments();
    if (arguments.size() != 2 || !QFileInfo(arguments[1]).isDir()) {
        std::cerr << "Usage: density_tile_benchmark <existing-output-directory>\n";
        return 2;
    }
    try {
        constexpr Workload sparseSmall{"sparse-16383", {16383, 16383}, false};
        constexpr Workload sparseLarge{"sparse-1048575", {1048575, 1048575}, false};
        constexpr Workload entropy{"entropy-3465x3463", {3465, 3463}, true};
        std::cout << "scenario,repetition,phase,ms,envelope_bytes,index_bytes,payload_bytes,"
                     "envelope_calls,index_calls,payload_calls\n";
        for (unsigned run = 0; run < 4; ++run) {
            const auto small = trial(sparseSmall, arguments[1], run);
            const auto large = trial(sparseLarge, arguments[1], run);
            require(small == large, "growing only the empty area changed logical I/O");
            trial(entropy, arguments[1], run);
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
