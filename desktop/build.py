"""Build the desktop preview from the frozen overlay-fast-v1 runtime on Windows."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import zipfile
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
BASE = "9d9e047360711171172ccf5235fd10134109d36e"
DLLS = ("d3d11.dll", "dxgi.dll", "vbox_vulkan.dll", "vbox_icd.json",
        "vulkan-1.dll", "d3dcompiler_47.dll")
X86 = {
    "dxgi.dll": "53defc65dd2e53d05924a960c0891e15692ca8780ed0509a1a7efda71f4d631e",
    "d3d11.dll": "7406e13d2694244499783d2e9fb1be285b6324890a348137fe5b5042c64b5913",
    "vulkan-1.dll": "07023c94a4ffa2c4aaea17dd0860a52d613254fedb366342868de3e08b24f9e4",
    "d3dcompiler_47.dll": "7dbfbe65db71ac123d58c07f519bfd79f5019724df5d8d0b49c9f73901cfd1d1",
}


def sha(file):
    return hashlib.sha256(file.read_bytes()).hexdigest()


def checked(src, dst, expected, machine):
    if sha(src) != expected:
        raise ValueError(f"Unexpected build of {src}")
    if src.suffix in (".dll", ".exe"):
        raw = src.read_bytes()
        pos = int.from_bytes(raw[60:64], "little")
        if raw[pos:pos+6] != b"PE\0\0" + machine.to_bytes(2, "little"):
            raise ValueError(f"Wrong architecture: {src}")
    shutil.copyfile(src, dst)
    if sha(dst) != expected:
        raise ValueError(f"Copy failed: {dst}")


def package(folder, dest):
    with zipfile.ZipFile(dest, "w", zipfile.ZIP_DEFLATED) as z:
        for path in sorted(folder.rglob("*")):
            if path.is_file():
                z.write(path, path.relative_to(folder.parent))
    print(dest, sha(dest))


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--runtime", required=True, type=Path)
    p.add_argument("--out", required=True, type=Path)
    p.add_argument("--loader", type=Path, default=REPO.parent / "vulkan-loader-win7")
    p.add_argument("--sdk", type=Path, default=Path(os.environ["ProgramFiles(x86)"]) /
                   "Windows Kits/10/Redist/D3D/x86")
    args = p.parse_args()
    src, out = args.runtime.resolve(), args.out.resolve()
    meta = json.loads((src / "manifest.json").read_text())
    small = json.loads((src / "manifest32.json").read_text())
    if meta["main"]["commit"] != BASE or sha(src / "manifest.json") != small["manifest"]:
        raise ValueError("Expected matched overlay-fast-v1 manifests")
    host = out / "Host"
    guest = host / "Guest"
    host.mkdir(parents=True, exist_ok=False)
    server = Path("build/host/RelWithDebInfo/vbox_host_server.exe")
    checked(src / server, host / server.name, meta["sha256"][str(server)], 0x8664)
    manifest = []
    for arch in ("x64", "x86"):
        (guest / arch).mkdir(parents=True)
        for name in DLLS:
            if arch == "x64":
                file = src / "guest" / name
                digest = meta["sha256"][str(file.relative_to(src))]
            elif name in small:
                file = src / "guest32" / name
                digest = small[name]
            else:
                folder = {"vulkan-1.dll": args.loader / "build32/loader/Release",
                          "d3dcompiler_47.dll": args.sdk}.get(name, REPO / "third_party/dxvk-bin/x32")
                file, digest = folder / name, X86[name]
            checked(file, guest / arch / name, digest, 0x8664 if arch == "x64" else 0x14c)
            manifest.append(f"{arch}/{name} {digest}\n")
    (guest / "runtime.txt").write_bytes("".join(manifest).encode())
    (host / "runtime.id").write_text(sha(guest / "runtime.txt"), encoding="ascii")
    (guest / "licenses").mkdir()
    for source, name in [(REPO / "LICENSE", "GPL-3.0.txt"),
                         (HERE / "NOTICE.md", "NOTICE.md"),
                         (REPO / "third_party/dxvk/LICENSE", "DXVK.txt"),
                         (args.loader / "LICENSE.txt", "Vulkan-Loader.txt")]:
        shutil.copyfile(source, guest / "licenses" / name)
    license_text = (REPO / "common/third_party/lz4/lz4.c").read_text().split("*/", 1)[0]
    (guest / "licenses/LZ4.txt").write_text(license_text[2:], encoding="utf-8")
    (guest / "Install.cmd").write_text((HERE / "Install.cmd").read_text("ascii"), encoding="ascii")
    (host / "Install-Host.cmd").write_text((HERE / "Install-Host.cmd").read_text("ascii"), encoding="ascii")
    shutil.copyfile(HERE / "README.md", host / "README.md")
    shutil.copyfile(HERE / "README.md", guest / "README.md")
    net = Path(os.environ["WINDIR"]) / "Microsoft.NET"
    fw = net / "Framework64/v4.0.30319"
    options = ["/nologo", "/codepage:65001", "/target:winexe", "/optimize+", "/warnaserror"]
    subprocess.run([net / "Framework/v3.5/csc.exe", *options, f"/out:{guest / 'VBoxGPU.exe'}",
                    "Common.cs", "Deploy.cs", "Guest.cs"], cwd=HERE, check=True)
    refs = [f"/r:{fw / 'WPF' / name}.dll" for name in
            ("UIAutomationClient", "UIAutomationTypes", "WindowsBase")]
    subprocess.run([fw / "csc.exe", *options, "/platform:x64", *refs,
                    f"/out:{host / 'VBoxGPU.Host.exe'}", "Common.cs", "Windows.cs", "Host.cs"],
                   cwd=HERE, check=True)
    with tempfile.TemporaryDirectory() as tmp:
        test = Path(tmp) / "Test"
        shutil.copytree(guest, test)
        binary = test / "TransactionTest.exe"
        subprocess.run([fw / "csc.exe", "/nologo", "/codepage:65001", "/define:TRANSACTION_TEST",
                        f"/out:{binary}", "Common.cs", "Deploy.cs", "TransactionTest.cs"],
                       cwd=HERE, check=True)
        subprocess.run([binary], cwd=test, check=True)
    package(host, out / "VBoxGPU-Desktop-P0.zip")
    package(guest, out / "VBoxGPU-Guest-P0.zip")


if __name__ == "__main__":
    main()
