# Win7 x64 DX11 回归

目标是验证 Win7 SP1 进程的 D3D11 设备、绘制、回传、窗口尺寸和异常路径。GPU 指令仍由 Host 上的 Vulkan 驱动执行。不能用此结果证明原生 Win7 WDDM、特定显卡驱动、跨进程共享纹理或整套 D3D11 API 兼容。

夸克独立播放器的硬件解码实验见 [D3D11 视频回归](video.md)，包括 DXVK 补丁、三种码流逐帧验证和共享纹理限制。

## 在这台 Windows Host 上重跑

在有 CMake、Git、VS 2022、Windows SDK 和 Vulkan SDK 的 Windows 开发终端中执行。请用原生 Windows Python 3.10+。先登录 w7，保持桌面解锁、英文输入法、屏幕至少 1920×1080，运行期间留出虚拟机键盘。自动模式通过 VirtualBox 给来宾发送 Win+R 和测试命令。加 --manual 可以改成自己在来宾中执行控制台显示的命令，每一轮的临时路径都不同。

```bat
cd /d S:\bld\vboxgpu
C:\Python313\python.exe tests\p0\run.py all --root S:\bld\vboxgpu_p0_20261231\games-final
```

用 build、local 或 guest 替换 all 可分别构建、进行本机回归或使用已构建清单验证 Win7。默认虚拟机为 w7，可用 --vm 指定。脚本不会开关机或处理登录。Host 只在回环地址 19837 监听，VirtualBox NAT 来宾通过 10.0.2.2 访问。需要 Guest Additions、可用的临时共享文件夹和 NAT 的 LocalhostReachable。脚本挂载只读测试包与独立可写结果目录，结束时撤销挂载并关闭自己启动的 Host。来宾保留每轮独立的 %TEMP%\\vgp0-* 目录，便于排查。

## 依赖及构建

- 主仓、当前 third_party/dxvk 工作树及子模块、相邻的 vulkan-loader-win7 工作树。DXVK 基线为 1676dca，加载器基线为 8fdc21e，使用后者已有的 build/loader/Release/vulkan-1.dll。脚本会重新构建 DXVK、Host、ICD 和测试程序。ICD 与测试程序静态链接 Release CRT。
- 在干净的 DXVK 基线 1676dca 上，从主仓根目录执行 `git -C third_party/dxvk apply ../../tests/p0/dxvk-presenter.patch ../../tests/p0/dxvk-win7.patch`。前者包含呈现等待超时和交换链日志，后者把九个可选 D3DKMT 入口改为动态解析，缺少入口时返回 STATUS_NOT_SUPPORTED。已有修改的工作树请先用 `git apply --check` 核对，避免重复应用。
- 可通过 VBOXMANAGE、MINGW64_BIN 和 VULKAN_SDK 指定本机安装。Windows SDK 的 x64 d3dcompiler_47.dll 取自 Windows Kits/10/Redist/D3D/x64。测试只在独立目录运行，不替换系统 DLL。
- 使用同一 manifest.json 的 Host、ICD、DXVK、Loader 和测试程序。新 ICD 在创建实例时需要支持 VPG2 的 Host，不能与早期服务器混用。握手传递所选适配器身份，尚未逐项协商所有 Vulkan 特性。
- 读取 manifest.json 可核对二进制和源代码差异摘要。完整检查通过才会写入对应运行目录下的 pass.json。日志分别在 host.log 和 out 目录，屏幕采样点取自来宾解压后的 BGRA 缓冲，位于 GDI 缩放之前。

## 验收

1. local 正常轮执行 180 帧一档、30 次切换。其余正向轮执行 24 帧一档、30 次切换。初始尺寸和此后每次切换都必须收到新画面，检查尺寸、背景及中心插值色，确认 D3D feature level 至少 11_0、五个模块均为应用目录版本。
2. 注入轮由 Host 在第 3 次描述符分配返回一次 VK_ERROR_OUT_OF_POOL_MEMORY。检查 DXVK 在已有池失败后换池并成功重试，后续自然池耗尽也要完成换池。失败句柄不会交给上层。
3. 本机反向测试人为令第一次 resize 失败，预期退出码 7，禁止 PASS。错误返回、异常、窗口被提前关闭、测试超时都不能算成功。
4. 出现加载错误或超时时，先看 Win7 桌面提示、out/exit.txt 和 DXVK 日志。Host 日志中的 batches/s 只表示命令批吞吐。测试结果不能当作性能基准。

正向轮另检查图像绑定偏移、驱动对齐要求和非零回传帧号严格递增，允许跳帧。本机 batch 轮只在测试子进程开启 VBOXGPU_DXVK_BATCH=1。此选项为 DXVK 的大型、可整体重置的池按布局预取集合，可能更早用完某类描述符，默认关闭。单个请求仍等待 Host 确认。批量耗尽时可缩回单个请求。故障注入轮保持逐次申请，单独验证换池。

## 两款应用验证

VPG2 的图像查询独立于绘制命令，查询不推进回传帧，也不写入录制。Host 和 ICD 必须一起升级。不要把 VPG2 的 ICD 与旧的 Host 混装。测试时在虚拟机里复制应用到临时目录，保留原安装和存档。在副本的可执行文件旁运行以下命令，先按下文配置本地 ICD 和 NAT。两个应用均可在各自的命令窗口中设置 `set VBOXGPU_DXVK_BATCH=1`。

- Heaven 4.0 使用已有 Win7 x86 DXVK 和 Loader，在 bin 目录替换为 x86 ICD 和 JSON。需要保留 unigine.cfg。在主机开发终端的仓库根目录用以下命令另建 32 位 ICD，输出在 build32-games/guest_vk_icd/RelWithDebInfo。SDK 路径按本机安装调整。

```bat
set CL=-utf-8
cmake -S . -B build32-games -A Win32 -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DVulkan_LIBRARY=C:/VulkanSDK/1.3.216.0/Lib32/vulkan-1.lib
cmake --build build32-games --config RelWithDebInfo --target vbox_vk_icd
```

- ULTRAKILL 使用下文的 x64 应用包。检查 0-1 关卡的滑铲、武器拾取、开火和击中反馈。Heaven 需看到真实三维场景，按 Enter 切换场景并检查材质、光照、阴影。启动参数分别如下。

```bat
Heaven.exe -data_path ../ -engine_config ../data/heaven_4.0.cfg -system_script heaven/unigine.cpp -sound_app openal -video_app direct3d11 -video_mode -1 -video_width 1280 -video_height 720 -video_fullscreen 0 -extern_define RELEASE
ULTRAKILL.exe -force-d3d11 -screen-fullscreen 0 -screen-width 1280 -screen-height 720
```

## 启动单个游戏和测量表现

在上面的 x64 构建完成后，用同一个目录构建 Win32 ICD。每次重新生成 manifest.json 后都要重做 build32。一次只运行一个应用，保持 Windows 控制台打开，正常退出游戏后等脚本收尾。

~~~bat
cd /d S:\bld\vboxgpu
set "VG=S:\bld\vboxgpu_p0_20261231\games-final"
C:\Python313\python.exe -Bu tests\p0\games.py build32 --root "%VG%"
C:\Python313\python.exe -Bu tests\p0\games.py heaven --root "%VG%"
C:\Python313\python.exe -Bu tests\p0\games.py ultrakill --root "%VG%"
~~~

- 只在可信任的 w7 上运行，桌面需解锁并可接收 Win+R。除了上面的网络和 Guest Additions 要求，来宾还要有 C:\Apps\Heaven Benchmark 4.0（bin 里已配套 Win7 x86 DXVK、Vulkan Loader）或 C:\moded\ultrakill。Heaven 复用现有 x86 DXVK 和 Loader，manifest32.json 校验配套清单及新 ICD。ULTRAKILL 使用清单内的 x64 组件。
- 每轮把程序复制到来宾 %TEMP%\vg-app-*。正常退出后把日志和副本中的 Saves 复制到对应轮次的 out，删除临时游戏目录。不会将进度写回安装目录。原游戏仍可能在用户配置目录和注册表里保存设置。出现异常时查看 copy.log、path.txt 和 host.log。确认应用已退出后再处理残留副本。
- Heaven 点击 Benchmark 跑完 26 个场景，查看 out/log.html 的引擎统计。ULTRAKILL 建议用相同存档反复跑 0-1 开场、滑铲、拾枪和第一场战斗。out/blits.json 按 ICD 启动后的整秒统计 GDI 成功写入，包含加载、菜单和暂停。按 out/icd.log 的 [Blit] us= 时间戳截取实玩区间。GDI 计数不能证明显示器实际扫描了每一帧。
- 脚本仅对子进程启用快速传输。VBOXGPU_BULK_DIR 两侧指向本轮独立的共享目录，Host 设置 VBOXGPU_LOOPBACK_ONLY=1。每个方向各 4 个槽位，默认每槽 16 MiB。Heaven 启动器单独设置 VBOXGPU_LARGE_UPLOADS，将上传槽位扩大到 40 MiB，回传仍为 16 MiB，临时空间合计 224 MiB。使用同一版 Host 和 ICD。8 KiB 至对应槽位上限的报文可走共享文件，其余数据仍走 TCP，帧顺序与响应由 TCP 控制。仅限可信应用及虚拟机。普通 TCP 模式两边都不设置该目录。
- VBOXGPU_DXVK_BATCH=1 适用于大池。无 flags 及 pNext、至少 512 个集合的池按布局分批申请，单批从 8 增长至 256，对特定 DXVK 池额外扩大物理容量。保留逐项申请作为回退路径。VBOXGPU_BLIT_STATS=1 开启 GDI 时间戳。
- Host 使用每个应用独立的 VBOXGPU_PIPELINE_CACHE，位于 --root 下，来宾共享目录以外。首次使用或设备、驱动缓存标识变化时需要重新编译。若要复测冷启动，在关闭程序后移走对应的 .vkcache 文件。直接运行 Host 时可用 VBOXGPU_PROFILE=1 开启逐命令计时，VBOXGPU_VALIDATE=1 开启已安装的验证层。两者都会影响性能，游戏启动器默认清除这些调试变量。在 games.py heaven 或 ultrakill 命令后添加 --validate，可单独要求 Host 启用已安装的 Vulkan 验证层，查看 host.log。不要把该轮与跑分混用。

### 排查手动视角延迟

`games.py` 启动游戏时默认启用 `VBOXGPU_LOW_LATENCY=1`。Host 发出响应后立即等待本帧的读回栅栏，完成后开始无损压缩。协议仍然要等下一次请求才能带回压缩好的画面。设置 `VBOXGPU_LOW_LATENCY=0` 可对照上一帧读回和默认 LZ4 速度。两种模式均复用压缩缓冲区。独立 Host 和 `run.py` 回归默认保持原时序。回归时可显式开启低延迟模式。

Win7 游戏启动器还会默认设置 `VBOXGPU_WIN7_BASIC=1`。如果来宾桌面合成已开启，游戏连接后会通过 DwmEnableComposition 暂停合成，整个 Win7 桌面的 Aero 外观会暂时改变，可能出现系统提示。仅在游戏进程存活时生效。需要保留 Aero 或复测时，启动前在 Windows 命令提示符执行 `set VBOXGPU_WIN7_BASIC=0`。两个开关互相独立。检查来宾 `out/icd.log` 的 `Win7 DWM composition=0 hr=0x00000000` 和 `host.log` 的 `Low latency`，确认启用状态。

在 Windows 命令提示符里启动 ULTRAKILL Lab，固定 1280×720 和相同画质。通过 Lab 控制台执行 `scene 0-2`，等玩家落地，保持游戏窗口前台，鼠标集成关闭，停止其他操作。第二个命令提示符可运行以下脚本，需要 pywin32。

~~~bat
C:\Python313\python.exe -B tests\p0\uklab\latency.py --vm w7 --roi 120 71 235 45 --count 50
~~~

示例矩形使用 480×270 缩略图坐标，适用于 1920×1080 桌面上居中的 720p 窗口。窗口移动时要重选无动画、无 HUD 且转向时颜色明显变化的区域。脚本先测一秒静止噪声，再交替向虚拟机发送水平相对位移。每次记录到来宾显示缓冲区首次显著变化的时间，最多等 400 毫秒。检查 detected、静止噪声及采样耗时，缺失样本需单列。截图轮询本身有开销，结果不包括物理鼠标、宿主 GUI 和显示器扫描。比较时固定同一场景和矩形。

### Host Overlay 实验模式

适用于本机 VirtualBox 7.2.6 图形界面和单屏 Win7 来宾。默认启动方式保持原来宾回显。使用配套的 x64 Host、x64 和 x86 ICD，在已有 P0 构建及 build32 完成后，从仓库根目录运行以下命令之一。此处 VG 指向本次独立构建目录。

~~~bat
set "VG=S:\bld\vboxgpu_p0_20261231\overlay"
C:\Python313\python.exe -Bu tests\p0\games.py ultrakill --overlay --root "%VG%"
C:\Python313\python.exe -Bu tests\p0\games.py heaven --overlay --root "%VG%"
~~~

- 让 w7 位于前台，VirtualBox 使用 100% 缩放，完整显示来宾桌面。进入 ULTRAKILL 后点击窗口捕获鼠标，默认 Right Ctrl 释放。鼠标捕获仍由 VirtualBox 管理。可用 `--keep-mouse-integration` 保留原来的鼠标集成状态。
- 仅对带 `--overlay` 的会话发送可选的客户区坐标。Host 由启动器锁定目标 VM 窗口，并在同一 GPU 队列上把离屏图像复制到独立 Vulkan 交换链。覆盖层不激活也不接收鼠标输入，标题栏和边框由 Win7 显示。切回非覆盖模式只需去掉参数重新启动。
- 来宾窗口失焦、拖动、被其他来宾窗口覆盖，或宿主窗口失焦、无法确定 1:1 视口时，暂时隐藏整个覆盖层，重启逐帧回传。恢复正常时自动回到直显。WSI 初始化或创建失败时会话可以继续使用普通回显。原型只支持 BGRA8 和完整可见的客户区，不做逐像素遮挡合成。切换期间可能短暂看到旧画面。
- 默认使用 FIFO 垂直同步。要对比低延迟模式，可只在本次启动的命令行设置 `set "VBOXGPU_OVERLAY_IMMEDIATE=1"` 再用 `--overlay` 运行。检查 `host.log` 的 `[Overlay] swapchain` 行，确认 `mode=IMMEDIATE`。驱动不支持时使用 FIFO。立即呈现可能增加 GPU 负载或造成画面撕裂，提交帧数可能超过实际刷新率。用 `set "VBOXGPU_OVERLAY_IMMEDIATE="` 取消。
- 主菜单和暂停菜单中，来宾报告标准箭头时，Host 按客户区内的热点坐标显示系统箭头。箭头窗口不获取焦点或鼠标输入，不移动宿主真实指针。返回游戏后按来宾状态自动隐藏。遇到其他可见的系统光标时暂时回退到来宾显示，避免把自定义形状画成普通箭头。
- 验证时在 ULTRAKILL 主菜单移动到 Options，检查箭头与按钮高亮一致并点击。进入关卡后按 Esc，检查箭头重新出现，移动到 Resume 并点击，确认箭头消失且视角可以转动。切出 VM 时箭头和画面覆盖层都应隐藏。日志中的 `[Overlay] arrow visible` 和 `[Overlay] arrow hidden` 记录状态切换，仍需核对宿主桌面实际画面。
- 直显时仍约每 500 毫秒更新一次来宾备用画面。来宾截图、共享槽录屏、来宾 GDI 统计只看到低频副本。需要录像时不要加 `--overlay`。启动器禁止与 `--tas` 同时使用。查看 `host.log` 里的 `[Overlay] visible` 和 `fallback`，退出后检查 `out/overlay.json` 的呈现次数。呈现次数不保证显示器实际扫出了每一帧。

#### 对照测试

1. 在同一个构建目录分别使用普通启动和 `--overlay` 启动，均加上 `--lab --console`。进入 0-2 并停在出生点，维持相同场景、窗口位置与设置。
2. 需要 Windows pywin32。在下方命令中将矩形改成宿主屏幕物理像素坐标，取窗口上部没有 HUD、枪或动画的区域。普通回显测量去掉最后一个 `--overlay`。启动探针后有 5 秒切回 VM，测试期间不要操作鼠标或移动窗口。
3. 观察 `detected` 和 `attempts`，若有丢失应单列。计时从 IMouse 相对位移开始，到宿主桌面采样出现显著变化为止，包括轮询开销，不包括实体鼠标和显示器扫描。不要和采样来宾的 `latency.py` 混算。
4. 在游戏与宿主其他窗口间来回切换，再次测量以排除覆盖层掉到 VM 背后。拖动来宾游戏窗口，检查标题栏对齐，切到其他来宾窗口遮挡游戏，确认回传能恢复。退出后应无悬浮窗口或临时共享目录。

~~~bat
C:\Python313\python.exe -B tests\p0\uklab\overlay_probe.py --vm w7 --rect 714 455 1080 170 --count 50 --overlay
~~~

### ULTRAKILL Demo 1.05 调试与 720p 回归

教学关按 F 提示、0-2 的血量、0-1 的拾枪和第一波战斗可独立复测。正常试玩仍使用 ULTRAKILL.cmd。调试时先登录 w7，关闭已有的游戏、Host 和占用虚拟机输入的程序，保持来宾桌面解锁。主机双击同一目录的 ULTRAKILL-Lab.cmd，或在仓库根目录执行下列命令，%VG% 指向本轮配套构建的根目录。

```bat
C:\Python313\python.exe -Bu tests\p0\games.py ultrakill --root "%VG%" --lab --console
```

在新开的 `uk>` 窗口逐条输入命令。另一个命令行也可用 `UK.cmd status`、`UK.cmd run combat` 或 `C:\Python313\python.exe -Bu tests\p0\uklab.py --root "%VG%" shell` 连接。同一时刻由一个控制台发脚本。收到 done 后再发下一条。脚本运行时请放开鼠标键盘，来宾游戏窗口保持前台无遮挡。调试模式叠加真实输入，沿用本机按键、灵敏度和难度。例程按当前默认键位和英文界面编写。

| 命令 | 行为 |
| --- | --- |
| `run font` | 重载 Tutorial，按 N，等待玩家落地，走近木板，记录提示和血量并暂停，约 40 秒 |
| `run cycle` | 重载 0-2 五次，分别截取 hp0 至 hp4 |
| `run combat` | 重载 0-1，移动到枪房入口，触发游戏拾枪和刷怪逻辑，蓄力、开火、出拳，至少一次真实击杀后暂停。帧时、敌人和输入会影响结果 |
| `scene tutorial`、`scene 0-1`、`scene 0-2`、`scene menu`、`restart` | 直接调用 Unity 场景加载，目标必须在本机版本中。直接跳转可能缺少正常流程设置的前置状态 |
| `status`、`actors`、`ui`、`shot test1` | 记录场景、分辨率、位置、视线、HP、活敌和击杀，枚举触发器与敌人，导出文字和相机，截取上一次已显示的 GDI 客户区 |
| `pause`、`step`、`resume` | 控制 Unity timeScale。单步放行一次 Update，物理步数可能不同，未缩放的动画、渲染与 GPU 仍可继续 |
| `stop`、`quit`、`exit` | 取消队列并释放模拟按键和恢复时间、退出游戏、只断开控制台。Ctrl+C 中断等待后输入 stop，或另开窗口执行 UK.cmd stop |

用 `run S:\path\test.txt` 运行 UTF-8 脚本，每行一条指令。参考 [combat.txt](uklab/combat.txt) 和 [font.txt](uklab/font.txt)。`#` 开头为注释。`warp 40 13 390` 用世界坐标，`look 0 -2` 使用一次鼠标轴增量，`down W Mouse0`、`up W Mouse0`、`release` 使用 Unity KeyCode。`wait 500` 按实时时间等待毫秒数。`until floor 15000` 等待本例电梯落地条件（可控且 y < 0），其他条件有 revolver、enemies、kill、punch。超时会报告错误、释放输入并清空队列。调试器截图、扫描对象和轮询会影响帧率，性能基线使用普通启动器。

每轮数据见启动器打印的 out/lab。events.log 中有帧号、启动后秒数和命令结果。ui.txt、actors.txt 和同名 PNG 在同轮内会覆盖。运行 font 和 cycle 后，在 WSL 仓库根目录用 `python3 tests/p0/uklab/check.py /mnt/s/.../out/lab` 检查两组截图，单组用 `--only font` 或 `--only cycle`。依赖 Pillow。逐区对照固定 1280×720 英文 HUD 亮像素数，偏差超过 10% 标为 REVIEW。它能发现明显缺笔，仍需目视确认。引擎的像素化选项会让部分相机以 640×360 渲染后放大。

仅对本机测试副本启用。主机从 tests/UltraKill 读取已核对 SHA-256 的 Assembly-CSharp.dll，使用 Roslyn 和 Mono.Cecil 为临时副本增加启动、输入和 PlayerPrefs 转接。不同开发机可指定 VG_CSC 与 VG_CECIL。来宾先二进制比对原件，匹配后才把调试 DLL 放入临时目录。游戏脚本的 PlayerPrefs 修改留在内存，Saves 写入独立副本，正常退出后保留到 out/Saves。控制文件使用既有的临时共享，不开放新的网络控制端口。请勿发布生成的游戏程序集。

### ULTRAKILL 鼠标转向

先打开 w7 的 VirtualBox 窗口并保持菜单栏可见，再从 Windows 主机启动 ULTRAKILL.cmd。游戏需要相对鼠标移动。在这台机器上，鼠标集成打开时，绝对坐标能移动菜单指针，进入 0-1 后无法转头。

- 游戏启动器用 Windows UI Automation 操作 w7 窗口的「热键 → 鼠标集成」（Input → Mouse Integration）。出现 Mouse Integration: On -> Off 或 Off -> Off 后，在虚拟机内点一下游戏窗口，按提示捕获鼠标。右 Ctrl 是本机用于释放鼠标的主机键。重进窗口需要重新捕获。
- 游戏正常退出后，只有本次由 On 切到 Off 且窗口仍是同一实例时，脚本才会恢复 On。保留主机控制台直到退出。若强制结束脚本、菜单隐藏、窗口重建或自动操作失败，请在该菜单手动切换。不会改动 USB Tablet、Guest Additions 或其他虚拟机的设置。
- 使用 games.py ultrakill --keep-mouse-integration 可保留当前模式。此功能仅针对 ULTRAKILL，Heaven 不切换鼠标。没有 GUI 时，脚本提示手动操作并继续启动。
- 若要仅检查当前状态，可从 Windows 主机仓库根目录运行 powershell.exe -NoProfile -File tests\p0\mouse-integration.ps1 -Vm w7 -Action Inspect。

## 用于自己的程序

在目标 x64 应用副本目录放入 guest 下的 d3d11.dll、dxgi.dll、vulkan-1.dll、vbox_vulkan.dll 和 vbox_icd.json。仅当应用需要且缺失时添加 d3dcompiler_47.dll。保留原始程序和 DLL。下列示例只改变当前进程环境。先在 Windows Host 的构建输出目录启动服务器。

```bat
set VBOXGPU_LOOPBACK_ONLY=1
build\host\RelWithDebInfo\vbox_host_server.exe 19837
```

在 Win7 应用副本所在目录的 cmd 里运行。用实际文件名替换 MyApp.exe。

```bat
set "VK_ICD_FILENAMES=%CD%\vbox_icd.json"
set "VBOX_GPU_HOST=10.0.2.2"
set "VBOX_GPU_PORT=19837"
MyApp.exe
```

使用应用自己的固定场景和截图验证行为，再与原生 DX11 环境进行对照。当前包仅覆盖 x64。

## ULTRAKILL 单机 TAS

在 Windows 开发环境下给 ultrakill 加上 `--tas 47 --console` 即可从普通难度 0-1 启动。按 F8 接管。参见 [启动、接管、路点与帧率验收](uklab/TAS.md)。
