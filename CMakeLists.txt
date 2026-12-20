cmake_minimum_required(VERSION 3.13)
project(srgnvdec VERSION 0.3.0 LANGUAGES C)

include(GNUInstallDirs)

# 包内源文件平铺引用头文件(靠下面的私有 include 目录)、uapi 宏又只从 CMake 传入，
# 没有这张表 clangd 会在每个 #include 上报 file not found。只在顶层构建时开，
# 免得被 add_subdirectory 引入时改动上层项目的生成设置。
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
endif()

# ---------------------------------------------------------------------------
# 选项
# ---------------------------------------------------------------------------
#
# uapi 版本只能编译期定：两代 stateless H.264 的控制结构体布局不同，等同于用
# #ifdef 选一套寄存器布局。按 uapi 命名而不是按板子，将来第三块板用 5.4 uapi
# 时不必改包。
set(SRGNVDEC_UAPI "stable" CACHE STRING "stateless H.264 uapi: prestable(5.4) | stable(5.11+)")
set_property(CACHE SRGNVDEC_UAPI PROPERTY STRINGS prestable stable)

option(SRGNVDEC_WITH_MP4    "编入 ISO-BMFF(mp4) 解封装" ON)
option(SRGNVDEC_WITH_H265   "编入 H.265/HEVC 解码" OFF)
option(SRGNVDEC_WITH_PP     "编入旋转后处理(F1C=cedrus-rotate/VE, D1=sun8i-rotate/G2D)" OFF)
option(SRGNVDEC_WITH_AAC    "编入 FAAD2 AAC-LC 解码及 tinyalsa 输出" OFF)
option(SRGNVDEC_BUILD_TESTS "编入宿主机时间戳/播放回归测试" OFF)
option(SRGNVDEC_BUILD_TOOLS "编 srgnvdec_play 最小播放程序" ON)
option(SRGNVDEC_BUILD_FUZZ  "编 libFuzzer target(需要 clang)" OFF)

if(SRGNVDEC_UAPI STREQUAL "prestable")
  set(SRGNVDEC_UAPI_PRESTABLE 1)
elseif(SRGNVDEC_UAPI STREQUAL "stable")
  set(SRGNVDEC_UAPI_PRESTABLE 0)
else()
  message(FATAL_ERROR "SRGNVDEC_UAPI must be prestable or stable (got '${SRGNVDEC_UAPI}')")
endif()

message(STATUS "srgnvdec ${PROJECT_VERSION}: uapi=${SRGNVDEC_UAPI} "
               "mp4=${SRGNVDEC_WITH_MP4} pp=${SRGNVDEC_WITH_PP} h265=${SRGNVDEC_WITH_H265}")

# ---------------------------------------------------------------------------
# 库
# ---------------------------------------------------------------------------
set(SRGNVDEC_SOURCES
  src/version.c
  src/bitreader.c
  src/nalu.c
  src/h264_parser.c
  src/h264_dpb.c
  src/h264_codec.c
  src/vdec_v4l2.c
  src/vdec_pp.c
)
set(SRGNVDEC_PUBLIC_HEADERS
  include/srgnvdec/vdec.h
  include/srgnvdec/vdec_codec.h
  include/srgnvdec/h264_ctrls.h
  include/srgnvdec/h264_parser.h
  include/srgnvdec/h264_dpb.h
  include/srgnvdec/vdec_v4l2.h
  include/srgnvdec/vdec_pp.h       # 借帧模型;vdec_v4l2.h 内嵌 struct vdec_pp
  include/srgnvdec/rot_v4l2.h      # 被 vdec_pp.h 引用(struct rot_ctx)
  include/srgnvdec/nalu.h          # 被 h264_parser.h 引用
)

# uapi 分支：控制集的填充/提交是两份实现，各自定义 srgnvdec_lib_uapi_prestable
if(SRGNVDEC_UAPI_PRESTABLE)
  list(APPEND SRGNVDEC_SOURCES src/h264_ctrls_54.c)
  # 5.4 的 pre-stable 结构体内核从未导出，包里自带副本
  list(APPEND SRGNVDEC_PUBLIC_HEADERS include/srgnvdec/h264-ctrls-5.4.h)
endif()
if(NOT SRGNVDEC_UAPI_PRESTABLE)
  list(APPEND SRGNVDEC_SOURCES src/h264_ctrls_stable.c)
endif()

if(SRGNVDEC_WITH_MP4)
  list(APPEND SRGNVDEC_SOURCES src/mp4_demux.c src/stream.c src/playback.c src/startup_prefetch.c)
  list(APPEND SRGNVDEC_PUBLIC_HEADERS include/srgnvdec/mp4_demux.h
                                      include/srgnvdec/stream.h
                                      include/srgnvdec/playback.h)
  set(SRGNVDEC_HAVE_MP4 1)
else()
  set(SRGNVDEC_HAVE_MP4 0)
endif()
if(SRGNVDEC_WITH_AAC)
  if(NOT SRGNVDEC_WITH_MP4 OR SRGNVDEC_UAPI_PRESTABLE)
    message(FATAL_ERROR "AAC 播放需要 MP4=ON 和 stable uapi；F1C 不启用音频")
  endif()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(FAAD2 REQUIRED IMPORTED_TARGET faad2)
  pkg_check_modules(TINYALSA REQUIRED IMPORTED_TARGET tinyalsa>=2.0.0)
  list(APPEND SRGNVDEC_SOURCES src/audio.c)
  set(SRGNVDEC_HAVE_AAC 1)
  set(SRGNVDEC_PC_REQUIRES "faad2 tinyalsa >= 2.0.0")
else()
  set(SRGNVDEC_HAVE_AAC 0)
endif()
if(SRGNVDEC_WITH_MP4)
  set(THREADS_PREFER_PTHREAD_FLAG ON)
  find_package(Threads REQUIRED)
  set(SRGNVDEC_PC_LIBS "-pthread")
endif()
if(SRGNVDEC_WITH_PP)
  list(APPEND SRGNVDEC_SOURCES src/rot_v4l2.c)
  set(SRGNVDEC_HAVE_PP 1)
else()
  set(SRGNVDEC_HAVE_PP 0)
endif()

# H.265 只有 stable uapi 一份实现：5.4 那代内核根本没有 HEVC stateless 控制
if(SRGNVDEC_WITH_H265 AND SRGNVDEC_UAPI_PRESTABLE)
  message(FATAL_ERROR "SRGNVDEC_WITH_H265 需要 SRGNVDEC_UAPI=stable")
endif()
if(SRGNVDEC_WITH_H265)
  set(SRGNVDEC_HAVE_H265 1)
  list(APPEND SRGNVDEC_SOURCES src/hevc_parser.c src/hevc_dpb.c
                              src/hevc_ctrls_stable.c src/hevc_codec.c)
  list(APPEND SRGNVDEC_PUBLIC_HEADERS include/srgnvdec/hevc_parser.h
                                      include/srgnvdec/hevc_dpb.h
                                      include/srgnvdec/hevc_ctrls.h)
else()
  set(SRGNVDEC_HAVE_H265 0)
endif()

add_library(srgnvdec ${SRGNVDEC_SOURCES})
add_library(srgnvdec::srgnvdec ALIAS srgnvdec)
if(SRGNVDEC_WITH_MP4)
  target_link_libraries(srgnvdec PRIVATE Threads::Threads)
endif()
if(SRGNVDEC_WITH_AAC)
  target_link_libraries(srgnvdec PRIVATE PkgConfig::FAAD2 PkgConfig::TINYALSA m)
  string(APPEND SRGNVDEC_PC_LIBS " -lm")
endif()

# PUBLIC：调用方的 #if 必须和库看到同一个值，否则 struct vdec_h264_ctrls 布局
# 对不上而编译器不会吭声(vdec.h 的 srgnvdec_abi_ok() 是最后一道运行时对账)。
# HAVE_MP4/HAVE_PP 让调用方能在编译期知道那两块编进来没有，而不是等链接报
# undefined reference。
target_compile_definitions(srgnvdec
  PUBLIC
    SRGNVDEC_UAPI_PRESTABLE=${SRGNVDEC_UAPI_PRESTABLE}
    SRGNVDEC_HAVE_MP4=${SRGNVDEC_HAVE_MP4}
    SRGNVDEC_HAVE_PP=${SRGNVDEC_HAVE_PP}
    SRGNVDEC_HAVE_H265=${SRGNVDEC_HAVE_H265}
    SRGNVDEC_HAVE_AAC=${SRGNVDEC_HAVE_AAC}
)

# 版本号只有 version.c 需要，不必进调用方的 -D
set_source_files_properties(src/version.c PROPERTIES
  COMPILE_DEFINITIONS SRGNVDEC_VERSION_STR="${PROJECT_VERSION}")

target_include_directories(srgnvdec
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE
    # 内部源文件平铺引用("h264_parser.h")，保持原样搬运不改 include 行
    ${CMAKE_CURRENT_SOURCE_DIR}/include/srgnvdec
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# 移植自 v4l2-request-test 的代码过不了 -Wpedantic，与上游保持 -Wall -Wextra。
# -Wundef 是这个包的刚需：uapi 分支全靠 #if <宏>，宏名一旦拼错就静默当 0 走
# 另一条布局，头文件里的 #error 守卫只认得对的名字、抓不到拼错的。
target_compile_options(srgnvdec PRIVATE -Wall -Wextra -Wundef)
set_target_properties(srgnvdec PROPERTIES
  C_STANDARD 11
  VERSION ${PROJECT_VERSION}
  SOVERSION 1
  POSITION_INDEPENDENT_CODE ON
)

# ---------------------------------------------------------------------------
# 安装
# ---------------------------------------------------------------------------
install(TARGETS srgnvdec EXPORT srgnvdecTargets
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(FILES ${SRGNVDEC_PUBLIC_HEADERS}
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/srgnvdec)

install(EXPORT srgnvdecTargets
  FILE srgnvdecTargets.cmake
  NAMESPACE srgnvdec::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/srgnvdec)

include(CMakePackageConfigHelpers)
write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/srgnvdecConfigVersion.cmake
  VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
configure_package_config_file(
  cmake/srgnvdecConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/srgnvdecConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/srgnvdec)
install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/srgnvdecConfig.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/srgnvdecConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/srgnvdec)

configure_file(cmake/srgnvdec.pc.in ${CMAKE_CURRENT_BINARY_DIR}/srgnvdec.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/srgnvdec.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

# ---------------------------------------------------------------------------
# 最小播放程序
# ---------------------------------------------------------------------------
if(SRGNVDEC_BUILD_TOOLS)
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(LIBDRM libdrm)
  endif()

  add_executable(srgnvdec_play tools/srgnvdec_play.c)
  # SRGNVDEC_UAPI_PRESTABLE 由 target 的 PUBLIC 定义带过来
  target_link_libraries(srgnvdec_play PRIVATE srgnvdec)
  target_compile_options(srgnvdec_play PRIVATE -Wall -Wextra -Wundef)

  if(LIBDRM_FOUND)
    target_include_directories(srgnvdec_play PRIVATE ${LIBDRM_INCLUDE_DIRS})
    target_link_libraries(srgnvdec_play PRIVATE ${LIBDRM_LIBRARIES})
  else()
    # 没有 libdrm 就只编宿主机模式(解析 + DPB 重排仿真，不碰硬件)
    target_compile_definitions(srgnvdec_play PRIVATE SRGNVDEC_PLAY_HOST_ONLY=1)
    message(STATUS "libdrm 未找到 — srgnvdec_play 只编宿主机模式(-H)")
  endif()

  install(TARGETS srgnvdec_play RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

if(SRGNVDEC_BUILD_TESTS)
  if(NOT SRGNVDEC_WITH_MP4)
    message(FATAL_ERROR "tests require MP4")
  endif()
  enable_testing()
  add_executable(test_playback tests/test_playback.c)
  target_compile_options(test_playback PRIVATE -UNDEBUG)
  target_link_libraries(test_playback PRIVATE srgnvdec Threads::Threads)
  target_include_directories(test_playback PRIVATE src)
  add_test(NAME playback COMMAND test_playback)
  add_executable(test_startup_order tests/test_startup_order.c)
  target_compile_options(test_startup_order PRIVATE -UNDEBUG)
  target_link_libraries(test_startup_order PRIVATE srgnvdec)
  add_test(NAME startup_order COMMAND test_startup_order)
  add_executable(test_d1s_caps tests/test_d1s_caps.c)
  target_compile_options(test_d1s_caps PRIVATE -UNDEBUG)
  target_link_libraries(test_d1s_caps PRIVATE srgnvdec)
  add_test(NAME d1s_caps COMMAND test_d1s_caps)
  if(NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(test_startup_prefetch tests/test_startup_prefetch.c src/startup_prefetch.c)
    target_include_directories(test_startup_prefetch PRIVATE src include/srgnvdec)
    # The host fixture wraps the native pread/fstatfs symbols, not their libc aliases.
    target_compile_options(test_startup_prefetch PRIVATE -UNDEBUG -U_FORTIFY_SOURCE -U_FILE_OFFSET_BITS)
    target_link_options(test_startup_prefetch PRIVATE
                        -Wl,--wrap=fstatfs,--wrap=statx,--wrap=pread)
    target_link_libraries(test_startup_prefetch PRIVATE Threads::Threads)
    add_test(NAME startup_prefetch COMMAND test_startup_prefetch)

    add_executable(test_mp4_cache_evict tests/test_mp4_cache_evict.c src/mp4_demux.c)
    target_include_directories(test_mp4_cache_evict PRIVATE src include/srgnvdec)
    target_compile_options(test_mp4_cache_evict PRIVATE -UNDEBUG -U_FORTIFY_SOURCE -U_FILE_OFFSET_BITS)
    target_link_options(test_mp4_cache_evict PRIVATE -Wl,--wrap=posix_fadvise)
    add_test(NAME mp4_cache_evict COMMAND test_mp4_cache_evict)
  endif()
  find_package(Python3 COMPONENTS Interpreter QUIET)
  find_program(FFMPEG_EXECUTABLE ffmpeg)
  find_program(FFPROBE_EXECUTABLE ffprobe)
  if(Python3_FOUND AND FFMPEG_EXECUTABLE AND NOT CMAKE_CROSSCOMPILING)
    add_library(slice_probe MODULE tests/slice_probe.c)
    target_link_libraries(slice_probe PRIVATE srgnvdec)
    set(slice_codecs h264)
    if(SRGNVDEC_WITH_H265)
      list(APPEND slice_codecs hevc)
    endif()
    foreach(codec IN LISTS slice_codecs)
      add_test(NAME slice_framing_${codec} COMMAND ${Python3_EXECUTABLE}
               ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_slice_framing.py
               ${FFMPEG_EXECUTABLE} $<TARGET_FILE:slice_probe> ${codec})
      set_tests_properties(slice_framing_${codec} PROPERTIES SKIP_RETURN_CODE 77)
    endforeach()
  endif()
  if(Python3_FOUND AND FFMPEG_EXECUTABLE AND FFPROBE_EXECUTABLE AND NOT CMAKE_CROSSCOMPILING)
    add_test(NAME demux_timing COMMAND ${Python3_EXECUTABLE}
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_demux_timing.py)
  endif()
endif()

# ---------------------------------------------------------------------------
# Fuzz target
# ---------------------------------------------------------------------------
# 被测代码只吃字节、与硬件无关，纯 host 编译。每个 target 单独编译源文件而不是
# 链 libsrgnvdec —— sanitizer/coverage 插桩必须编进被测代码本身。
if(SRGNVDEC_BUILD_FUZZ)
  if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "SRGNVDEC_BUILD_FUZZ 需要 clang (当前: ${CMAKE_C_COMPILER_ID})")
  endif()
  add_subdirectory(fuzz)
endif()
