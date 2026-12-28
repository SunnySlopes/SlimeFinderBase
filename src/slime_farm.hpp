/*
 * SlimeFinderBase — 史莱姆农场挂机点搜索核心（公开 C API）
 * ============================================================================
 *
 * 给定世界种子和“玩家挂机点矩形范围”，找出 24 < dist <= 128 的刷怪环
 * 内史莱姆有效面积最大的挂机点，按 64x64 方块去重、area↓ chunks↓ x↑ z↑
 * 排序后返回。内部链路：
 *
 *   radar      SlimeRadar 的 sr_search_cpu()：在 17x17 甜甜圈里数史莱姆
 *              区块数，先粗筛出所有 >= 阈值的热点中心（区块坐标）。
 *   prepare    SlimeOptimizer 的 computeRingSpans()/isSlimeChunk()：把挂机
 *              点矩形 + 外半径覆盖到的区块建成 1 byte/区块 的史莱姆掩码，
 *              再逐行做 block 级前缀和。
 *   optimize   每个 64x64 方块格子作为独立任务多线程扫描，用“每行两个前
 *              缀和相减”求面积，只对可能获胜的点去数“触及的不同史莱姆
 *              区块”。
 *   finalize   排序 + 64x64 去重 + 可选的群系折算 + 输出上限。
 *
 * 头文件是纯 C 声明，可被 C、C++、JNI addon 直接包含；实现在
 * src/slime_farm.cpp。两个子模块（slimeradar/、slimeoptimizer/）不需要
 * 修改，只把它们已有的源码一起编进来。
 *
 * 关于最低史莱姆区块数
 * --------------------
 * min_slime_chunks 必须由调用方解析后填入（1..192）：
 *   - CLI 给了自定义块数（--min-chunks）时直接用自定义值；
 *   - 没给时 CLI 从 threshold.json 按 min_slime_area 档位取默认值；
 * 本模块不再内置一份阈值表，避免和 threshold.json 两份配置漂移。
 */

#ifndef SLIME_FINDER_BASE_SLIME_FARM_HPP
#define SLIME_FINDER_BASE_SLIME_FARM_HPP

#include <cstdint>

#define SLIME_FARM_API_VERSION 1

/* 返回值。0 成功，负数为错误码。 */
enum {
    SLIME_FARM_OK = 0,
    SLIME_FARM_ERR_PARAM = -1,
    SLIME_FARM_ERR_BUSY = -2,
    SLIME_FARM_ERR_STATE = -3,
    SLIME_FARM_ERR_ALLOC = -4,
    SLIME_FARM_ERR_RADAR = -5,
    SLIME_FARM_ERR_OVERFLOW = -6,
    SLIME_FARM_ERR_INTERNAL = -7
};

/* 阶段编号。正常搜索只有 1..4，5/6/7 是终态。 */
enum {
    SLIME_FARM_STAGE_IDLE = 0,
    SLIME_FARM_STAGE_RADAR = 1,
    SLIME_FARM_STAGE_PREPARE = 2,
    SLIME_FARM_STAGE_OPTIMIZE = 3,
    SLIME_FARM_STAGE_FINALIZE = 4,
    SLIME_FARM_STAGE_DONE = 5,
    SLIME_FARM_STAGE_CANCELLED = 6,
    SLIME_FARM_STAGE_ERROR = 7
};

/*
 * 群系折算使用的版本档（SlimeFarmParams::version_rule）。
 * 每个版本档都有自己独立的一套群系折算系数，修改一个档位不会影响其他档位：
 *   SLIME_FARM_BIOME_RULE_1_18          1.18
 *   SLIME_FARM_BIOME_RULE_1_19_26_1     1.19 ~ 26.1
 *   SLIME_FARM_BIOME_RULE_26_2_26_3     26.2 ~ 26.3
 *   SLIME_FARM_BIOME_RULE_26_4          26.4（独立版本；使用 26.4 自己的分母表）
 */
enum {
    SLIME_FARM_BIOME_RULE_1_18 = 0,
    SLIME_FARM_BIOME_RULE_1_19_26_1 = 1,
    SLIME_FARM_BIOME_RULE_26_2_26_3 = 2,
    SLIME_FARM_BIOME_RULE_26_4 = 3
};

typedef struct SlimeFarmParams {
    int64_t seed;

    /* 玩家挂机点矩形，方块坐标，闭区间 [x0,x1] x [z0,z1]。 */
    int32_t afk_x0, afk_x1;
    int32_t afk_z0, afk_z1;

    /*
     * 最低史莱姆区块数（必填，1..192）：
     *   - 默认作为 Radar 的甜甜圈阈值（17x17 内 1<d^2<=64 的区块数）；
     *   - 同时作为最终“刷怪环触及的不同史莱姆区块数”的下限。
     * 由调用方解析：自定义块数优先，否则按 threshold.json 的对应档位
     * default 填入。本模块不做自动推导；传 0 会被判为参数错误。
     */
    int32_t min_slime_chunks;

    /* 最低有效史莱姆面积（环内落在史莱姆区块里的方块数），>=0。 */
    int64_t min_slime_area;

    /* 刷怪环：inner < dist <= outer，默认 24 / 128。 */
    int32_t inner_radius;
    int32_t outer_radius;

    /* Radar 命中点周围搜索挂机点的区块半径，默认 5（即 ±5 chunk）。 */
    int32_t player_search_range;

    /* 可选：显式 Radar 阈值；-1 表示使用 min_slime_chunks。 */
    int32_t radar_threshold;

    /* 保留：Radar tile 边长（区块）。目前由 radar 阶段按阈值自动估计，
     * 只做参数校验（0 或 256..16384）。 */
    int32_t radar_tile_chunks;

    /* 0=自动（hardware_concurrency）；否则 1..256。 */
    int32_t threads;

    /* 0=返回全部；>0 只保留排序后的前 N 个。 */
    int32_t max_results;

    /*
     * 群系折算（可选）。折算只影响输出的等效面积与排序，不改变搜索到的
     * 挂机点本身；开启后先保留 max_results 个热点，再逐个折算并只输出
     * output_limit 个。
     *
     * biome_at(ctx, x, y, z) 返回 y=-63 处的群系 ID（cubiomes BiomeID）。
     * 该回调由调用方提供（本模块不直接依赖 cubiomes）；为 NULL 时自动
     * 跳过折算。
     */
    int32_t convert_biomes;

    /*
     * 群系规则（版本档），取 SLIME_FARM_BIOME_RULE_*：
     *   0=1.18，1=1.19~26.1，2=26.2~26.3，3=26.4（独立折算系数表）。
     * 越界（不在 0..3）会被 slime_farm_start 判为参数错误。
     */
    int32_t version_rule;

    int32_t (*biome_at)(void* ctx, int32_t x, int32_t y, int32_t z);
    void* biome_ctx;

    /* 折算后最多输出条数；0=不额外截断。 */
    int32_t output_limit;

    /* 保留，必须为 0。 */
    int32_t flags;
} SlimeFarmParams;

typedef struct SlimeFarmHit {
    int64_t x;         /* 挂机点方块 X */
    int64_t z;         /* 挂机点方块 Z */
    int64_t area;      /* 折算前有效史莱姆面积（环内史莱姆方块数） */
    double area_equiv; /* 群系折算后的等效面积；未折算时等于 area */
    int32_t chunks;    /* 刷怪环触及的不同史莱姆区块数 */
    int32_t cell_x;    /* floorDiv(x,64)，用于 64x64 去重 */
    int32_t cell_z;    /* floorDiv(z,64) */
} SlimeFarmHit;

typedef struct SlimeFarmProgress {
    int32_t stage;            /* SLIME_FARM_STAGE_* */
    int32_t stage_count;      /* 正常阶段数 = 4 */
    int32_t stage_index;      /* 1..4；终态时为最后阶段 */
    int32_t paused;           /* 1=已请求暂停且尚未结束 */
    int32_t done;             /* 1=线程已结束（成功/取消/错误） */
    int32_t cancelled;        /* 1=已取消 */
    int32_t error;            /* 1=出错，见 message */
    int32_t overall_permille; /* 0..1000，粗略总进度 */

    uint64_t stage_current;
    uint64_t stage_total;
    uint64_t stage_elapsed_ms;
    uint64_t elapsed_ms;
    uint64_t eta_ms; /* UINT64_MAX=未知 */

    uint64_t radar_hits;      /* Radar 命中中心数 */
    uint64_t eligible_chunks; /* 被热点覆盖、需要扫描的区块数 */
    uint64_t cells_done;      /* 已完成的 64x64 格子数 */
    uint64_t cells_total;     /* 总 64x64 格子数 */
    uint64_t tiles_done;      /* 已完成的大范围分块数 */
    uint64_t tiles_total;     /* 大范围分块总数（<=1 表示未分块） */
    uint64_t results;         /* 当前已保留结果数（完成后为最终数） */

    char stage_name[24];
    char message[96];
} SlimeFarmProgress;

extern "C" {

/* 填默认值：seed=0, AFK=[0,0]x[0,0], min_slime_chunks=0(未解析),
 * min_slime_area=0, 24/128, player_search_range=5, radar_threshold=-1。 */
void slime_farm_params_init(SlimeFarmParams* p);

/* 启动一次搜索。返回 SLIME_FARM_OK 或负错误码。 */
int slime_farm_start(const SlimeFarmParams* p);

/* 请求暂停/恢复/取消；均非阻塞。 */
int slime_farm_pause(void);
int slime_farm_resume(void);
int slime_farm_cancel(void);

/* 轮询进度。非阻塞；out 不能为空。返回 SLIME_FARM_OK。 */
int slime_farm_poll(SlimeFarmProgress* out);

/* 等待结束。timeout_ms=0 表示无限等待。0=完成，1=超时，<0=错误。 */
int slime_farm_wait(uint32_t timeout_ms);

/* 结果数量；结果已按 area↓, chunks↓, x↑, z↑ 排序。 */
int32_t slime_farm_result_count(void);

/*
 * 复制结果。capacity 为 out 能容纳的条数；返回总结果数（可能 > capacity）。
 * out 可为空（capacity=0）用于查询数量。
 */
int32_t slime_farm_get_results(SlimeFarmHit* out, int32_t capacity);

/* 取消并 join 工作线程，释放全局状态。可重复调用。 */
void slime_farm_shutdown(void);

} /* extern "C" */

#endif /* SLIME_FINDER_BASE_SLIME_FARM_HPP */
