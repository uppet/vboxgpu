# D3D11 视频硬解实验

[网盘场景实测与兼容性分析](../../docs/video-windows.md)

仅在信任的 x64 本机测试环境启用。正式 P0 下载包不包含这项功能。实验目标为独立播放器提交的未加密 H.264、HEVC Main 和 Main10。宿主按 Vulkan 适配器 LUID 匹配硬件 D3D11 设备，检查解码器 GUID、输出格式和码流配置。没有受保护播放、通用 DXVA2 或完整视频处理器支持。

## 构建并启用

1. 参照 [Win7 回归环境](README.md) 准备 DXVK 1676dca、Win7 兼容补丁和加载器。使用单独的 DXVK 工作树，在仓库根目录依次执行以下命令。更新公共协议头后需重新复制并一起编译。
2. 重新构建 x64 的 vbox_host_server、vbox_vk_icd 和 DXVK 的 d3d11.dll、dxgi.dll。宿主 EXE 使用系统 D3D11，放在不含 DXVK 的目录。来宾测试目录使用同批次 DXVK、vbox_vulkan.dll、vbox_icd.json 和 Win7 兼容的 vulkan-1.dll。不要替换系统 DLL。
3. 只在测试用命令行及其子进程中设置环境变量，关闭窗口即可结束配置。不需要安装桌面版或改动默认播放器。运行普通 VPG2 应用时移除 VBOXGPU_VIDEO。视频 ICD 使用 VPG4，旧 Host 无法处理这个握手。请使用相同源码构建的两端。

```bat
git -C third_party/dxvk apply --check ../../tests/p0/dxvk-video.patch
git -C third_party/dxvk apply ../../tests/p0/dxvk-video.patch
copy common\bridge_video.h third_party\dxvk\src\d3d11\
```

## 用独立 Host 验证

在第一个宿主命令窗口运行以下命令。每轮使用空的输出目录和新的日志，保持测试过程串行，避免混入其他会话。不要将端口暴露到外网。

```bat
set VBOXGPU_LOOPBACK_ONLY=1
set VBOXGPU_MAX_SESSIONS=10
set VBOXGPU_LARGE_UPLOADS=1
set VBOXGPU_VIDEO=1
build\host\RelWithDebInfo\vbox_host_server.exe 39839 > video.log 2>&1
```

在另一个宿主窗口从仓库根目录执行。不要在这个窗口继承其他实验变量。示例中的 lab 目录包含上文的来宾组件和支持 D3D11VA、libx264、libx265 的 x64 FFmpeg。测试会覆盖指定目录内的同名测试文件。检查结束后关闭测试 Host。

```bat
python tests\p0\video.py generate fixtures --ffmpeg lab\ffmpeg.exe
python tests\p0\video.py decode fixtures --ffmpeg lab\ffmpeg.exe --port 39839
python tests\p0\video.py check fixtures --log video.log
```

Win7 测试沿用同一批 MP4。可在来宾运行 decode 并加 `--host 10.0.2.2 --label w7 --out results`，或用 Win7 兼容的 FFmpeg 手动执行下列命令。先在测试组件目录设置环境变量，示例使用默认 NAT。HEVC Main 与 AVC 的像素格式均为 nv12，Main10 使用 p010le。

```bat
set VBOXGPU_VIDEO=1
set VBOX_GPU_HOST=10.0.2.2
set VBOX_GPU_PORT=39839
set VK_ICD_FILENAMES=%CD%\vbox_icd.json
set VK_LOADER_LAYERS_DISABLE=*
set DXVK_CONFIG=d3d11.disableDirectImageMapping = True
set VBOXGPU_DXVK_BATCH=1
for %c in (avc hevc) do ffmpeg -threads 1 -hwaccel d3d11va -hwaccel_output_format d3d11 -i %c.mp4 -vf hwdownload,format=nv12 -f framemd5 -y %c-w7.md5
ffmpeg -threads 1 -hwaccel d3d11va -hwaccel_output_format d3d11 -i main10.mp4 -vf hwdownload,format=p010le -f framemd5 -y main10-w7.md5
```

将三个结果放入宿主 results 目录，执行 `python tests/p0/video.py check fixtures --out results --label w7 --log video.log`。检查器要求每组恰好 12 帧、时间戳和每帧原始数据的长度与校验值一致，同时要求日志中每种编码均创建并实际使用了硬件解码器。FFmpeg 过滤器强制读回硬件帧。该检查无法测量播放器的显示帧率或判断是否丢帧。

## 跨进程共享测试

在 x64 VS 命令行编译，将 shared.exe 放到上述来宾组件目录，设置与 FFmpeg 相同的环境变量。父子进程需要连接同一个专用 Host。每次预期三行 PASS，退出码为 0。

```bat
cl /EHsc /MT /std:c++17 tests\p0\shared_texture.cpp /Fe:shared.exe d3d11.lib dxgi.lib
```

从组件目录运行 `shared.exe`。父进程写入 128×72 BGRA 图案，子进程打开纹理、逐像素读回、改写，再由父进程逐像素验证。覆盖传统 GetSharedHandle / OpenSharedResource、带 IDXGIKeyedMutex 的传统句柄、可继承的匿名 NT 句柄 CreateSharedHandle / OpenSharedResource1。带锁测试包含错误键超时和超过 32 位的键。

## 视频与共享边界

- 用 `video.py check fixtures --log video.log --require-interop` 要求三种编码在各自第 3 帧记录 gpuShare=1，同时检查上述 36 帧。专用日志需只含本轮串行测试。codec=0、1、2 依次对应 H.264、HEVC Main 和 Main10。只记录前三帧和后续每 60 帧。
- D3D11 硬解参考帧留在宿主。当前切片经 GPU 复制到 NV12 或 P010 共享纹理，Vulkan 导入同一块显存，再由 GPU 复制到目标图像。两种 API 交接时无 CPU 像素读回，整个流程仍有两次 GPU 复制，通常通过 GPU 围栏同步。无法导入时走暂存区。宿主设置 VBOXGPU_DISABLE_INTEROP=1 可测试回退。单次最多 9 MiB、四个解码器、每个数组最多 64 层。
- 跨进程共享只在同一个受信任 VPG4 渲染器内有效。每个来宾句柄对应宿主的资源标识，宿主在 Vulkan 设备间共享专用显存。仅支持部分格式的单层、单 mip、非 MSAA 2D 纹理。匿名 NT 句柄依赖至少一个存活的纹理，未支持命名对象和任意原生进程。互斥由宿主按键和持有者协调，释放时等待 GPU。未向应用开放通用 Vulkan Win32 外部句柄扩展。
- 配套宿主可在专用的 VBOXGPU_BULK_DIR 写入 batch-lz4-v1.txt，允许来宾尝试 LZ4 压缩大批量命令。显式读回、UI 合成和 GDI 显示仍会传输像素。视频模式强制锁定 D3D11 即时上下文，避免查询与提交同时改动命令块。

## 大帧回读与多窗口回归

从仓库根目录使用 x64 VS 开发者命令行编译。把两个 EXE 放入测试组件目录，和 shared.exe 一样连接专用 Host。以下测试也可在 Windows 宿主本机通过回环地址运行，将来宾环境变量中的 VBOX_GPU_HOST 改成 127.0.0.1。请在组件目录设置 VK_ICD_FILENAMES，并将 VBOXGPU_ICD_LOG 指向可写的新日志文件。

```bat
cl /EHsc /MT /O2 /utf-8 tests\p0\video_bgra.cpp d3d11.lib
cl /EHsc /MT /O2 /utf-8 tests\p0\video_windows.cpp user32.lib gdi32.lib d3d11.lib dxgi.lib
```

在测试组件目录中依次运行。不要在双窗口测试期间遮挡两个色块。主屏应至少为 800×600。

```bat
set VBOXGPU_OVERLAY=0
set VBOXGPU_VIDEO_WINDOWS=1
set VBOXGPU_LOCAL_BGRA_MODULE=
set "VBOXGPU_ICD_LOG=%CD%\video-windows.log"
video_bgra.exe
set VBOXGPU_LOCAL_BGRA_MODULE=video_bgra.exe
video_bgra.exe --expect-local
set VBOXGPU_LOCAL_BGRA_MODULE=
video_windows.exe
```

- 第一项必须成功打开 1920×1080 共享纹理，并检查 3840×1608、3840×2160 的分块读回。测试对每行首尾两个像素进行检查。
- 第二项专门验证兼容模式。VBOXGPU_LOCAL_BGRA_MODULE 指定当前进程中已经加载的模块名。仅匹配时，传统 BGRA8 共享渲染目标按本地纹理处理，获取共享句柄应返回 E_INVALIDARG。此选项会削弱匹配进程的共享能力，默认留空。测试用自身 EXE 演示作用域，无需第三方应用。
- VBOXGPU_VIDEO_WINDOWS=1 启用单路多窗口呈现。第三项让两个不同尺寸的窗口轮流显示，隐藏窗口持续提交红色。第一轮可见窗口为绿色，第二轮为蓝色。每轮预热 20 次后从客户区取样 50 次，要求两轮都为 unexpected=0，进程正常退出。检查日志里两个交换链分别出现 `visible=0 output=0` 和 `visible=1 output=1`。如果没有这个记录，即使屏幕颜色正确也不能说明测到了虚拟显卡。
- 另有一个已知失败用例 `video_windows.exe --clear`。它用 ClearRenderTargetView 替代默认的 UpdateSubresource，只清屏后直接呈现。在测试环境里返回黑色，原因待定位。请保留两种模式的独立结果。

## 性能排查

- 支持 ID3D11Device5 与 Vulkan 外部信号量的宿主可用同一条时间线在 GPU 上交接。三个命令缓冲按完成值复用。设置 VBOXGPU_VIDEO_SYNC=1 强制同步路径，VBOXGPU_DISABLE_INTEROP=1 可测试 CPU 暂存。使用 `video.py check fixtures --log video.log --require-timeline` 同时核对共享显存和围栏。测试普通 CPU 回退时去掉这项要求。
- 专用日志里的 [Video] 是解码提交。[Overlay] 的 presented 包含重复帧。它们都不能单独证明屏幕帧率。
- 来宾 icd.log 的 [VideoStats] 中 frame、promote、describe、keyed、drain、download 按调用次数/累计微秒记录，watchUs 是扫描和打包映射内存的累计时间。raw 和 wire 只统计应用请求的暂存读回，不包含普通窗口回传。
- 单独运行渲染器时设置 VBOXGPU_VIDEO_TRACE=1 可记录共享资源、颜色目标、描述符和复制方向。描述符记录不能证明着色器实际采样。
