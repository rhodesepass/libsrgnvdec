# libFuzzer target。见 fuzz/README.md。
#
# 不链 libsrgnvdec：sanitizer + coverage 插桩必须编进被测代码本身，所以每个
# target 直接列源文件。h264 编两份，两套 uapi 的控制填充路径都要被喂到 ——
# 5.4 那份自带 uapi 副本，host 上照样编得过；stable 那份要 host kernel
# headers >= 5.11。
#
# uapi 宏在这里逐 target 显式给：主库那个 PUBLIC 定义是按构建配置定的单一值，
# 而 fuzz 要在一次构建里同时覆盖两条路径。

set(FUZZ_FLAGS
  -fsanitize=fuzzer,address,undefined
  -fno-sanitize-recover=undefined
  -g -O1)

function(add_srgnvdec_fuzzer name prestable)
  cmake_parse_arguments(F "" "" "SOURCES" ${ARGN})
  add_executable(${name} ${F_SOURCES})
  target_include_directories(${name} PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/include/srgnvdec   # 源文件平铺引用
    ${CMAKE_SOURCE_DIR}/src)
  target_compile_options(${name} PRIVATE ${FUZZ_FLAGS})
  target_link_options(${name} PRIVATE ${FUZZ_FLAGS})
  target_compile_definitions(${name} PRIVATE
    SRGNVDEC_UAPI_PRESTABLE=${prestable}
    SRGNVDEC_VERSION_STR="fuzz")
endfunction()

set(H264_SRCS
  ${CMAKE_CURRENT_SOURCE_DIR}/fuzz_h264.c
  ${CMAKE_SOURCE_DIR}/src/h264_parser.c
  ${CMAKE_SOURCE_DIR}/src/nalu.c
  ${CMAKE_SOURCE_DIR}/src/bitreader.c)

# 裸码流: nalu 切分 + SPS/PPS/slice 解析 + 控制填充
add_srgnvdec_fuzzer(fuzz_h264 0
  SOURCES ${H264_SRCS} ${CMAKE_SOURCE_DIR}/src/h264_ctrls_stable.c)
add_srgnvdec_fuzzer(fuzz_h264_f1c 1
  SOURCES ${H264_SRCS} ${CMAKE_SOURCE_DIR}/src/h264_ctrls_54.c)

# HEVC: hvcC/参数集/切片头 + RPS 展开 + DPB + 控制填充。
# 只有 stable uapi 一份实现(5.4 没有 HEVC stateless)，要求 host 内核头够新。
add_srgnvdec_fuzzer(fuzz_h265 0
  SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/fuzz_h265.c
          ${CMAKE_SOURCE_DIR}/src/hevc_parser.c
          ${CMAKE_SOURCE_DIR}/src/hevc_dpb.c
          ${CMAKE_SOURCE_DIR}/src/hevc_ctrls_stable.c
          ${CMAKE_SOURCE_DIR}/src/nalu.c
          ${CMAKE_SOURCE_DIR}/src/bitreader.c)
target_compile_definitions(fuzz_h265 PRIVATE SRGNVDEC_HAVE_H265=1)

# ISO-BMFF 解封装: box 遍历 + stsz/stco/stsc 采样表
add_srgnvdec_fuzzer(fuzz_mp4 0
  SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/fuzz_mp4_demux.c
          ${CMAKE_SOURCE_DIR}/src/mp4_demux.c)
