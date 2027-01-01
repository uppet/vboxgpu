# VBoxGPU 开发指引

[当前计划](ROADMAP.md) · [架构和编译](docs/development.md) · [自动化入口](docs/automation_framework.md) · [来宾回归](tests/p0/README.md)

## 运行边界

- 目标是让 Windows 7 SP1 中选定的 DX11 应用使用宿主 Vulkan 显卡。当前走 DXVK、ICD 代理与 VPG2。WDDM 和虚拟 PCI 位于研究计划中。
- 日常启动使用桌面工具，测试脚本用独立副本。保留原有存档、配置和图形组件。避免向系统目录部署 DLL，避免按进程名批量终止程序。
- 桌面工具只允许一个活动应用。Fast 直显用于交互，回传用于连续录制。游戏验收默认使用 1280×720 窗口。不要把批次吞吐、覆盖层呈现数、录像时间轴当成游戏帧率。
- 运行桌面版构建需要配套快照、两种位数的依赖和 Windows .NET Framework 编译器。参考 [desktop/README.md](desktop/README.md)。可从 WSL 通过 delegate-runner 调用 Windows 开发终端。

## 调试

- 查看每次会话的 renderer.log、ICD 和 DXVK 日志。热路径逐条输出可能严重影响性能，验证时重新测量。
- 改协议时同步检查 common、guest_vk_icd 和 host，对齐 VPG2 握手、传输与对象生命周期。录制和回放命令见开发说明。
- 桌面工具维护应验证安装失败回滚、受管文件恢复、应用间隔离、鼠标状态和共享清理。参见 [维护版验收](docs/desktop/acceptance.md)。
- 旧设计文档归档于 docs/history。已知限制及后续工作只在 ROADMAP.md 维护。

## 代码提交

- 如果 Claude 模型参与修改，署名加上 `Co-Authored-By: Claude`（不补充邮件地址）
