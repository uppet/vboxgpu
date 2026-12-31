# VBox GPU Bridge

为 VirtualBox Windows 7 虚拟机提供 DX11 级别 3D 加速。

## 工作原理

```
Guest (VM)                               Host (物理机)
┌──────────────────────┐                ┌──────────────────────┐
│ DX11 App (32/64-bit) │                │                      │
│   ↓                  │                │  Venus Decoder       │
│ DXVK 2.7.1           │    TCP loopback│   ↓                  │
│  (DX11 → Vulkan)     │ ─────────────→ │  Host Vulkan GPU     │
│   ↓                  │  Venus 命令流  │   ↓                  │
│ ICD Proxy            │ ←───────────── │  LZ4 压缩帧回传      │
│ (vbox_vulkan.dll)    │  压缩帧数据    │  回传至 Guest 显示   │
└──────────────────────┘                └──────────────────────┘
```

Guest 侧的 DXVK 将 DX11 调用翻译为 Vulkan，经我们的 ICD 代理拦截后序列化为 Venus 命令流，通过 TCP 传输到 Host，Host 解码后调用真实 Vulkan GPU 渲染，渲染结果 LZ4 压缩后回传 Guest 显示。

## 最近一次 Win7 实测

ULTRAKILL Demo 1.05 在 Windows 7 SP1 虚拟机里跑完了普通难度的六关，从 0-1 一直到致谢画面。宿主机使用 Radeon RX 9070 XT。TAS 在本次运行中没有人工接管，保留了检查点恢复和一次同关重载。

这次以 1280×720 运行，关闭像素化、简化部分特效。按来宾成功绘制的完整活动秒统计，平均 41.97 FPS，744 秒中有 24 秒低于 30 FPS。录制工具在来宾最终显示之前采样，文件的 60 FPS 时间轴不能用来推算游戏帧率。

[录像说明和章节](tests/p0/uklab/DEMO.md) · [Win7 构建和回归](tests/p0/README.md) · [TAS 脚本及录制](tests/p0/uklab/TAS.md)

当前测试包使用配套的 VPG2 Host 和 ICD。控制消息经 TCP 传送，在可信的本地虚拟机中可用临时共享目录传输大块数据。请同时更新两端。

### 已验证游戏
| 游戏 | 引擎 | 架构 | 状态 |
|------|------|------|------|
| SortTheCourt | Unity 5.3 | 32-bit | ✓ 60 FPS 可玩 |
| ULTRAKILL Demo 1.05 | Unity | 64-bit | Win7 720p 普通难度六关通过，仍有掉帧，画面兼容性待继续验证 |

### 已完成功能

**渲染核心**
- [x] Vulkan ICD 代理框架（Vulkan 1.3, 60+ 扩展，DXVK 2.7.1 兼容）
- [x] Venus 命令流编解码（完整 Vulkan 命令子集）
- [x] Dynamic Rendering（VK_KHR_dynamic_rendering）
- [x] 深度测试（5 个深度动态状态 + depth attachment）
- [x] Alpha blend（全 blend state 序列化）
- [x] BDA (BufferDeviceAddress) 同步转发（DXVK 2.7.1 必需）
- [x] 大型 mapped memory 传输（16MB+ descriptor heap 全量 flush）

**GPU 资源序列化**
- [x] Image / Memory / ImageView / Sampler
- [x] Buffer（含 SHADER_DEVICE_ADDRESS）
- [x] DescriptorSet / DescriptorLayout / PipelineLayout
- [x] Swapchain / Framebuffer / RenderPass
- [x] 资源销毁全链路（15 个 vkDestroy*/vkFreeMemory）

**传输层**
- [x] TCP loopback（Host server 独立线程，窗口始终响应）
- [x] 命令流录制/回放（--dump / --replay 模式）
- [x] 画面回传：LZ4 压缩 + 异步 recv + GDI StretchDIBits（~60 FPS）
- [x] 双缓冲 readback（GPU copy 与 CPU 发送流水线化）

**兼容性**
- [x] 32-bit ICD（build32 目录，支持 PE32 游戏）
- [x] Venus codegen 框架（59/67 API 可自动生成，按需集成）

### 待完成（M1.6 剩余 / M2 规划）
- [ ] Stencil test
- [ ] Mipmap 生成/采样
- [ ] 多 Render Target (MRT)
- [ ] Mapped memory 增量传输（dirty tracking 优化，当前全量）
- [ ] 更多像素格式（BC 压缩纹理、R16、R32F）
- [ ] 阶段二：WDDM UMD 驱动下沉（脱离 DXVK 魔改）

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
    win_capture.cpp      画面捕获 + LZ4 压缩回传

scripts/
  disasm_cmdstream.py    命令流反汇编工具

tests/
  dx11_triangle/         静态三角形测试
  dx11_depth_test/       深度测试
  dx11_multi_blend/      多物体 + alpha blend
  SortTheCourt/          Unity 5.3 游戏测试
  UltraKill/             本地游戏副本，需自行准备
  p0/                    Win7 回归、应用启动、TAS 和回传帧录制
```

## 构建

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

## 运行（SortTheCourt 示例）

```bash
# 1. 部署 32-bit ICD
cp build32/guest_vk_icd/Debug/vbox_vulkan.dll tests/SortTheCourt/

# 2. 启动 Host server
build/host/Debug/vbox_host_server.exe

# 3. 启动游戏（新终端）
export VK_ICD_FILENAMES='S:\bld\vboxgpu\tests\SortTheCourt\vbox_icd.json'
export VK_LOADER_LAYERS_DISABLE='*'
cd tests/SortTheCourt && ./SortTheCourt.exe -screen-width 800 -screen-height 600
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

## 许可证

GPLv3（与 VirtualBox 一致）
