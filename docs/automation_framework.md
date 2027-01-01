# 自动化测试入口

| 场景 | 入口 | 运行位置 |
| --- | --- | --- |
| 安装、文件恢复、异常退出 | [桌面版回归](../desktop/README.md#开发与回归) | Windows 构建机与 Win7 来宾 |
| DX11 设备、尺寸变化、故障注入 | [tests/p0/run.py](../tests/p0/README.md) | Windows 开发终端 |
| ULTRAKILL、Heaven 独立测试副本 | [tests/p0/games.py](../tests/p0/README.md) | Windows 宿主机控制虚拟机 |
| 固定路线、人工接管和录像 | [TAS 操作说明](../tests/p0/uklab/TAS.md) | 仅在调试副本运行 |
| Windows 本机窗口识别、输入、帧比较 | [tests/automation](../tests/automation) | 本地交互式 Windows 桌面 |

## 本机测试

在仓库根目录通过开发终端运行下列命令。需要系统 Vulkan 驱动、Visual Studio、Windows SDK、CMake、Python 和 Pillow、NumPy、pywin32。本机 UI 脚本会控制鼠标和键盘，运行时请保留独立测试桌面。

```bat
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DVBOXGPU_BUILD_CAPTURE_HELPER=ON
cmake --build build --config Debug --target capture_helper vbox_host_server
python tests\automation\runner.py sort_the_court --rounds 5
```

需自行提供 tests/SortTheCourt/SortTheCourt.exe 和同目录的匹配运行库及 vbox_icd.json。使用独立副本，确认回环端口 19837 未占用。脚本只停止自己启动的进程。sort_sequence.py 可重放固定的五次回答。两者使用 Windows Graphics Capture 采集游戏窗口。截图和运行日志写到 automation_out。

比较相同视角和相同尺寸的两张图片，可以单独运行

```bat
python tests\automation\diff_frames.py native.png bridge.png --out automation_out\diff
```

输出的像素差异也可能来自动态特效或采样时间。请结合场景判断。Fast 直显时来宾只保留低频副本，需要连续回传帧时关闭 Fast。

## 旧脚本迁移

旧版手动构建批处理、覆盖游戏文件的部署脚本、按进程名强制结束的脚本和依赖已移除截图信号的单次探针已退出当前流程。使用 [开发说明](development.md) 构建，用桌面工具运行应用，复现历史实验可查阅 [desktop-p0 源码](https://github.com/uppet/vboxgpu/tree/desktop-p0)。
