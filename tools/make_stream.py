#!/usr/bin/env python3
"""ffmpeg -> GNPE HLS-like stream (GNPC segments + m3u8 playlist).

The dongle (gnpe.stream) pulls an m3u8 playlist whose segment lines
are GNPC clip files (80x160, <=90 frames each) from plain static
http/https hosting. This script is the transcoder side: it runs
ffmpeg to scale/crop any input to 80x160 RGB565BE frames, RLE-encodes
each frame when that is smaller than raw, packs seg_frames frames per
GNPC segment and writes index.m3u8 next to them. The server side
needs no intelligence: `python3 -m http.server` on a LAN PC, or an
object store (Altare U3 etc.) synced with rclone, is enough. Muse
then sends only the playlist URL through the tunnel:

    gnpe.stream {url: "http://<host>:8000/index.m3u8", loops: 0}

Modes:
  VOD (default): whole input -> segments + playlist with
    #EXT-X-ENDLIST. loops on the dongle replays it.
  Live (--live): input is read continuously (a stream URL, a capture
    device, or lavfi), segments are written as they fill and the
    playlist is atomically rewritten as a rolling window of the last
    --window segments with #EXT-X-MEDIA-SEQUENCE and no ENDLIST.
    The dongle reloads the playlist and plays new segments until
    stopped. Upload/sync the output directory continuously (e.g.
    `rclone sync` in a loop) or serve it directly over HTTP.
    Segment files older than the window (+2 grace) are deleted.

Examples:
  make_stream.py input.mp4 out/                 # VOD, 30fps, 1s segs
  make_stream.py --fps 24 --seg-frames 48 in.mkv out/
  make_stream.py --fit pad input.mp4 out/       # letterbox, no crop
  make_stream.py --live --window 6 https://example/live.m3u8 out/
  make_stream.py --check out/                   # verify playlist+segs

Notes:
  - Raw rate is 80*160*2*fps bytes/s (768KB/s at 30fps); RLE usually
    cuts flat/animated content a lot, photographic content little.
    If Wi-Fi cannot keep up, lower --fps first.
  - A signed playlist URL does not sign relative segment URLs. For
    object storage either make the segments reachable as listed
    (absolute signed URLs in the playlist) or serve over a trusted
    LAN / https. Keep the U3 bucket public-off as usual.
"""
import argparse
import os
import struct
import subprocess
import sys

W, H = 80, 160
FRAME_BYTES = W * H * 2
MAX_SEG_FRAMES = 90  # dongle cap per GNPC segment


def rle_encode(frame: bytes) -> bytes:
    """count u8 (1-255) + colour u16 BE, same as gnpe.anim rle565."""
    out = bytearray()
    px = struct.unpack(f">{W * H}H", frame)
    run_colour, run = px[0], 1
    for c in px[1:]:
        if c == run_colour and run < 255:
            run += 1
        else:
            out += bytes((run, run_colour >> 8, run_colour & 0xFF))
            run_colour, run = c, 1
    out += bytes((run, run_colour >> 8, run_colour & 0xFF))
    return bytes(out)


def write_segment(path: str, frames: list[bytes], fps: int) -> int:
    """Write one GNPC v1 segment; returns file size."""
    with open(path, "wb") as f:
        f.write(b"GNPC" + struct.pack("<BBHHHI", 1, fps, len(frames),
                                       W, H, 0))
        for frame in frames:
            rle = rle_encode(frame)
            if len(rle) < FRAME_BYTES:
                f.write(struct.pack("<IB", len(rle), 1) + rle)
            else:
                f.write(struct.pack("<IB", FRAME_BYTES, 0) + frame)
    return os.path.getsize(path)


def playlist_text(seq0: int, names: list[str], seg_seconds: float,
                  endlist: bool) -> str:
    lines = ["#EXTM3U", "#EXT-X-VERSION:3",
             f"#EXT-X-TARGETDURATION:{max(1, round(seg_seconds))}",
             f"#EXT-X-MEDIA-SEQUENCE:{seq0}"]
    for name in names:
        lines.append(f"#EXTINF:{seg_seconds:.3f},")
        lines.append(name)
    if endlist:
        lines.append("#EXT-X-ENDLIST")
    return "\n".join(lines) + "\n"


def write_playlist(outdir: str, text: str) -> None:
    tmp = os.path.join(outdir, "index.m3u8.tmp")
    with open(tmp, "w") as f:
        f.write(text)
    os.replace(tmp, os.path.join(outdir, "index.m3u8"))  # atomic swap


def ffmpeg_cmd(args) -> list[str]:
    if args.fit == "pad":
        vf = (f"fps={args.fps},scale={W}:{H}:force_original_aspect_ratio=decrease,"
              f"pad={W}:{H}:(ow-iw)/2:(oh-ih)/2:black")
    else:  # crop: fill the panel, centre-crop the overflow
        vf = (f"fps={args.fps},scale={W}:{H}:force_original_aspect_ratio=increase,"
              f"crop={W}:{H}")
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error"]
    if args.live:
        cmd += ["-re"]  # read at native rate; drop for lavfi testsrc
    if args.lavfi:
        cmd += ["-f", "lavfi", "-i", args.input]
    else:
        cmd += ["-i", args.input]
    cmd += ["-an", "-vf", vf, "-pix_fmt", "rgb565be",
            "-f", "rawvideo", "-"]
    return cmd


def run(args) -> int:
    os.makedirs(args.outdir, exist_ok=True)
    seg_seconds = args.seg_frames / args.fps
    proc = subprocess.Popen(ffmpeg_cmd(args), stdout=subprocess.PIPE)
    assert proc.stdout is not None
    seq = 0
    window: list[str] = []  # live: segment names currently listed
    total_frames = 0
    try:
        while True:
            frames = []
            while len(frames) < args.seg_frames:
                frame = proc.stdout.read(FRAME_BYTES)
                if len(frame) < FRAME_BYTES:
                    break  # EOF (or truncated last frame: dropped)
                frames.append(frame)
            if not frames:
                break
            name = f"seg{seq:05d}.gnpc"
            size = write_segment(os.path.join(args.outdir, name),
                                 frames, args.fps)
            total_frames += len(frames)
            print(f"{name}: {len(frames)} frames, {size} bytes",
                  file=sys.stderr)
            seq += 1
            if args.live:
                window.append(name)
                while len(window) > args.window:
                    old = window.pop(0)
                    # Keep 2 grace segments on disk for slow clients.
                    stale = seq - 1 - args.window - 2
                    if stale >= 0:
                        try:
                            os.remove(os.path.join(
                                args.outdir, f"seg{stale:05d}.gnpc"))
                        except FileNotFoundError:
                            pass
                    del old
                write_playlist(args.outdir, playlist_text(
                    seq - len(window), window, seg_seconds, endlist=False))
            if len(frames) < args.seg_frames:
                break  # short final segment = input ended
    except KeyboardInterrupt:
        print("interrupted", file=sys.stderr)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
    if seq == 0:
        print("no frames produced (check input / ffmpeg)", file=sys.stderr)
        return 1
    if not args.live:
        names = [f"seg{i:05d}.gnpc" for i in range(seq)]
        write_playlist(args.outdir,
                       playlist_text(0, names, seg_seconds, endlist=True))
    elif args.endlist_on_exit:
        write_playlist(args.outdir, playlist_text(
            seq - len(window), window, seg_seconds, endlist=True))
    print(f"done: {seq} segments, {total_frames} frames "
          f"({total_frames / args.fps:.1f}s at {args.fps}fps) "
          f"-> {args.outdir}/index.m3u8", file=sys.stderr)
    return 0


def check(outdir: str) -> int:
    """Reparse playlist + segments the way the dongle does."""
    with open(os.path.join(outdir, "index.m3u8")) as f:
        lines = [ln.strip() for ln in f if ln.strip()]
    assert lines and lines[0] == "#EXTM3U", "missing #EXTM3U"
    seq0, endlist, names = 0, False, []
    for ln in lines[1:]:
        if ln.startswith("#EXT-X-MEDIA-SEQUENCE:"):
            seq0 = int(ln.split(":", 1)[1])
        elif ln == "#EXT-X-ENDLIST":
            endlist = True
        elif not ln.startswith("#"):
            names.append(ln)
    total = 0
    for name in names:
        if "://" in name:
            print(f"{name}: remote segment, skipped")
            continue
        data = open(os.path.join(outdir, name), "rb").read()
        assert data[:4] == b"GNPC" and data[4] == 1, f"{name}: bad magic"
        fps, frames, w, h = data[5], data[6] | data[7] << 8, \
            data[8] | data[9] << 8, data[10] | data[11] << 8
        assert 1 <= fps <= 60 and 1 <= frames <= MAX_SEG_FRAMES, name
        assert (w, h) == (W, H), name
        off = 16
        for _ in range(frames):
            length, enc = struct.unpack_from("<IB", data, off)
            off += 5
            payload = data[off:off + length]
            assert len(payload) == length, f"{name}: truncated"
            if enc == 0:
                assert length == FRAME_BYTES, name
            else:
                assert enc == 1, name
                px = sum(payload[i] for i in range(0, length, 3))
                assert length % 3 == 0 and px == W * H, \
                    f"{name}: RLE decodes to {px}px"
            off += length
        assert off == len(data), f"{name}: {len(data) - off} trailing bytes"
        total += frames
        print(f"{name}: {frames} frames {fps}fps {len(data)}B ok")
    print(f"check ok: seq0={seq0} segments={len(names)} "
          f"frames={total} endlist={endlist}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("input", nargs="?", help="input file/URL (or lavfi graph)")
    ap.add_argument("outdir", nargs="?", help="output directory")
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("--seg-frames", type=int, default=30,
                    help="frames per segment (1-90, default 30 = 1s@30fps)")
    ap.add_argument("--fit", choices=("crop", "pad"), default="crop")
    ap.add_argument("--live", action="store_true",
                    help="rolling-window live playlist, no ENDLIST")
    ap.add_argument("--window", type=int, default=6,
                    help="live playlist window in segments")
    ap.add_argument("--lavfi", action="store_true",
                    help="input is an ffmpeg lavfi graph (testsrc2 etc.)")
    ap.add_argument("--endlist-on-exit", action="store_true",
                    help="live: append ENDLIST when the input ends")
    ap.add_argument("--check", metavar="DIR",
                    help="verify an output directory and exit")
    args = ap.parse_args()
    if args.check:
        return check(args.check)
    if not args.input or not args.outdir:
        ap.error("input and outdir are required (or use --check DIR)")
    if not 1 <= args.fps <= 60:
        ap.error("--fps must be 1..60")
    if not 1 <= args.seg_frames <= MAX_SEG_FRAMES:
        ap.error(f"--seg-frames must be 1..{MAX_SEG_FRAMES}")
    return run(args)


if __name__ == "__main__":
    sys.exit(main())
