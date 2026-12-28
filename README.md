# SlimeFinderBase

史莱姆农场挂机点搜索器（独立 CLI）。给定世界种子和“玩家挂机点矩形范围”，在
`24 < dist <= 128` 的刷怪环里找史莱姆有效面积最大的挂机点，按 `64x64` 方块格子
去重后从高到低输出。

搜索核心直接链接以下子模块的源码，**不修改**它们的任何文件：

| 子模块 | 地址 | 用途 |
| --- | --- | --- |
| `slimeradar/` | <https://github.com/CITYWIDESIGN/SlimeRadar> | `sr_search_cpu()`：17×17 甜甜圈粗筛，多线程 + SAT/AVX2 |
| `slimeoptimizer/` | <https://github.com/CITYWIDESIGN/SlimeOptimizer> | `computeRingSpans()` / `isSlimeChunk()`：刷怪环几何与史莱姆区块判定 |
| `cubiomes/` | <https://github.com/xpple/cubiomes> | `getBiomeAt()`：按 `(x, -63, z)` 采样群系，做河流/溶洞/蘑菇岛等折算 |

算法分四段：`radar`（甜甜圈阈值粗筛热点）→ `prepare`（史莱姆掩码 + block 级行
前缀和）→ `optimize`（每个 64×64 格子扫最优挂机点）→ `finalize`（排序 + 去重 +
群系折算）。

## 子模块初始化

首次 `git clone` 之后：

```powershell
git submodule update --init --recursive
```

## 构建

需要 CMake 3.20+ 和支持 C++17 的编译器。仓库在 MSYS2 UCRT64 GCC 16 上验证通过；
MSVC 也保留了一套编译选项，但更容易踩到 C/C++ 混链的坑，推荐用 MinGW。

### CMake（推荐）

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
.\build\bin\SlimeFinderBase-cli.exe --help
```

MinGW 下会静态链接 `libgcc` / `libstdc++` / `libwinpthread`，生成的 exe 可以直接
复制到别的 Windows 机器运行（只依赖 Win10+ 自带的 UCRT）。

### 不用 CMake：MSYS2 直接编

```powershell
powershell -ExecutionPolicy Bypass -File .\build_cli_msys2.ps1
.\build\cli\SlimeFinderBase-cli.exe --help
```

脚本会把 `threshold.json` 一起复制到 `build\cli\`，所以 exe 能直接找到配置。

### 安装 / 打包

```powershell
cmake --install build --prefix dist
```

产物：`dist\bin\SlimeFinderBase-cli.exe` + `dist\bin\threshold.json`。这两个文件放
在一起就可以分发（`threshold.json` 必须在 exe 同目录或当前目录）。

## 命令行用法

```text
SlimeFinderBase-cli --seed <seed> [options]
```

| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `--seed <int64>` | 必填 | 世界种子，可负 |
| `--min-x` / `--max-x` | `-16384` / `16383` | 挂机点 X 范围（含端点，方块坐标） |
| `--min-z` / `--max-z` | `-16384` / `16383` | 挂机点 Z 范围（含端点） |
| `--square <side>` | 未设置 | 以 0,0 为中心的正方形区域；不能和显式 min/max 混用 |
| `--min-area <blocks>` | `10000` | 最低有效史莱姆面积（环内史莱姆方块数） |
| `--min-chunks <n>` | 未设置 | 史莱姆区块数（1..192）。**写了就用自定义值**，同时也是 radar 的甜甜圈阈值 |
| `--config <file>` | 自动查找 | `threshold.json` 路径；默认先在 exe 同目录、再当前目录找 |
| `--player-range <n>` | `5` | radar 命中点周围搜索挂机点的区块半径 |
| `--inner <blocks>` | `24` | 刷怪环内半径（`dist > inner`） |
| `--outer <blocks>` | `128` | 刷怪环外半径（`dist <= outer`） |
| `--threads <n>` | CPU 核数（≤256） | 工作线程数 |
| `--mc <id\|version>` | `26.4` | 群系采样版本（`1.18` … `26.4`、`26.4.1`、`latest`，或 cubiomes `MCVersion` 数值；`26.4` = `36`） |
| `--convert-biomes` | 开启 | 按群系折算有效面积后排序（见下文） |
| `--no-convert-biomes` | — | 关闭折算，直接按原始面积排序 |
| `--limit <n>` | `100` | 最多输出条数；`0` 表示不额外截断 |
| `--out <file>` | 未设置 | 把同一份文本报告写入文件（同时仍打印到 stdout） |
| `--quiet` | 关闭 | 不显示进度行 |
| `--verify` | 关闭 | 用暴力重算校验每个输出点（见“验证”） |
| `--help` / `-h` | — | 帮助 |
| `--version` | — | 版本 |

示例：

```powershell
# 默认区域（32768x32768）、默认最低面积 10000，输出前 20 条并写入 txt
SlimeFinderBase-cli --seed 0 --limit 20 --out slime_seed0.txt

# 指定矩形、线程数和版本；自定义 35 个史莱姆区块
SlimeFinderBase-cli --seed -184718958561915 --min-x -8192 --max-x 8191 `
    --min-z -8192 --max-z 8191 --min-chunks 35 --min-area 9000 --threads 8 --mc 1.21.11

# 以 0,0 为中心 131072×131072 的大范围，按 1.18 群系折算
SlimeFinderBase-cli --seed 12345 --square 131072 --mc 1.18 --limit 50 --out big.txt
```

## 史莱姆块数规则（自定义优先，否则读 JSON）

- **写了 `--min-chunks N`**：直接使用自定义块数 `N`，完全不读 `threshold.json`。
- **没写**：读 `threshold.json`，按 `--min-area` 所在档位取 `default` 作为块数。

`threshold.json` 的键是最低有效史莱姆面积，`default` 是该档默认块数：

```json
{
  "9000":  { "default": 35 },
  "9250":  { "default": 36 },
  "10000": { "default": 39 },
  "15000": { "default": 58 }
}
```

档位按相邻键的中点划分（与参考实现一致）：

```text
9000..9125   → 9000 档     9126..9375   → 9250 档
…                          14876..15000 → 15000 档
```

即取离 `--min-area` 最近的档位键，正好在中点时取较低档。`--min-area` 超出
`[9000, 15000]` 时会报错并要求显式传 `--min-chunks`。

文件里也可以写 `"9000": 35` 这种简写；未知字段会被忽略（方便加注释），但块数
必须是 1..192 的整数、档位不能重复。

查找顺序：`--config` 指定 → exe 同目录 `threshold.json` → 当前目录
`threshold.json`。

## 输出格式

纯文本，`#` 开头的行是参数摘要，随后是 tab 分隔的表格：

```text
# SlimeFinderBase CLI 1.1.0
# seed=0 afk=[-16384,16383]x[-16384,16383] ring=24<d<=128 playerRange=5 minArea=10000 minChunks=39(threshold.json) config=...\threshold.json threads=12 mc=26.4(36) rule=3 convert=1 limit=5 hits=5 elapsed=0.429s
x	z	area	chunks	equiv
1405	-12748	11739	52	11551.68
1408	-12748	11717	51	11511.80
1405	-12736	11370	48	11178.78
1408	-12736	11343	49	11129.67
7326	-6606	10684	47	10676.52
```

| 列 | 含义 |
| --- | --- |
| `x` / `z` | 挂机点方块坐标 |
| `area` | 刷怪环内落在史莱姆区块里的方块数 |
| `chunks` | 刷怪环触及的不同史莱姆区块数 |
| `equiv` | 群系折算后的等效面积（未开启折算时等于 `area`） |

排序：`area↓ chunks↓ x↑ z↑`；开启群系折算后按 `equiv↓` 排。每个 `64x64` 方块
格子只保留一个最优挂机点。

## 群系折算

开启（默认）时，用 cubiomes 在 `y = -63` 处采样每个史莱姆方块所在群系并加权：

| 群系 | 折算系数（`1.18 ~ 26.3`） |
| --- | --- |
| 河流 | ×515/615 |
| 溶洞（滴水石洞） | ×515/610 |
| 原始松木针叶林 | ×515/540 |
| 蘑菇岛 | ×0 |
| 深暗之域 | ×0（1.18 取 ×1） |
| 硫磺洞穴 | ×0（26.2 起） |
| 其余 | ×1 |

`--mc` 决定采样版本，版本档（输出头里的 `rule`）自动推导：

| 版本档 `rule` | 游戏版本 | 折算系数表 |
| --- | --- | --- |
| `0` | `1.18` | 河流/溶洞/原始松木针叶林/蘑菇岛，深暗之域按 ×1 |
| `1` | `1.19 ~ 26.1` | 在上表基础上深暗之域 ×0 |
| `2` | `26.2 ~ 26.3` | 再增加硫磺洞穴 ×0 |
| `3` | `26.4` | **独立版本、独立系数表**；按 26.4 自己的群系刷怪表分母折算（见下表） |

每个版本档在 `src/slime_farm.cpp` 里各有一张独立的折算系数表，调整某个版本
不会波及其他版本。`26.4` 不再归入 `26.2+`：它使用 cubiomes 的 `MC_26_4`
独立采样群系，并走单独的 `rule=3` 系数表。**26.4 的折算系数为 ×515/分母**，
分母取自 26.4 的群系刷怪表；分母为 0 的群系取 ×0：

| 群系 | 26.4 分母 | 26.4 折算系数 |
| --- | ---: | --- |
| 深暗之域（`deep_dark`） | 0 | ×0 |
| 冻水深海（`deep_frozen_ocean`） | 640 | ×515/640 |
| 溶洞（`dripstone_caves`） | 610 | ×515/610 |
| 冻洋（`frozen_ocean`） | 640 | ×515/640 |
| 冰封山峰（`frozen_peaks`） | 635 | ×515/635 |
| 冻河（`frozen_river`） | 636 | ×515/636 |
| 冰刺之地（`ice_spikes`） | 540 | ×515/540 |
| 尖峭山峰（`jagged_peaks`） | 620 | ×515/620 |
| 蘑菇岛（`mushroom_fields`） | 0 | ×0 |
| 原始松木针叶林（`old_growth_pine_taiga`） | 540 | ×515/540 |
| 河流（`river`） | 615 | ×515/615 |
| 雪原（`snowy_plains`） | 525 | ×515/525 |
| 积雪斜坡（`snowy_slopes`） | 620 | ×515/620 |
| 硫磺洞穴（`sulfur_caves`） | 0 | ×0 |
| 其余群系（含 26.4 新增的冰封洞穴 `ice_caves`） | — | ×1 |

默认 `--mc 26.4`；显式写 `--mc 26.3`（或 `--mc 35`）仍按旧的 `rule=2` 计算，
不受 26.4 系数表影响。修改 26.4 的系数只需调整 `src/slime_farm.cpp` 中的
`kRule264Weights`（主模块），不需要改动任何子模块。

折算后等效面积低于 `--min-area` 的结果不会输出（与 GUI 行为一致）。参数与
`native/slime_host.cpp` 完全一致：
`FORCE_OCEAN_VARIANTS` + `DIM_OVERWORLD` + `getBiomeAt(..., 1, x, y, z)`。

## 验证

`--verify` 会用 SlimeOptimizer 的 `computeRingOffsets()` + `isSlimeChunk()`
逐块重算每个输出点的 `area` 和 `chunks`，不一致时报错并以退出码 5 结束：

```powershell
SlimeFinderBase-cli --seed 0 --limit 0 --verify
```

开发时另外做过两层对拍：

1. 与 `tools/slime/slime_search.cpp` 单文件版逐行比较（见下文差异说明）；
2. 对若干 `64x64` 格子做完整暴力扫描，确认每个格子的 `(area, chunks, x, z)`
   最优解与搜索核心输出完全一致。

## 退出码

| 码 | 含义 |
| --- | --- |
| `0` | 成功 |
| `1` | 运行错误（配置/文件/参数校验失败） |
| `2` | 命令行用法错误 |
| `3` | 搜索过程出错 |
| `4` | 被 Ctrl+C 取消 |
| `5` | `--verify` 校验失败 |

## 与 `tools/slime/slime_search.cpp` 的差异

算法和数据结构是从 All-In-One Finder 的单文件集成版移植的，改动只有三处：

1. 公开的 C 结构体/函数声明拆到 `src/slime_farm.hpp`，实现在 `src/slime_farm.cpp`，
   方便 CLI 或以后的 addon 复用。
2. `threshold.json` 改为**运行时解析**（参考实现把表编进代码）。因此自定义块数
   优先、没写就按 JSON 档位，两份配置不会再漂移。
3. 修复了 `stamp` 时间戳复用的一个 bug：参考实现每个格子把 `visit` 从 0 重数，
   而 `stamp` 里保留着旧值，本格子的 `visit` 恰好撞上旧值时会把区块误判成“已经
   数过”，`chunks` 偶发少计 1~2 个（参考实现同一参数两次运行结果都可能不同）。
   现在 `visit` 在线程内单调递增，结果确定，并且能通过 `--verify` 的暴力重算。
   由于 `chunks` 参与过滤和排序，个别结果的坐标/块数会与旧单文件工具不同，
   但新的数值是经过暴力校验的。

此外新增了：cubiomes 群系折算、`--out` 文本报告、`--verify`、`--mc` 版本选择、
CMake/MSYS2 两种构建方式。

## 目录结构

```text
SlimeFinderBase/
├─ CMakeLists.txt            CMake 构建（链接三个子模块的源码）
├─ build_cli_msys2.ps1       不用 CMake 的 MSYS2 直接构建脚本
├─ threshold.json            面积 → 最低史莱姆区块数
├─ src/
│  ├─ main.cpp               CLI：参数、进度、文本报告
│  ├─ slime_farm.hpp         搜索核心的公开 C API
│  ├─ slime_farm.cpp         搜索核心（radar / prepare / optimize / finalize）
│  ├─ threshold.hpp/.cpp     threshold.json 解析与档位查找
│  └─ biome_provider.hpp/.cpp  cubiomes 群系采样
├─ slimeradar/               子模块
├─ slimeoptimizer/           子模块
└─ cubiomes/                 子模块
```

## 许可

本项目（`src/`、`CMakeLists.txt`、脚本与文档等自有部分）以 [MIT License](LICENSE)
发布，Copyright (c) 2026 SunnySlopes。

三个子模块是独立的第三方仓库，仍遵循各自的许可（cubiomes 为 MIT），不因本项目的
LICENSE 而改变。

## 致谢

搜索数学来自 [SlimeRadar](https://github.com/CITYWIDESIGN/SlimeRadar) 与
[SlimeOptimizer](https://github.com/CITYWIDESIGN/SlimeOptimizer)；群系采样来自
[cubiomes](https://github.com/xpple/cubiomes)。各子模块的许可与版权归其作者所有。
