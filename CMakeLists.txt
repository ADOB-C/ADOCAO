cmake_minimum_required(VERSION 3.20)

# Prefer GCC over Clang. **MSVC 不支持**（`core/level/JsonScan.hpp` 用了 `__builtin_ctz`，
# 且 SIMD 后端只认 GCC/Clang 的宏），选到 MSVC 会在配置阶段直接报错，而不是编到一半炸。
# Must be set before project().
if(NOT CMAKE_C_COMPILER AND NOT CMAKE_CXX_COMPILER)
    find_program(GCC_C   gcc)
    find_program(GCC_CXX g++)
    find_program(CLANG_C   clang)
    find_program(CLANG_CXX clang++)
    if(GCC_C AND GCC_CXX)
        set(CMAKE_C_COMPILER   "${GCC_C}"   CACHE FILEPATH "C compiler")
        set(CMAKE_CXX_COMPILER "${GCC_CXX}" CACHE FILEPATH "C++ compiler")
    elseif(CLANG_C AND CLANG_CXX)
        set(CMAKE_C_COMPILER   "${CLANG_C}"   CACHE FILEPATH "C compiler")
        set(CMAKE_CXX_COMPILER "${CLANG_CXX}" CACHE FILEPATH "C++ compiler")
    endif()
endif()

# Objective-C++ 只有 macOS 的 MacBorderless.mm 需要，而且**必须在 project() 之前**开：
# GLFW（FetchContent 子项目）要继承这个语言设置才能正确编它的 .m/.mm。
# 但**不能无条件** enable —— Windows/mingw 上 CMake 会去找 ObjC++ 编译器（cc1objplus 不存在），
# Configure 直接失败（2026-10-21 CI windows-portable 就是这么红的）。
# 所以用**宿主系统**判断（project() 之前还拿不到 APPLE）。
# 判据要**同时**看宿主与目标：从 macOS 交叉编 Windows（`-DCMAKE_SYSTEM_NAME=Windows`）时
# 宿主仍是 Darwin，光看宿主就会去启用 ObjC++，而 CMake 会拿**宿主** clang++ 试编 .mm，
# Apple ld 解析不了 mingw 风格的 `-Wl,-Map=` → Configure 直接失败（2026-11-07 交叉打包踩到）。
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin" AND
   (NOT DEFINED CMAKE_SYSTEM_NAME OR CMAKE_SYSTEM_NAME STREQUAL "Darwin"))
    enable_language(OBJCXX)
endif()

project(ADOCAO VERSION 7.3.0 LANGUAGES CXX C)

if(MSVC)
    message(FATAL_ERROR
        "ADOCAO 不支持 MSVC。\n"
        "  Windows 请用 build.bat（MinGW/GCC）；Linux/macOS 用 gcc 或 clang。\n"
        "  原因：core/level/JsonScan.hpp 无条件使用 __builtin_ctz，SIMD 后端只认 GCC/Clang 宏。")
endif()

option(ADOCAO_PORTABLE "Build a static-linked portable executable" OFF)

# ── Zoom level (min zoom-out distance) ─────────────────────────
set(ADOCAO_ZOOM_LEVEL "Ultra" CACHE STRING
    "Min zoom-out level: Normal(10) Extra(5) Super(2.5) Ultra(1) Hyper(0.5) Extreme(0.25) Unimaginable(0.1)")
set_property(CACHE ADOCAO_ZOOM_LEVEL PROPERTY STRINGS
    "Normal" "Extra" "Super" "Ultra" "Hyper" "Extreme" "Unimaginable")

if(ADOCAO_ZOOM_LEVEL STREQUAL "Normal")
    set(ADOCAO_MIN_ZOOM 10.0)
elseif(ADOCAO_ZOOM_LEVEL STREQUAL "Extra")
    set(ADOCAO_MIN_ZOOM 5.0)
elseif(ADOCAO_ZOOM_LEVEL STREQUAL "Super")
    set(ADOCAO_MIN_ZOOM 2.5)
elseif(ADOCAO_ZOOM_LEVEL STREQUAL "Ultra")
    set(ADOCAO_MIN_ZOOM 1.0)
elseif(ADOCAO_ZOOM_LEVEL STREQUAL "Hyper")
    set(ADOCAO_MIN_ZOOM 0.5)
elseif(ADOCAO_ZOOM_LEVEL STREQUAL "Extreme")
    set(ADOCAO_MIN_ZOOM 0.25)
elseif(ADOCAO_ZOOM_LEVEL STREQUAL "Unimaginable")
    set(ADOCAO_MIN_ZOOM 0.1)
else()
    message(WARNING "Unknown ADOCAO_ZOOM_LEVEL '${ADOCAO_ZOOM_LEVEL}', falling back to Ultra (1.0)")
    set(ADOCAO_MIN_ZOOM 1.0)
endif()
add_compile_definitions(ADOCAO_MIN_ZOOM=${ADOCAO_MIN_ZOOM}f)

# `.adocao` 的 writerCommit：构建期记下写入方的 git commit。
# 只喂给 archive 目标（全局 define 会让每次提交都触发全量重编），而且**没有 git 就留空** ——
# 写入方那边会把空值写成 20 个 0（读取方根本不看这个字段，它只作溯源）。
execute_process(COMMAND git rev-parse HEAD
                WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                OUTPUT_VARIABLE ADOCAO_GIT_COMMIT
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET)
if(NOT ADOCAO_GIT_COMMIT MATCHES "^[0-9a-fA-F][0-9a-fA-F]*$" OR NOT ADOCAO_GIT_COMMIT)
    set(ADOCAO_GIT_COMMIT "")
endif()
message(STATUS "Zoom level: ${ADOCAO_ZOOM_LEVEL} (min ${ADOCAO_MIN_ZOOM}x)")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# **禁止 FMA 收缩**（2026-11-02 定案）：GCC 默认 `-ffp-contract=fast`、Clang 默认 `on`，
# 两边会把 `a*b+c` 融成 FMA 的**时机不同** → 同一份源码在 Linux 与 macOS 上算出差 1 ULP 的
# double。实测：`tests/adocao_window_test` 在 `-ffp-contract=fast` 下正好复现 CI 的
# 「tileStartTimes 1612/9000 逐位不一致」，而 macOS 默认编译是绿的 —— 那条"偶发红"
# 其实就是**构建机编译器默认值不同**（`c695dca` 红 / `3ba4283` 绿只是碰上了不同的 runner）。
# 关掉收缩之后所有平台走同一套舍入，逐位对拍（.adocao checkpoints、窗口重算、像素门槛）
# 才真正是跨平台可比的。代价：少数 a*b+c 不再用 FMA（实测这几种谱面帧时间无可测变化）。
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-ffp-contract=off)
endif()

# Maximum safe optimization (no -ffast-math — timing precision is critical)
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    # 交叉编译（如 mingw 出 Windows 包）时不能 `-march=native`（那是**构建机**的 CPU）。
    if(CMAKE_CROSSCOMPILING)
        add_compile_options(-O3 -fomit-frame-pointer)
    else()
        add_compile_options(-O3 -march=native -fomit-frame-pointer)
    endif()
endif()

# ---- Dependencies via FetchContent ----
include(FetchContent)

# ---- 本地依赖源码（离线 / 受限网络的逃生通道）--------------------------------
# 现象：`FetchContent` 的 git clone 报
#   `fatal: unable to access 'https://github.com/glfw/glfw.git/':
#    schannel: failed to receive handshake, SSL/TLS connection failed`
# 这是**网络层**断了（github.com 的 TLS 握手被中间设备/线路打断，直连与走代理都可能中招），
# 跟本仓库代码无关 —— 换成 openssl 后端的报错是 `unexpected eof while reading`，症状同源。
#
# 逃生方式：把各依赖的源码目录放到 `deps-src/<name>`（仓库内、已 gitignore）或
# `$ENV{ADOCAO_DEPS_DIR}/<name>`，这里就把它挂成 `FETCHCONTENT_SOURCE_DIR_<NAME>`，
# 下载步骤整段跳过。**两者都不存在时行为完全不变**（CI 照旧 clone），版本仍由下面
# 各 Declare 的 GIT_TAG 决定 —— 本地目录只是"替身"，不引入第二套版本口径。
foreach(_dep glfw glm rapidjson imgui stb miniaudio tinyfiledialogs lzma zstd zlib)
    string(TOUPPER "${_dep}" _dep_upper)
    set(_dep_src "")
    if(DEFINED ENV{ADOCAO_DEPS_DIR} AND EXISTS "$ENV{ADOCAO_DEPS_DIR}/${_dep}")
        set(_dep_src "$ENV{ADOCAO_DEPS_DIR}/${_dep}")
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/deps-src/${_dep}")
        set(_dep_src "${CMAKE_CURRENT_SOURCE_DIR}/deps-src/${_dep}")
    endif()
    if(_dep_src)
        set(_dep_var "FETCHCONTENT_SOURCE_DIR_${_dep_upper}")
        if(NOT "${${_dep_var}}" STREQUAL "")
            # 调用方显式传了别的路径（-D 或已缓存的），尊重它，不覆盖
            message(STATUS "Deps: ${_dep} <- ${${_dep_var}}（外部指定）")
        else()
            # 注意：第一次配置失败时 FetchContent 会留下**空值**的 cache 条目，
            # 只写 `set(... CACHE ...)` 是改不动它的（已存在的 cache 不覆盖），必须 FORCE。
            set(${_dep_var} "${_dep_src}" CACHE PATH
                "本地 ${_dep} 源码目录（跳过 git clone；deps-src/ 或 ADOCAO_DEPS_DIR）" FORCE)
            message(STATUS "Deps: ${_dep} <- ${_dep_src}（跳过下载）")
        endif()
    endif()
endforeach()

# rapidjson & stb are header-only with no usable CMake build (rapidjson's
# bundled CMake adds nested projects that fail as a subdirectory). Keep
# FetchContent_Populate for them; silence CMP0169 deprecation warning.
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()

# GLFW
FetchContent_Declare(
    glfw
    GIT_REPOSITORY https://github.com/glfw/glfw.git
    GIT_TAG 3.4
    GIT_SHALLOW TRUE
)
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(glfw)

# glm
FetchContent_Declare(
    glm
    GIT_REPOSITORY https://github.com/g-truc/glm.git
    GIT_TAG 1.0.1
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(glm)

# RapidJSON (header-only, fast JSON parsing)
FetchContent_Declare(
    rapidjson
    GIT_REPOSITORY https://github.com/Tencent/rapidjson.git
    GIT_TAG master
    GIT_SHALLOW TRUE
)
FetchContent_GetProperties(rapidjson)
if(NOT rapidjson_POPULATED)
    FetchContent_Populate(rapidjson)
endif()

# Dear ImGui
set(IMGUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.92.9b
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(imgui)

# stb (header-only, just need the source for stb_vorbis)
FetchContent_Declare(
    stb
    GIT_REPOSITORY https://github.com/nothings/stb.git
    GIT_TAG master
    GIT_SHALLOW TRUE
)
FetchContent_GetProperties(stb)
if(NOT stb_POPULATED)
    FetchContent_Populate(stb)
endif()

# miniaudio (single-header)
FetchContent_Declare(
    miniaudio
    GIT_REPOSITORY https://github.com/mackron/miniaudio.git
    GIT_TAG 0.11.22
    GIT_SHALLOW TRUE
)
# Suppress miniaudio optional dependency not-found messages
set(MINIAUDIO_NO_EXTRA_NODES ON CACHE BOOL "" FORCE)
set(MINIAUDIO_NO_LIBVORBIS ON CACHE BOOL "" FORCE)
set(MINIAUDIO_NO_LIBOPUS ON CACHE BOOL "" FORCE)
set(MINIAUDIO_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(MINIAUDIO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SDL2_LIBRARY "SDL2_LIBRARY-NOTFOUND" CACHE FILEPATH "" FORCE)
set(STEAMAUDIO_LIBRARY "STEAMAUDIO_LIBRARY-NOTFOUND" CACHE FILEPATH "" FORCE)
FetchContent_MakeAvailable(miniaudio)

# 资产包：`ADOCAO-data.tar.xz`（xz 里的 tar，条目名就是 `assets/shaders/...`）。
# 2026-10-25 起不再用 zip —— 读包走 archive 模块的钩子（liblzma 已经在那儿），
# 于是 **miniz 这个依赖整个删掉了**（`ADOCAO_ASSET_ZIP` 选项一并退休）。

# tinyfiledialogs (single-header C library)
FetchContent_Declare(
    tinyfiledialogs
    GIT_REPOSITORY https://github.com/native-toolkit/tinyfiledialogs.git
    GIT_TAG 2.9.3
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(tinyfiledialogs)

# tinyfiledialogs 的 detectPresence() 不检查 popen() 失败：进程/线程槽位耗尽时
# popen 返回 NULL（EAGAIN），紧接着 fgets(..., NULL) 直接 SIGSEGV（2026-10-18 真踩过：
# 机器 load 37 时点"浏览"必崩，崩溃栈 flockfile ← fgets ← detectPresence）。
# 这里在 configure 阶段补一行防御（幂等）：popen 失败就当成"这个对话框程序不存在"。
if(EXISTS "${tinyfiledialogs_SOURCE_DIR}/tinyfiledialogs.c")
    file(READ "${tinyfiledialogs_SOURCE_DIR}/tinyfiledialogs.c" _tfd_src)
    string(FIND "${_tfd_src}" "if ( lIn == NULL ) { return 0 ; }" _tfd_done)
    if(_tfd_done EQUAL -1)
        string(REPLACE
            "lIn = popen ( lTestedString , \"r\" ) ;"
            "lIn = popen ( lTestedString , \"r\" ) ;\n    if ( lIn == NULL ) { return 0 ; }"
            _tfd_src "${_tfd_src}")
        file(WRITE "${tinyfiledialogs_SOURCE_DIR}/tinyfiledialogs.c" "${_tfd_src}")
        message(STATUS "tinyfiledialogs: 已补 popen(NULL) 防御")
    endif()
endif()

# xz / zstd containers: levels made by ../Song.adofai (audio-as-chart) are stored as
# .adofai.xz or .adofai.zst, so ADOCAO decodes both. Built from source like the other
# deps — the Windows portable build machine has no system liblzma/libzstd.
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
# liblzma 自带一整套 ctest 用例（19 个）；我们只跑自己的对拍测试，
# 否则 CI 会连带依赖第三方测试。
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)

FetchContent_Declare(lzma
    GIT_REPOSITORY https://github.com/tukaani-project/xz.git
    GIT_TAG v5.6.3
    GIT_SHALLOW TRUE
)
set(XZ_NLS OFF CACHE BOOL "" FORCE)          # no i18n / gettext
set(XZ_TOOL_XZ OFF CACHE BOOL "" FORCE)
set(XZ_TOOL_XZDEC OFF CACHE BOOL "" FORCE)
set(XZ_TOOL_LZMADEC OFF CACHE BOOL "" FORCE)
set(XZ_TOOL_LZMAINFO OFF CACHE BOOL "" FORCE)
set(XZ_TOOL_SCRIPTS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(lzma)
# liblzma 只给自己加了 PRIVATE include（它预设消费者用 find_package），作为子项目
# 用要替它把公开头文件目录挂出来。
target_include_directories(liblzma INTERFACE
    $<BUILD_INTERFACE:${lzma_SOURCE_DIR}/src/liblzma/api>)
# 上游的 CLI（xz / xzdec / lzmadec / lzmainfo）我们一个都不用：27 个 .c 白编，还会把 CI 日志
# 淹掉（依赖排在默认构建的最前面，tail 一眼望去全是 _deps/lzma-build）。上游没有开关，
# 就用 EXCLUDE_FROM_ALL 挪出默认构建（想手动编仍然可以 `cmake --build build --target xz`）。
foreach(_xz_tool xz xzdec lzmadec lzmainfo create_compress_files)
    if(TARGET ${_xz_tool})
        set_target_properties(${_xz_tool} PROPERTIES EXCLUDE_FROM_ALL TRUE)
    endif()
endforeach()

# zstd keeps its CMakeLists in build/cmake/ (no root CMakeLists), so populate it and
# add that directory by hand; target is libzstd_static / zstd::libzstd_static.
FetchContent_Declare(zstd
    GIT_REPOSITORY https://github.com/facebook/zstd.git
    GIT_TAG v1.5.6
    GIT_SHALLOW TRUE
)
set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_LEGACY_SUPPORT OFF CACHE BOOL "" FORCE)
set(ZSTD_MULTITHREAD_SUPPORT OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)   # 我们只要 libzstd，不要 zstd 命令行
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_GetProperties(zstd)
if(NOT zstd_POPULATED)
    FetchContent_Populate(zstd)
    add_subdirectory(${zstd_SOURCE_DIR}/build/cmake ${zstd_BINARY_DIR})
endif()

# ---- Library/application targets (directory = library boundary) ----
# ── 链接阶段体积优化（2026-10-23）─────────────────────────────────────────────
# 之前完全没开：Release 只有 `-O3`，符号表全留、每个函数/常量各占一段，链接器没法删死代码。
# 实测（macOS arm64）：4,340,424 B → **3,347,080 B**（−23%），再 `strip -x` → 3,104,024 B（−28.5%）。
# 正确性：ctest 41/41、`adocao image` 与标准构建**逐字节相同**。
#
# 只作用于**我们自己的目标**：设置在 FetchContent 之后、`add_subdirectory` 之前，
# 依赖（zstd/lzma/glfw…）不跟着吃 LTO（否则链接时间和风险都白涨）。
option(ADOCAO_LTO "Release 启用 LTO + 函数/数据分段 + gc-sections" ON)
if(ADOCAO_LTO AND (CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "MinSizeRel"))
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    add_compile_options(-ffunction-sections -fdata-sections)   # MSVC 到不了这里（顶层已报错）
    if(APPLE)
        add_link_options(-Wl,-dead_strip)
    elseif(UNIX OR MINGW)
        add_link_options(-Wl,--gc-sections)
    endif()
    message(STATUS "LTO: ON（本仓库目标；-ffunction-sections + dead_strip/gc-sections）")
endif()

add_subdirectory(core)
add_subdirectory(archive)
add_subdirectory(glad)
add_subdirectory(render)
add_subdirectory(audio)
add_subdirectory(app)

# ---- Tests ----
# `-DADOCAO_BUILD_TESTS=OFF`：**发版构建**不该把 30 多个测试/工具可执行文件也编一遍
# （Release 只需要 `adocao` 这一个产物）。默认 ON，本地与 build.yml 都照常跑测试。
option(ADOCAO_BUILD_TESTS "构建 tests/（发版时可关）" ON)
if(ADOCAO_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
