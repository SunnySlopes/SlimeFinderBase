/*
 * SlimeFinderBase — 群系采样（cubiomes 子模块封装）
 * ============================================================================
 *
 * 结果排序默认按“群系折算”后的等效面积（与 All-In-One Finder GUI 的
 * convert 勾选一致）。折算系数按版本档各自成表，定义在搜索核心里：
 * 河流 ×515/615、溶洞 ×515/610、原始松木针叶林 ×515/540、蘑菇岛 ×0，
 * 深暗之域 / 硫磺洞穴按版本档取 0 或保持默认 ×1；其余群系 ×1。
 * 26.4 是独立版本档（rule=3），使用按 26.4 刷怪表分母建立的独立系数表。
 * 折算需要按 (x, -63, z) 采样群系，本文件封装 cubiomes：
 *
 *   setupGenerator(&gen, mc, FORCE_OCEAN_VARIANTS)
 *   applySeed(&gen, DIM_OVERWORLD, seed)
 *   getBiomeAt(&gen, 1, x, y, z)
 *
 * 与 native/slime_host.cpp 的 biomeAtCb 完全相同（scale=1、旗标一致）。
 * 只在 finalize 阶段由单个线程调用，不需要加锁。
 */

#ifndef SLIME_FINDER_BASE_BIOME_PROVIDER_HPP
#define SLIME_FINDER_BASE_BIOME_PROVIDER_HPP

#include <cstdint>
#include <string>

namespace sfb {

class BiomeSampler {
public:
    BiomeSampler();
    ~BiomeSampler();

    BiomeSampler(const BiomeSampler&) = delete;
    BiomeSampler& operator=(const BiomeSampler&) = delete;

    /* 初始化 Generator。mc 为 cubiomes MCVersion，seed 为世界种子。 */
    bool init(int mc, int64_t seed, std::string& error);

    /* y=-63 处方块坐标的 cubiomes 群系 ID；失败/未初始化返回 -1。 */
    int32_t biomeAt(int32_t x, int32_t y, int32_t z) const;

    /* 供 SlimeFarmParams::biome_at 使用的 C 回调。 */
    static int32_t callback(void* ctx, int32_t x, int32_t y, int32_t z);

    /* --mc 的版本名或 cubiomes 数值 → MCVersion。 */
    static bool resolveVersion(const std::string& text, int& mc);
    static const char* versionName(int mc);
    static int newestVersion();

    /*
     * 版本档（群系折算系数表的索引，取值见 SLIME_FARM_BIOME_RULE_*）：
     *   0 = 1.18；1 = 1.19~26.1；2 = 26.2~26.3；3 = 26.4。
     * 26.4 使用独立的版本档和独立的折算系数表（按 26.4 的分母表），
     * 不再并入 26.2+。
     */
    static int versionRule(int mc);

private:
    struct Impl;
    Impl* m_impl = nullptr;
};

} /* namespace sfb */

#endif /* SLIME_FINDER_BASE_BIOME_PROVIDER_HPP */
