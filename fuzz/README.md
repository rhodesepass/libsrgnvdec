# srgnvdec 解析器 Fuzzing

对设备上处理**外部不可信素材**的解析器做 fuzz。这些代码全部与硬件无关(只吃字节),
所以直接在 host 上用 clang libFuzzer + ASan + UBSan 编译运行,不需要交叉工具链或上板。

## 目标

| target | 被测代码 | 覆盖的攻击面 |
|---|---|---|
| `fuzz_mp4` | `src/mp4_demux.c` | ISO-BMFF box 遍历、stsz/stco/stsc 采样表 —— 加载的 mp4 文件 |
| `fuzz_h264` | `src/{nalu,bitreader,h264_parser}.c` + `h264_ctrls_stable.c` |
| `fuzz_h264_f1c` | 同上, 但 `h264_ctrls_54.c` | NAL 切分、Exp-Golomb 位流、SPS/PPS/slice 头、控制填充 —— mp4 里的码流 |
| `fuzz_h265` | `src/{nalu,bitreader,hevc_parser,hevc_dpb}.c` + `hevc_ctrls_stable.c` | hvcC、VPS/SPS/PPS、slice 头 + RPS 展开、DPB 槽位/重排、控制填充 —— 同上 |

h264 编两份: 控制填充按 uapi 分两套布局(见 `include/srgnvdec/h264_ctrls.h`), 两条产线的
填充逻辑都要被喂到。5.4 那份自带 uapi 副本, host 上照样编得过; stable 那份要 host 的
kernel headers >= 5.11。

## 用法

```bash
CC=clang cmake -S . -B build-fuzz -DSRGNVDEC_BUILD_FUZZ=ON -DSRGNVDEC_BUILD_TOOLS=OFF
cmake --build build-fuzz -j

export VDEC_FUZZ_BIN_DIR=$PWD/build-fuzz/fuzz   # run.sh 默认找 build/fuzz
fuzz/seed_corpus.sh        # 生成起始种子(语料空时 run.sh 也会自动调)
fuzz/run.sh h264 300       # 跑某个 target N 秒(默认 300)
fuzz/run.sh h264_f1c
fuzz/run.sh h265
fuzz/run.sh mp4

# 复现单个崩溃样本:
build-fuzz/fuzz/fuzz_h264 fuzz/findings/h264_crash-xxxx
# 或已入库的回归样本:
build-fuzz/fuzz/fuzz_h264 fuzz/regressions/h264_nalu_intoverflow.bin
```

崩溃/超时/OOM 样本落在 `fuzz/findings/<target>_` 前缀下。工作语料在 `fuzz/corpus_*/`(gitignore,不入库)。

### 语料要不要入库?

| 内容 | 入库? | 原因 |
|---|---|---|
| `seed_corpus.sh` 生成的命名种子 | 否(脚本可再生成) | 几十个小文件,脚本可复现 |
| `corpus_*` 变异长大后的 hash 样本 | **否** | 易到几十 MB / 上万文件,跑 fuzzer 会再长出来 |
| `regressions/` 崩溃复现样本 | **是** | 保证修复不被回归;体积可忽略 |

需要把某次长跑的覆盖率固化时,用 merge 精简后再自行决定是否归档,不要整包 commit:

```bash
mkdir -p fuzz/corpus_h264_min
build-fuzz/fuzz/fuzz_h264 -merge=1 fuzz/corpus_h264_min fuzz/corpus_h264
```

(整机随机按键的 monkey test 打的是 app 的状态机, 不随本包走, 留在 drm_app_neo。)

## 备注

- 崩溃归类:`crash-`=ASan/UBSan,`timeout-`=死循环(单次执行 >8s),`oom-`=内存超限(>512MB)。
- `-rss_limit_mb=512` 是 host 侧上限;设备实际只有 64MB,任何触到 host 上限的输入在设备上更早死。
- 后续可加的 target:`vdec_v4l2` 的 buffer 状态机(需要 v4l2 桩)、H.265 parser(加进来之后)。
