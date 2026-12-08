#!/usr/bin/env bash
#
# 生成 fuzz 起始种子语料(小、可读、覆盖校验分支)。
#
# 完整变异语料(corpus_* 里那几千个 hash 文件)不必入库 —— 跑 fuzzer 会自己长出来。
# 入库的是: 本脚本 + regressions/(崩溃复现样本)。
#
# 用法:
#   fuzz/seed_corpus.sh              # 往 corpus_* 写入命名种子(不删已有变异样本)
#   fuzz/seed_corpus.sh --reset      # 清空 corpus_* 后只留种子(丢掉本地变异语料)
#   fuzz/seed_corpus.sh h264         # 只生成某个 target
#
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$HERE")"
RESET=0
ONLY=""

for arg in "$@"; do
  case "$arg" in
    --reset) RESET=1 ;;
    h264|h265|mp4) ONLY="$arg" ;;
    -h|--help) sed -n '2,14p' "$0"; exit 0 ;;
    *) echo "未知参数: $arg"; exit 1 ;;
  esac
done

want() { [ -z "$ONLY" ] || [ "$ONLY" = "$1" ]; }

write_file() {
  # write_file <path> <contents via stdin>
  local path="$1"
  mkdir -p "$(dirname "$path")"
  cat >"$path"
}


# ---------------------------------------------------------------------------
# mp4: 最小合法壳 + 畸形 box(对准 stsz/stco/size 溢出类路径)
# ---------------------------------------------------------------------------
seed_mp4() {
  local d="$HERE/corpus_mp4"
  [ "$RESET" = 1 ] && rm -rf "$d"
  mkdir -p "$d"

  python3 - <<'PY' "$d"
import struct, sys
from pathlib import Path
d = Path(sys.argv[1])

def box(typ: bytes, payload: bytes) -> bytes:
    assert len(typ) == 4
    return struct.pack(">I", 8 + len(payload)) + typ + payload

def ftyp() -> bytes:
    # major=isom, minor=0, compat=isom/iso2/mp41
    return box(b"ftyp", b"isom" + struct.pack(">I", 0) + b"isomiso2mp41")

# 最小: 只有 ftyp
(d / "00_ftyp_only.mp4").write_bytes(ftyp())

# ftyp + 空 mdat
(d / "01_ftyp_mdat.mp4").write_bytes(ftyp() + box(b"mdat", b"\x00" * 16))

# 巨 size 字段(触发 box 迭代指针算术溢出类路径; 已修)
(d / "02_huge_size.mp4").write_bytes(ftyp() + struct.pack(">I", 0xFFFFFFFF) + b"mdat" + b"\x00" * 8)

# size=1 的 64-bit largesize 声明但数据不够
(d / "03_largesize_trunc.mp4").write_bytes(
    ftyp() + struct.pack(">I", 1) + b"mdat" + struct.pack(">Q", 1 << 40))

# size=0 (至 EOF)
(d / "04_size_zero.mp4").write_bytes(ftyp() + struct.pack(">I", 0) + b"mdat" + b"ABCD")

# 畸形 stsz: sample_count 巨大
stsz = struct.pack(">I", 0) + struct.pack(">I", 0) + struct.pack(">I", 0x0FFFFFFF)  # ver/flags, default, count
(d / "05_stsz_huge_count.mp4").write_bytes(ftyp() + box(b"stsz", stsz))

# 畸形 stco: entry_count 巨大
stco = struct.pack(">I", 0) + struct.pack(">I", 0xFFFFFFFF)
(d / "06_stco_huge_count.mp4").write_bytes(ftyp() + box(b"stco", stco))

# 嵌套 moov/trak/mdia/minf/stbl 空壳
stbl = box(b"stbl", box(b"stsd", struct.pack(">I", 0) + struct.pack(">I", 0))
                 + box(b"stts", struct.pack(">I", 0) + struct.pack(">I", 0))
                 + box(b"stsc", struct.pack(">I", 0) + struct.pack(">I", 0))
                 + box(b"stsz", struct.pack(">I", 0) + struct.pack(">I", 0) + struct.pack(">I", 0))
                 + box(b"stco", struct.pack(">I", 0) + struct.pack(">I", 0)))
minf = box(b"minf", box(b"vmhd", struct.pack(">I", 0) + struct.pack(">HH", 0, 0) + struct.pack(">I", 0))
                 + box(b"dinf", b"") + stbl)
mdia = box(b"mdia", box(b"mdhd", b"\x00" * 24) + box(b"hdlr", b"\x00" * 8 + b"vide" + b"\x00" * 12)
                 + minf)
trak = box(b"trak", box(b"tkhd", b"\x00" * 84) + mdia)
moov = box(b"moov", box(b"mvhd", b"\x00" * 100) + trak)
(d / "07_empty_moov.mp4").write_bytes(ftyp() + moov)

# 截断
(d / "08_trunc_header.mp4").write_bytes(b"\x00\x00\x00\x20ft")
(d / "09_all_ff.bin").write_bytes(b"\xff" * 64)
PY

  # 可选: 从仓库素材截一小段真实 mp4(有 ffmpeg 才做)
  local src="$ROOT/assets/fallback/loop_1.mp4"
  if [ -f "$src" ] && command -v ffmpeg >/dev/null 2>&1; then
    ffmpeg -y -loglevel error -i "$src" -t 0.1 -c copy -an "$d/90_loop_snip.mp4" || true
  elif [ -f "$HERE/corpus_mp4/loop_short.mp4" ]; then
    : # 已有
  fi
  # 若已有命名短样本则保留
  if [ -f "$ROOT/assets/fallback/loop_1.mp4" ] && [ ! -f "$d/90_loop_snip.mp4" ]; then
    # 无 ffmpeg 时只拷文件头, 足够让 demuxer 走进真实路径
    head -c 32768 "$ROOT/assets/fallback/loop_1.mp4" >"$d/90_loop_head.mp4"
  fi

  echo "[+] mp4 seeds -> $d ($(ls -1 "$d" | wc -l) files)"
}

# ---------------------------------------------------------------------------
# h264: 裸 NAL / 长度前缀 / 已知崩溃形状(回归已另存 regressions/)
# ---------------------------------------------------------------------------
seed_h264() {
  local d="$HERE/corpus_h264"
  [ "$RESET" = 1 ] && rm -rf "$d"
  mkdir -p "$d"

  python3 - <<'PY' "$d"
import struct, sys
from pathlib import Path
d = Path(sys.argv[1])

# 空 / 极短
(d / "00_empty").write_bytes(b"")
(d / "01_one_byte").write_bytes(b"\x00")
(d / "02_ff8").write_bytes(b"\xff" * 8)          # 曾触发 nalu 整数溢出

# Annex-B start codes
(d / "10_annexb_zeros").write_bytes(b"\x00\x00\x00\x01\x00")
(d / "11_annexb_sps_like").write_bytes(
    b"\x00\x00\x00\x01\x67" + bytes([0x42, 0x00, 0x0a, 0xf8, 0x41, 0xa2])
    + b"\x00\x00\x00\x01\x68" + bytes([0xce, 0x3c, 0x80])
    + b"\x00\x00\x00\x01\x65" + b"\x88" * 32)

# AVCC 长度前缀: 4 字节大端长度 + NAL
def avcc(nal: bytes) -> bytes:
    return struct.pack(">I", len(nal)) + nal

(d / "20_avcc_tiny").write_bytes(avcc(b"\x67\x42\x00\x0a") + avcc(b"\x65\x00"))
(d / "21_avcc_len_overflow").write_bytes(b"\xff\xff\xff\xff" + b"\x65\x00")
(d / "22_avcc_len_too_big").write_bytes(struct.pack(">I", 0x100000) + b"\x65" + b"\x00" * 8)

# 截断码流(触发 bitreader 耗尽脏状态)
(d / "30_trunc_expgolomb").write_bytes(b"\x00\x00\x00\x01\x67\xff")

# 随机垃圾让 mutator 有材料
(d / "40_noise").write_bytes(bytes(range(256)))
PY

  # 从真实 mp4 抽 annex-B(可选)
  local src="$ROOT/assets/fallback/loop_1.mp4"
  if [ -f "$src" ] && command -v ffmpeg >/dev/null 2>&1; then
    ffmpeg -y -loglevel error -i "$src" -t 0.1 -c:v copy -bsf:v h264_mp4toannexb \
      -an -f h264 "$d/90_loop_snip.h264" || true
  fi

  # 把 regressions 也放进语料, 保证每次 fuzz 都覆盖已修路径
  if [ -d "$HERE/regressions" ]; then
    for f in "$HERE/regressions"/h264_*.bin; do
      [ -f "$f" ] || continue
      cp -f "$f" "$d/99_$(basename "$f")"
    done
  fi

  echo "[+] h264 seeds -> $d ($(ls -1 "$d" | wc -l) files)"
}

# ---------------------------------------------------------------------------
# h265: 输入约定见 fuzz_h265.c —— 首字节低 2 位是 len_size, 其余为 NAL 序列
# ---------------------------------------------------------------------------
seed_h265() {
  local d="$HERE/corpus_h265"
  [ "$RESET" = 1 ] && rm -rf "$d"
  mkdir -p "$d"

  python3 - <<'PY' "$d"
import struct, sys
from pathlib import Path
d = Path(sys.argv[1])

# HEVC NAL 头 2 字节: type 在首字节 bit6..1。VPS=32→0x40, SPS=33→0x42,
# PPS=34→0x44, IDR_W_RADL=19→0x26, TRAIL_R=1→0x02。第二字节 0x01 (tid+1=1)。
def nal(t: int, payload: bytes) -> bytes:
    return bytes([t << 1, 0x01]) + payload

def lp4(n: bytes) -> bytes:
    return struct.pack(">I", len(n)) + n

(d / "00_empty").write_bytes(b"")
(d / "01_one_byte").write_bytes(b"\x03")
(d / "02_ff8").write_bytes(b"\x03" + b"\xff" * 8)

# len_size=4, 参数集壳 + 截断 IDR(真值不必合法, 关键是走进各解析函数)
(d / "10_paramsets_trunc_idr").write_bytes(
    b"\x03" + lp4(nal(32, b"\x0c\x01\xff\xff\x01\x60\x00\x00\x03\x00\x90"))
            + lp4(nal(33, b"\x01\x60\x00\x00\x03\x00\x90\x00\x00\x03\x00\x00"
                          b"\x03\x00\x5a\xa0\x02\xd0\x80\x10\x5e\x5a\xee\x4c"))
            + lp4(nal(34, b"\xc1\x62\x4e\x08"))
            + lp4(nal(19, b"\xaf\x0c" + b"\x88" * 16)))

# 长度字段溢出/超长
(d / "11_len_overflow").write_bytes(b"\x03\xff\xff\xff\xff\x26\x01\x00")
(d / "12_trunc_expgolomb").write_bytes(b"\x03" + lp4(nal(33, b"\xff")))

(d / "40_noise").write_bytes(bytes(range(256)))
PY

  # 真实素材: annex-b → len4 前缀, 截前 64KB(有 ffmpeg + 素材才做)
  local src="${SRGNVDEC_H265_SAMPLE:-$HOME/epass/265.mp4}"
  if [ -f "$src" ] && command -v ffmpeg >/dev/null 2>&1; then
    ffmpeg -y -loglevel error -i "$src" -t 0.2 -c:v copy -bsf:v hevc_mp4toannexb \
      -an -f hevc /tmp/srgnvdec_seed.h265 || true
    python3 - <<'PY' "$d"
import struct, sys
from pathlib import Path
d = Path(sys.argv[1])
try:
    raw = Path("/tmp/srgnvdec_seed.h265").read_bytes()[:65536]
except OSError:
    sys.exit(0)
# annex-b → [len4][NAL]，尾部截断的 NAL 也保留(截断本身就是好种子)
out, i, starts = b"\x03", 0, []
while True:
    j = raw.find(b"\x00\x00\x01", i)
    if j < 0:
        break
    starts.append(j + 3)
    i = j + 3
for k, s in enumerate(starts):
    e = (starts[k + 1] - 3) if k + 1 < len(starts) else len(raw)
    while e > s and raw[e - 1] == 0:
        e -= 1
    out += struct.pack(">I", e - s) + raw[s:e]
(d / "90_real_snip").write_bytes(out)
PY
    rm -f /tmp/srgnvdec_seed.h265
  fi

  if [ -d "$HERE/regressions" ]; then
    for f in "$HERE/regressions"/h265_*.bin; do
      [ -f "$f" ] || continue
      cp -f "$f" "$d/99_$(basename "$f")"
    done
  fi

  echo "[+] h265 seeds -> $d ($(ls -1 "$d" | wc -l) files)"
}

want mp4      && seed_mp4
want h264     && seed_h264
want h265     && seed_h265

echo "[+] done. 接着: cmake -DVDEC_BUILD_FUZZ=ON ... && fuzz/run.sh <target>"
echo "    提示: 长跑后可用 merge 精简语料(不必整包入库):"
echo "      ./fuzz_h264 -merge=1 fuzz/corpus_h264_min fuzz/corpus_h264"
