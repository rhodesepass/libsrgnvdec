#!/usr/bin/env python3
"""Standalone host regression; requires cc, ffmpeg and ffprobe."""
import json
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]


def run(*args):
    return subprocess.check_output([str(a) for a in args], text=True)


def check(binary, path, kind, compare_dts=True):
    actual = [tuple(map(int, line.split(","))) for line in
              run(binary, kind, path).splitlines()]
    packets = json.loads(run("ffprobe", "-v", "error", "-select_streams",
                             "a" if kind == "audio" else "v", "-show_packets",
                             "-of", "json", path))["packets"]
    assert len(actual) == len(packets), (kind, len(actual), len(packets))
    for index, (got, packet) in enumerate(zip(actual, packets)):
        expected = tuple(round(float(packet[k]) * 1000000)
                         for k in ("dts_time", "pts_time"))
        # FFmpeg synthesizes a decode lead for negative-CTTS tracks; stts
        # itself begins at zero. Presentation timestamps remain authoritative.
        assert got[1] == expected[1], (kind, index, got, expected)
        if compare_dts:
            assert got[0] == expected[0], (kind, index, got, expected)
        assert got[2] > 0
    check_presentation(actual, kind)
    if path.stem == "vfr" and kind == "video":
        assert any(row[2] != row[3] for row in actual)


def check_presentation(actual, kind):
    ordered_pts = sorted(set(row[1] for row in actual))
    endpoints = dict(zip(ordered_pts, ordered_pts[1:] + [actual[0][4]]))
    for _, pts, _, presentation, track_end, track_start in actual:
        end = min(endpoints[pts], track_end)
        expected = max(0, end - pts) if end > track_start else 0
        assert presentation == expected, (kind, pts, presentation, expected)
        assert not presentation or pts + presentation <= track_end


with tempfile.TemporaryDirectory(prefix="srgnvdec-demux-") as tmp:
    tmp = pathlib.Path(tmp)
    binary = tmp / "dump"
    run("cc", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
        "-I" + str(ROOT / "include/srgnvdec"), ROOT / "src/mp4_demux.c",
        ROOT / "tests/demux_dump.c", "-o", binary)
    for variant in ("cfr", "vfr", "negative_cts", "delayed_audio"):
        vfr = variant == "vfr"
        path = tmp / (variant + ".mp4")
        filters = ["-vf", "select='not(mod(n,3))+not(mod(n,7))'", "-fps_mode", "vfr"] if vfr else []
        offset = ["-itsoffset", "0.3"] if variant == "delayed_audio" else []
        movflags = ["-movflags", "+negative_cts_offsets"] if variant == "negative_cts" else []
        run("ffmpeg", "-v", "error", "-f", "lavfi", "-i",
            "testsrc2=size=64x64:rate=30", *offset, "-f", "lavfi", "-i",
            "sine=frequency=1000:sample_rate=48000", "-t", "2",
            *filters, "-c:v", "libx264", "-bf", "2", "-c:a", "aac", *movflags, path)
        check(binary, path, "video", variant != "negative_cts")
        check(binary, path, "audio")
    original = (tmp / "cfr.mp4").read_bytes()
    edited = bytearray(original)
    edit_pos = edited.index(b"elst")
    assert edited[edit_pos + 4] == 0
    edited[edit_pos + 12:edit_pos + 16] = (1000).to_bytes(4, "big")
    edited[edit_pos + 16:edit_pos + 20] = (4096).to_bytes(4, "big")
    edited_path = tmp / "trimmed.mp4"
    edited_path.write_bytes(edited)
    trimmed = [tuple(map(int, line.split(","))) for line in
               run(binary, "video", edited_path).splitlines()]
    check_presentation(trimmed, "trimmed video")
    assert any(row[1] < 0 and row[3] == 0 for row in trimmed)
    assert any(row[1] >= row[4] and row[3] == 0 for row in trimmed)
    delayed = bytearray((tmp / "delayed_audio.mp4").read_bytes())
    first_edit = delayed.index(b"elst")
    audio_edit = delayed.index(b"elst", first_edit + 4)
    assert delayed[audio_edit + 4] == 0
    assert int.from_bytes(delayed[audio_edit + 8:audio_edit + 12], "big") == 2
    delayed[audio_edit + 28:audio_edit + 32] = (333).to_bytes(4, "big")
    delayed_path = tmp / "delayed-trimmed.mp4"
    delayed_path.write_bytes(delayed)
    delayed_rows = [tuple(map(int, line.split(","))) for line in
                    run(binary, "audio", delayed_path).splitlines()]
    check_presentation(delayed_rows, "delayed trimmed audio")
    assert any(0 < row[1] < row[5] < row[1] + row[3] for row in delayed_rows)
    for _, pts, _, duration, _, start in delayed_rows:
        clipped_pts = max(pts, start)
        clipped_duration = max(0, pts + duration - clipped_pts)
        assert clipped_pts >= start
        assert not clipped_duration or clipped_pts + clipped_duration == pts + duration
    for tag in (b"stts", b"ctts", b"stsc", b"elst"):
        broken = bytearray(original)
        pos = broken.index(tag)
        broken[pos + 8:pos + 12] = b"\xff" * 4
        path = tmp / (tag.decode() + ".mp4")
        path.write_bytes(broken)
        result = subprocess.run([str(binary), "video", str(path)],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        assert result.returncode == 1, (tag, result.returncode, result.stderr)
    small = tmp / "dump-small"
    run("cc", "-DMP4_TRACK_BUDGET=1024", "-I" + str(ROOT / "include/srgnvdec"),
        ROOT / "src/mp4_demux.c", ROOT / "tests/demux_dump.c", "-o", small)
    for track in ("video", "audio"):
        result = subprocess.run([small, track, tmp / "cfr.mp4"], capture_output=True)
        assert result.returncode == 3, (track, result)

    pos = original.index(b"stco") + 12
    metadata_chunk = bytearray(original)
    metadata_chunk[pos:pos + 4] = (8).to_bytes(4, "big")
    for damaged in (metadata_chunk, original[:-1], original + b"\x00",
                    original.replace(b"mdat", b"free", 1)):
        path = tmp / "invalid-layout.mp4"
        path.write_bytes(damaged)
        assert subprocess.run([binary, "video", path], capture_output=True).returncode == 1

    # An extra empty media extent can precede a track whose bytes are in the second extent.
    pos = original.index(b"free")
    assert original[pos - 4:pos] == (8).to_bytes(4, "big")
    path = tmp / "two-mdats.mp4"
    path.write_bytes(original[:pos] + b"mdat" + original[pos + 4:])
    for track in ("video", "audio"):
        assert run(binary, track, path) == run(binary, track, tmp / "cfr.mp4")
    print("PASS: timestamps, edit intervals, media extents, malformed tables and track memory budgets")
