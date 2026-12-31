"""Windows x64 P0 build, isolated loopback regression and VirtualBox Win7 test."""
import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import time

SRC = Path(__file__).resolve().parents[2]
DXVK = SRC / "third_party/dxvk"
LOADER = SRC.parent / "vulkan-loader-win7"
CONFIG = "RelWithDebInfo"
PORT = 19837
VBOX = os.getenv("VBOXMANAGE", shutil.which("VBoxManage") or r"S:\VirtualBox\VBoxManage.exe")


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def digest(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def build(root):
    build_dir = root / "build"
    env = dict(os.environ, CL="-utf-8")
    sp.run(["cmake", "-S", SRC, "-B", build_dir, "-A", "x64",
            "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded"], env=env, check=True)
    sp.run(["cmake", "--build", build_dir, "--config", CONFIG, "--parallel", "6",
            "--target", "vbox_host_server", "vbox_vk_icd", "dx11_resize_test"], env=env, check=True)
    mingw = Path(os.getenv("MINGW64_BIN", r"C:\msys64\mingw64\bin"))
    dx_build = root / "dxvk-win7"
    sdk = Path(os.environ.get("VULKAN_SDK", r"C:\VulkanSDK\1.3.216.0")) / "Bin"
    win = Path(os.environ["SystemRoot"])
    dx_env = dict(os.environ, PATH=os.pathsep.join(map(str, (mingw, sdk, win / "System32", win))))
    if not (dx_build / "build.ninja").exists():
        sp.run([mingw / "meson.exe", "setup", "--wrap-mode=nodownload", "--buildtype", "release",
                "-Db_ndebug=true", "-Denable_d3d8=false", "-Denable_d3d9=false",
                "-Denable_d3d10=false", "-Denable_d3d11=true", "-Denable_dxgi=true",
                dx_build, DXVK], env=dx_env, check=True)
    sp.run([mingw / "ninja.exe", "-C", dx_build, "-j", "10"], env=dx_env, check=True)
    pack = root / "guest"
    pack.mkdir(exist_ok=True)
    redist = Path(os.environ["ProgramFiles(x86)"]) / "Windows Kits/10/Redist/D3D/x64"
    artifacts = [
        dx_build / "src/d3d11/d3d11.dll", dx_build / "src/dxgi/dxgi.dll",
        LOADER / "build/loader/Release/vulkan-1.dll", redist / "d3dcompiler_47.dll",
        build_dir / "guest_vk_icd/vbox_icd.json",
        build_dir / "guest_vk_icd" / CONFIG / "vbox_vulkan.dll",
        build_dir / "tests/dx11_resize_test" / CONFIG / "dx11_resize_test.exe",
        Path(__file__).with_name("run-win7.cmd"),
    ]
    require(set(p.name for p in pack.iterdir()) <= {p.name for p in artifacts},
            "Unexpected files in guest package. Use a new --root.")
    for src in artifacts:
        dst = pack / src.name
        if src.suffix == ".cmd":
            dst.write_text(src.read_text(encoding="ascii"), encoding="ascii", newline="\r\n")
        else:
            shutil.copyfile(src, dst)
    files = [*pack.iterdir(), build_dir / "host" / CONFIG / "vbox_host_server.exe"]
    def revision(repo):
        git = ["git", "-c", "core.safecrlf=false", "-C", repo]
        return dict(commit=sp.check_output([*git, "rev-parse", "HEAD"], text=True).strip(),
                    diff_sha256=hashlib.sha256(sp.check_output([*git, "diff", "--binary", "HEAD"])).hexdigest())
    meta = dict(source_sha256={str(x.relative_to(SRC)): digest(x) for x in
                               [SRC / "common/bridge_protocol.h", SRC / "common/transport/bulk_channel.h", Path(__file__).resolve()]},
                main=revision(SRC), dxvk=revision(DXVK), loader=revision(LOADER),
                sha256={str(p.relative_to(root)): digest(p) for p in files})
    (root / "manifest.json").write_text(json.dumps(meta, indent=2), encoding="utf-8")


def close_host(p):
    if p.poll() is not None:
        return
    user = ctypes.windll.user32
    @ctypes.WINFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)
    def visit(hwnd, _):
        pid = ctypes.c_uint()
        user.GetWindowThreadProcessId(ctypes.c_void_p(hwnd), ctypes.byref(pid))
        if pid.value == p.pid:
            user.PostMessageW(ctypes.c_void_p(hwnd), 0x10, 0, 0)
        return 1
    user.EnumWindows(visit, 0)
    try:
        p.wait(timeout=8)
    except sp.TimeoutExpired:
        p.kill()
        p.wait()
        raise RuntimeError("Host shutdown timed out")


def vm_run(vm, pack, run, host, manual):
    def vb(*args):
        return sp.check_output([VBOX, *args])
    users = vb("guestproperty", "get", vm, "/VirtualBox/GuestInfo/OS/LoggedInUsers")
    require(re.search(rb":\s*[1-9]\d*", users), "Sign in to the Win7 desktop first.")
    added = []
    # Redirector caches for removed UNC names can outlive a session.
    tag = str(time.time_ns())[-9:]
    cmd = rf"cmd.exe /d /c \\VBOXSVR\vgp{tag}\run-win7.cmd {tag}"
    try:
        for name, folder, extra in [("vgp" + tag, pack, ["--readonly"]), ("vgr" + tag, run / "out", [])]:
            vb("sharedfolder", "add", vm, "--name", name, "--hostpath", folder, "--transient", *extra)
            added.append(name)
        time.sleep(4)
        if manual:
            print("Run on the Win7 desktop:", cmd, flush=True)
        else:
            vb("controlvm", vm, "keyboardputscancode", "e0", "5b", "13", "93", "e0", "db")
            time.sleep(1)
            vb("controlvm", vm, "keyboardputstring", cmd)
            vb("controlvm", vm, "keyboardputscancode", "1c", "9c")
        marker = run / "out/exit.txt"
        deadline = time.monotonic() + 240
        while not marker.exists():
            require(host.poll() is None and time.monotonic() < deadline, "Guest timed out or Host exited")
            time.sleep(1)
        require((run / "out/version.log").is_file(), "Win7 package copy or verification failed")
        require("6.1." in (run / "out/version.log").read_text(errors="replace"), "Expected Windows 7")
        return int(marker.read_text().strip())
    finally:
        for name in reversed(added):
            vb("sharedfolder", "remove", vm, "--name", name, "--transient")


def scenario(root, label, inject=False, negative=False, vm=None, manual=False, full=False, batch=False):
    meta = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
    for rel, expected in meta["sha256"].items():
        require(digest(root / rel) == expected, "Package mismatch: " + rel)
    run = root / (time.strftime("%Y%m%d-%H%M%S-") + label)
    run.mkdir()
    print("Run:", run, flush=True)
    pack = root / "guest"
    require(set(p.name for p in pack.iterdir()) == {Path(rel).name for rel in meta["sha256"] if Path(rel).parent == Path("guest")}, "Unexpected files in guest package")
    out = run / "out"
    out.mkdir()
    env = {k:v for k,v in os.environ.items()
           if not k.startswith(("VK_", "VBOXGPU_", "VBOX_GPU_", "DXVK_"))}
    server = root / "build/host" / CONFIG / "vbox_host_server.exe"
    host_env = dict(env, VBOXGPU_LOOPBACK_ONLY="1",
                    VBOXGPU_LOW_LATENCY=os.getenv("VBOXGPU_LOW_LATENCY", "0"))
    if batch:
        (run / "bulk").mkdir()
        host_env["VBOXGPU_BULK_DIR"] = str(run / "bulk")
    host_env["VBOXGPU_FAIL_ALLOC_AT"] = "3" if inject else "0"
    with (run / "host.log").open("wb") as stream:
        host = sp.Popen([server, str(PORT)], cwd=run, env=host_env, stdout=stream, stderr=sp.STDOUT)
        try:
            for _ in range(150):
                require(host.poll() is None, "Host exited before accepting clients")
                if b"Listening on port 19837" in (run / "host.log").read_bytes():
                    break
                time.sleep(0.1)
            else:
                raise RuntimeError("Host startup timed out")
            if vm:
                rc = vm_run(vm, pack, run, host, manual)
            else:
                for file in pack.iterdir():
                    shutil.copyfile(file, out / file.name)
                guest_env = dict(env, VK_ICD_FILENAMES=str(out / "vbox_icd.json"),
                                 VK_LOADER_LAYERS_DISABLE="*", VBOXGPU_CHECK_FRAMES="1",
                                 VBOX_GPU_HOST="127.0.0.1", VBOX_GPU_PORT=str(PORT),
                                 VBOXGPU_ICD_LOG=str(out / "icd.log"))
                if batch:
                    guest_env["VBOXGPU_DXVK_BATCH"] = "1"
                    guest_env["VBOXGPU_BULK_DIR"] = str(run / "bulk")
                if negative:
                    guest_env["VBOXGPU_TEST_RESIZE_FAIL"] = "1"
                with (out / "test.log").open("wb") as log:
                    rc = sp.run([out / "dx11_resize_test.exe", "180" if full else "24", "30"],
                                stdout=log, stderr=sp.STDOUT, cwd=out, env=guest_env, timeout=180).returncode
            require(host.poll() is None, "Host crashed during test")
        finally:
            close_host(host)
    require(host.returncode == 0, "Host exit code %d" % host.returncode)
    log = (out / "test.log").read_text(errors="replace")
    server_log = (run / "host.log").read_text(errors="replace")
    require("[Bridge]" in server_log, "Missing Host adapter reply, Guest rc=0x%08x" % (rc & 0xffffffff))
    if batch:
        require("bulk share ready" in server_log and not list((run / "bulk").iterdir()),
                "Bulk handshake failed or transfer files remain")
    if negative:
        require(rc == 7 and "FATAL: resize failed" in log and "PASS cycles" not in log,
                "Negative control did not fail as expected")
    else:
        require(rc == 0 and "PASS cycles=30 pixelCheck=1" in log, "Guest failed, rc=%d" % rc)
        require([int(i) for i in re.findall(r"OK cycle=(\d+)", log)] == list(range(31)),
                "Missing or duplicate pixel checks")
        require(server_log.count("CreateSwapchain (offscreen RT pool)") >= 31, "Incomplete Host resize")
        require("DEVICE_LOST" not in (out / "icd.log").read_text(errors="replace"), "Device lost")
    ids = [int(n) for n in re.findall(r" T6 @[^\n]*? frame=([1-9]\d*)", server_log)]
    if not negative:
        require(ids and all(b > a for a, b in zip(ids, ids[1:])), "Missing, stale or reordered frame")
        binds = re.findall(r"BindImageMemory: img=\d+ mem=\d+ off=(\d+) reqSize=\d+ reqAlign=(\d+) result=(-?\d+)", server_log)
        require(binds and all(int(a) and int(o) % int(a) == 0 and res == "0" for o, a, res in binds),
                "Missing, misaligned or failed image binding")
        rows = re.findall(r"call=(\d+) pool=(\d+) set=\d+ result=(-?\d+) injected=(\d+)", server_log)
        for i, row in enumerate(rows):
            if not batch and row[2] == "-1000069000":
                require(i + 1 < len(rows) and rows[i+1][1] != row[1] and rows[i+1][2] == "0",
                        "No successful pool rollover at call " + row[0])
    if inject:
        require(len(rows) >= 4 and rows[2][2:] == ("-1000069000", "1") and
                rows[2][1] == rows[1][1] and rows[3][1] != rows[2][1] and
                rows[3][2:] == ("0", "0") and sum(int(row[3]) for row in rows) == 1,
                "Expected one allocation failure followed by a successful pool change")
    result = dict(scenario=label, exit_code=rc, host_exit=host.returncode,
                  adapter=next(l for l in server_log.splitlines() if "[Bridge]" in l),
                  pixel_checks=log.count("OK cycle="), injected=inject,
                  returned_frames=len(ids), batch=batch,
                  out_of_pool=server_log.count("AllocDescSets FAILED: result=-1000069000"),
                  manifest_sha256=digest(root / "manifest.json"))
    (run / "pass.json").write_text(json.dumps(result, indent=2))
    print("PASS", result, flush=True)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("action", choices=["build", "local", "guest", "all"])
    ap.add_argument("--root", type=Path, default=SRC / "build/p0")
    ap.add_argument("--vm", default="w7")
    ap.add_argument("--manual", action="store_true", help="Do not send Win+R to the VM")
    a = ap.parse_args()
    root = a.root.resolve()
    root.mkdir(exist_ok=True, parents=True)
    if a.action in ("build", "all"):
        build(root)
    if a.action in ("local", "all"):
        scenario(root, "normal", full=True)
        scenario(root, "batch", batch=True)
        scenario(root, "fault", inject=True)
        scenario(root, "negative", negative=True)
    if a.action in ("guest", "all"):
        scenario(root, "win7", vm=a.vm, manual=a.manual)
        scenario(root, "win7-fault", vm=a.vm, manual=a.manual, inject=True)
