#!/usr/bin/env bash
#
# 跑一个 fuzz target。崩溃/超时/OOM 样本落在 fuzz/findings/<target>_ 前缀下,
# 用 fuzz/<target> <样本文件> 可单独复现。
#
# 用法:
#   fuzz/run.sh h264 [秒数]      默认 300 (stable uapi 填充路径, D1s)
#   fuzz/run.sh h264_f1c [秒数]  同上, 5.4 pre-stable 填充路径 (F1C)
#   fuzz/run.sh h265 [秒数]      HEVC 解析/RPS/DPB/填充 (仅 stable uapi)
#   fuzz/run.sh mp4  [秒数]
#
# 复现单个样本:  fuzz/fuzz_h264 fuzz/findings/h264_crash-xxxx
#
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# fuzz 二进制由 CMake 产出(VDEC_BUILD_FUZZ=ON), 默认找 <包根>/build/fuzz
BIN_DIR="${VDEC_FUZZ_BIN_DIR:-$(dirname "$HERE")/build/fuzz}"
T="${1:?用法: run.sh <h264|h264_f1c|h265|mp4> [秒数]}"
SECS="${2:-300}"

case "$T" in
  h264)     BIN="$BIN_DIR/fuzz_h264";     CORP="$HERE/corpus_h264";     MAXLEN=4096   ;;
  # 同一份语料喂两套 uapi 的填充路径(见 build.sh)
  h264_f1c) BIN="$BIN_DIR/fuzz_h264_f1c"; CORP="$HERE/corpus_h264";     MAXLEN=4096   ;;
  h265)     BIN="$BIN_DIR/fuzz_h265";     CORP="$HERE/corpus_h265";     MAXLEN=8192   ;;
  mp4)      BIN="$BIN_DIR/fuzz_mp4";      CORP="$HERE/corpus_mp4";      MAXLEN=131072 ;;
  *) echo "未知 target: $T"; exit 1 ;;
esac
[ -x "$BIN" ] || { echo "找不到 $BIN — 先用 -DVDEC_BUILD_FUZZ=ON 构建(或设 VDEC_FUZZ_BIN_DIR)"; exit 1; }

mkdir -p "$HERE/findings"

# 语料目录为空时自动生成起始种子(完整变异语料不入库, 见 seed_corpus.sh)。
if [ ! -d "$CORP" ] || [ -z "$(ls -A "$CORP" 2>/dev/null)" ]; then
  echo "[*] corpus 为空, 运行 seed_corpus.sh $T"
  "$HERE/seed_corpus.sh" "$T"
fi

# -timeout: 单次执行超过即判超时(抓死循环); -rss_limit_mb: 抓内存爆炸。
# 设备只有 64MB, 这里给 512MB 作 host 侧上限, 触到即视为内存 DoS。
exec timeout "$SECS" "$BIN" \
    -max_len="$MAXLEN" -timeout=8 -rss_limit_mb=512 \
    -artifact_prefix="$HERE/findings/${T}_" \
    "$CORP"
