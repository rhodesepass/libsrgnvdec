#!/bin/sh
set -eu

src=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

faad_cflags=${FAAD_CFLAGS:-$(pkg-config --cflags faad2)}
faad_libs=${FAAD_LIBS:-$(pkg-config --libs faad2)}
tinyalsa_cflags=${TINYALSA_CFLAGS:-$(pkg-config --cflags tinyalsa)}
sanitizers=${SANITIZERS:--fsanitize=address,undefined}

# PCM functions come from the test; compressed AAC is decoded by real FAAD2.
${CC:-cc} -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -Werror -g \
    $sanitizers $faad_cflags $tinyalsa_cflags \
    -I"$src/src" -I"$src/include" -I"$src/include/srgnvdec" \
    "$src/tests/audio_test.c" "$src/src/audio.c" "$src/src/mp4_demux.c" \
    $faad_libs -lpthread -o "$tmp/audio_test"

ffmpeg -hide_banner -loglevel error -y -f lavfi \
    -i sine=frequency=997:sample_rate=48000:duration=1 \
    -c:a aac -b:a 96k "$tmp/mono.m4a"
ffmpeg -hide_banner -loglevel error -y -f lavfi \
    -i sine=frequency=997:sample_rate=44100:duration=1 \
    -ac 2 -c:a aac -b:a 128k "$tmp/stereo.m4a"
ffmpeg -hide_banner -loglevel error -y -itsoffset 0.25 -f lavfi \
    -i sine=frequency=997:sample_rate=48000:duration=0.75 \
    -c:a aac -b:a 96k "$tmp/delayed.m4a"

"$tmp/audio_test" "$tmp/mono.m4a"
"$tmp/audio_test" "$tmp/stereo.m4a"
"$tmp/audio_test" "$tmp/delayed.m4a" 20000

${CC:-cc} -D_POSIX_C_SOURCE=200809L -DSRGNVDEC_HAVE_AAC=1 \
    -std=c11 -Wall -Wextra -Werror -g \
    $sanitizers $faad_cflags $tinyalsa_cflags \
    -I"$src/src" -I"$src/include" -I"$src/include/srgnvdec" \
    "$src/tests/test_av_sync.c" "$src/src/audio.c" "$src/src/mp4_demux.c" \
    "$src/src/playback.c" $faad_libs -lpthread -o "$tmp/av_test"

ffmpeg -hide_banner -loglevel error -y -f lavfi \
    -i color=black:size=32x32:rate=5:duration=1 \
    -c:v mpeg4 -an "$tmp/no_audio.mp4"
ffmpeg -hide_banner -loglevel error -y -f lavfi \
    -i sine=frequency=997:sample_rate=48000:duration=1 \
    -c:a libmp3lame "$tmp/unsupported.mp4"
"$tmp/av_test" "$tmp/mono.m4a" "$tmp/no_audio.mp4" "$tmp/unsupported.mp4"
