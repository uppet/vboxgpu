"""Local ULTRAKILL Demo 1.05 test driver. Only for the user's installed copy."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess as sp
import tempfile
import uuid
import time

HERE = Path(__file__).resolve().parent
SRC = HERE.parent.parent
LAB = HERE / "uklab"
GAME = SRC / "tests/UltraKill"
SHA = "883c6fc6ded0d469412aa944dfdd4985b169e6727c63eb8cdf4811f486423184"


def build(dest):
    managed = GAME / "ULTRAKILL_Data/Managed"
    src = managed / "Assembly-CSharp.dll"
    if hashlib.sha256(src.read_bytes()).hexdigest() != SHA:
        raise ValueError("This lab requires the matching local Demo 1.05 assembly")
    csc = os.getenv("VG_CSC") or shutil.which("csc.exe") or str(
        Path(os.environ["ProgramFiles"]) / "Microsoft Visual Studio/2022/Community/MSBuild/Current/Bin/Roslyn/csc.exe")
    cecil = Path(os.environ.get("VG_CECIL", r"C:\Program Files\dotnet\sdk\3.1.115\Sdks\ILLink.Tasks\tools\net472\Mono.Cecil.dll"))
    dest.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        shutil.copyfile(cecil, folder / "Mono.Cecil.dll")
        tool = folder / "Instrument.exe"
        sp.run([csc, "/nologo", "/r:" + str(cecil), "/out:" + str(tool), LAB / "Instrument.cs"], check=True)
        dll = dest / "VgLab.dll"
        refs = ("mscorlib System System.Core netstandard UnityEngine UnityEngine.CoreModule "
                "UnityEngine.InputLegacyModule UnityEngine.UIModule UnityEngine.PhysicsModule "
                "UnityEngine.ImageConversionModule "
                "UnityEngine.TextRenderingModule UnityEngine.UI Unity.TextMeshPro Assembly-CSharp").split()
        sp.run([csc, "/nologo", "/noconfig", "/nostdlib", "/utf8output", "/target:library", "/out:" + str(dll),
                *["/r:" + str(managed / (x+".dll")) for x in refs], LAB / "VgLab.cs", LAB / "Tas.cs"], check=True)
        sp.run([tool, src, dll, dest / src.name], cwd=managed, check=True)
        shutil.copyfile(src, dest / "original.bin")


def send(folder, commands):
    data = "\n".join(commands) + "\n"
    pending = folder / "commands.txt"
    tmp = folder / (uuid.uuid4().hex + ".tmp")
    tmp.write_text(data, encoding="utf-8")
    try:
        # Publish a complete NTFS file without replacing a pending request.
        if pending.exists():
            raise RuntimeError("Previous batch has not been read")
        os.link(tmp, pending)
    finally:
        tmp.unlink()


HELP = """run font | run combat | run cycle | run <file> | log | exit (detach) | quit (game)
tas 47 | tas 47 here | manual (F8) | pilot | seed 0 | tape on/off | replay firstFrame lastFrame | probe | pace
route x,z[,flags[,radius[,y]]] ... | scene tutorial | scene 0-1 | scene 0-2 | scene menu | restart
pause | step | resume | status | actors | ui | shot <name>
warp x y z | look dx dy | down W Mouse0 | up W Mouse0 | release
wait ms | until floor/revolver/enemies/kill/punch ms | stop (cancel + resume)"""


def execute(folder, line):
    cmd, _, arg = line.strip().partition(" ")
    log = folder / "events.log"
    if cmd == "help":
        print(HELP)
        return
    if cmd == "log":
        print("\n".join(log.read_text(encoding="utf-8").splitlines()[-20:]))
        return
    if cmd == "run" and arg == "cycle":
        commands = ["stop"]
        for i in range(5):
            commands += ["scene 0-2", "wait 4500", "until floor 14000", "wait 550", f"shot hp{i}", "status"]
        commands.append("pause")
    elif cmd == "run":
        script = LAB / (arg + ".txt") if arg in ("combat", "font") else Path(arg.strip('"'))
        commands = script.read_text(encoding="utf-8-sig").splitlines()
    else:
        commands = ["stop", "quit"] if line == "quit" else [line]
    commands = [s.strip() for s in commands if s.strip() and not s.strip().startswith("#")]
    if not commands:
        raise ValueError("Empty script")
    if (folder.parent / "exit.txt").exists():
        raise RuntimeError("Game has exited")
    offset = log.stat().st_size if log.exists() else 0
    send(folder, commands)
    limit = time.monotonic() + 150
    started = False
    while time.monotonic() < limit:
        if log.exists():
            with log.open("rb") as f:
                f.seek(offset)
                lines = f.read().splitlines(keepends=True)
            for raw in lines:
                if not raw.endswith(b"\n"):
                    break
                offset += len(raw)
                event = raw.decode("utf-8", errors="replace").strip()
                print(event, flush=True)
                msg = event.split(" ", 2)[-1]
                if msg.startswith("ERROR "):
                    raise RuntimeError(msg)
                if msg == "manual" and commands == ["manual"]:
                    return
                if msg == "stopped":
                    if started:
                        raise RuntimeError("Cancelled")
                    if commands == ["stop"]:
                        return
                if msg.startswith("> "):
                    started = True
                if msg == "> quit" or (started and msg.startswith("done ")):
                    return
        if (folder.parent / "exit.txt").exists():
            raise RuntimeError("Game exited")
        time.sleep(.12)
    raise TimeoutError("No completion within 150 s. Check log or send stop.")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("command", nargs="*")
    p.add_argument("--root", type=Path, default=SRC / "build/p0")
    p.add_argument("--dir", type=Path)
    a = p.parse_args()
    pointer = a.root / "lab-active.txt"
    if not a.dir and not pointer.exists():
        p.error("Start ULTRAKILL-Lab.cmd and wait for Lab before connecting")
    folder = a.dir or Path(pointer.read_text(encoding="utf-8").strip())
    print(folder)
    if a.command and a.command != ["shell"]:
        execute(folder, " ".join(a.command))
        return
    print(HELP)
    while True:
        try:
            line = input("uk> ").strip()
            if line == "exit":
                return
            if line:
                execute(folder, line)
            if line == "quit":
                return
        except EOFError:
            return
        except KeyboardInterrupt:
            print("Detached from wait. Use stop to cancel scripted input.")
        except (ValueError, RuntimeError, OSError) as e:
            print(e)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, RuntimeError, OSError) as e:
        raise SystemExit(str(e))
