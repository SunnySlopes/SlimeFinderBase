/*
 * SlimeFinderBase — threshold.json 读取与档位解析
 * ============================================================================
 *
 * 文件格式（与 All-In-One Finder 的 tools/slime/threshold.json 一致）：
 *
 *   {
 *     "9000":  { "default": 35 },
 *     "9250":  { "default": 36 },
 *     ...
 *     "15000": { "default": 58 }
 *   }
 *
 * 键是最低有效史莱姆面积（方块数），"default" 是该档默认的最低史莱姆
 * 区块数（同时也是 radar 的甜甜圈阈值）。也接受 "9000": 35 这种直接写
 * 数字的简写；未知字段会被忽略，方便加注释。
 *
 * 注意：CLI 的 --min-chunks 优先于本文件；只有没写自定义块数时才按
 * threshold.json 解析。
 */

#ifndef SLIME_FINDER_BASE_THRESHOLD_HPP
#define SLIME_FINDER_BASE_THRESHOLD_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sfb {

struct AreaThresholdEntry {
    int64_t area = 0;   /* 档位键：最低有效史莱姆面积（方块数） */
    int32_t chunks = 0; /* 该档默认的最低史莱姆区块数 */
};

class ThresholdTable {
public:
    /* 读取并解析文件。失败时 error 带文件路径与行号说明。 */
    bool loadFromFile(const std::string& path, std::string& error);

    bool empty() const { return m_entries.empty(); }
    std::size_t size() const { return m_entries.size(); }
    int64_t minArea() const;
    int64_t maxArea() const;

    /*
     * 按“相邻档位中点”规则解析 minArea：
     *   9000..9125 → 9000 档；9126..9375 → 9250 档；……；
     *   14876..15000 → 15000 档。
     * 即取离 minArea 最近的档位键，正好在中点时取较低档。
     * minArea 超出表范围时返回 false（调用方应要求显式 --min-chunks）。
     */
    bool resolve(int64_t minArea, int32_t& chunks) const;

    const std::vector<AreaThresholdEntry>& entries() const { return m_entries; }

private:
    std::vector<AreaThresholdEntry> m_entries; /* 按 area 升序，无重复 */
};

/*
 * 定位 threshold.json：
 *   1) explicitPath 非空：必须是存在的文件，否则 error 说明原因；
 *   2) 否则依次尝试 <exe 所在目录>/threshold.json、<当前目录>/threshold.json。
 * 找到返回绝对路径；找不到返回空串并写 error。
 */
std::string findThresholdConfig(const std::string& explicitPath,
                                const std::string& exePath,
                                std::string& error);

} /* namespace sfb */

#endif /* SLIME_FINDER_BASE_THRESHOLD_HPP */
