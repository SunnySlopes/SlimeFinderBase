/*
 * SlimeFinderBase — 群系采样实现（cubiomes）
 */

#include "biome_provider.hpp"
#include "slime_farm.hpp"

#include "cubiomes/biomes.h"
#include "cubiomes/generator.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <new>

namespace sfb {
namespace {

struct VersionAlias {
    const char* name;
    int mc;
};

/* 与 cubiomes biomes.h 的 MCVersion 对应；顺序无关，逐个精确匹配。 */
constexpr VersionAlias kVersionAliases[] = {
    {"1.18", MC_1_18},
    {"1.18.1", MC_1_18},
    {"1.18.2", MC_1_18},
    {"1.19", MC_1_19_2},
    {"1.19.2", MC_1_19_2},
    {"1.19.4", MC_1_19_4},
    {"1.20", MC_1_20_6},
    {"1.20.6", MC_1_20_6},
    {"1.21", MC_1_21_11},
    {"1.21.1", MC_1_21_1},
    {"1.21.3", MC_1_21_3},
    {"1.21.4", MC_1_21_4},
    {"1.21.5", MC_1_21_5},
    {"1.21.6", MC_1_21_6},
    {"1.21.9", MC_1_21_9},
    {"1.21.11", MC_1_21_11},
    {"26.1", MC_26_1},
    {"26.2", MC_26_2},
    {"26.3", MC_26_3},
    {"26.4", MC_26_4},
    {"26.4.1", MC_26_4},
    {"latest", MC_NEWEST},
};

} /* namespace */

struct BiomeSampler::Impl {
    Generator gen{};
    bool ready = false;
};

BiomeSampler::BiomeSampler() : m_impl(new Impl()) {}

BiomeSampler::~BiomeSampler() { delete m_impl; }

bool BiomeSampler::init(int mc, int64_t seed, std::string& error) {
    if (m_impl == nullptr) {
        error = "biome sampler is not allocated";
        return false;
    }
    if (mc < MC_B1_8 || mc > MC_NEWEST) {
        error = "unsupported Minecraft version id " + std::to_string(mc);
        return false;
    }

    /* 与 native/slime_host.cpp 一致：FORCE_OCEAN_VARIANTS + DIM_OVERWORLD。 */
    setupGenerator(&m_impl->gen, mc, FORCE_OCEAN_VARIANTS);
    applySeed(&m_impl->gen, DIM_OVERWORLD, static_cast<uint64_t>(seed));
    m_impl->ready = true;
    return true;
}

int32_t BiomeSampler::biomeAt(int32_t x, int32_t y, int32_t z) const {
    if (m_impl == nullptr || !m_impl->ready) return -1;
    return static_cast<int32_t>(getBiomeAt(&m_impl->gen, 1, x, y, z));
}

int32_t BiomeSampler::callback(void* ctx, int32_t x, int32_t y, int32_t z) {
    if (ctx == nullptr) return -1;
    return static_cast<BiomeSampler*>(ctx)->biomeAt(x, y, z);
}

bool BiomeSampler::resolveVersion(const std::string& text, int& mc) {
    if (text.empty()) return false;

    for (const VersionAlias& alias : kVersionAliases) {
        if (text == alias.name) {
            mc = alias.mc;
            return true;
        }
    }

    /* 也接受原始 cubiomes 数值（例如 35 表示 MC_26_3）。 */
    const char* begin = text.c_str();
    if (*begin == '+') ++begin;
    errno = 0;
    char* end = nullptr;
    const long parsed = std::strtol(begin, &end, 10);
    if (errno != 0 || end == begin || *end != '\0') return false;
    if (parsed < MC_B1_8 || parsed > MC_NEWEST) return false;
    mc = static_cast<int>(parsed);
    return true;
}

const char* BiomeSampler::versionName(int mc) {
    switch (mc) {
        case MC_1_18: return "1.18.2";
        case MC_1_19_2: return "1.19.2";
        case MC_1_19_4: return "1.19.4";
        case MC_1_20_6: return "1.20.6";
        case MC_1_21_1: return "1.21.1";
        case MC_1_21_3: return "1.21.3";
        case MC_1_21_4: return "1.21.4";
        case MC_1_21_5: return "1.21.5";
        case MC_1_21_6: return "1.21.6";
        case MC_1_21_9: return "1.21.9";
        case MC_1_21_11: return "1.21.11";
        case MC_26_1: return "26.1";
        case MC_26_2: return "26.2";
        case MC_26_3: return "26.3";
        case MC_26_4: return "26.4";
        default: return "unknown";
    }
}

int BiomeSampler::newestVersion() { return MC_NEWEST; }

int BiomeSampler::versionRule(int mc) {
    if (mc <= MC_1_18) return SLIME_FARM_BIOME_RULE_1_18;
    if (mc >= MC_26_4) return SLIME_FARM_BIOME_RULE_26_4;
    if (mc >= MC_26_2) return SLIME_FARM_BIOME_RULE_26_2_26_3;
    return SLIME_FARM_BIOME_RULE_1_19_26_1;
}

} /* namespace sfb */
