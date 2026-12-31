"""Record 720p return frames from a trusted local VBoxGPU lab on Windows."""
import argparse
import ctypes as c
import mmap
import os
from pathlib import Path
import queue
import struct
import subprocess
import threading
import time

STRIDE = 16 << 20
RAW = 1280 * 720 * 4
FPS = 60


def frame_info(buf, slot):
    """Read the reply header, skip BDA records, then check the timing trailer."""
    offset = slot * STRIDE
    _, w, h, size = struct.unpack_from("<4I", buf, offset)
    if (w, h) != (1280, 720) or not 256 < size < RAW + 30000:
        return None
    trailer = offset + 16 + size
    count, = struct.unpack_from("<I", buf, trailer)
    if count > 4096:
        return None
    trailer += 4 + count * 16
    _, recv, sent, frame, _, _, _, tag = struct.unpack_from("<IQQIQQQI", buf, trailer)
    # Timing is followed by either the error trailer or an allocation record.
    if 0 < recv <= sent and tag in (0x524F5245, 0x31435056):
        return sent, offset, size, frame


def pump(buf, pending, halt):
    # A passive observer must never hold up the guest. Slots may be reused.
    last = 0
    while not halt.is_set():
        items = []
        for slot in range(4):
            info = frame_info(buf, slot)
            if info and info[0] > last:
                items.append((info, slot))
        for info, slot in sorted(items):
            sent, offset, size, frame = info
            if sent <= last:
                continue
            data = buf[offset + 16:offset + 16 + size]
            if frame_info(buf, slot) == info:
                pending.put_nowait((sent, frame, data))
                last = sent
        halt.wait(0.001)


def find_channel(root):
    deadline = time.monotonic() + 90
    while time.monotonic() < deadline:
        pointer = root / "lab-active.txt"
        if pointer.is_file():
            folder = Path(pointer.read_text(encoding="utf8").strip()).resolve().parent
            if not folder.is_relative_to(root) or folder.name != "out":
                raise ValueError("Unexpected lab folder")
            files = list(folder.glob("vg-*-d.tmp"))
            if len(files) == 1 and files[0].stat().st_size == 4 * STRIDE:
                return files[0]
        time.sleep(0.05)
    raise TimeoutError("No active 720p lab channel")


def open_channel(path):
    import msvcrt
    import win32file
    # Let the server remove the temporary file when the session ends.
    handle = win32file.CreateFile(str(path), 0x80000000, 7, None, 3, 0, None)
    fd = msvcrt.open_osfhandle(handle.Detach(), os.O_RDONLY | os.O_BINARY)
    try:
        return mmap.mmap(fd, 0, access=mmap.ACCESS_READ)
    finally:
        os.close(fd)


def record(buf, folder, decode, pipe, log):
    pending = queue.Queue(maxsize=120)
    halt = threading.Event()
    thread = threading.Thread(target=pump, args=(buf, pending, halt), daemon=True)
    thread.start()
    old, new = c.create_string_buffer(RAW), c.create_string_buffer(RAW)
    events = folder / "lab/events.log"
    first = finish = None
    frames = skipped = 0
    begin = check = time.monotonic()
    try:
        while True:
            now = time.monotonic()
            if now >= check:
                if first is None and now - begin > 50:
                    raise TimeoutError("No valid 720p frames")
                if finish is None and events.exists() and "tour credits" in events.read_text(encoding="utf8"):
                    finish = now + 14
                if (folder / "exit.txt").exists() or (finish and now >= finish):
                    break
                print(f"{frames / FPS:.2f}s, skipped {skipped} invalid frames", flush=True)
                check = now + 2
            if not thread.is_alive():
                raise RuntimeError("Frame reader stopped. Check encoder speed.")
            try:
                stamp, frame, data = pending.get(timeout=0.2)
            except queue.Empty:
                continue
            if decode(data, new, len(data), RAW) != RAW:
                skipped += 1
                continue
            if first is None:
                first = stamp
            target = round((stamp - first) * FPS / 1_000_000)
            if target > frames + FPS * 60:
                raise ValueError("Clock discontinuity")
            # Repeat the last image during stalls instead of speeding up playback.
            while frames < target:
                pipe.write(old)
                frames += 1
            old, new = new, old
            log.write(f"{stamp},{frame},{target},{time.time():.6f}\n")
        if first is None:
            raise RuntimeError("Empty capture")
        pipe.write(old)
    finally:
        halt.set()
        thread.join()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--lz4", type=Path, required=True)
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    output = args.output.resolve()
    index = output.with_suffix(".csv")
    if output.suffix.lower() != ".mkv" or output.exists() or index.exists():
        parser.error("Use a new .mkv path with a free .csv sidecar")
    decode = c.CDLL(str(args.lz4.resolve(strict=True))).LZ4_decompress_safe
    decode.argtypes = [c.c_char_p, c.c_void_p, c.c_int, c.c_int]
    decode.restype = c.c_int
    channel = find_channel(args.root.resolve())
    command = [args.ffmpeg, "-n", "-hide_banner", "-nostdin", "-loglevel", "error",
               "-f", "rawvideo", "-pixel_format", "bgra", "-video_size", "1280x720",
               "-framerate", str(FPS), "-i", "pipe:0", "-an",
               "-vf", "scale=in_range=full:out_range=tv:out_color_matrix=bt709,format=yuv420p",
               "-colorspace", "bt709", "-color_trc", "bt709", "-color_primaries", "bt709",
               "-c:v", "libx264", "-preset", "veryfast", "-threads", "10", "-crf", "18",
               "-g", str(FPS), "-x264-params", "scenecut=0", "-maxrate", "16M",
               "-bufsize", "32M", str(output)]
    with open_channel(channel) as buf, index.open("x", encoding="ascii") as log:
        with subprocess.Popen(command, stdin=subprocess.PIPE) as encoder:
            record(buf, channel.parent, decode, encoder.stdin, log)
        if encoder.returncode:
            raise RuntimeError(f"FFmpeg exited with {encoder.returncode}")


if __name__ == "__main__":
    main()
