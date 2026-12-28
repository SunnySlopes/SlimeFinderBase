cmake_minimum_required(VERSION 3.20)
project(SlimeFinderBase C CXX)

# ---------------------------------------------------------------------------
# SlimeFinderBase 独立命令行程序
#
# 依赖三个子模块（都在本仓库根目录，不需要外部源码树）：
#   slimeradar/      SlimeRadar      雷达粗筛 + slime.h 数学核心
#   slimeoptimizer/  SlimeOptimizer  刷怪环几何 / 史莱姆区块判定
#   cubiomes/        cubiomes        按 (x,-63,z) 采样群系，用于折算排序
#
# 三个子模块的源码直接编进同一个 exe，不修改它们的 CMake：
#   - slimeradar 只取 cpu_search.c / cpu_simd_avx2.c（不要 main.c）；
#   - slimeoptimizer 只取 geometry/slime_check/java_random（不要 main.cpp）；
#   - cubiomes 取 getBiomeAt() 需要的全部根目录源文件。
#
# 首次克隆后需要初始化子模块：
#   git submodule update --init --recursive
# ---------------------------------------------------------------------------

if (NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(SFB_RADAR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/slimeradar"
    CACHE PATH "Path to the SlimeRadar checkout")
set(SFB_OPTIMIZER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/slimeoptimizer"
    CACHE PATH "Path to the SlimeOptimizer checkout")
set(SFB_CUBIOMES_DIR "${CMAKE_CURRENT_SOURCE_DIR}/cubiomes"
    CACHE PATH "Path to the cubiomes checkout")

if (NOT EXISTS "${SFB_RADAR_DIR}/src/cpu_search.c" OR
    NOT EXISTS "${SFB_RADAR_DIR}/src/slimerander.h" OR
    NOT EXISTS "${SFB_RADAR_DIR}/src/slime.h")
  message(FATAL_ERROR
    "SlimeRadar submodule is missing: ${SFB_RADAR_DIR}\n"
    "Run 'git submodule update --init --recursive' in the repository root, "
    "or pass -DSFB_RADAR_DIR=<path-to-slimeradar>.")
endif()

if (NOT EXISTS "${SFB_OPTIMIZER_DIR}/include/geometry.hpp" OR
    NOT EXISTS "${SFB_OPTIMIZER_DIR}/src/slime_check.cpp")
  message(FATAL_ERROR
    "SlimeOptimizer submodule is missing: ${SFB_OPTIMIZER_DIR}\n"
    "Run 'git submodule update --init --recursive' in the repository root, "
    "or pass -DSFB_OPTIMIZER_DIR=<path-to-slimeoptimizer>.")
endif()

if (NOT EXISTS "${SFB_CUBIOMES_DIR}/generator.c" OR
    NOT EXISTS "${SFB_CUBIOMES_DIR}/biomes.h")
  message(FATAL_ERROR
    "cubiomes submodule is missing: ${SFB_CUBIOMES_DIR}\n"
    "Run 'git submodule update --init --recursive' in the repository root, "
    "or pass -DSFB_CUBIOMES_DIR=<path-to-cubiomes>.")
endif()

set(SFB_RADAR_SOURCES
    "${SFB_RADAR_DIR}/src/cpu_search.c"
    "${SFB_RADAR_DIR}/src/cpu_simd_avx2.c")

set(SFB_OPTIMIZER_SOURCES
    "${SFB_OPTIMIZER_DIR}/src/geometry.cpp"
    "${SFB_OPTIMIZER_DIR}/src/slime_check.cpp"
    "${SFB_OPTIMIZER_DIR}/src/java_random.cpp")

# getBiomeAt() 走 biome noise，只需要 generator/biomenoise/noise 等基础源文件。
# 刻意不编 finders.c / carver.c / xradv.c 和 features/：
#   本程序只用 getBiomeAt() 采样群系，不用要塞、峡谷、宝箱战利品生成；
#   finders.c 还会额外拖进 features/ 的 loot 实现（约 1.5MB 死代码）。
set(SFB_CUBIOMES_SOURCES
    "${SFB_CUBIOMES_DIR}/generator.c"
    "${SFB_CUBIOMES_DIR}/layers.c"
    "${SFB_CUBIOMES_DIR}/biomenoise.c"
    "${SFB_CUBIOMES_DIR}/biomes.c"
    "${SFB_CUBIOMES_DIR}/noise.c"
    "${SFB_CUBIOMES_DIR}/terrainnoise.c"
    "${SFB_CUBIOMES_DIR}/util.c"
    "${SFB_CUBIOMES_DIR}/xrms.c"
    "${SFB_CUBIOMES_DIR}/quadbase.c")

add_executable(SlimeFinderBase-cli
    src/main.cpp
    src/slime_farm.cpp
    src/threshold.cpp
    src/biome_provider.cpp
    ${SFB_RADAR_SOURCES}
    ${SFB_OPTIMIZER_SOURCES}
    ${SFB_CUBIOMES_SOURCES})

# 仓库根目录：源码里用 #include "cubiomes/generator.h"。
target_include_directories(SlimeFinderBase-cli PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${SFB_RADAR_DIR}/src"
    "${SFB_OPTIMIZER_DIR}/include")

find_package(Threads REQUIRED)
target_link_libraries(SlimeFinderBase-cli PRIVATE Threads::Threads)

set_target_properties(SlimeFinderBase-cli PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

if (MSVC)
  target_compile_options(SlimeFinderBase-cli PRIVATE /O2 /W3 /DNDEBUG)
  # 静态链接运行库，产物不依赖 vcruntime DLL。
  set_property(TARGET SlimeFinderBase-cli PROPERTY
      MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
  # 逐位一致的硬性要求：必须 -ffp-contract=off，绝不可加 -ffast-math
  # （与 All-In-One Finder native 构建一致，否则群系噪声结果会漂移）。
  target_compile_options(SlimeFinderBase-cli PRIVATE
      -O3 -DNDEBUG -fwrapv -ffp-contract=off -funroll-loops)
  target_compile_options(SlimeFinderBase-cli PRIVATE
      $<$<COMPILE_LANGUAGE:CXX>:-Wall>
      $<$<COMPILE_LANGUAGE:CXX>:-Wextra>)
  # AVX2 判定文件需要 -mavx2 才能编（运行时仍按 CPUID 分派）。
  set_source_files_properties("${SFB_RADAR_DIR}/src/cpu_simd_avx2.c"
      PROPERTIES COMPILE_OPTIONS "-mavx2")
  set_source_files_properties(${SFB_CUBIOMES_SOURCES}
      PROPERTIES COMPILE_OPTIONS "-mpopcnt;-ffp-contract=off;-fwrapv")
  # GCC/MinGW：静态链接 libgcc/libstdc++/libwinpthread，exe 可脱离编译环境。
  if (MINGW OR CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_link_options(SlimeFinderBase-cli PRIVATE
        -static -static-libgcc -static-libstdc++)
  endif()
  if (NOT WIN32)
    target_link_libraries(SlimeFinderBase-cli PRIVATE m)
  endif()
endif()

# ---------------------------------------------------------------------------
# 安装 / 打包：exe 和 threshold.json 一起放进 <prefix>/bin，直接可分发。
#   cmake --install build --prefix dist
# ---------------------------------------------------------------------------
include(GNUInstallDirs)
install(TARGETS SlimeFinderBase-cli
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/threshold.json"
        DESTINATION "${CMAKE_INSTALL_BINDIR}")
