"""Regression check for VBoxGPU D3D11VA. Use a dedicated renderer and test directory."""
import argparse
import os
from pathlib import Path
import re
import subprocess

CASES = (("avc", "libx264", "nv12"), ("hevc", "libx265", "nv12"),
         ("main10", "libx265", "p010le"))


def run(ffmpeg, *args, env=None):
    subprocess.run([str(ffmpeg), "-nostdin", "-v", "error", "-y", *args],
                   check=True, timeout=60, env=env)


def generate(root, ffmpeg):
    root.mkdir(parents=True, exist_ok=True)
    for name, encoder, fmt in CASES:
        sample = root / (name + ".mp4")
        options = ["-pix_fmt", "yuv420p10le" if fmt == "p010le" else "yuv420p"]
        if encoder == "libx265":
            options.extend(["-x265-params", "log-level=error:pools=2", "-tag:v", "hvc1"])
        run(ffmpeg, "-f", "lavfi", "-i", "testsrc2=size=320x192:rate=10", "-frames:v", "12",
            "-c:v", encoder, "-g", "10", "-bf", "2", *options, sample)
        run(ffmpeg, "-hwaccel", "none", "-i", sample, "-pix_fmt", fmt, "-f", "framemd5",
            root / (name + "-sw.md5"))


def decode(root, args):
    ffmpeg = args.ffmpeg.resolve(strict=True)
    icd = (ffmpeg.parent / "vbox_icd.json").resolve(strict=True)
    if not 1024 < args.port < 65536:
        raise ValueError("Expected renderer --port")
    env = dict(os.environ, VBOXGPU_VIDEO="1", VBOX_GPU_HOST=args.host, VBOX_GPU_PORT=str(args.port),
               VK_ICD_FILENAMES=str(icd), VK_LOADER_LAYERS_DISABLE="*", VBOXGPU_DXVK_BATCH="1",
               DXVK_CONFIG="d3d11.disableDirectImageMapping = True", VBOXGPU_OVERLAY="0",
               VBOXGPU_ICD_LOG=str(args.out / "video-icd.log"), DXVK_LOG_PATH=str(args.out))
    args.out.mkdir(parents=True, exist_ok=True)
    for name, _, fmt in CASES:
        run(ffmpeg, "-threads", "1", "-hwaccel", "d3d11va", "-hwaccel_output_format", "d3d11",
            "-i", root / (name + ".mp4"), "-vf", "hwdownload,format=" + fmt,
            "-f", "framemd5", args.out / (name + "-" + args.label + ".md5"), env=env)


def frames(path, fmt):
    lines = path.read_text(encoding="ascii").splitlines()
    rows = [[f.strip() for f in line.split(",")] for line in lines if line and not line.startswith("#")]
    if len(rows) != 12:
        raise ValueError(f"{path} expected 12 frames, got {len(rows)}")
    for i, row in enumerate(rows):
        size = 320 * 192 * (3 if fmt == "p010le" else 1.5)
        if (len(row) != 6 or int(row[2]) != i or int(row[4]) != size
                or not re.fullmatch("[0-9a-f]{32}", row[5])):
            raise ValueError(f"{path} invalid frame {i}")
    return rows


def check(root, args):
    if not args.log:
        raise ValueError("Pass --log from this dedicated Host run")
    log = args.log.read_text(errors="replace", encoding="utf8")
    sessions = log.split("[Video] hardware ")[1:]
    for codec, (name, _, fmt) in enumerate(CASES):
        create = rf"\[Video\] create id=(\d+) codec={codec} 320x192 fmt={104 if codec == 2 else 103} "
        trace = create + r".*?\[Video\] decoded id=\1 frame=3 "
        if args.require_interop or args.require_timeline:
            trace += r"[^\n]*\bgpuShare=1\b"
        if args.require_timeline:
            trace += r"[^\n]*\btimeline=1\b"
        if not any(re.search(trace, s, re.S) for s in sessions):
            required = " with shared timeline" if args.require_timeline else (" with GPU sharing" if args.require_interop else "")
            raise ValueError(f"{name} no matching hardware decode trace{required}")
        ref = frames(root / (name + "-sw.md5"), fmt)
        actual = frames(args.out / (name + "-" + args.label + ".md5"), fmt)
        for i, (a, b) in enumerate(zip(ref, actual)):
            if a != b:
                raise ValueError(f"{name} mismatch at frame {i}")
        print(f"{name} {fmt} 12/12 match ({args.label})")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("action", choices=("generate", "decode", "check"))
    p.add_argument("root", type=Path, help="fixtures and software reference directory")
    p.add_argument("--out", type=Path, help="hardware results, defaults to root")
    p.add_argument("--ffmpeg", type=Path, default=Path("ffmpeg.exe"))
    p.add_argument("--host", choices=("127.0.0.1", "10.0.2.2"), default="127.0.0.1")
    p.add_argument("--port", type=int, default=0)
    p.add_argument("--label", choices=("hw", "w7"), default="hw")
    p.add_argument("--log", type=Path)
    p.add_argument("--require-interop", action="store_true",
                   help="require a GPU-shared surface at frame 3 of each codec in the dedicated log")
    p.add_argument("--require-timeline", action="store_true",
                   help="also require GPU fence handoff on every codec")
    a = p.parse_args()
    a.out = (a.out or a.root).resolve()
    if a.action == "generate":
        generate(a.root, a.ffmpeg.resolve(strict=True))
    elif a.action == "decode":
        decode(a.root, a)
    else:
        check(a.root, a)
