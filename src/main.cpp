/*
 * SlimeFinderBase — 独立命令行程序
 * ============================================================================
 *
 * 在给定种子和玩家挂机点矩形范围内，找 24 < dist <= 128 的刷怪环里史莱姆
 * 有效面积最大的挂机点。搜索核心见 src/slime_farm.cpp（SlimeRadar +
 * SlimeOptimizer 的集成），本文件只负责参数解析、进度显示和文本报告。
 *
 * 用法见 printUsage() / README.md。关键约定：
 *   --min-chunks 写了就用自定义块数；
 *   没写就按 threshold.json 里 --min-area 对应档位的 default 取块数；
 *   --out 把同一份文本报告写到文件（默认同时打印到 stdout）。
 */

#include "biome_provider.hpp"
#include "slime_farm.hpp"
#include "threshold.hpp"

#include "geometry.hpp"
#include "slime_check.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr const char *kCliVersion = "1.1.0";

/* 默认挂机点范围：以 0,0 为中心、边长 32768 方块的正方形（与 GUI 默认一致）。 */
constexpr int kDefaultMinX = -16384;
constexpr int kDefaultMaxX = 16383;
constexpr int kDefaultMinZ = -16384;
constexpr int kDefaultMaxZ = 16383;

/* 与 GUI 默认一致：minArea=10000；块数没写时由 threshold.json 决定。 */
constexpr int64_t kDefaultMinArea = 10000;
constexpr int kDefaultPlayerRange = 5;
constexpr int kDefaultInner = 24;
constexpr int kDefaultOuter = 128;
constexpr int kDefaultLimit = 100;

constexpr int kMaxThreads = 256;
constexpr int kMaxOuter = 4096;
constexpr int kMaxPlayerRange = 512;

/* Minecraft 世界边界（方块坐标）与参考实现的分块上限。 */
constexpr int kWorldCoord = 30000000;
constexpr int64_t kMaxSearchSide = 60000001;

volatile std::sig_atomic_t g_interrupted = 0;

void handleInterrupt(int) { g_interrupted = 1; }

struct Options {
    long long seed = 0;
    bool seedSet = false;

    int minX = kDefaultMinX;
    int maxX = kDefaultMaxX;
    int minZ = kDefaultMinZ;
    int maxZ = kDefaultMaxZ;
    bool boundsSet = false;
    int square = 0;

    long long minArea = kDefaultMinArea;

    int minChunks = 0;
    bool minChunksSet = false;

    int playerRange = kDefaultPlayerRange;
    int inner = kDefaultInner;
    int outer = kDefaultOuter;
    int threads = 0;
    int limit = kDefaultLimit;

    int mc = 0;
    bool mcSet = false;
    bool convert = true;

    std::string configPath;
    std::string outPath;

    bool quiet = false;
    bool verify = false;
    bool help = false;
    bool version = false;
};

struct ChunkResolution {
    int chunks = 0;
    std::string source;     /* "custom" 或 "threshold.json" */
    std::string configPath; /* 实际读取的 threshold.json */
};

void printUsage(std::ostream &os)
{
    os <<
        "SlimeFinderBase standalone CLI\n"
        "\n"
        "Finds slime-farm AFK points: within a ring of 24 < dist <= 128 blocks,\n"
        "the point that covers the most slime blocks, deduplicated per 64x64 cell.\n"
        "\n"
        "Usage:\n"
        "  SlimeFinderBase-cli --seed <seed> [options]\n"
        "\n"
        "Required:\n"
        "  --seed <int64>          Minecraft world seed (decimal, may be negative)\n"
        "\n"
        "AFK rectangle (inclusive block coordinates; default a 32768x32768 square):\n"
        "  --min-x <int>           default -16384\n"
        "  --max-x <int>           default 16383\n"
        "  --min-z <int>           default -16384\n"
        "  --max-z <int>           default 16383\n"
        "  --square <side>         symmetric area centered on 0; cannot be combined\n"
        "                          with explicit min/max bounds\n"
        "\n"
        "Search parameters:\n"
        "  --min-area <blocks>     minimum effective slime area, default 10000\n"
        "  --min-chunks <n>        slime chunk count, 1..192: used as the radar\n"
        "                          donut threshold and as the final distinct-chunk\n"
        "                          minimum. Omit it to take the default for\n"
        "                          --min-area from threshold.json.\n"
        "  --config <file>         threshold.json path; default: next to the\n"
        "                          executable, then the current directory\n"
        "  --player-range <int>    AFK search radius in chunks around radar hits,\n"
        "                          default 5\n"
        "  --inner <int>           ring inner radius in blocks, default 24\n"
        "  --outer <int>           ring outer radius in blocks, default 128\n"
        "  --threads <int>         worker threads, 1..256; default all CPU cores\n"
        "  --mc <id|version>       biome sampling version for --convert-biomes,\n"
        "                          default 26.4\n"
        "  --convert-biomes        weight slime blocks by biome (default on)\n"
        "  --no-convert-biomes     rank by raw slime area instead\n"
        "\n"
        "Output:\n"
        "  --limit <int>           maximum hits, default 100; 0 means no extra\n"
        "                          truncation\n"
        "  --out <file>            also write the text report to <file>\n"
        "  --quiet                 suppress the progress line\n"
        "  --verify                brute-force recheck every reported hit\n"
        "  --help, -h              show this help\n"
        "  --version               show CLI version\n"
        "\n"
        "Version names: 1.18, 1.18.2, 1.19, 1.19.2, 1.19.4, 1.20, 1.20.6,\n"
        "  1.21, 1.21.1, 1.21.3, 1.21.4, 1.21.5, 1.21.6, 1.21.9, 1.21.11,\n"
        "  26.1, 26.2, 26.3, 26.4, 26.4.1, latest. A raw cubiomes MCVersion id\n"
        "  is also accepted (26.4 = 36).\n";
}

[[noreturn]] void usageError(const std::string &message)
{
    std::cerr << "error: " << message << "\n\n";
    printUsage(std::cerr);
    std::exit(2);
}

[[noreturn]] void runtimeError(const std::string &message)
{
    std::cerr << "error: " << message << "\n";
    std::exit(1);
}

[[noreturn]] void searchError(const std::string &message)
{
    std::cerr << "error: " << message << "\n";
    std::exit(3);
}

template <typename T>
bool parseInteger(std::string_view text, T &value)
{
    if (text.empty())
        return false;
    const char *first = text.data();
    const char *last = first + text.size();
    if (*first == '+')
        ++first;
    if (first == last)
        return false;
    const std::from_chars_result result = std::from_chars(first, last, value);
    return result.ec == std::errc() && result.ptr == last;
}

std::string_view requireValue(int argc, char **argv, int &index, std::string_view option)
{
    if (index + 1 >= argc)
        usageError("missing value for " + std::string(option));
    ++index;
    return argv[index];
}

Options parseOptions(int argc, char **argv)
{
    Options options;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h")
        {
            options.help = true;
        }
        else if (arg == "--version")
        {
            options.version = true;
        }
        else if (arg == "--seed")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.seed))
                usageError("invalid --seed: " + std::string(value));
            options.seedSet = true;
        }
        else if (arg == "--min-x")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.minX))
                usageError("invalid --min-x: " + std::string(value));
            options.boundsSet = true;
        }
        else if (arg == "--max-x")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.maxX))
                usageError("invalid --max-x: " + std::string(value));
            options.boundsSet = true;
        }
        else if (arg == "--min-z")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.minZ))
                usageError("invalid --min-z: " + std::string(value));
            options.boundsSet = true;
        }
        else if (arg == "--max-z")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.maxZ))
                usageError("invalid --max-z: " + std::string(value));
            options.boundsSet = true;
        }
        else if (arg == "--square")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.square))
                usageError("invalid --square: " + std::string(value));
            if (options.square <= 0 ||
                static_cast<long long>(options.square) > kMaxSearchSide)
                usageError("--square must be between 1 and " +
                           std::to_string(kMaxSearchSide));
        }
        else if (arg == "--min-area")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.minArea))
                usageError("invalid --min-area: " + std::string(value));
            if (options.minArea < 0)
                usageError("--min-area must not be negative");
        }
        else if (arg == "--min-chunks")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.minChunks))
                usageError("invalid --min-chunks: " + std::string(value));
            if (options.minChunks < 1 || options.minChunks > 192)
                usageError("--min-chunks must be between 1 and 192");
            options.minChunksSet = true;
        }
        else if (arg == "--config")
        {
            options.configPath = std::string(requireValue(argc, argv, i, arg));
            if (options.configPath.empty())
                usageError("--config requires a non-empty path");
        }
        else if (arg == "--player-range")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.playerRange))
                usageError("invalid --player-range: " + std::string(value));
            if (options.playerRange < 0 || options.playerRange > kMaxPlayerRange)
                usageError("--player-range must be between 0 and " +
                           std::to_string(kMaxPlayerRange));
        }
        else if (arg == "--inner")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.inner))
                usageError("invalid --inner: " + std::string(value));
            if (options.inner < 0 || options.inner > kMaxOuter)
                usageError("--inner must be between 0 and " +
                           std::to_string(kMaxOuter));
        }
        else if (arg == "--outer")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.outer))
                usageError("invalid --outer: " + std::string(value));
            if (options.outer < 1 || options.outer > kMaxOuter)
                usageError("--outer must be between 1 and " +
                           std::to_string(kMaxOuter));
        }
        else if (arg == "--threads")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.threads))
                usageError("invalid --threads: " + std::string(value));
            if (options.threads < 1 || options.threads > kMaxThreads)
                usageError("--threads must be between 1 and " +
                           std::to_string(kMaxThreads));
        }
        else if (arg == "--limit")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!parseInteger(value, options.limit))
                usageError("invalid --limit: " + std::string(value));
            if (options.limit < 0)
                usageError("--limit must not be negative");
        }
        else if (arg == "--mc")
        {
            const std::string_view value = requireValue(argc, argv, i, arg);
            if (!sfb::BiomeSampler::resolveVersion(std::string(value), options.mc))
                usageError("invalid --mc: " + std::string(value));
            options.mcSet = true;
        }
        else if (arg == "--convert-biomes")
        {
            options.convert = true;
        }
        else if (arg == "--no-convert-biomes")
        {
            options.convert = false;
        }
        else if (arg == "--out")
        {
            options.outPath = std::string(requireValue(argc, argv, i, arg));
            if (options.outPath.empty())
                usageError("--out requires a non-empty path");
        }
        else if (arg == "--quiet")
        {
            options.quiet = true;
        }
        else if (arg == "--verify")
        {
            options.verify = true;
        }
        else
        {
            usageError("unknown option: " + std::string(arg));
        }
    }
    return options;
}

std::string formatPercent(const SlimeFarmProgress &progress)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << (progress.overall_permille / 10.0);
    return out.str();
}

std::string formatEta(const SlimeFarmProgress &progress)
{
    if (progress.eta_ms == std::numeric_limits<uint64_t>::max())
        return "--";
    std::ostringstream out;
    out << std::fixed << std::setprecision(1)
        << (static_cast<double>(progress.eta_ms) / 1000.0) << "s";
    return out.str();
}

void printProgress(const SlimeFarmProgress &progress)
{
    std::fprintf(stderr,
                 "\r[%s %5s%%] %llu/%llu hits=%llu eligible=%llu cells=%llu "
                 "eta=%s%s",
                 progress.stage_name, formatPercent(progress).c_str(),
                 static_cast<unsigned long long>(progress.stage_current),
                 static_cast<unsigned long long>(progress.stage_total),
                 static_cast<unsigned long long>(progress.radar_hits),
                 static_cast<unsigned long long>(progress.eligible_chunks),
                 static_cast<unsigned long long>(progress.cells_total),
                 formatEta(progress).c_str(),
                 progress.paused ? " [paused]" : "");
    std::fflush(stderr);
}

std::string formatReport(const Options &options, const SlimeFarmParams &params,
                         const ChunkResolution &chunks,
                         const std::vector<SlimeFarmHit> &hits,
                         double elapsedSeconds)
{
    std::ostringstream out;
    out << "# SlimeFinderBase CLI " << kCliVersion << "\n";
    out << "# seed=" << options.seed
        << " afk=[" << params.afk_x0 << "," << params.afk_x1 << "]x["
        << params.afk_z0 << "," << params.afk_z1 << "]"
        << " ring=" << params.inner_radius << "<d<=" << params.outer_radius
        << " playerRange=" << params.player_search_range
        << " minArea=" << params.min_slime_area
        << " minChunks=" << params.min_slime_chunks << "(" << chunks.source
        << ")";
    if (chunks.source == "threshold.json" && !chunks.configPath.empty())
        out << " config=" << chunks.configPath;
    out << " threads=" << params.threads
        << " mc=" << sfb::BiomeSampler::versionName(options.mc)
        << "(" << options.mc << ")"
        << " rule=" << sfb::BiomeSampler::versionRule(options.mc)
        << " convert=" << (params.convert_biomes ? 1 : 0)
        << " limit=" << options.limit
        << " hits=" << hits.size()
        << " elapsed=" << std::fixed << std::setprecision(3) << elapsedSeconds
        << "s\n";

    out << "x\tz\tarea\tchunks\tequiv\n";
    for (const SlimeFarmHit &hit : hits)
    {
        out << hit.x << '\t' << hit.z << '\t' << hit.area << '\t' << hit.chunks
            << '\t' << std::fixed << std::setprecision(2) << hit.area_equiv
            << '\n';
    }
    return out.str();
}

/*
 * 暴力重算：用 SlimeOptimizer 的 computeRingOffsets() + isSlimeChunk()
 * 逐块数环内的史莱姆方块数和不同史莱姆区块数，与搜索核心的输出对比。
 * 与参考实现的 SLIME_FARM_SELF_TEST 相同，只用于验收/回归。
 */
bool verifyHits(const SlimeFarmParams &params,
                const std::vector<SlimeFarmHit> &hits)
{
    const std::vector<std::pair<int, int>> offsets =
        computeRingOffsets(params.inner_radius, params.outer_radius);

    bool ok = true;
    for (std::size_t i = 0; i < hits.size(); ++i)
    {
        const SlimeFarmHit &hit = hits[i];
        int64_t area = 0;
        std::set<std::pair<int32_t, int32_t>> chunks;

        for (const auto &offset : offsets)
        {
            const int32_t chunkX = static_cast<int32_t>(
                floorDiv(hit.x + offset.first, 16));
            const int32_t chunkZ = static_cast<int32_t>(
                floorDiv(hit.z + offset.second, 16));
            if (!isSlimeChunk(params.seed, chunkX, chunkZ))
                continue;
            ++area;
            chunks.emplace(chunkX, chunkZ);
        }

        const bool match = area == hit.area &&
                           static_cast<int32_t>(chunks.size()) == hit.chunks;
        if (!match)
        {
            ok = false;
            std::fprintf(stderr,
                         "verify FAILED at (%lld,%lld): got area=%lld chunks=%d,"
                         " want area=%lld chunks=%zu\n",
                         static_cast<long long>(hit.x),
                         static_cast<long long>(hit.z),
                         static_cast<long long>(hit.area), hit.chunks,
                         static_cast<long long>(area), chunks.size());
        }
    }
    return ok;
}

} // namespace

int main(int argc, char **argv)
{
    Options options = parseOptions(argc, argv);

    if (options.help)
    {
        printUsage(std::cout);
        return 0;
    }
    if (options.version)
    {
        std::cout << "SlimeFinderBase-cli " << kCliVersion << "\n";
        return 0;
    }

    if (!options.seedSet)
        usageError("--seed is required");
    if (options.square > 0 && options.boundsSet)
        usageError("--square cannot be combined with explicit --min-x/--max-x/"
                   "--min-z/--max-z");

    if (options.square > 0)
    {
        const int side = options.square;
        const int min = -(side / 2);
        options.minX = min;
        options.maxX = min + side - 1;
        options.minZ = min;
        options.maxZ = min + side - 1;
    }

    if (options.minX > options.maxX)
        usageError("--min-x must be <= --max-x");
    if (options.minZ > options.maxZ)
        usageError("--min-z must be <= --max-z");
    if (options.outer <= options.inner)
        usageError("--outer must be greater than --inner");

    if (options.minX < -kWorldCoord || options.maxX > kWorldCoord ||
        options.minZ < -kWorldCoord || options.maxZ > kWorldCoord)
        usageError("search bounds are outside the Minecraft world border (" +
                   std::to_string(kWorldCoord) + ")");

    const long long width =
        static_cast<long long>(options.maxX) - options.minX + 1;
    const long long height =
        static_cast<long long>(options.maxZ) - options.minZ + 1;
    if (width <= 0 || height <= 0)
        usageError("search area must be non-empty");
    if (width > kMaxSearchSide || height > kMaxSearchSide)
        usageError("search area is too large (maximum " +
                   std::to_string(kMaxSearchSide) + " blocks per side)");
    if (width > kMaxSearchSide * kMaxSearchSide / height)
        usageError("search area is too large");

    /* 坐标 + 外半径必须能装进 int32；核心也会检查，这里先给出明确报错。 */
    if (static_cast<long long>(options.minX) - options.outer < INT32_MIN ||
        static_cast<long long>(options.maxX) + options.outer > INT32_MAX ||
        static_cast<long long>(options.minZ) - options.outer < INT32_MIN ||
        static_cast<long long>(options.maxZ) + options.outer > INT32_MAX)
        usageError("search bounds are too close to the int32 limit");

    if (!options.mcSet)
        options.mc = sfb::BiomeSampler::newestVersion();

    int threads = options.threads;
    if (threads <= 0)
    {
        const unsigned int hardware = std::thread::hardware_concurrency();
        threads = static_cast<int>(
            std::min<unsigned int>(kMaxThreads, hardware == 0 ? 1u : hardware));
    }

    /* 最低史莱姆区块数：自定义优先，否则 threshold.json。 */
    ChunkResolution chunks;
    if (options.minChunksSet)
    {
        chunks.chunks = options.minChunks;
        chunks.source = "custom";
    }
    else
    {
        std::string locateError;
        const std::string configPath = sfb::findThresholdConfig(
            options.configPath, (argc > 0 && argv[0] != nullptr) ? argv[0] : "",
            locateError);
        if (configPath.empty())
        {
            if (options.configPath.empty())
                runtimeError(locateError +
                             "; pass --config <file> or --min-chunks <n>");
            runtimeError(locateError);
        }

        sfb::ThresholdTable table;
        std::string loadError;
        if (!table.loadFromFile(configPath, loadError))
            runtimeError(loadError);

        int32_t resolved = 0;
        if (!table.resolve(options.minArea, resolved))
        {
            runtimeError(
                "--min-area " + std::to_string(options.minArea) +
                " is outside the threshold.json range [" +
                std::to_string(table.minArea()) + ", " +
                std::to_string(table.maxArea()) +
                "]; pass --min-chunks explicitly");
        }
        chunks.chunks = resolved;
        chunks.source = "threshold.json";
        chunks.configPath = configPath;
    }

    SlimeFarmParams params;
    slime_farm_params_init(&params);
    params.seed = static_cast<int64_t>(options.seed);
    params.afk_x0 = options.minX;
    params.afk_x1 = options.maxX;
    params.afk_z0 = options.minZ;
    params.afk_z1 = options.maxZ;
    params.min_slime_chunks = chunks.chunks;
    params.min_slime_area = options.minArea;
    params.inner_radius = options.inner;
    params.outer_radius = options.outer;
    params.player_search_range = options.playerRange;
    params.threads = threads;
    params.max_results = options.limit;
    params.output_limit = options.limit;

    sfb::BiomeSampler sampler;
    if (options.convert)
    {
        std::string biomeError;
        if (!sampler.init(options.mc, params.seed, biomeError))
            runtimeError("biome sampler init failed: " + biomeError);
        params.convert_biomes = 1;
        params.version_rule = sfb::BiomeSampler::versionRule(options.mc);
        params.biome_at = &sfb::BiomeSampler::callback;
        params.biome_ctx = &sampler;
    }

    std::ofstream outFile;
    if (!options.outPath.empty())
    {
        outFile.open(options.outPath, std::ios::out | std::ios::trunc);
        if (!outFile)
            runtimeError("cannot open --out file: " + options.outPath);
    }

    std::signal(SIGINT, handleInterrupt);

    std::cerr << "searching seed=" << options.seed
              << " afk=[" << params.afk_x0 << "," << params.afk_x1 << "]x["
              << params.afk_z0 << "," << params.afk_z1 << "]"
              << " ring=" << params.inner_radius << "<d<=" << params.outer_radius
              << " minArea=" << params.min_slime_area
              << " minChunks=" << params.min_slime_chunks << "(" << chunks.source
              << ")"
              << " threads=" << params.threads
              << " convert=" << (params.convert_biomes ? 1 : 0)
              << " mc=" << sfb::BiomeSampler::versionName(options.mc) << "\n";

    const auto started = std::chrono::steady_clock::now();
    const int startResult = slime_farm_start(&params);
    if (startResult != SLIME_FARM_OK)
    {
        const char *reason = "internal error";
        switch (startResult)
        {
        case SLIME_FARM_ERR_PARAM: reason = "invalid parameters"; break;
        case SLIME_FARM_ERR_BUSY: reason = "a search is already running"; break;
        case SLIME_FARM_ERR_ALLOC: reason = "out of memory"; break;
        case SLIME_FARM_ERR_RADAR: reason = "radar stage failed"; break;
        case SLIME_FARM_ERR_OVERFLOW: reason = "result buffer overflow"; break;
        case SLIME_FARM_ERR_STATE: reason = "invalid state"; break;
        default: break;
        }
        runtimeError("search start failed: " + std::string(reason));
    }

    bool cancelRequested = false;
    int lastStage = -1;
    for (;;)
    {
        SlimeFarmProgress progress;
        slime_farm_poll(&progress);

        if (!cancelRequested && g_interrupted == 1)
        {
            cancelRequested = true;
            slime_farm_cancel();
        }

        if (!options.quiet)
        {
            if (progress.stage != lastStage)
            {
                if (lastStage >= 0)
                    std::fputc('\n', stderr);
                lastStage = progress.stage;
            }
            printProgress(progress);
        }

        if (progress.done)
        {
            if (!options.quiet)
                std::fputc('\n', stderr);
            if (progress.error)
                searchError("search failed: " +
                            std::string(progress.message[0] != '\0'
                                            ? progress.message
                                            : "unknown error"));
            if (progress.cancelled)
            {
                slime_farm_shutdown();
                std::fputs("cancelled\n", stderr);
                return 4;
            }
            break;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    slime_farm_wait(0);
    const int32_t count = slime_farm_result_count();
    std::vector<SlimeFarmHit> hits(static_cast<std::size_t>(count > 0 ? count : 0));
    if (count > 0)
        slime_farm_get_results(hits.data(), count);

    const double elapsedSeconds = std::chrono::duration<double>(
                                      std::chrono::steady_clock::now() - started)
                                      .count();
    const std::string report =
        formatReport(options, params, chunks, hits, elapsedSeconds);

    std::cout << report;
    if (outFile.is_open())
    {
        outFile << report;
        outFile.flush();
        if (!outFile)
            runtimeError("failed to write --out file: " + options.outPath);
    }

    bool verified = true;
    if (options.verify)
    {
        verified = verifyHits(params, hits);
        std::fprintf(stderr, "verify: %s (%zu hit(s) rechecked)\n",
                     verified ? "OK" : "FAILED", hits.size());
    }

    std::cerr << "done in " << std::fixed << std::setprecision(0)
              << (elapsedSeconds * 1000.0) << " ms, " << hits.size()
              << " hit(s)";
    if (!options.outPath.empty())
        std::cerr << ", report written to " << options.outPath;
    std::cerr << "\n";

    slime_farm_shutdown();
    return verified ? 0 : 5;
}
