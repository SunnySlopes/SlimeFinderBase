/*
 * SlimeFinderBase — 搜索核心实现（移植自 All-In-One Finder 的
 * tools/slime/slime_search.cpp 单文件集成版）
 * ============================================================================
 *
 * 与参考实现相比只改了两处，算法/数据结构完全一致：
 *
 *   1) 公开的 C 结构体与函数声明拆到 slime_farm.hpp，实现在本文件；
 *   2) 删掉内置的 threshold 表与自动推导：最低史莱姆区块数改由调用方
 *      解析后填入 SlimeFarmParams::min_slime_chunks（自定义值优先，
 *      否则按 threshold.json 档位），避免两份配置漂移。
 *
 * 依赖（均为仓库根目录的子模块，不修改其源码）：
 *   slimeradar/      sr_search_cpu() 雷达粗筛 + slime.h 数学核心
 *   slimeoptimizer/  computeRingSpans() / isSlimeChunk() / floorDiv()
 *
 * 构建：见 CMakeLists.txt 或 build_cli_msys2.ps1。
 */

#include <cstdint>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/* SlimeRadar 的公共 C API 用 C linkage 声明；cpu_search.c 也必须用 C 编译。 */
extern "C" {
#include "slimerander.h"
}

/* 雷达常量 / 甜甜圈掩码 / chunk_seed 数学核心（static inline，C++ 可包含）。 */
#include "slime.h"

/* SlimeOptimizer 的核心：刷怪环行区间、floorDiv、史莱姆区块判定。 */
#include "geometry.hpp"
#include "slime_check.hpp"

/* 本模块的公开声明。 */
#include "slime_farm.hpp"

// ============================================================================
// 内部常量与状态
// ============================================================================

namespace {

constexpr int kDefaultInner = 24;
constexpr int kDefaultOuter = 128;
constexpr int kDefaultPlayerRange = 5;

constexpr int kDedupCell = 64;              /* 64x64 方块去重 */
constexpr int kChunksPerCell = kDedupCell / 16;  /* 64/16 = 4 */
constexpr int64_t kTileBlocks = 32768;      /* 大范围搜索的 AFK 分块边长（方块） */

/* 与 slimeradar/src/cpu_search.c 的 SR_MAX_RESULTS 保持一致。 */
constexpr uint64_t kRadarCapacity = 1u << 20;

constexpr int kMinRadarTile = 256;
constexpr int kMaxRadarTile = 16384;

/* 内存安全上限（可按机器调整）。 */
constexpr int64_t kMaxSlimeMaskCells = 128ll * 1024 * 1024;  /* 128M chunks */
constexpr int64_t kMaxPrefCells = 80ll * 1024 * 1024;        /* ~320MB uint32 */
constexpr int64_t kMaxHotCells = 128ll * 1024 * 1024;        /* 128M chunk grid */
constexpr int64_t kMaxPrefWidth = 300000;                    /* uint32 行前缀宽度上限 */
constexpr int64_t kMaxDedupCells = 8ll * 1024 * 1024;        /* 8M 64x64 cells */

struct SearchState {
    SlimeFarmParams p{};

    std::atomic<int> stage{SLIME_FARM_STAGE_IDLE};
    std::atomic<uint64_t> stage_current{0};
    std::atomic<uint64_t> stage_total{0};
    std::atomic<uint64_t> stage_start_offset_ms{0};

    std::atomic<uint64_t> radar_hits{0};
    std::atomic<uint64_t> eligible_chunks{0};
    std::atomic<uint64_t> cells_done{0};
    std::atomic<uint64_t> cells_total{0};
    std::atomic<uint64_t> tiles_done{0};
    std::atomic<uint64_t> tiles_total{0};
    std::atomic<uint64_t> result_count{0};

    std::atomic<bool> done{true};
    std::atomic<bool> cancelled{false};
    std::atomic<bool> pause_requested{false};
    std::atomic<bool> failed{false};

    /* 每次 start 递增；done_generation 标记“哪一次搜索已经完成”。
     * wait() 用它避免把后一次搜索误当成前一次。 */
    std::atomic<uint64_t> generation{0};
    std::atomic<uint64_t> done_generation{0};

    std::atomic<int64_t> start_time_ms{0};

    std::mutex mutex;                 /* 保护 hits / message */
    std::condition_variable cv;       /* done 与暂停唤醒 */
    std::thread worker;

    std::vector<SlimeFarmHit> hits;
    std::string message;
};

SearchState g_s;
std::mutex g_api_mutex;   /* 串行化 start/wait/shutdown */

inline int64_t steady_now_ms() {
    using namespace std::chrono;
    return static_cast<int64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
            .count());
}

inline uint64_t elapsed_ms() {
    const int64_t start =
        g_s.start_time_ms.load(std::memory_order_relaxed);
    if (start == 0) return 0;
    const int64_t now = steady_now_ms();
    return (now > start) ? static_cast<uint64_t>(now - start) : 0;
}

int resolve_threads(const SlimeFarmParams& p) {
    int n = p.threads;
    if (n <= 0) {
        unsigned hw = std::thread::hardware_concurrency();
        n = (hw == 0) ? 1 : static_cast<int>(hw);
    }
    if (n < 1) n = 1;
    if (n > 256) n = 256;
    return n;
}

/*
 * 暂停/取消检查点。返回 false 表示已取消。
 * 暂停时阻塞在条件变量上；恢复或取消时唤醒。
 */
bool checkpoint() {
    if (g_s.cancelled.load(std::memory_order_relaxed)) return false;
    if (!g_s.pause_requested.load(std::memory_order_relaxed)) return true;

    std::unique_lock<std::mutex> lock(g_s.mutex);
    g_s.cv.wait(lock, [] {
        return !g_s.pause_requested.load(std::memory_order_relaxed) ||
               g_s.cancelled.load(std::memory_order_relaxed);
    });
    return !g_s.cancelled.load(std::memory_order_relaxed);
}

void set_stage(int stage, uint64_t total) {
    g_s.stage.store(stage, std::memory_order_relaxed);
    g_s.stage_current.store(0, std::memory_order_relaxed);
    g_s.stage_total.store(total, std::memory_order_relaxed);
    g_s.stage_start_offset_ms.store(elapsed_ms(), std::memory_order_relaxed);
}

void set_failure(const char* msg) {
    {
        std::lock_guard<std::mutex> lock(g_s.mutex);
        g_s.message = msg ? msg : "internal error";
    }
    g_s.failed.store(true, std::memory_order_relaxed);
}

const char* stage_name(int stage) {
    switch (stage) {
        case SLIME_FARM_STAGE_RADAR: return "radar";
        case SLIME_FARM_STAGE_PREPARE: return "prepare";
        case SLIME_FARM_STAGE_OPTIMIZE: return "optimize";
        case SLIME_FARM_STAGE_FINALIZE: return "finalize";
        case SLIME_FARM_STAGE_DONE: return "done";
        case SLIME_FARM_STAGE_CANCELLED: return "cancelled";
        case SLIME_FARM_STAGE_ERROR: return "error";
        default: return "idle";
    }
}

int stage_index(int stage) {
    switch (stage) {
        case SLIME_FARM_STAGE_RADAR: return 1;
        case SLIME_FARM_STAGE_PREPARE: return 2;
        case SLIME_FARM_STAGE_OPTIMIZE: return 3;
        case SLIME_FARM_STAGE_FINALIZE: return 4;
        case SLIME_FARM_STAGE_DONE: return 4;
        case SLIME_FARM_STAGE_CANCELLED: return 4;
        case SLIME_FARM_STAGE_ERROR: return 4;
        default: return 0;
    }
}

/* ------------------------------------------------------------------------- */
/* 群系折算                                                                   */
/* ------------------------------------------------------------------------- */

/* cubiomes BiomeID（tools/cubiomes/biomes.h）；固定 ID，不依赖 cubiomes 头。 */
constexpr int32_t kBiomeRiver = 7;
constexpr int32_t kBiomeFrozenOcean = 10;
constexpr int32_t kBiomeFrozenRiver = 11;
constexpr int32_t kBiomeSnowyPlains = 12;
constexpr int32_t kBiomeMushroomFields = 14;
constexpr int32_t kBiomeOldGrowthPineTaiga = 32;
constexpr int32_t kBiomeDeepFrozenOcean = 50;
constexpr int32_t kBiomeIceSpikes = 140;
constexpr int32_t kBiomeDripstoneCaves = 174;
constexpr int32_t kBiomeSnowySlopes = 179;
constexpr int32_t kBiomeJaggedPeaks = 180;
constexpr int32_t kBiomeFrozenPeaks = 181;
constexpr int32_t kBiomeDeepDark = 183;
constexpr int32_t kBiomeSulfurCaves = 187;
constexpr int32_t kBiomeIceCaves = 189;

constexpr double kWeightRiver = 515.0 / 615.0;
constexpr double kWeightDripstoneCaves = 515.0 / 610.0;
constexpr double kWeightOldGrowthPineTaiga = 515.0 / 540.0;

/*
 * 折算规则（在 y=-63 处取群系）。每个版本档使用下面独立的一张系数表，
 * 表里没有列出的群系一律 ×1：
 *
 *   1.18（rule 0）：
 *     河流 ×515/615，溶洞 ×515/610，原始松木针叶林 ×515/540，蘑菇岛 ×0。
 *     1.18 实际没有深暗之域/硫磺洞穴，深暗之域若出现按 ×1（保持旧行为）。
 *   1.19 ~ 26.1（rule 1）：
 *     河流 ×515/615，溶洞 ×515/610，原始松木针叶林 ×515/540，
 *     蘑菇岛 ×0，深暗之域 ×0。没有硫磺洞穴（若出现按 ×1）。
 *   26.2 ~ 26.3（rule 2）：
 *     河流 ×515/615，溶洞 ×515/610，原始松木针叶林 ×515/540，
 *     蘑菇岛 ×0，深暗之域 ×0，硫磺洞穴 ×0。
 *   26.4（rule 3，独立版本）：
 *     使用单独的 kRule264Weights 表。非零分母的群系统一按 ×515/分母
 *     折算，分母为 0 的群系 ×0；表里没有列出的群系（包括 26.4 新增的
 *     冰洞）仍按默认 ×1。以后调整 26.4 的折算系数只需改这张表，不会
 *     影响 26.2/26.3 及更早版本；26.4 的群系采样本身仍由 cubiomes 的
 *     MC_26_4 独立完成。
 */
struct BiomeWeight {
    int32_t biome;
    double weight;
};

/* 1.18：深暗之域/硫磺洞穴尚不存在，保持旧行为（深暗之域 ×1）。 */
constexpr BiomeWeight kRule118Weights[] = {
    {kBiomeRiver, kWeightRiver},
    {kBiomeDripstoneCaves, kWeightDripstoneCaves},
    {kBiomeOldGrowthPineTaiga, kWeightOldGrowthPineTaiga},
    {kBiomeMushroomFields, 0.0},
    {kBiomeDeepDark, 1.0},
};

/* 1.19 ~ 26.1。 */
constexpr BiomeWeight kRule119To261Weights[] = {
    {kBiomeRiver, kWeightRiver},
    {kBiomeDripstoneCaves, kWeightDripstoneCaves},
    {kBiomeOldGrowthPineTaiga, kWeightOldGrowthPineTaiga},
    {kBiomeMushroomFields, 0.0},
    {kBiomeDeepDark, 0.0},
    {kBiomeSulfurCaves, 1.0},
};

/* 26.2 ~ 26.3：新增硫磺洞穴 ×0。 */
constexpr BiomeWeight kRule262To263Weights[] = {
    {kBiomeRiver, kWeightRiver},
    {kBiomeDripstoneCaves, kWeightDripstoneCaves},
    {kBiomeOldGrowthPineTaiga, kWeightOldGrowthPineTaiga},
    {kBiomeMushroomFields, 0.0},
    {kBiomeDeepDark, 0.0},
    {kBiomeSulfurCaves, 0.0},
};

/*
 * 26.4 的独立折算系数表。
 *
 * 分母取自 26.4 的群系刷怪表：非零分母统一用 ×515/分母，
 * 分母 0 的群系（深暗之域、蘑菇岛、硫磺洞穴）取 ×0。
 * 冰洞不在该表内，暂按默认 ×1 处理。
 *
 *    群系                       分母    折算系数
 *    deep_dark                    0      ×0
 *    deep_frozen_ocean          640      ×515/640
 *    dripstone_caves            610      ×515/610
 *    frozen_ocean               640      ×515/640
 *    frozen_peaks               635      ×515/635
 *    frozen_river               636      ×515/636
 *    ice_spikes                 540      ×515/540
 *    jagged_peaks               620      ×515/620
 *    mushroom_fields              0      ×0
 *    old_growth_pine_taiga      540      ×515/540
 *    river                      615      ×515/615
 *    snowy_plains               525      ×515/525
 *    snowy_slopes               620      ×515/620
 *    sulfur_caves                 0      ×0
 *
 * 这是一份独立表，不会改动 kRule262To263Weights 或其他版本档。
 */
constexpr BiomeWeight kRule264Weights[] = {
    {kBiomeDeepDark, 0.0},
    {kBiomeDeepFrozenOcean, 515.0 / 640.0},
    {kBiomeDripstoneCaves, kWeightDripstoneCaves},
    {kBiomeFrozenOcean, 515.0 / 640.0},
    {kBiomeFrozenPeaks, 515.0 / 635.0},
    {kBiomeFrozenRiver, 515.0 / 636.0},
    {kBiomeIceSpikes, 515.0 / 540.0},
    {kBiomeJaggedPeaks, 515.0 / 620.0},
    {kBiomeMushroomFields, 0.0},
    {kBiomeOldGrowthPineTaiga, kWeightOldGrowthPineTaiga},
    {kBiomeRiver, kWeightRiver},
    {kBiomeSnowyPlains, 515.0 / 525.0},
    {kBiomeSnowySlopes, 515.0 / 620.0},
    {kBiomeSulfurCaves, 0.0},
    /* 表外群系（含 26.4 新增的冰洞）按默认 ×1。 */
    {kBiomeIceCaves, 1.0},
};

double biome_weight(int32_t biome, int32_t version_rule) {
    const BiomeWeight* weights = nullptr;
    std::size_t count = 0;
    switch (version_rule) {
        case SLIME_FARM_BIOME_RULE_1_18:
            weights = kRule118Weights;
            count = sizeof(kRule118Weights) / sizeof(kRule118Weights[0]);
            break;
        case SLIME_FARM_BIOME_RULE_1_19_26_1:
            weights = kRule119To261Weights;
            count = sizeof(kRule119To261Weights) /
                    sizeof(kRule119To261Weights[0]);
            break;
        case SLIME_FARM_BIOME_RULE_26_2_26_3:
            weights = kRule262To263Weights;
            count = sizeof(kRule262To263Weights) /
                    sizeof(kRule262To263Weights[0]);
            break;
        case SLIME_FARM_BIOME_RULE_26_4:
            weights = kRule264Weights;
            count = sizeof(kRule264Weights) / sizeof(kRule264Weights[0]);
            break;
        default:
            return 1.0;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (weights[i].biome == biome) return weights[i].weight;
    }
    return 1.0;
}

/*
 * 对已经按面积降序、截断到 max_results 的结果做群系折算。
 *
 * 只对“环内落在史莱姆区块里的方块”加权：等效面积 = 每个史莱姆方块
 * 所在群系的系数之和。群系按 4x4 方块（Minecraft 的 quart 分辨率）缓存，
 * 因此每个热点最多约 65x65 次群系采样，而不是 49640 次。
 */
void apply_biome_conversion(const SlimeFarmParams& p,
                            std::vector<SlimeFarmHit>& hits) {
    if (hits.empty()) return;

    if (!p.convert_biomes || p.biome_at == nullptr) {
        for (auto& hit : hits) hit.area_equiv = static_cast<double>(hit.area);
        if (p.output_limit > 0 &&
            hits.size() > static_cast<size_t>(p.output_limit)) {
            hits.resize(static_cast<size_t>(p.output_limit));
        }
        return;
    }

    set_stage(SLIME_FARM_STAGE_FINALIZE, static_cast<uint64_t>(hits.size()));
    const std::vector<RingSpan> spans =
        computeRingSpans(p.inner_radius, p.outer_radius);
    const int64_t outer = p.outer_radius;
    const int64_t qdim = (2 * outer) / 4 + 1;

    for (auto& hit : hits) {
        if (!checkpoint()) return;

        const int64_t bx0 = hit.x - outer;
        const int64_t bz0 = hit.z - outer;
        std::vector<int32_t> biome_cache(
            static_cast<size_t>(qdim) * static_cast<size_t>(qdim),
            std::numeric_limits<int32_t>::min());

        double equiv = 0.0;
        for (const RingSpan& sp : spans) {
            const int64_t z = hit.z + sp.dz;
            const int64_t qz = floorDiv(z - bz0, 4);
            for (int64_t x = hit.x + sp.loDx; x <= hit.x + sp.hiDx; ++x) {
                if (!isSlimeChunk(p.seed,
                                  static_cast<int32_t>(floorDiv(x, 16)),
                                  static_cast<int32_t>(floorDiv(z, 16)))) {
                    continue;
                }
                const int64_t qx = floorDiv(x - bx0, 4);
                int32_t& cached =
                    biome_cache[static_cast<size_t>(qz) *
                                    static_cast<size_t>(qdim) +
                                static_cast<size_t>(qx)];
                if (cached == std::numeric_limits<int32_t>::min()) {
                    cached = p.biome_at(p.biome_ctx, static_cast<int32_t>(x),
                                        -63, static_cast<int32_t>(z));
                }
                equiv += biome_weight(cached, p.version_rule);
            }
        }
        hit.area_equiv = equiv;
        g_s.stage_current.fetch_add(1, std::memory_order_relaxed);
    }

    std::sort(hits.begin(), hits.end(),
              [](const SlimeFarmHit& a, const SlimeFarmHit& b) {
                  if (a.area_equiv != b.area_equiv) {
                      return a.area_equiv > b.area_equiv;
                  }
                  if (a.area != b.area) return a.area > b.area;
                  if (a.chunks != b.chunks) return a.chunks > b.chunks;
                  if (a.x != b.x) return a.x < b.x;
                  return a.z < b.z;
              });

    /* 勾选群系折算时，最低面积按折算后的等效面积判定：等效面积不达标的
     * 结果不再输出（原始面积在扫描阶段已按同一阈值过滤）。 */
    hits.erase(std::remove_if(hits.begin(), hits.end(),
                              [&](const SlimeFarmHit& hit) {
                                  return hit.area_equiv + 1e-9 <
                                         static_cast<double>(p.min_slime_area);
                              }),
               hits.end());

    if (p.output_limit > 0 &&
        hits.size() > static_cast<size_t>(p.output_limit)) {
        hits.resize(static_cast<size_t>(p.output_limit));
    }
}


int validate_params(const SlimeFarmParams& p) {
    if (p.afk_x1 < p.afk_x0 || p.afk_z1 < p.afk_z0) return SLIME_FARM_ERR_PARAM;
    if (p.inner_radius < 0 || p.outer_radius <= p.inner_radius) return SLIME_FARM_ERR_PARAM;
    if (p.outer_radius > 4096) return SLIME_FARM_ERR_PARAM;
    if (p.player_search_range < 0 || p.player_search_range > 512) return SLIME_FARM_ERR_PARAM;
    if (p.min_slime_chunks < 1 || p.min_slime_chunks > 192) return SLIME_FARM_ERR_PARAM;
    if (p.min_slime_area < 0) return SLIME_FARM_ERR_PARAM;
    if (p.radar_threshold < -1 || p.radar_threshold > 192) {
        return SLIME_FARM_ERR_PARAM;
    }
    if (p.radar_tile_chunks != 0 &&
        (p.radar_tile_chunks < kMinRadarTile || p.radar_tile_chunks > kMaxRadarTile)) {
        return SLIME_FARM_ERR_PARAM;
    }
    if (p.threads < 0 || p.threads > 256) return SLIME_FARM_ERR_PARAM;
    if (p.max_results < 0) return SLIME_FARM_ERR_PARAM;
    if (p.convert_biomes < 0 || p.convert_biomes > 1) return SLIME_FARM_ERR_PARAM;
    if (p.version_rule < SLIME_FARM_BIOME_RULE_1_18 ||
        p.version_rule > SLIME_FARM_BIOME_RULE_26_4) {
        return SLIME_FARM_ERR_PARAM;
    }
    if (p.output_limit < 0) return SLIME_FARM_ERR_PARAM;
    if (p.flags != 0) return SLIME_FARM_ERR_PARAM;

    /* 坐标范围必须能安全落到 int32 区块坐标。 */
    const int64_t m = p.outer_radius;
    const int64_t ax0 = p.afk_x0, ax1 = p.afk_x1;
    const int64_t az0 = p.afk_z0, az1 = p.afk_z1;
    const int64_t cx0 = floorDiv(ax0 - m, 16);
    const int64_t cx1 = floorDiv(ax1 + m, 16);
    const int64_t cz0 = floorDiv(az0 - m, 16);
    const int64_t cz1 = floorDiv(az1 + m, 16);
    if (cx0 < INT32_MIN || cx1 > INT32_MAX || cz0 < INT32_MIN || cz1 > INT32_MAX) {
        return SLIME_FARM_ERR_PARAM;
    }

    /* 行前缀、slime mask、hot grid 都按单个分块分配，见 run_search_tile()。
     * 这里只校验整个矩形能否安全表示，以及分块后单块必然满足的边界。 */
    const int64_t width = ax1 - ax0 + 1;
    const int64_t height = az1 - az0 + 1;
    if (width <= 0 || height <= 0) return SLIME_FARM_ERR_PARAM;

    /* 每个分块本身必须不超过内存上限。 */
    const int64_t tile_w = std::min<int64_t>(width, kTileBlocks);
    const int64_t tile_h = std::min<int64_t>(height, kTileBlocks);
    const int64_t tile_pref_w = tile_w + 2 * m + 1;
    if (tile_pref_w > kMaxPrefWidth ||
        (64 + 2 * m) * tile_pref_w > kMaxPrefCells) {
        return SLIME_FARM_ERR_PARAM;
    }
    const int64_t tile_cw = floorDiv(tile_w + m, 16) - floorDiv(-m, 16) + 1;
    const int64_t tile_ch = floorDiv(tile_h + m, 16) - floorDiv(-m, 16) + 1;
    if (tile_cw * tile_ch > kMaxSlimeMaskCells) return SLIME_FARM_ERR_PARAM;

    /* Radar 区域是 AFK 区块范围 ± pr，再各自 +1 成半开区间。 */
    const int64_t acx0 = floorDiv(ax0, 16);
    const int64_t acx1 = floorDiv(ax1, 16);
    const int64_t acz0 = floorDiv(az0, 16);
    const int64_t acz1 = floorDiv(az1, 16);
    const int64_t pr = p.player_search_range;
    const int64_t gx0 = acx0 - pr, gx1 = acx1 + pr;
    const int64_t gz0 = acz0 - pr, gz1 = acz1 + pr;
    if (gx0 - 1 < INT32_MIN || gx1 + 1 > INT32_MAX ||
        gz0 - 1 < INT32_MIN || gz1 + 1 > INT32_MAX) {
        return SLIME_FARM_ERR_PARAM;
    }
    return SLIME_FARM_OK;
}

/*
 * 用二项分布尾概率估计 Radar tile 边长，使一个 tile 的命中数大概率 <
 * 1M（Radar 内部结果缓冲上限）。只是性能/溢出保护，不影响结果正确性；
 * 真正溢出时 run_radar 会减半 tile 重跑。
 */
double binomial_tail(int n, double p, int k) {
    if (k <= 0) return 1.0;
    if (k > n) return 0.0;
    const double lp = std::log(p);
    const double lq = std::log1p(-p);
    double sum = 0.0;
    for (int i = k; i <= n; ++i) {
        const double logc = std::lgamma(static_cast<double>(n + 1)) -
                            std::lgamma(static_cast<double>(i + 1)) -
                            std::lgamma(static_cast<double>(n - i + 1));
        sum += std::exp(logc + i * lp + (n - i) * lq);
    }
    return std::min(1.0, sum);
}

bool scan_radar_rect(const SlimeFarmParams& p, int threads, int threshold,
                     int64_t x0, int64_t z0, int64_t x1, int64_t z1,
                     std::vector<SrResult>& out) {
    out.clear();
    SrParams rp{};
    rp.world_seed = p.seed;
    rp.threshold = static_cast<uint8_t>(threshold);
    rp.x0 = static_cast<int32_t>(x0);
    rp.z0 = static_cast<int32_t>(z0);
    rp.x1 = static_cast<int32_t>(x1);
    rp.z1 = static_cast<int32_t>(z1);

    struct Ctx {
        std::vector<SrResult>* hits;
    } ctx{&out};

    const int rc = sr_search_cpu(&rp, static_cast<unsigned>(threads), &ctx,
                                 [](void* vp, SrResult r) {
                                     static_cast<Ctx*>(vp)->hits->push_back(r);
                                 },
                                 nullptr);
    if (rc != SR_OK) throw std::runtime_error("sr_search_cpu failed");
    return true;
}

/*
 * 单次 Radar 调用最多缓存 SR_MAX_RESULTS（1M）个命中。若接近上限，
 * 把矩形沿 z 对半拆开重新扫描，避免被静默截断。
 */
bool scan_radar_rect_safe(const SlimeFarmParams& p, int threads, int threshold,
                          int64_t x0, int64_t z0, int64_t x1, int64_t z1,
                          std::vector<SrResult>& out, int depth = 0) {
    scan_radar_rect(p, threads, threshold, x0, z0, x1, z1, out);
    if (out.size() < kRadarCapacity - 1 || z1 - z0 <= 1 || depth >= 16) {
        return true;
    }
    const int64_t zm = (z0 + z1) / 2;
    std::vector<SrResult> lo, hi;
    if (!scan_radar_rect_safe(p, threads, threshold, x0, z0, x1, zm, lo,
                              depth + 1) ||
        !scan_radar_rect_safe(p, threads, threshold, x0, zm, x1, z1, hi,
                              depth + 1)) {
        return false;
    }
    out.clear();
    out.reserve(lo.size() + hi.size());
    out.insert(out.end(), lo.begin(), lo.end());
    out.insert(out.end(), hi.begin(), hi.end());
    return true;
}

/*
 * 连续雷达扫描：按 z 方向的大 band 调用 sr_search_cpu，而不是按 AFK
 * 分块调用。band 高度根据阈值命中概率自适应，保证单次结果大概率低于
 * Radar 的 1M 缓冲；同时限制最大 band 高度，让暂停/停止的响应不至于
 * 等到整张全图扫描结束。
 *
 * 所有命中只保存为 (chunkX, chunkZ, count) 列表（约 12 字节/条），
 * 不再分配整图 hot_grid / hot_prefix。
 */
bool run_radar_all(const SlimeFarmParams& p, int threads,
                   int64_t x0, int64_t z0, int64_t x1, int64_t z1,
                   std::vector<SrResult>& hits) {
    const uint64_t total = static_cast<uint64_t>(x1 - x0) *
                           static_cast<uint64_t>(z1 - z0);
    set_stage(SLIME_FARM_STAGE_RADAR, total);

    const int threshold = p.radar_threshold >= 0
        ? p.radar_threshold : p.min_slime_chunks;
    const double tail = binomial_tail(192, 0.1, threshold);

    /*
     * 用“大正方形 tile”连续扫描。tile 越大，sr_search_cpu 的线程/结果
     * 缓冲复用越好；65536 区块边长的 tile 约 43 亿个中心，单次约 0.8 秒，
     * 暂停/停止的响应也足够快。
     */
    int64_t side = 65536;
    if (tail > 0.0) {
        /* 目标：单 tile 期望命中约 60 万，低于 1M 结果缓冲。 */
        const double area = 600000.0 / tail;
        const double s = std::sqrt(area);
        side = static_cast<int64_t>(s);
    }
    if (side < 256) side = 256;
    if (side > 65536) side = 65536;
    if (side > x1 - x0) side = x1 - x0;
    if (side > z1 - z0) side = z1 - z0;

    hits.clear();
    hits.reserve(1u << 16);
    std::vector<SrResult> tile;
    tile.reserve(1u << 16);
    uint64_t done = 0;
    for (int64_t z = z0; z < z1; z += side) {
        const int64_t zz = std::min(z1, z + side);
        for (int64_t x = x0; x < x1; x += side) {
            if (!checkpoint()) return false;
            const int64_t xx = std::min(x1, x + side);
            if (!scan_radar_rect_safe(p, threads, threshold, x, z, xx, zz,
                                      tile)) {
                return false;
            }
            hits.insert(hits.end(), tile.begin(), tile.end());
            done += static_cast<uint64_t>(xx - x) *
                    static_cast<uint64_t>(zz - z);
            g_s.stage_current.store(done, std::memory_order_relaxed);
            g_s.radar_hits.store(hits.size(), std::memory_order_relaxed);
        }
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Prepare 阶段：slime mask + block 级行前缀和 + 热点膨胀/资格区块          */
/* ------------------------------------------------------------------------- */

/*
 * 对 rows 个独立任务并行执行 fn(row)。fn 内部自己写互不重叠的数据。
 * 返回 false 表示取消/线程异常。
 */
template <typename Fn>
bool parallel_rows(int64_t rows, int threads, Fn&& fn) {
    if (rows <= 0) return true;
    int n = threads;
    if (n > rows) n = static_cast<int>(rows);
    if (n < 1) n = 1;

    std::atomic<int64_t> next{0};
    std::atomic<bool> stop{false};
    std::atomic<bool> failed{false};

    auto work = [&]() {
        try {
            for (;;) {
                const int64_t r = next.fetch_add(1, std::memory_order_relaxed);
                if (r >= rows || stop.load(std::memory_order_relaxed)) break;
                if (!checkpoint()) {
                    stop.store(true, std::memory_order_relaxed);
                    break;
                }
                fn(r);
                g_s.stage_current.fetch_add(1, std::memory_order_relaxed);
            }
        } catch (...) {
            failed.store(true, std::memory_order_relaxed);
            stop.store(true, std::memory_order_relaxed);
        }
    };

    std::vector<std::thread> pool;
    pool.reserve(static_cast<size_t>(n - 1));
    for (int t = 0; t < n - 1; ++t) pool.emplace_back(work);
    work();
    for (auto& th : pool) th.join();

    if (failed.load() && !g_s.cancelled.load()) {
        set_failure("parallel worker failed");
    }
    return !failed.load() && !g_s.cancelled.load();
}

struct SearchGeom {
    /* AFK 矩形 */
    int64_t ax0 = 0, ax1 = 0, az0 = 0, az1 = 0;
    int64_t m = 0;  /* outer radius */

    /* slime mask 覆盖的 chunk 矩形（含外半径余量） */
    int64_t min_cx = 0, min_cz = 0;
    int64_t cw = 0, ch = 0;

    /* block 级行前缀（按 band 构建，见 run_search） */
    int64_t x_base = 0, z_base = 0;
    int64_t pref_w = 0;

    /* AFK 区块范围 */
    int64_t acx0 = 0, acx1 = 0, acz0 = 0, acz1 = 0;

    /* 64x64 去重格子范围 */
    int64_t cell_x0 = 0, cell_z0 = 0, cell_w = 0, cell_h = 0;
};

/* ------------------------------------------------------------------------- */
/* Optimize 阶段                                                             */
/* ------------------------------------------------------------------------- */

struct SpanTerm {
    int32_t lo = 0;
    int32_t hi1 = 0;      /* hiDx + 1 */
};

struct PairTerm {
    int32_t dz = 0;
    int32_t n = 0;
    SpanTerm pos[2];
    SpanTerm neg[2];      /* dz>0 时与 pos 相同（环对 dz 对称） */
};

struct CellBest {
    int64_t area = -1;
    int32_t chunks = -1;
    int64_t x = 0, z = 0;
};

/*
 * 扫描一个 64x64 格子。
 * stamp 是线程私有的“已访问区块”时间戳数组，跨格子复用、避免每次清零。
 * stamp_epoch 是这条线程上单调递增的时间戳游标（见下面 visit 的注释）。
 */
void scan_cell(int64_t cell_index, const SearchGeom& g,
               const SlimeFarmParams& p,
               const std::vector<uint8_t>& slime,
               const uint32_t* pref, int64_t pref_z_base,
               const std::vector<uint8_t>& eligible,
               const std::vector<RingSpan>& spans,
               const std::vector<PairTerm>& pairs,
               int stamp_dim, int stamp_k,
               std::vector<int32_t>& stamp, int32_t& stamp_epoch,
               CellBest& best) {
    const int64_t cell_x = g.cell_x0 + cell_index % g.cell_w;
    const int64_t cell_z = g.cell_z0 + cell_index / g.cell_w;

    const int64_t ecw = g.acx1 - g.acx0 + 1;
    const int64_t ccx0 = std::max(g.acx0, cell_x * kChunksPerCell);
    const int64_t ccx1 = std::min(g.acx1, cell_x * kChunksPerCell + kChunksPerCell - 1);
    const int64_t ccz0 = std::max(g.acz0, cell_z * kChunksPerCell);
    const int64_t ccz1 = std::min(g.acz1, cell_z * kChunksPerCell + kChunksPerCell - 1);

    /*
     * visit 必须在这条线程上单调递增（每个候选点 +1），不能每个格子从 0
     * 重新数：stamp 里保留着之前的旧值，如果本候选点的 visit 恰好等于某个
     * 旧值，那个区块就会被误判成“已经数过”，chunks 少计 1~2 个。
     * （参考实现每格 visit=0 重数，已用 --verify 暴力对拍复现了该少计。）
     * 游标接近 INT32_MAX 时把 stamp 整体清成 -1 再从头开始。
     */
    uint32_t area_row[kDedupCell];   /* 一格最多 64 个方块宽 */

    for (int64_t cz = ccz0; cz <= ccz1; ++cz) {
        /* 把该 chunk 行内连续的 eligible 区块合成 run，避免逐块重复扫描
         * 同一批 dz 前缀行。通常一个 64x64 格只有 1~4 个 run。 */
        struct Run {
            int64_t bx0 = 0;
            int64_t bx1 = 0;
        };
        Run runs[kChunksPerCell];
        int nruns = 0;

        for (int64_t cx = ccx0; cx <= ccx1;) {
            const size_t base_idx =
                static_cast<size_t>(cz - g.acz0) * ecw +
                static_cast<size_t>(cx - g.acx0);
            if (!eligible[base_idx]) {
                ++cx;
                continue;
            }
            const int64_t run_cx0 = cx;
            while (cx + 1 <= ccx1 &&
                   eligible[static_cast<size_t>(cz - g.acz0) * ecw +
                            static_cast<size_t>(cx + 1 - g.acx0)]) {
                ++cx;
            }
            const int64_t run_cx1 = cx;
            runs[nruns].bx0 = std::max(g.ax0, run_cx0 * 16);
            runs[nruns].bx1 = std::min(g.ax1, run_cx1 * 16 + 15);
            ++nruns;
            ++cx;
        }
        if (nruns == 0) continue;

        const int64_t bz0 = std::max(g.az0, cz * 16);
        const int64_t bz1 = std::min(g.az1, cz * 16 + 15);

        for (int64_t pz = bz0; pz <= bz1; ++pz) {
            if (!checkpoint()) return;

            for (int r = 0; r < nruns; ++r) {
                const int width =
                    static_cast<int>(runs[r].bx1 - runs[r].bx0 + 1);
                const int64_t off0 = runs[r].bx0 - g.x_base;

                for (int i = 0; i < width; ++i) area_row[i] = 0;

                /* 环按 ±dz 成对累加。内层沿连续 x 扫描，前缀行是顺序读取，
                 * 比“每个挂机点跳 153 行”的旧顺序缓存友好得多。 */
                for (const PairTerm& pt : pairs) {
                    const uint32_t* rp =
                        pref + static_cast<size_t>(pz + pt.dz - pref_z_base) *
                                   static_cast<size_t>(g.pref_w);
                    const uint32_t* rn =
                        pref + static_cast<size_t>(pz - pt.dz - pref_z_base) *
                                   static_cast<size_t>(g.pref_w);

                    for (int k = 0; k < pt.n; ++k) {
                        const int32_t lo = pt.pos[k].lo;
                        const int32_t hi1 = pt.pos[k].hi1;
                        for (int i = 0; i < width; ++i) {
                            area_row[i] += static_cast<uint32_t>(
                                rp[off0 + i + hi1] - rp[off0 + i + lo]);
                        }
                        if (pt.dz != 0) {
                            const int32_t nlo = pt.neg[k].lo;
                            const int32_t nhi1 = pt.neg[k].hi1;
                            for (int i = 0; i < width; ++i) {
                                area_row[i] += static_cast<uint32_t>(
                                    rn[off0 + i + nhi1] -
                                    rn[off0 + i + nlo]);
                            }
                        }
                    }
                }

                for (int i = 0; i < width; ++i) {
                    const int64_t px = runs[r].bx0 + i;
                    const uint32_t area = area_row[i];

                    if (static_cast<int64_t>(area) < p.min_slime_area) continue;
                    if (static_cast<int64_t>(area) < best.area) continue;

                    /* 只有可能赢的点才数“触及的不同史莱姆区块”。 */
                    int32_t visit = 0;
                    if (stamp_epoch >= INT32_MAX - 1) {
                        std::fill(stamp.begin(), stamp.end(), -1);
                        visit = 1;
                    } else {
                        visit = stamp_epoch + 1;
                    }
                    stamp_epoch = visit;
                    int chunks = 0;
                    const int64_t base_cx = floorDiv(px, 16);
                    const int64_t base_cz = floorDiv(pz, 16);

                    for (const RingSpan& sp : spans) {
                        const int64_t cz2 = floorDiv(pz + sp.dz, 16);
                        const int64_t cx0 = floorDiv(px + sp.loDx, 16);
                        const int64_t cx1 = floorDiv(px + sp.hiDx, 16);
                        const uint8_t* srow =
                            slime.data() +
                            static_cast<size_t>(cz2 - g.min_cz) *
                                static_cast<size_t>(g.cw);

                        for (int64_t cx2 = cx0; cx2 <= cx1; ++cx2) {
                            if (!srow[cx2 - g.min_cx]) continue;
                            const int si =
                                static_cast<int>((cx2 - base_cx) + stamp_k) *
                                    stamp_dim +
                                static_cast<int>((cz2 - base_cz) + stamp_k);
                            if (stamp[si] != visit) {
                                stamp[si] = visit;
                                ++chunks;
                            }
                        }
                    }

                    if (chunks < p.min_slime_chunks) continue;
                    if (static_cast<int64_t>(area) > best.area ||
                        (static_cast<int64_t>(area) == best.area &&
                         chunks > best.chunks)) {
                        best.area = static_cast<int64_t>(area);
                        best.chunks = chunks;
                        best.x = px;
                        best.z = pz;
                    }
                }
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* 主搜索流程                                                                */
/* ------------------------------------------------------------------------- */

bool run_search_tile(const SlimeFarmParams& p0,
                     int32_t afk_x0, int32_t afk_x1,
                     int32_t afk_z0, int32_t afk_z1,
                     const std::vector<SrResult>& radar_hits,
                     std::vector<SlimeFarmHit>& out) {
    SlimeFarmParams p = p0;
    p.afk_x0 = afk_x0;
    p.afk_x1 = afk_x1;
    p.afk_z0 = afk_z0;
    p.afk_z1 = afk_z1;

    SearchGeom g;
    g.ax0 = p.afk_x0;
    g.ax1 = p.afk_x1;
    g.az0 = p.afk_z0;
    g.az1 = p.afk_z1;
    g.m = p.outer_radius;

    g.acx0 = floorDiv(g.ax0, 16);
    g.acx1 = floorDiv(g.ax1, 16);
    g.acz0 = floorDiv(g.az0, 16);
    g.acz1 = floorDiv(g.az1, 16);

    const int64_t pr = p.player_search_range;

    if (radar_hits.empty()) {
        /* 本分块附近没有雷达热点，无需构建 mask。 */
        out.clear();
        return true;
    }

    const int threads = resolve_threads(p);

    /* ---- Stage 2: Prepare ---- */
    g.min_cx = floorDiv(g.ax0 - g.m, 16);
    g.min_cz = floorDiv(g.az0 - g.m, 16);
    g.cw = floorDiv(g.ax1 + g.m, 16) - g.min_cx + 1;
    g.ch = floorDiv(g.az1 + g.m, 16) - g.min_cz + 1;

    if (g.cw * g.ch > kMaxSlimeMaskCells) {
        throw std::runtime_error("slime mask too large");
    }

    std::vector<uint8_t> slime(
        static_cast<size_t>(g.cw) * static_cast<size_t>(g.ch), 0);

    g.x_base = g.ax0 - g.m;
    g.z_base = g.az0 - g.m;
    g.pref_w = (g.ax1 - g.ax0 + 1) + 2 * g.m + 1;

    if (g.pref_w > kMaxPrefWidth ||
        (64 + 2 * g.m) * g.pref_w > kMaxPrefCells) {
        throw std::runtime_error("row prefix too large");
    }

    const int64_t ecw = g.acx1 - g.acx0 + 1;
    const int64_t ech = g.acz1 - g.acz0 + 1;
    if (ecw <= 0 || ech <= 0 || ecw > kMaxHotCells / ech) {
        throw std::runtime_error("AFK chunk box too large");
    }
    std::vector<uint8_t> eligible(
        static_cast<size_t>(ecw) * static_cast<size_t>(ech), 0);

    const uint64_t prepare_total = static_cast<uint64_t>(g.ch) +
                                   static_cast<uint64_t>(ech);
    set_stage(SLIME_FARM_STAGE_PREPARE, prepare_total);

    /* 2.1 slime mask：1 byte / chunk，1=史莱姆区块。 */
    if (!parallel_rows(g.ch, threads, [&](int64_t zr) {
            const int32_t cz = static_cast<int32_t>(g.min_cz + zr);
            uint8_t* row = slime.data() + static_cast<size_t>(zr) *
                                               static_cast<size_t>(g.cw);
            for (int64_t xr = 0; xr < g.cw; ++xr) {
                const int32_t cx = static_cast<int32_t>(g.min_cx + xr);
                row[xr] = isSlimeChunk(p.seed, cx, cz) ? 1u : 0u;
            }
        })) {
        return false;
    }

    /* 2.2 热点膨胀：直接把本分块关联的 radar hits 标记到 eligible，
     *     不再分配整块 hot_grid / hot_prefix。 */
    uint64_t eligible_count = 0;
    for (const SrResult& hit : radar_hits) {
        const int64_t cz0 = std::max(g.acz0,
            static_cast<int64_t>(hit.z) - pr);
        const int64_t cz1 = std::min(g.acz1,
            static_cast<int64_t>(hit.z) + pr);
        const int64_t cx0 = std::max(g.acx0,
            static_cast<int64_t>(hit.x) - pr);
        const int64_t cx1 = std::min(g.acx1,
            static_cast<int64_t>(hit.x) + pr);
        if (cx0 > cx1 || cz0 > cz1) continue;
        for (int64_t cz = cz0; cz <= cz1; ++cz) {
            uint8_t* row = eligible.data() +
                static_cast<size_t>(cz - g.acz0) * static_cast<size_t>(ecw);
            for (int64_t cx = cx0; cx <= cx1; ++cx) {
                uint8_t& v = row[static_cast<size_t>(cx - g.acx0)];
                if (!v) {
                    v = 1;
                    ++eligible_count;
                }
            }
        }
    }
    g_s.eligible_chunks.store(eligible_count, std::memory_order_relaxed);
    g_s.stage_current.fetch_add(static_cast<uint64_t>(ech),
                                std::memory_order_relaxed);

    /* 2.4 把有资格区块映射到 64x64 格子；每个格子只扫描一次。 */
    const int64_t cell_x0 = floorDiv(g.ax0, kDedupCell);
    const int64_t cell_x1 = floorDiv(g.ax1, kDedupCell);
    const int64_t cell_z0 = floorDiv(g.az0, kDedupCell);
    const int64_t cell_z1 = floorDiv(g.az1, kDedupCell);
    const int64_t cell_w = cell_x1 - cell_x0 + 1;
    const int64_t cell_h = cell_z1 - cell_z0 + 1;

    g.cell_x0 = cell_x0;
    g.cell_z0 = cell_z0;
    g.cell_w = cell_w;
    g.cell_h = cell_h;

    if (cell_w * cell_h > kMaxDedupCells) {
        throw std::runtime_error("dedup cell grid too large");
    }

    std::vector<uint8_t> cell_mark(
        static_cast<size_t>(cell_w) * static_cast<size_t>(cell_h), 0);

    for (int64_t cz = g.acz0; cz <= g.acz1; ++cz) {
        if (((cz - g.acz0) & 15) == 0 && !checkpoint()) return false;
        for (int64_t cx = g.acx0; cx <= g.acx1; ++cx) {
            if (!eligible[static_cast<size_t>(cz - g.acz0) *
                              static_cast<size_t>(ecw) +
                          static_cast<size_t>(cx - g.acx0)]) {
                continue;
            }
            const int64_t mx = floorDiv(cx, kChunksPerCell) - cell_x0;
            const int64_t mz = floorDiv(cz, kChunksPerCell) - cell_z0;
            cell_mark[static_cast<size_t>(mz) * static_cast<size_t>(cell_w) +
                      static_cast<size_t>(mx)] = 1;
        }
    }

    std::vector<int64_t> cell_list;
    cell_list.reserve(static_cast<size_t>(cell_w * cell_h));
    for (int64_t mz = 0; mz < cell_h; ++mz) {
        if ((mz & 15) == 0 && !checkpoint()) return false;
        for (int64_t mx = 0; mx < cell_w; ++mx) {
            if (cell_mark[static_cast<size_t>(mz) * static_cast<size_t>(cell_w) +
                          static_cast<size_t>(mx)]) {
                cell_list.push_back(mz * cell_w + mx);
            }
        }
    }

    /* ---- Stage 3: Optimize（按 z band 建前缀 + 扫描，控制内存/缓存） ---- */
    const int64_t cells_total = static_cast<int64_t>(cell_list.size());

    struct PrefixBand {
        int64_t mz0 = 0;
        int64_t mz1 = 0;
        size_t cell_begin = 0;
        size_t cell_end = 0;
        int64_t pz0 = 0;
        int64_t rows = 0;
    };

    const int64_t full_pref_rows = (g.az1 - g.az0 + 1) + 2 * g.m;
    const int64_t kFullPrefBudget = 64ll * 1024 * 1024;  /* bytes */
    const int64_t kBandPrefBudget = 32ll * 1024 * 1024;  /* bytes */

    int64_t band_cell_rows = cell_h;
    if (full_pref_rows * g.pref_w * 2 > kFullPrefBudget) {
        int64_t max_rows = kBandPrefBudget / (2 * g.pref_w);
        if (max_rows < 64 + 2 * g.m) max_rows = 64 + 2 * g.m;
        band_cell_rows = (max_rows - 2 * g.m) / 64;
        if (band_cell_rows < 1) band_cell_rows = 1;
    }

    std::vector<PrefixBand> bands;
    uint64_t total_pref_rows = 0;
    {
        size_t cursor = 0;
        int64_t mz = 0;
        while (mz < cell_h) {
            /* 跳过没有命中格子的空 cell 行。 */
            while (mz < cell_h &&
                   (cursor >= cell_list.size() ||
                    cell_list[cursor] / cell_w != mz)) {
                ++mz;
            }
            if (mz >= cell_h) break;

            PrefixBand b;
            b.mz0 = mz;
            b.cell_begin = cursor;

            int64_t rows_in_band = 0;
            while (mz < cell_h && rows_in_band < band_cell_rows) {
                size_t row_end = cursor;
                while (row_end < cell_list.size() &&
                       cell_list[row_end] / cell_w == mz) {
                    ++row_end;
                }
                if (row_end == cursor) break;
                cursor = row_end;
                ++mz;
                ++rows_in_band;
            }
            if (rows_in_band == 0) break;

            b.mz1 = mz - 1;
            b.cell_end = cursor;

            const int64_t band_z_first =
                std::max(g.az0, (g.cell_z0 + b.mz0) * kDedupCell);
            const int64_t band_z_last =
                std::min(g.az1, (g.cell_z0 + b.mz1 + 1) * kDedupCell - 1);
            b.pz0 = band_z_first - g.m;
            b.rows = (band_z_last - band_z_first + 1) + 2 * g.m;

            if (b.rows <= 0 || b.rows * g.pref_w > kMaxPrefCells) {
                throw std::runtime_error("prefix band too large");
            }
            total_pref_rows += static_cast<uint64_t>(b.rows);
            bands.push_back(b);
        }
    }

    set_stage(SLIME_FARM_STAGE_OPTIMIZE, total_pref_rows +
                                              static_cast<uint64_t>(cells_total));
    g_s.cells_total.store(static_cast<uint64_t>(cells_total),
                          std::memory_order_relaxed);
    g_s.cells_done.store(0, std::memory_order_relaxed);

    /* 环按 dz 建表，再配成 ±dz 对。 */
    const std::vector<RingSpan> spans =
        computeRingSpans(p.inner_radius, p.outer_radius);
    std::vector<std::vector<SpanTerm>> by_dz(
        static_cast<size_t>(2 * p.outer_radius + 1));
    for (const RingSpan& sp : spans) {
        SpanTerm t;
        t.lo = sp.loDx;
        t.hi1 = sp.hiDx + 1;
        by_dz[static_cast<size_t>(sp.dz + p.outer_radius)].push_back(t);
    }

    std::vector<PairTerm> pairs;
    pairs.reserve(static_cast<size_t>(p.outer_radius) + 1);
    for (int dz = 1; dz <= p.outer_radius; ++dz) {
        const auto& src = by_dz[static_cast<size_t>(dz + p.outer_radius)];
        if (src.empty()) continue;
        PairTerm pt;
        pt.dz = dz;
        pt.n = static_cast<int32_t>(std::min<size_t>(2, src.size()));
        for (int k = 0; k < pt.n; ++k) {
            pt.pos[k] = src[static_cast<size_t>(k)];
            pt.neg[k] = src[static_cast<size_t>(k)];
        }
        pairs.push_back(pt);
    }
    {
        const auto& src = by_dz[static_cast<size_t>(p.outer_radius)];
        if (!src.empty()) {
            PairTerm pt;
            pt.dz = 0;
            pt.n = static_cast<int32_t>(std::min<size_t>(2, src.size()));
            for (int k = 0; k < pt.n; ++k) {
                pt.pos[k] = src[static_cast<size_t>(k)];
                pt.neg[k] = src[static_cast<size_t>(k)];
            }
            pairs.push_back(pt);
        }
    }

    /* 线程私有 stamp 缓冲 + 单调递增的时间戳游标。 */
    const int stamp_k = static_cast<int>((p.outer_radius + 15) / 16) + 2;
    const int stamp_dim = 2 * stamp_k + 1;

    int nthreads = threads;
    if (nthreads > cells_total) nthreads = static_cast<int>(cells_total);
    if (nthreads < 1) nthreads = 1;

    std::vector<std::vector<int32_t>> stamps(static_cast<size_t>(nthreads));
    for (auto& st : stamps) {
        st.assign(static_cast<size_t>(stamp_dim) * stamp_dim, -1);
    }
    std::vector<int32_t> stamp_epochs(static_cast<size_t>(nthreads), 0);

    std::vector<CellBest> cell_best(static_cast<size_t>(cells_total));
    std::vector<uint8_t> cell_has(static_cast<size_t>(cells_total), 0);
    std::atomic<bool> thread_failed{false};
    std::vector<uint32_t> pref_band;

    for (const PrefixBand& b : bands) {
        if (!checkpoint()) return false;

        pref_band.assign(
            static_cast<size_t>(b.rows) * static_cast<size_t>(g.pref_w), 0);

        /* band 内 block 级行前缀：pref[z][x] = 该行 [x_base,x) 内史莱姆方块数。 */
        if (!parallel_rows(b.rows, threads, [&](int64_t zr) {
                const int64_t z = b.pz0 + zr;
                const int64_t cz = floorDiv(z, 16);
                const uint8_t* srow =
                    slime.data() + static_cast<size_t>(cz - g.min_cz) *
                                       static_cast<size_t>(g.cw);
                uint32_t* row = pref_band.data() +
                                static_cast<size_t>(zr) *
                                    static_cast<size_t>(g.pref_w);

                row[0] = 0;
                uint32_t acc = 0;
                int64_t i = 0;
                int64_t x = g.x_base;
                const int64_t x_end = g.x_base + (g.pref_w - 2);

                while (x <= x_end) {
                    const int64_t cx = floorDiv(x, 16);
                    const int64_t seg_end = std::min(x_end, cx * 16 + 15);
                    const int64_t len = seg_end - x + 1;
                    const uint32_t v = srow[cx - g.min_cx];
                    uint32_t cur = acc;
                    for (int64_t k = 0; k < len; ++k) {
                        cur += v;
                        row[++i] = static_cast<uint32_t>(cur);
                    }
                    acc += v * static_cast<uint32_t>(len);
                    x = seg_end + 1;
                }
            })) {
            return false;
        }

        const size_t band_cells = b.cell_end - b.cell_begin;
        if (band_cells == 0) continue;

        std::atomic<int64_t> next_cell{static_cast<int64_t>(b.cell_begin)};
        const int64_t cell_limit = static_cast<int64_t>(b.cell_end);

        auto worker = [&](int t) {
            try {
                auto& stamp = stamps[static_cast<size_t>(t)];
                auto& stamp_epoch = stamp_epochs[static_cast<size_t>(t)];
                for (;;) {
                    const int64_t idx =
                        next_cell.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= cell_limit) break;
                    if (!checkpoint()) break;

                    CellBest best;
                    scan_cell(cell_list[static_cast<size_t>(idx)], g, p, slime,
                              pref_band.data(), b.pz0, eligible, spans, pairs,
                              stamp_dim, stamp_k, stamp, stamp_epoch, best);
                    if (best.area >= 0) {
                        cell_best[static_cast<size_t>(idx)] = best;
                        cell_has[static_cast<size_t>(idx)] = 1;
                    }
                    g_s.cells_done.fetch_add(1, std::memory_order_relaxed);
                    g_s.stage_current.fetch_add(1, std::memory_order_relaxed);
                }
            } catch (...) {
                thread_failed.store(true, std::memory_order_relaxed);
            }
        };

        int band_threads = nthreads;
        if (band_threads > static_cast<int>(band_cells)) {
            band_threads = static_cast<int>(band_cells);
        }
        if (band_threads < 1) band_threads = 1;

        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(band_threads - 1));
        for (int t = 0; t < band_threads - 1; ++t) pool.emplace_back(worker, t);
        worker(band_threads - 1);
        for (auto& th : pool) th.join();

        if (thread_failed.load()) {
            throw std::runtime_error("optimize worker failed");
        }
        if (g_s.cancelled.load()) return false;
    }

    std::vector<SlimeFarmHit> hits;
    hits.reserve(cell_list.size());
    const int32_t cxo = static_cast<int32_t>(cell_x0);
    const int32_t czo = static_cast<int32_t>(cell_z0);

    for (size_t i = 0; i < cell_list.size(); ++i) {
        if (!cell_has[i]) continue;
        const CellBest& b = cell_best[i];
        SlimeFarmHit h;
        h.x = b.x;
        h.z = b.z;
        h.area = b.area;
        h.chunks = b.chunks;
        h.cell_x = cxo + static_cast<int32_t>(cell_list[i] % cell_w);
        h.cell_z = czo + static_cast<int32_t>(cell_list[i] / cell_w);
        hits.push_back(h);
    }

    /* 本分块内部先按面积排序，最多保留 max_results 个，便于外层合并。 */
    std::sort(hits.begin(), hits.end(),
              [](const SlimeFarmHit& a, const SlimeFarmHit& b) {
                  if (a.area != b.area) return a.area > b.area;
                  if (a.chunks != b.chunks) return a.chunks > b.chunks;
                  if (a.x != b.x) return a.x < b.x;
                  return a.z < b.z;
              });

    if (p.max_results > 0 &&
        hits.size() > static_cast<size_t>(p.max_results)) {
        hits.resize(static_cast<size_t>(p.max_results));
    }
    for (auto& hit : hits) hit.area_equiv = static_cast<double>(hit.area);
    out = std::move(hits);
    return true;
}

/* 按全局 64x64 方块格子去重；调用前 hits 已按面积降序，保留每格第一个。 */
void dedupe_by_cell(std::vector<SlimeFarmHit>& hits) {
    if (hits.size() < 2) return;
    std::unordered_set<uint64_t> seen;
    seen.reserve(hits.size() * 2 + 1);
    std::vector<SlimeFarmHit> unique;
    unique.reserve(hits.size());
    for (const SlimeFarmHit& hit : hits) {
        const uint64_t key =
            (static_cast<uint64_t>(static_cast<uint32_t>(hit.cell_x)) << 32) |
            static_cast<uint32_t>(hit.cell_z);
        if (seen.insert(key).second) unique.push_back(hit);
    }
    hits.swap(unique);
}

/* 合并分块结果：按面积保留前 max_results 个。分块边界与 64x64 去重格
 * 对齐，因此跨分块时仍按 cell 再做一次全局去重。 */
void merge_best(std::vector<SlimeFarmHit>& best,
                std::vector<SlimeFarmHit>& tile,
                int32_t max_results) {
    if (tile.empty()) return;
    best.insert(best.end(), tile.begin(), tile.end());
    std::sort(best.begin(), best.end(),
              [](const SlimeFarmHit& a, const SlimeFarmHit& b) {
                  if (a.area != b.area) return a.area > b.area;
                  if (a.chunks != b.chunks) return a.chunks > b.chunks;
                  if (a.x != b.x) return a.x < b.x;
                  return a.z < b.z;
              });
    dedupe_by_cell(best);
    if (max_results > 0 &&
        best.size() > static_cast<size_t>(max_results)) {
        best.resize(static_cast<size_t>(max_results));
    }
}

/*
 * 主流程：
 *   1) 连续 Radar 扫描整个搜索区域（内部按大 band 调用 sr_search_cpu），
 *      只收集命中 chunk 列表，不分配整图 hot_grid / hot_prefix。
 *   2) 把命中按 AFK 分块 bucket；每个分块用命中列表直接标记 eligible。
 *   3) 每个 AFK 分块执行 prepare / optimize，最后合并 top-N。
 *
 * AFK 分块边长 32768 只影响 optimizer 的内存/缓存；Radar 不再按分块调用。
 */
bool run_search() {
    const SlimeFarmParams p = g_s.p;
    std::vector<SlimeFarmHit> best;
    const int threads = resolve_threads(p);

    /* AFK 分块边界对齐到 64 方块，避免一个 64x64 去重格被切到两个分块里。
     * 第一块从用户 min 开始，之后每块最多 kTileBlocks 宽/高。 */
    const int64_t x_origin0 =
        floorDiv(static_cast<int64_t>(p.afk_x0), kDedupCell) * kDedupCell;
    const int64_t z_origin0 =
        floorDiv(static_cast<int64_t>(p.afk_z0), kDedupCell) * kDedupCell;

    std::vector<int64_t> x_starts;
    std::vector<int64_t> z_starts;
    x_starts.push_back(p.afk_x0);
    for (int64_t origin = x_origin0;; origin += kTileBlocks) {
        const int64_t end = std::min<int64_t>(p.afk_x1,
                                              origin + kTileBlocks - 1);
        if (end >= p.afk_x1) break;
        x_starts.push_back(std::max<int64_t>(p.afk_x0, origin + kTileBlocks));
    }
    z_starts.push_back(p.afk_z0);
    for (int64_t origin = z_origin0;; origin += kTileBlocks) {
        const int64_t end = std::min<int64_t>(p.afk_z1,
                                              origin + kTileBlocks - 1);
        if (end >= p.afk_z1) break;
        z_starts.push_back(std::max<int64_t>(p.afk_z0, origin + kTileBlocks));
    }

    const int64_t tiles_x = static_cast<int64_t>(x_starts.size());
    const int64_t tiles_z = static_cast<int64_t>(z_starts.size());
    g_s.tiles_done.store(0, std::memory_order_relaxed);
    g_s.tiles_total.store(static_cast<uint64_t>(tiles_x * tiles_z),
                          std::memory_order_relaxed);

    /* ---- 连续 Radar：一次扫描整个搜索区域，而不是每个 AFK 分块调用一次 ---- */
    const int64_t pr = p.player_search_range;
    const int64_t acx0 = floorDiv(static_cast<int64_t>(p.afk_x0), 16);
    const int64_t acx1 = floorDiv(static_cast<int64_t>(p.afk_x1), 16);
    const int64_t acz0 = floorDiv(static_cast<int64_t>(p.afk_z0), 16);
    const int64_t acz1 = floorDiv(static_cast<int64_t>(p.afk_z1), 16);

    std::vector<SrResult> radar_hits;
    if (!run_radar_all(p, threads, acx0 - pr, acz0 - pr,
                       acx1 + pr + 1, acz1 + pr + 1, radar_hits)) {
        return false;
    }

    if (!radar_hits.empty()) {
        /* 把每个 radar hit 放进它可能影响到的 AFK 分块 bucket。
         * 一个 hit 最多跨 2x2 个分块（pr 远小于分块大小）。
         * 用 hash map 只保存非空 bucket，避免为全图 300 多万个分块
         * 各分配一个空 vector。 */
        std::unordered_map<uint64_t, std::vector<SrResult>> buckets;
        buckets.reserve(static_cast<size_t>(radar_hits.size()) * 2 + 1);

        for (const SrResult& hit : radar_hits) {
            const int64_t bx0 = static_cast<int64_t>(hit.x) * 16 - pr * 16;
            const int64_t bx1 = static_cast<int64_t>(hit.x) * 16 + 15 + pr * 16;
            const int64_t bz0 = static_cast<int64_t>(hit.z) * 16 - pr * 16;
            const int64_t bz1 = static_cast<int64_t>(hit.z) * 16 + 15 + pr * 16;
            if (bx1 < p.afk_x0 || bx0 > p.afk_x1 ||
                bz1 < p.afk_z0 || bz0 > p.afk_z1) {
                continue;
            }

            const int64_t cx0 = std::max<int64_t>(p.afk_x0, bx0);
            const int64_t cx1 = std::min<int64_t>(p.afk_x1, bx1);
            const int64_t cz0 = std::max<int64_t>(p.afk_z0, bz0);
            const int64_t cz1 = std::min<int64_t>(p.afk_z1, bz1);

            const int64_t tx0 = static_cast<int64_t>(
                std::upper_bound(x_starts.begin(), x_starts.end(), cx0) -
                x_starts.begin()) - 1;
            const int64_t tx1 = std::min<int64_t>(tiles_x - 1,
                static_cast<int64_t>(
                    std::upper_bound(x_starts.begin(), x_starts.end(), cx1) -
                    x_starts.begin()) - 1);
            const int64_t tz0 = static_cast<int64_t>(
                std::upper_bound(z_starts.begin(), z_starts.end(), cz0) -
                z_starts.begin()) - 1;
            const int64_t tz1 = std::min<int64_t>(tiles_z - 1,
                static_cast<int64_t>(
                    std::upper_bound(z_starts.begin(), z_starts.end(), cz1) -
                    z_starts.begin()) - 1);

            for (int64_t tz = std::max<int64_t>(0, tz0); tz <= tz1; ++tz) {
                for (int64_t tx = std::max<int64_t>(0, tx0); tx <= tx1; ++tx) {
                    buckets[static_cast<uint64_t>(tz * tiles_x + tx)].push_back(hit);
                }
            }
        }
        std::vector<SrResult>().swap(radar_hits);

        /* 只处理真正有 radar 命中的 AFK 分块。 */
        g_s.tiles_done.store(0, std::memory_order_relaxed);
        g_s.tiles_total.store(static_cast<uint64_t>(buckets.size()),
                              std::memory_order_relaxed);
        for (auto& entry : buckets) {
            if (!checkpoint()) return false;
            const uint64_t key = entry.first;
            const int64_t tz = static_cast<int64_t>(key / static_cast<uint64_t>(tiles_x));
            const int64_t tx = static_cast<int64_t>(key % static_cast<uint64_t>(tiles_x));
            const int64_t z0 = z_starts[static_cast<size_t>(tz)];
            const int64_t z1 = tz + 1 < tiles_z
                ? z_starts[static_cast<size_t>(tz + 1)] - 1 : p.afk_z1;
            const int64_t x0 = x_starts[static_cast<size_t>(tx)];
            const int64_t x1 = tx + 1 < tiles_x
                ? x_starts[static_cast<size_t>(tx + 1)] - 1 : p.afk_x1;

            std::vector<SlimeFarmHit> tile_best;
            if (!run_search_tile(p, static_cast<int32_t>(x0),
                                 static_cast<int32_t>(x1),
                                 static_cast<int32_t>(z0),
                                 static_cast<int32_t>(z1),
                                 entry.second, tile_best)) {
                return false;
            }
            merge_best(best, tile_best, p.max_results);
            g_s.tiles_done.fetch_add(1, std::memory_order_relaxed);
        }
    }

    /* ---- Finalize：排序 + max_results + 群系折算 + 输出上限 ---- */
    set_stage(SLIME_FARM_STAGE_FINALIZE, 1);
    std::sort(best.begin(), best.end(),
              [](const SlimeFarmHit& a, const SlimeFarmHit& b) {
                  if (a.area != b.area) return a.area > b.area;
                  if (a.chunks != b.chunks) return a.chunks > b.chunks;
                  if (a.x != b.x) return a.x < b.x;
                  return a.z < b.z;
              });
    dedupe_by_cell(best);
    if (p.max_results > 0 &&
        best.size() > static_cast<size_t>(p.max_results)) {
        best.resize(static_cast<size_t>(p.max_results));
    }

    for (auto& hit : best) hit.area_equiv = static_cast<double>(hit.area);
    apply_biome_conversion(p, best);
    g_s.stage_current.store(std::max<uint64_t>(
        g_s.stage_current.load(std::memory_order_relaxed), 1),
        std::memory_order_relaxed);

    size_t final_count = 0;
    {
        std::lock_guard<std::mutex> lock(g_s.mutex);
        g_s.hits.swap(best);
        final_count = g_s.hits.size();
    }
    g_s.result_count.store(final_count, std::memory_order_relaxed);
    g_s.stage_current.store(1, std::memory_order_relaxed);
    return true;
}

void worker_main() {
    bool ok = false;
    try {
        ok = run_search();
    } catch (const std::bad_alloc&) {
        set_failure("out of memory");
    } catch (const std::exception& e) {
        set_failure(e.what());
    } catch (...) {
        set_failure("unknown error");
    }

    if (g_s.failed.load()) {
        g_s.stage.store(SLIME_FARM_STAGE_ERROR, std::memory_order_relaxed);
    } else if (!ok || g_s.cancelled.load()) {
        g_s.stage.store(SLIME_FARM_STAGE_CANCELLED, std::memory_order_relaxed);
    } else {
        g_s.stage.store(SLIME_FARM_STAGE_DONE, std::memory_order_relaxed);
    }

    g_s.done_generation.store(g_s.generation.load(std::memory_order_acquire),
                              std::memory_order_release);
    g_s.done.store(true, std::memory_order_release);
    g_s.cv.notify_all();
}

}  // namespace

// ============================================================================
// C API 实现
// ============================================================================

extern "C" {

void slime_farm_params_init(SlimeFarmParams* p) {
    if (!p) return;
    std::memset(p, 0, sizeof(*p));
    p->seed = 0;
    p->afk_x0 = p->afk_x1 = 0;
    p->afk_z0 = p->afk_z1 = 0;
    p->min_slime_chunks = 0; /* 0 = 未解析；调用方必须先填 1..192 */
    p->min_slime_area = 0;
    p->inner_radius = kDefaultInner;
    p->outer_radius = kDefaultOuter;
    p->player_search_range = kDefaultPlayerRange;
    p->radar_threshold = -1;
    p->radar_tile_chunks = 0;
    p->threads = 0;
    p->max_results = 0;
    p->convert_biomes = 0;
    p->version_rule = SLIME_FARM_BIOME_RULE_26_4;
    p->biome_at = nullptr;
    p->biome_ctx = nullptr;
    p->output_limit = 0;
    p->flags = 0;
}

int slime_farm_start(const SlimeFarmParams* p) {
    if (!p) return SLIME_FARM_ERR_PARAM;
    /* min_slime_chunks 必须已由调用方解析（自定义值或 threshold.json）；
     * 本模块不做自动推导，传 0 会被 validate_params 判为参数错误。 */
    const SlimeFarmParams& resolved = *p;
    const int vrc = validate_params(resolved);
    if (vrc != SLIME_FARM_OK) return vrc;

    std::lock_guard<std::mutex> api_lock(g_api_mutex);

    if (g_s.worker.joinable()) {
        if (!g_s.done.load(std::memory_order_acquire)) {
            return SLIME_FARM_ERR_BUSY;
        }
        g_s.worker.join();
    }

    {
        std::lock_guard<std::mutex> lock(g_s.mutex);
        g_s.hits.clear();
        g_s.message.clear();
    }

    g_s.p = resolved;
    g_s.stage.store(SLIME_FARM_STAGE_RADAR, std::memory_order_relaxed);
    g_s.stage_current.store(0, std::memory_order_relaxed);
    g_s.stage_total.store(0, std::memory_order_relaxed);
    g_s.stage_start_offset_ms.store(0, std::memory_order_relaxed);
    g_s.radar_hits.store(0, std::memory_order_relaxed);
    g_s.eligible_chunks.store(0, std::memory_order_relaxed);
    g_s.cells_done.store(0, std::memory_order_relaxed);
    g_s.cells_total.store(0, std::memory_order_relaxed);
    g_s.tiles_done.store(0, std::memory_order_relaxed);
    g_s.tiles_total.store(0, std::memory_order_relaxed);
    g_s.result_count.store(0, std::memory_order_relaxed);
    g_s.done.store(false, std::memory_order_relaxed);
    g_s.cancelled.store(false, std::memory_order_relaxed);
    g_s.pause_requested.store(false, std::memory_order_relaxed);
    g_s.failed.store(false, std::memory_order_relaxed);
    const uint64_t new_gen =
        g_s.generation.fetch_add(1, std::memory_order_acq_rel) + 1;

    /* 给第一次 poll 一个非零的 radar 总量；worker 会再精确设置一次。 */
    {
        const int64_t acx0 = floorDiv(static_cast<int64_t>(resolved.afk_x0), 16);
        const int64_t acx1 = floorDiv(static_cast<int64_t>(resolved.afk_x1), 16);
        const int64_t acz0 = floorDiv(static_cast<int64_t>(resolved.afk_z0), 16);
        const int64_t acz1 = floorDiv(static_cast<int64_t>(resolved.afk_z1), 16);
        const int64_t pr = resolved.player_search_range;
        const int64_t gw = (acx1 + pr) - (acx0 - pr) + 1;
        const int64_t gh = (acz1 + pr) - (acz0 - pr) + 1;
        g_s.stage_total.store(static_cast<uint64_t>(gw * gh),
                              std::memory_order_relaxed);
    }
    g_s.start_time_ms.store(steady_now_ms(), std::memory_order_relaxed);

    try {
        g_s.worker = std::thread(worker_main);
    } catch (...) {
        set_failure("thread creation failed");
        g_s.stage.store(SLIME_FARM_STAGE_ERROR, std::memory_order_relaxed);
        g_s.done_generation.store(new_gen, std::memory_order_release);
        g_s.done.store(true, std::memory_order_release);
        g_s.cv.notify_all();
        return SLIME_FARM_ERR_INTERNAL;
    }
    return SLIME_FARM_OK;
}

int slime_farm_pause(void) {
    if (g_s.generation.load(std::memory_order_acquire) == 0 ||
        g_s.done.load(std::memory_order_acquire)) {
        return SLIME_FARM_ERR_STATE;
    }
    g_s.pause_requested.store(true, std::memory_order_relaxed);
    return SLIME_FARM_OK;
}

int slime_farm_resume(void) {
    if (g_s.generation.load(std::memory_order_acquire) == 0 ||
        g_s.done.load(std::memory_order_acquire)) {
        return SLIME_FARM_ERR_STATE;
    }
    g_s.pause_requested.store(false, std::memory_order_relaxed);
    g_s.cv.notify_all();
    return SLIME_FARM_OK;
}

int slime_farm_cancel(void) {
    if (g_s.generation.load(std::memory_order_acquire) == 0 ||
        g_s.done.load(std::memory_order_acquire)) {
        return SLIME_FARM_ERR_STATE;
    }
    g_s.cancelled.store(true, std::memory_order_relaxed);
    g_s.pause_requested.store(false, std::memory_order_relaxed);
    g_s.cv.notify_all();
    return SLIME_FARM_OK;
}

int slime_farm_poll(SlimeFarmProgress* out) {
    if (!out) return SLIME_FARM_ERR_PARAM;
    std::memset(out, 0, sizeof(*out));

    const int stage = g_s.stage.load(std::memory_order_relaxed);
    out->stage = stage;
    out->stage_count = 4;
    out->stage_index = stage_index(stage);
    out->done = g_s.done.load(std::memory_order_acquire) ? 1 : 0;
    out->cancelled = g_s.cancelled.load(std::memory_order_relaxed) ? 1 : 0;
    out->error = g_s.failed.load(std::memory_order_relaxed) ? 1 : 0;
    out->paused = (!out->done &&
                   g_s.pause_requested.load(std::memory_order_relaxed))
                      ? 1
                      : 0;

    out->stage_current = g_s.stage_current.load(std::memory_order_relaxed);
    out->stage_total = g_s.stage_total.load(std::memory_order_relaxed);
    out->radar_hits = g_s.radar_hits.load(std::memory_order_relaxed);
    out->eligible_chunks = g_s.eligible_chunks.load(std::memory_order_relaxed);
    out->cells_done = g_s.cells_done.load(std::memory_order_relaxed);
    out->cells_total = g_s.cells_total.load(std::memory_order_relaxed);
    out->tiles_done = g_s.tiles_done.load(std::memory_order_relaxed);
    out->tiles_total = g_s.tiles_total.load(std::memory_order_relaxed);
    out->results = g_s.result_count.load(std::memory_order_relaxed);

    const uint64_t elapsed = elapsed_ms();
    out->elapsed_ms = elapsed;

    const uint64_t stage_start =
        g_s.stage_start_offset_ms.load(std::memory_order_relaxed);
    out->stage_elapsed_ms = elapsed >= stage_start ? elapsed - stage_start : 0;

    out->eta_ms = std::numeric_limits<uint64_t>::max();
    if (!out->paused && out->stage_current > 0 &&
        out->stage_total > out->stage_current) {
        const double frac = static_cast<double>(out->stage_total -
                                                out->stage_current) /
                            static_cast<double>(out->stage_current);
        out->eta_ms = static_cast<uint64_t>(
            static_cast<double>(out->stage_elapsed_ms) * frac);
    } else if (out->stage_total > 0 &&
               out->stage_current >= out->stage_total) {
        out->eta_ms = 0;
    }

    int overall = 0;
    if (out->stage_index >= 1) {
        const int base = (out->stage_index - 1) * 1000 / 4;
        int part = 0;
        if (out->stage_total > 0) {
            uint64_t cur = out->stage_current;
            if (cur > out->stage_total) cur = out->stage_total;
            part = static_cast<int>(cur * 1000 / out->stage_total / 4);
        }
        overall = base + part;
    }
    if (stage == SLIME_FARM_STAGE_DONE) overall = 1000;
    if (overall < 0) overall = 0;
    if (overall > 1000) overall = 1000;
    out->overall_permille = overall;

    std::snprintf(out->stage_name, sizeof(out->stage_name), "%s",
                  stage_name(stage));

    {
        std::lock_guard<std::mutex> lock(g_s.mutex);
        if (!g_s.message.empty()) {
            std::snprintf(out->message, sizeof(out->message), "%s",
                          g_s.message.c_str());
        }
    }
    return SLIME_FARM_OK;
}

int slime_farm_wait(uint32_t timeout_ms) {
    const uint64_t gen = g_s.generation.load(std::memory_order_acquire);
    if (gen == 0) return SLIME_FARM_OK;

    {
        std::unique_lock<std::mutex> lock(g_s.mutex);
        const auto finished = [gen] {
            return g_s.done_generation.load(std::memory_order_acquire) >= gen;
        };
        if (timeout_ms == 0) {
            g_s.cv.wait(lock, finished);
        } else if (!g_s.cv.wait_for(
                       lock, std::chrono::milliseconds(timeout_ms), finished)) {
            return 1;
        }
    }

    /* join 时短暂持有 api 锁；等待期间不持有，因此 shutdown()/pause() 仍能
     * 从其他线程打断一个暂停中的搜索。 */
    std::lock_guard<std::mutex> api_lock(g_api_mutex);
    if (g_s.generation.load(std::memory_order_acquire) == gen &&
        g_s.worker.joinable()) {
        g_s.worker.join();
    }
    return SLIME_FARM_OK;
}

int32_t slime_farm_result_count(void) {
    std::lock_guard<std::mutex> lock(g_s.mutex);
    return static_cast<int32_t>(g_s.hits.size());
}

int32_t slime_farm_get_results(SlimeFarmHit* out, int32_t capacity) {
    std::lock_guard<std::mutex> lock(g_s.mutex);
    const int32_t total = static_cast<int32_t>(g_s.hits.size());
    if (out && capacity > 0) {
        const int32_t n = std::min(total, capacity);
        std::memcpy(out, g_s.hits.data(),
                    static_cast<size_t>(n) * sizeof(SlimeFarmHit));
    }
    return total;
}

void slime_farm_shutdown(void) {
    std::thread th;
    {
        std::lock_guard<std::mutex> api_lock(g_api_mutex);
        if (!g_s.worker.joinable()) return;
        if (!g_s.done.load(std::memory_order_acquire)) {
            g_s.cancelled.store(true, std::memory_order_relaxed);
            g_s.pause_requested.store(false, std::memory_order_relaxed);
            g_s.cv.notify_all();
        }
        th = std::move(g_s.worker);
    }
    if (th.joinable()) th.join();
}
}  // extern "C"
