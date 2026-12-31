"""Run a local Win7 game copy on the paired loopback-only Host. Windows Python."""
import argparse
import collections
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import subprocess as sp
import time
import sys
import tempfile

from run import CONFIG, PORT, SRC, VBOX, close_host, digest, require


def build32(root):
    build = root / "build32"
    env = dict(os.environ, CL="-utf-8")
    sdk = Path(os.getenv("VULKAN_SDK", r"C:\VulkanSDK\1.3.216.0"))
    sp.run(["cmake", "-S", SRC, "-B", build, "-A", "Win32",
            "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded",
            "-DVulkan_LIBRARY=" + str(sdk / "Lib32/vulkan-1.lib")], env=env, check=True)
    sp.run(["cmake", "--build", build, "--config", CONFIG, "--parallel", "6",
            "--target", "vbox_vk_icd"], env=env, check=True)
    dest = root / "guest32"
    dest.mkdir(exist_ok=True)
    icd = build / "guest_vk_icd"
    for src in (icd / "vbox_icd.json", icd / CONFIG / "vbox_vulkan.dll"):
        shutil.copyfile(src, dest / src.name)
    hashes = {p.name: digest(p) for p in dest.iterdir() if p.is_file()}
    hashes["manifest"] = digest(root / "manifest.json")
    (root / "manifest32.json").write_text(json.dumps(hashes, indent=2))


def measure(folder):
    log = (folder / "icd.log").read_text(errors="replace")
    require("bulk share connected" in log and "DEVICE_LOST" not in log, "ICD failed")
    blits = [int(x) for x in re.findall(r"\[Blit\] us=(\d+)", log)]
    require(len(blits) > 1, "No completed GDI frames")
    bins = collections.Counter(t // 1000000 for t in blits)
    rates = [bins[i] for i in range(blits[-1] // 1000000)]
    data = dict(blits=len(blits), complete_seconds=rates, time_origin="ICD start, includes loading",
                max_gap_ms=max(y-x for x, y in zip(blits, blits[1:])) / 1000)
    (folder / "blits.json").write_text(json.dumps(data, indent=2))
    print(len(blits), "completed blits. See", folder / "blits.json")


def mouse_integration(vm, action, owner=None):
    # Runtime-only Qt action. No host keyboard injection or changes to VM hardware.
    script = Path(__file__).with_name("mouse-integration.ps1")
    powershell = Path(os.environ["SystemRoot"]) / "System32/WindowsPowerShell/v1.0/powershell.exe"
    args = [powershell, "-NoProfile", "-NonInteractive", "-File", script,
            "-Vm", vm, "-Action", action]
    if owner:
        args += ["-Owner", owner]
    try:
        result = sp.run(args, stdout=sp.PIPE, stderr=sp.PIPE, timeout=12)
        match = re.fullmatch(rb"(\d+-\d+) (On|Off) (On|Off)", result.stdout.strip())
        if result.returncode or not match:
            msg = result.stderr.decode(errors="replace").splitlines()
            raise ValueError(msg[0] if msg else "No status from VirtualBox GUI")
        window, before, after = [x.decode() for x in match.groups()]
        print(f"Mouse Integration: {before} -> {after}", flush=True)
        if action == "Disable" and after == "Off":
            print("Click the game in the VM to capture the mouse. Press Host (default Right Ctrl) to release.",
                  flush=True)
            return window if before == "On" else None
    except (OSError, ValueError, sp.TimeoutExpired) as e:
        target = "off" if action == "Disable" else "on"
        print(f"Mouse Integration: {e}. Check VirtualBox Input > Mouse Integration manually ({target}).",
              flush=True)
    return None


def overlay_target(vm):
    # Only resolve the selected VM. Never take the target HWND from a guest.
    script = r"""
    $matchesVm = @(Get-Process -Name VirtualBoxVM -ErrorAction SilentlyContinue | Where-Object {
        $_.MainWindowHandle -and $_.MainWindowTitle.StartsWith($env:VG_VM_NAME + ' [',
            [StringComparison]::OrdinalIgnoreCase)
    })
    if ($matchesVm.Count -eq 1) { $matchesVm[0].MainWindowHandle.ToInt64() }
    """
    ps = Path(os.environ["SystemRoot"]) / "System32/WindowsPowerShell/v1.0/powershell.exe"
    try:
        out = sp.check_output([ps, "-NoProfile", "-NonInteractive", "-Command", script],
                              env=dict(os.environ, VG_VM_NAME=vm), timeout=10).strip()
    except (OSError, sp.SubprocessError) as exc:
        print("VM window lookup failed:", exc, file=sys.stderr)
        return None
    return out.decode("ascii") if out.isdigit() else None


def play(root, vm, game, validate=False, keep_mouse_integration=False, lab=False, console=False,
         tas=None, overlay=False):
    def vb(*args):
        return sp.check_output([VBOX, *args])
    users = vb("guestproperty", "get", vm, "/VirtualBox/GuestInfo/OS/LoggedInUsers")
    require(re.search(rb":\s*[1-9]\d*", users), "Sign in to w7 first")
    tag = str(secrets.randbelow(10**10)).zfill(10)
    work = root / (time.strftime("%Y%m%d-%H%M%S-") + game)
    work.mkdir()
    print("Run:", work, flush=True)
    pack = work / "pack"
    out = work / "out"
    pack.mkdir()
    out.mkdir()
    server = root / "build/host" / CONFIG / "vbox_host_server.exe"
    manifest = root / "manifest.json"
    meta = json.loads(manifest.read_text())
    require(meta["sha256"][str(server.relative_to(root))] == digest(server), "Host mismatch")
    names = ["vbox_icd.json", "vbox_vulkan.dll"]
    if game == "heaven":
        src = root / "guest32"
        expected = json.loads((root / "manifest32.json").read_text())
        require(expected["manifest"] == digest(manifest), "Rebuild the x86 package with build32")
    else:
        src = root / "guest"
        names += ["d3d11.dll", "dxgi.dll", "vulkan-1.dll", "d3dcompiler_47.dll"]
        expected = {name: meta["sha256"][str(Path("guest") / name)] for name in names}
    for name in names:
        shutil.copyfile(src / name, pack / name)
        require(digest(pack / name) == expected[name], "Guest mismatch: " + name)
    control = out / "lab"
    if lab:
        require(game == "ultrakill", "Lab requires ultrakill")
        import uklab
        with tempfile.TemporaryDirectory(dir=work) as staging:
            staged = Path(staging) / "lab"
            uklab.build(staged)
            staged.rename(pack / "lab")
        control.mkdir()
        shutil.copyfile(uklab.LAB / 'routes.txt', control / 'routes.txt')
        if tas is not None:
            uklab.send(control, ["tape on", "effects lite", f"tas {tas}"])
    cmd = Path(__file__).with_name("game-win7.cmd").read_text(encoding="ascii")
    basic = os.getenv("VBOXGPU_WIN7_BASIC", "1") == "1"
    if basic:
        print("Win7 desktop composition will pause during play. Set VBOXGPU_WIN7_BASIC=0 to keep it.", flush=True)
    target = overlay_target(vm) if overlay else None
    if overlay and not target:
        print("No unique VirtualBox window. Falling back to guest display.", flush=True)
    cmd = cmd.replace("@OVERLAY@", "1" if target else "0")
    cmd = cmd.replace("@BASIC@", "1" if basic else "0")
    (pack / "play.cmd").write_text(cmd.replace("@TAG@", tag).replace("@GAME@", game),
                                  encoding="ascii", newline="\r\n")
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("VK_", "VBOXGPU_", "VBOX_GPU_", "DXVK_"))}
    env.update(VBOXGPU_LOOPBACK_ONLY="1", VBOXGPU_BULK_DIR=str(out),
               VBOXGPU_LOW_LATENCY=os.getenv("VBOXGPU_LOW_LATENCY", "1"),
               VBOXGPU_PIPELINE_CACHE=str(root / (game + ".vkcache")))
    if target:
        env.update(VBOXGPU_OVERLAY_VM=target, VBOXGPU_LOW_LATENCY="1")
        if os.getenv("VBOXGPU_OVERLAY_IMMEDIATE") == "1":
            env["VBOXGPU_OVERLAY_IMMEDIATE"] = "1"
        print("Overlay armed. Focus the VM at 100% scale. See host.log for presentation stats.", flush=True)
    if game == "heaven":
        env["VBOXGPU_LARGE_UPLOADS"] = "1"
    if not validate:
        env["VBOXGPU_QUIET_TIMING"] = "1"
    if validate:
        env["VBOXGPU_VALIDATE"] = "1"
        (work / "validation-requested.txt").write_text("Validation requested, exclude from benchmarks.")
    active = root / "lab-active.txt"
    added = []
    mouse_owner = None
    try:
        for name, folder, args in [("vgi"+tag, pack, ["--readonly"]), ("vgo"+tag, out, [])]:
            vb("sharedfolder", "add", vm, "--name", name, "--hostpath", folder, "--transient", *args)
            added.append(name)
        with (work / "host.log").open("wb") as log:
            host = sp.Popen([server, str(PORT)], cwd=work, env=env, stdout=log, stderr=sp.STDOUT)
            try:
                time.sleep(4)
                require(host.poll() is None and b"Listening on port 19837" in (work / "host.log").read_bytes(),
                        "Host not listening on loopback")
                if game == "ultrakill" and not keep_mouse_integration:
                    mouse_owner = mouse_integration(vm, "Disable")
                vb("controlvm", vm, "keyboardputscancode", "e0", "5b", "13", "93", "e0", "db")
                time.sleep(1)
                vb("controlvm", vm, "keyboardputstring", rf"cmd.exe /d /c \\VBOXSVR\vgi{tag}\play.cmd")
                vb("controlvm", vm, "keyboardputscancode", "1c", "9c")
                if lab:
                    pointer = work / "lab-active.tmp"
                    pointer.write_text(str(control), encoding="utf-8")
                    pointer.replace(active)
                    if console:
                        sp.Popen([sys.executable, "-Bu", Path(__file__).with_name("uklab.py"),
                                  "--dir", control, "shell"], creationflags=sp.CREATE_NEW_CONSOLE)
                    print("Lab:", control, flush=True)
                deadline = time.monotonic() + 120
                while not (out / "exit.txt").exists():
                    require(host.poll() is None, "Host exited unexpectedly")
                    require((out / "ready").exists() or time.monotonic() < deadline, "Win7 launch timed out")
                    time.sleep(1)
                time.sleep(1)
            finally:
                close_host(host)
        require(host.returncode == 0 and int((out / "exit.txt").read_text()) == 0, "Game or host failed")
        if target:
            lines = (work / "host.log").read_text(errors="replace")
            stats = re.findall(r"\[Overlay\] total=(\d+) presented=(\d+)", lines)
            presented = sum(int(item[1]) for item in stats)
            print("Host overlay presents:", presented, flush=True)
            if not presented:
                print("No host frames presented. This run used guest display.", flush=True)
            (out / "overlay.json").write_text(json.dumps(dict(
                frames=sum(int(item[0]) for item in stats), presented=presented,
                note="GDI counts measure fallback and periodic guest refreshes only."), indent=2))
        measure(out)
        if tas is not None:
            sp.run([sys.executable, "-B", uklab.LAB / "fps.py", out], check=True)
    finally:
        if lab:
            try:
                if active.read_text(encoding="utf-8") == str(control):
                    active.unlink()
            except FileNotFoundError:
                pass
            except OSError as exc:
                print("Lab pointer cleanup:", exc)
            shutil.rmtree(pack / "lab", ignore_errors=True)
        if mouse_owner:
            mouse_integration(vm, "Restore", mouse_owner)
        for name in reversed(added):
            sp.run([VBOX, "sharedfolder", "remove", vm, "--name", name, "--transient"], check=False)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("game", choices=["build32", "heaven", "ultrakill"])
    ap.add_argument("--root", type=Path, default=SRC / "build/p0")
    ap.add_argument("--vm", default="w7")
    ap.add_argument("--validate", action="store_true",
                    help="Request installed Vulkan validation layer on the Host (slower)")
    ap.add_argument("--overlay", action="store_true",
                    help="Experimental 1:1 host Vulkan overlay for a foreground VirtualBox GUI")
    ap.add_argument("--keep-mouse-integration", action="store_true",
                    help="Leave the VirtualBox GUI mouse mode unchanged for ULTRAKILL")
    ap.add_argument("--lab", action="store_true", help="Instrument a temporary ULTRAKILL Demo copy")
    ap.add_argument("--console", action="store_true", help="Open a separate Windows lab console")
    ap.add_argument("--tas", type=int, help="Start demo TAS with seed (0 uses native RNG)")
    a = ap.parse_args()
    if a.overlay and (a.tas is not None or a.game == "build32"):
        ap.error("--overlay is for interactive games only")
    if a.tas is not None:
        if not 0 <= a.tas <= 2147483647:
            ap.error("--tas seed must fit a nonnegative Int32")
        a.lab = True
    if (a.console and not a.lab) or (a.lab and a.game != "ultrakill"):
        ap.error("--console requires --lab and --lab requires ultrakill")
    if a.game == "build32":
        build32(a.root.resolve())
    else:
        play(a.root.resolve(), a.vm, a.game, a.validate, a.keep_mouse_integration,
             a.lab, a.console, a.tas, a.overlay)
