# VBoxGPU Desktop P0

[图解安装指南](https://github.com/uppet/vboxgpu#readme)

这是 Windows 宿主机与 Win7 来宾的桌面预览版。沿用 overlay-fast-v1 的渲染器和两套图形运行库。日常使用无需 Python、源码、游戏副本或远程登录密码。

## 第一次使用

1. 先启动可信的 VirtualBox 虚拟机并登录桌面。来宾需要 Guest Additions 的共享文件夹功能，网卡 1 使用默认 NAT。请保留 VirtualBox 图形窗口。
2. 在 Windows 宿主机解压整个 Desktop 包，双击 Host 文件夹里的 `Install-Host.cmd`。安装到当前用户的 `%LOCALAPPDATA%\VBoxGPU\Manager`，并创建桌面入口 **VBoxGPU Host**。也可以直接运行解压目录里的 `VBoxGPU.Host.exe`，之后请保留该目录。
3. 在 Host 里选择虚拟机，点 **连接**。等待显示“已连接”。Host 记住这台机器的 UUID。下一次打开 Host 时会自动匹配已运行的机器。虚拟机重启后可以点 **刷新**。
4. 在来宾中按 Win + R，运行 `\\VBOXSVR\VBoxGPU\Install.cmd`。也可以将 Guest 包解压到来宾本地再运行 Install.cmd。安装位置为 `%LOCALAPPDATA%\VBoxGPU\Tools`。
5. 在 **VBoxGPU Guest Tools** 中拖入实际渲染程序的 EXE 或点 **添加应用**。如果目录已有不同的图形 DLL，请仔细核对文件名，再决定是否允许临时备份替换。工具按文件哈希记住授权，内容变化后需要重新添加。

## 日常使用

打开 **VBoxGPU Host** 并保持它运行。在来宾桌面双击 **应用名 - VBoxGPU**。Host 收到请求后才启动渲染服务并选择端口。一次只运行一个受管应用。退出应用后等待 Host 显示“等待应用启动”，再关闭 Host。

- **启用并保存** 保存该应用的参数、Fast 和鼠标选项。**启动** 也会保存当前选项。检测 EXE 的 PE 位数后自动使用 x86 或 x64 组件。
- **禁用** 让该快捷方式使用原目录和已保存的参数直接启动，无需 Host。原目录自带的 DXVK、模组或旧版桥接 DLL 会保持原状。原有快捷方式和系统 DLL 均不改写。
- 默认开启 Fast。沿用原版脚本的 DXVK_FRAME_RATE=60 和 IMMEDIATE 直显，未开启 120 FPS 或单帧在途实验。此环境变量并不能保证所有应用严格限帧。建议保持 VirtualBox 窗口在前台，缩放 100%。遮挡等条件下可能回退到图像回传。取消勾选 **Fast 直显** 可固定使用回传。
- ULTRAKILL 和 Heaven.exe 预设为 1280×720 窗口。请添加 Heaven 的 bin 目录下的 Heaven.exe。ULTRAKILL 默认勾选 **相对鼠标**。如果 VirtualBox 菜单不可访问，请手动检查“输入”菜单下的鼠标集成。默认 Host 键为右 Ctrl，可用于释放捕获。
- 仅选择可写的本地应用目录，关闭其中的其他程序。不要用于带反作弊或进程保护的游戏、安装器、启动后立即退出的引导程序或必须提权的程序。托管期间同目录的其他 EXE 也能看到临时 DLL。
- 运行时只管理 d3d11.dll、dxgi.dll、d3dcompiler_47.dll、vulkan-1.dll、vbox_vulkan.dll、vbox_icd.json。程序仍使用原工作目录、存档和配置，应用自身产生的变化会保留。

## 恢复与升级

- Guest 启动器异常退出时，独立守护进程会等应用关闭后恢复。来宾断电后，请先打开 Guest Tools，再运行原程序。也可点 **恢复文件** 重试。若文件被第三方改动，工具会保留备份和记录并停止，无冲突的文件会先还原，其他目录可继续使用。请保留新文件副本、同目录的 `.vg-*.bak` 和 `%LOCALAPPDATA%\\VBoxGPU\\Guest\\pending-*.xml`。确认新文件已另行保存后，将冲突文件移出应用目录，点 **恢复文件**。旧版 pending.xml 会自动识别。
- 正常退出 Host 会撤销临时共享。Host 被强制结束时重新打开并连接同一虚拟机，让它清理遗留共享并尝试恢复该窗口中由它切换的鼠标集成。只有同一个 VirtualBox 进程和窗口才能自动恢复该项。应用连接中断后请退出再启动。
- 来宾的 **打开日志** 可查看 desktop.log、Logs 和 Apps。宿主日志在 `%LOCALAPPDATA%\VBoxGPU\Host`，按 VM 和会话分目录。关闭应用后可清理历史日志。不要删除活动会话或恢复记录。
- **检查原有组件** 会列出同名 DLL 和位数。禁用加速保留原有文件。**移除应用** 只删除配置与本工具创建的快捷方式。配置保存在 Apps，损坏时自动尝试 .bak 并保留损坏副本。没有有效备份时，请重新添加该应用。
- 升级前关闭游戏、Guest Tools 和 Host，再按首次安装顺序重跑两端安装。请使用同一版本的完整解压包。工具先校验暂存文件再切换目录。原预览版没有安装清单，首次升级会保留 *.previous-* 目录供核对。
- 卸载时先退出应用和来宾工具，在 Win7 里按 Win + R，运行 %LOCALAPPDATA%\VBoxGPU\Tools\Uninstall.cmd。再关闭 Host，在外面的电脑运行 %LOCALAPPDATA%\VBoxGPU\Manager\Uninstall.cmd。可从原解压目录运行相应的 Uninstall.cmd。卸载保留配置和日志，遇到未解决的恢复冲突会停止。便携运行的 Host 只需在关闭后移除其快捷方式和解压目录。
- Host 检测到虚拟机暂停时会保留活动会话。关机或保存状态前请先关闭受管应用。连接中断时请先关闭应用，重新连接后再启动。

## 适用范围

已在 Windows x64 宿主、VirtualBox 7 图形界面、Win7 SP1 x64 来宾上测试。宿主需可用的 Vulkan 显卡驱动和 .NET Framework 4.x，来宾使用 .NET 3.5。请保持应用自身所需的 VC 运行库及系统更新。使用默认 NAT 地址 10.0.2.2，渲染器只监听宿主回环接口。无需 Extension Pack。

只连接同一使用者控制的本机虚拟机。连接时仅添加只读安装包共享 VBoxGPU 和专用读写目录 VBoxGPUData。运行库摘要用于版本匹配和损坏检查，不提供身份认证。软件包的项目许可和第三方组件说明见 Guest 文件夹内的 licenses 目录。此预览版没有代码签名，未验证不可信来宾、多用户并行、定制 NAT、无窗口模式或其他 VirtualBox UI 版本。

## 开发与回归

在 Windows 源码根目录运行以下命令。构建需要 Python 3、.NET Framework 3.5 和 4.x 编译器、Windows SDK x86 D3D 重分发组件、相邻 vulkan-loader-win7 构建树和本地固定的 Fast 运行库快照。输出目录必须是新的，防止混入旧文件。

```bat
python desktop\build.py --runtime "<含 manifest.json 与 manifest32.json 的快照>" --out "<新目录>"
```

构建会校验基线、文件哈希与 PE 位数，在临时目录运行 TransactionTest，再输出完整包与 Guest 包。Smoke.cs 是独立的来宾回归测试，使用隔离的临时应用目录和模拟原件，会主动结束它自己启动的临时启动器。Host 已连接且没有游戏运行时，在来宾的源码副本中执行

```bat
%WINDIR%\Microsoft.NET\Framework\v3.5\csc.exe /nologo /platform:x86 /out:Smoke.exe Smoke.cs
Smoke.exe "%LOCALAPPDATA%\VBoxGPU\Tools\VBoxGPU.exe"
```

Host 支持 `--vm <名称或 UUID>`、`--shortcut` 和 `--stop`。Guest 支持 `setup`、`enable <exe> [--backup] [--copy] [--relative] [--args "..."]`、`disable <exe>`、`launch <exe> [--quiet]`、`once <exe>`、`recover` 和 `restore-all`。最后一项恢复待处理会话并禁用所有配置。`--backup` 代表你已检查并同意临时替换已有组件。
