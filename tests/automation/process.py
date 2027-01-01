"""Local tests only stop processes started here."""

import os
import subprocess
import time
from pathlib import Path

HOST_SERVER_EXE = Path(__file__).resolve().parents[2] / "build/host/Debug/vbox_host_server.exe"
HOST_SERVER_CWD = Path(__file__).resolve().parents[2]

_LOG_DIR = HOST_SERVER_CWD / "automation_out"
HOST_LOG = _LOG_DIR / "auto_host_err.txt"


def _host_env():
    """Host 环境：清除 VK_ICD / VK_LOADER 变量。"""
    env = dict(os.environ)
    for key in list(env):
        if key.startswith(("VK_ICD", "VK_LOADER", "VK_DRIVER", "VBOXGPU_", "VBOX_GPU_")):
            del env[key]
    return env


class HostServer:
    def __init__(self):
        self._proc = None

    def ensure_running(self):
        if self.is_alive():
            return
        env = _host_env()
        env.update(VBOXGPU_LOOPBACK_ONLY="1", VBOXGPU_MAX_SESSIONS="1")
        _LOG_DIR.mkdir(parents=True, exist_ok=True)
        with HOST_LOG.open("wb") as log:
            self._proc = subprocess.Popen([str(HOST_SERVER_EXE), "19837"], cwd=HOST_SERVER_CWD,
                                          env=env, stdout=log, stderr=log)
        deadline = time.monotonic() + 10
        while self.is_alive() and time.monotonic() < deadline:
            if b"Listening on port 19837" in HOST_LOG.read_bytes():
                return
            time.sleep(0.2)
        self.stop()
        raise RuntimeError(f"Local renderer failed to start. Inspect {HOST_LOG}")

    def stop(self):
        if self.is_alive():
            self._proc.terminate()
            self._proc.wait(timeout=5)
        self._proc = None

    def is_alive(self):
        return self._proc is not None and self._proc.poll() is None

    @property
    def log_path(self):
        return HOST_LOG

    def __enter__(self):
        self.ensure_running()
        return self

    def __exit__(self, *_):
        self.stop()


class GuestProcess:
    """Manages a guest DX11 application.

    ICD env vars are derived automatically from exe_path.parent:
      VK_ICD_FILENAMES = <exe_dir>\\vbox_icd.json
    so vbox_vulkan.dll + vbox_icd.json must live alongside the exe.
    """

    def __init__(self, exe_path: Path, extra_env: dict = {}, extra_args: list = []):
        self.exe_path = exe_path
        self.extra_args = extra_args
        self.cwd = exe_path.parent
        self._stem = exe_path.stem
        self.env = {
            **_host_env(),
            "VBOX_GPU_HOST": "127.0.0.1",
            "VBOX_GPU_PORT": "19837",
            "VK_ICD_FILENAMES": str(exe_path.parent / "vbox_icd.json"),
            "VK_LOADER_LAYERS_DISABLE": "*",
            **extra_env,
        }
        self._proc = None
        self._stdout_f = None
        self._stderr_f = None

    def start(self):
        if self._proc is not None:
            return
        _LOG_DIR.mkdir(parents=True, exist_ok=True)
        self._stdout_f = open(_LOG_DIR / f"auto_{self._stem}_out.txt", "w")
        self._stderr_f = open(_LOG_DIR / f"auto_{self._stem}_err.txt", "w")
        self._proc = subprocess.Popen(
            [str(self.exe_path)] + self.extra_args,
            cwd=str(self.cwd),
            env=self.env,
            stdout=self._stdout_f,
            stderr=self._stderr_f,
        )

    def stop(self, timeout: float = 5.0):
        if self._proc is None:
            return
        self._proc.terminate()
        try:
            self._proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self._proc.kill()
            self._proc.wait(timeout=5)
        self._proc = None
        for f in (self._stdout_f, self._stderr_f):
            if f:
                try: f.close()
                except Exception: pass
        self._stdout_f = self._stderr_f = None

    def is_alive(self):
        return self._proc is not None and self._proc.poll() is None

    def __enter__(self):
        self.start()
        return self

    def __exit__(self, *_):
        self.stop()
