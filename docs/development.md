# VBoxGPU 开发说明

[桌面版图解安装](../README.md) · [工具打包与事务测试](../desktop/README.md) · [Win7 回归](../tests/p0/README.md)

## 两种显示路径

来宾中的 DXVK 将 D3D11 调用转换成 Vulkan 命令。ICD 代理通过 VPG2 连接宿主渲染器，传输命令流，并使用专用共享目录传输大块数据。Host 与 ICD 要使用匹配的构建。

- Fast 路径在宿主侧将离屏图像送入覆盖窗口的 Vulkan 交换链，采用 IMMEDIATE 呈现。覆盖窗口让输入穿透到 VirtualBox。焦点、遮挡或缩放不符合要求时可切换到回传。
- 回传路径将渲染结果读回并使用 LZ4 压缩，来宾通过 GDI 显示。录制来宾完整帧时应禁用 Fast。

## 桌面管理工具

- `desktop/Host.cs` 和 `desktop/Windows.cs` 负责识别虚拟机、连接共享目录、管理鼠标集成和渲染器子进程。
- `desktop/Guest.cs` 和 `desktop/Deploy.cs` 管理每个应用的配置、快捷方式、图形组件临时部署和异常恢复。
- `desktop/Installer.cs` 负责暂存校验、目录切换、回滚及卸载。目录无清单或检测到额外文件时会保留旧副本。应用配置与日志独立于安装目录。
- `desktop/build.py` 校验已构建的 Fast 快照，编译桌面工具并运行事务测试。它需要项目以外的依赖及配套运行库，详见[打包说明](../desktop/README.md#开发与回归)。

[本机截图、游戏和故障测试](automation_framework.md) · [当前计划与历史方案](../ROADMAP.md)

## 项目结构

```
common/
  venus/              命令编解码 (vn_command.h, vn_encoder.h, vn_stream.h)
  vboxgpu_config.h    全局配置（dirty tracking 阈值等）

guest_vk_icd/         Vulkan ICD 代理 → vbox_vulkan.dll (32/64-bit)
  src/icd_dispatch.cpp   Vulkan 入口 + Venus 编码 + flush 策略

host/
  src/
    main_server.cpp      TCP server 模式入口
    vk_bootstrap.cpp     Vulkan 设备初始化
    vn_decoder.cpp       命令解码 + 真实 Vulkan 执行
    host_overlay.cpp     覆盖窗口与回传切换
    win_capture.cpp      画面捕获 + LZ4 压缩回传

scripts/
  disasm_cmdstream.py    命令流反汇编工具

tests/
  dx11_triangle/         静态三角形测试
  dx11_depth_test/       深度测试
  dx11_multi_blend/      多物体 + alpha blend
  p0/                    Win7 回归、应用启动、TAS 和回传帧录制
```

## 单独构建渲染器和 ICD

需要 Windows 10/11 + Visual Studio 2022 + Vulkan SDK 1.3.216.0+。

```bash
# 64-bit（Host server + 64-bit ICD）
cmake -S . -B build -G "Visual Studio 17 2022"
cmake --build build --config Debug --target vbox_host_server
cmake --build build --config Debug --target vbox_vk_icd

# 32-bit ICD（SortTheCourt 等 PE32 游戏需要）
cmake -S . -B build32 -G "Visual Studio 17 2022" -A Win32
cmake --build build32 --config Debug --target vbox_vk_icd
```

## 调试工具

```bash
# 录制命令流 dump
vbox_host_server.exe --dump dumps/sc.bin

# 回放 dump（不需要游戏）
vbox_host_server.exe --replay dumps/sc.bin

# 反汇编命令流
python3 scripts/disasm_cmdstream.py dumps/sc.bin --max-batches 5
```
