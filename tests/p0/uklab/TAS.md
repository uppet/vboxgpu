# ULTRAKILL Demo 1.05 单机 TAS

下文的盘符、虚拟机名称和启动器路径是录制机的示例。其他机器请按 [P0 回归说明](../README.md) 准备配套的 Host、ICD、游戏副本和编译工具，并使用命令行启动。仓库不含游戏文件或本地启动器。

在 Windows Host 登录 w7 后双击 `S:\bld\vboxgpu_p0_20261231\games-final\ULTRAKILL-TAS.cmd`，或在仓库根目录运行

```bat
C:\Python313\python.exe -Bu tests\p0\games.py ultrakill --tas 47 --console --root S:\bld\vboxgpu_p0_20261231\games-final
```

需要与 `uklab.py` 一致的本地 Demo 程序集、Windows 编译环境和已构建的 P0 包。启动器对原程序集做 SHA-256 检查，给临时副本插桩，原版 `ULTRAKILL.cmd` 不包含 TAS。游戏进程关闭后还原运行前的鼠标集成状态。留出虚拟机键盘直到启动完成。

## 接管和调试

- 单击来宾游戏窗口，按 **F8** 释放脚本按键和视角。已在飞行中的角色仍会受惯性和伤害影响，选安全位置接管。默认右 Ctrl 释放鼠标捕获。控制台也可用 `manual`。同关在原路点附近可用 `pilot` 恢复，若已走远，用 `route` 指向新目标。
- F8 保留本轮 seed 和渲染参数，`seed 0` 可恢复原随机调用。默认 `--tas 47` 使用独立随机流、普通难度、关闭像素化的 1280×720 窗口、60 FPS 目标和游戏自带的简化爆炸、火焰、火花和冻结残骸选项。需要原效果对照时，打开 Lab，执行 `effects full` 再运行 `tas 47`。这些选项只写入内存。帧率目标不构成性能保证。
- `status` 查看坐标、HP、击杀和难度，`probe` 写出附近的门、敌人和碰撞体，`ui` 查看渲染目标和文字。可用 `shot name` 保存来宾游戏窗口。窗口须可见。截图和探针本身有开销。用 `pause`、`step`、`resume` 调试。暂停会改变时序。
- `tas 47` 装入 0-1，随后通过游戏的出口和结算继续。它不会走新手校准。单关定位使用 `scene 0-5` 再 `tas 47 here`。后者从当前关的脚本开头执行并重置随机流，无法重建已发生的随机事件和场景初始化。分关测试应另行标识。
- `stop` 取消脚本和等待，`quit` 正常退出游戏，`exit` 只关闭控制台。外部也可执行同目录的 `UK.cmd status` 或 `UK.cmd manual`。命令返回表示请求已接收，需查看结算截图和事件日志判断是否通关。

## 脚本和输入

`tests/p0/uklab/routes.txt` 每行一个关卡，后面是空格分隔的 `x,z[,标志[,半径[,y]]]`。每次启动时复制到该轮的 `out/lab`。运行期间可修改**副本**，下次装入对应关卡时读取。执行 `route 40,344,n 40,347,pd,1.3 40,352,spd` 可立即替换为单段指令，单段结束后交还控制。

| 标志 | 动作 |
| --- | --- |
| j、w、a、s、k | 起跳、允许蹬墙跳、冲刺、滑行、定时冲刺跳 |
| g、n、m | 等落地、忽略战斗、交战时继续赶路 |
| b、h | 追击可见敌人直到清场、锁定时保持位置 |
| f、p、d、u | 主射击、拳击、俯视、仰视 |
| c、e | 蓄力射击、切霰弹枪炸门后切回 |
| r、v | 记录助跑起点、失足时回退至此前最近的起点重新助跑。每次装入路线最多退回四次 |
| q | 追踪战斗掉落的霰弹枪，确认第二武器栏已有武器后继续 |
| i、o | 对准祭坛取物、放置，检查手中物品状态 |

`tape on` 在脚本驱动时记录 `inputs.tsv`，列为 Unity 帧号、进程内秒、鼠标增量 X 和 Y、按住的按键。只记录脚本生成的输入。用 `tape off` 刷盘。`replay 198 207` 从当前进程的记录中逐帧重放含首尾的一段连续输入，进入另一场景时中止。该命令不恢复初始快照，也不会回滚物理状态。跨机器、不同帧率应优先用路点脚本。每个托管随机调用点按场景和 seed 维护流，调用后还原 Unity 全局随机状态。尚未控制引擎物理、异步加载、原生随机调用和同一调用点的先后顺序。

## 数据和回归

退出后在本轮目录检查 `out/lab/events.log`、`out/lab/rank-*.png`、`out/blits.json` 和 `out/tas-fps.json`。后者需要新版 ICD，统计来宾 GDI 成功绘制次数，不能推断物理显示器最终显示了几次。按 Win7 QPC 对齐活动段，从第一条活动状态开始分成完整秒。段尾不足一秒单独计入 spans。载入、结算、死亡重载和调试停顿可跨越采样边界，判读异常时要回查事件和原始帧间隔。手动段也可能包括调试操作。无数据的间隔不能视为通过。每个 span 有两帧以上时，`p99_ms` 和 `worst_gap_ms` 是相邻成功绘制间隔的第 99 百分位和最大值，`over_50_ms` 统计超过 50 毫秒的次数。`gap_end_qpc` 标记最长间隔结束时刻，`next_blit_us` 是恢复时那次 GDI 绘制的耗时。它不包括主机渲染和回传。

普通试玩关闭 Host 的逐批计时输出。运行 `games.py` 时加 `--validate` 可保留该输出。自动化回归仍使用完整日志。运行 `python -B tests/p0/uklab/test_tas.py` 检查路点语法和客机时间对齐。按同目录 README 的方式重跑 DX11 回归。使用 `run font` 测试新手提示时请用单独启动的 Lab 默认画面，`check.py` 的像素基线针对原版像素化 HUD。

## 在宿主机录制回传画面

[社区演示记录](DEMO.md) 对应一次普通难度六关实测。这里的 capture.py 是将录制时使用的脚本整理成的命令行版本。它只读取本机可信测试目录中 1280×720 的回传帧，需要启用批量传输和 VBOXGPU_TIMING。仅录画面。采样可能错过被复用的缓冲区，停顿时保持上一帧。不要拿录制帧数做游戏性能基准。

在 Windows x64 的 VS 开发终端准备 64 位 Python 3.10+、pywin32 和带 libx264 的 FFmpeg。从仓库根目录运行，以下示例假设已有 P0 构建目录，FFmpeg 已加入 PATH。将 VG 和 MOVIE 改为本地路径，输出目录放在构建目录之外。

```bat
set "VG=S:\bld\vboxgpu_p0_20261231\games-final"
set "MOVIE=S:\bld\vboxgpu_p0_20261231\movie"
if not exist "%MOVIE%" mkdir "%MOVIE%"
cl /nologo /O2 /LD /DLZ4_DLL_EXPORT /Fo"%MOVIE%\lz4rec.obj" /Fe"%MOVIE%\lz4rec.dll" common\third_party\lz4\lz4.c
python -B tests\p0\uklab\capture.py --root "%VG%" --lz4 "%MOVIE%\lz4rec.dll" "%MOVIE%\tour01.mkv"
```

录制器等待 90 秒。在另一个终端中设置相同的 VG，按本文开头的命令启动游戏并加上 `--tas 47`。到达致谢页后录制器等待约 14 秒退出。游戏提前退出也会停止录制。输出的同名 CSV 依次记录宿主机发送时间（微秒）、源帧号、视频帧号、写日志时的 Unix 时间。每次录制请用新文件名。

```bat
ffmpeg -n -i "%MOVIE%\tour01.mkv" -map 0:v:0 -c:v copy -an -movflags +faststart "%MOVIE%\tour01.mp4"
```

上面的命令保留启动黑屏。社区版本从第 6 秒的关键帧开始封装，用该轮的关卡加载事件和回传时间生成章节。其他轮次的时间点会随运行条件变化。
