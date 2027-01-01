# VBoxGPU 计划与验收

[安装指南](README.md) · [开发与构建](docs/development.md) · [桌面工具](desktop/README.md) · [本地测试](docs/automation_framework.md)

## 当前基线

目标是在具备 Vulkan 显卡的 Windows 电脑上，运行和测试仍需支持 Windows 7 的 DX11 应用。桌面版一次服务一台本机虚拟机和一个受管应用。保留 Fast 直显和画面回传。更改渲染路径前，先在同一组工作负载上对照验证。

| 阶段 | 状态 | 可复核的结果 |
| --- | --- | --- |
| 初期原型 | 已归档 | 三角形、深度、混合、纹理和 32 位应用实验。对应源码在 tests 和 guest_vk_icd |
| Win7 回归 | 持续运行 | [设备创建、尺寸切换与故障测试](tests/p0/README.md)，[ULTRAKILL 六关回传录像说明](tests/p0/uklab/DEMO.md) |
| Desktop P0 | 已发布预览 | [desktop-p0](https://github.com/uppet/vboxgpu/releases/tag/desktop-p0)，按应用加速和独立安装包 |
| P0 维护版 | 本地验收通过 | [安装恢复、异常退出与 720p 验收记录](docs/desktop/acceptance.md)。发布前重新核对下载链接、清单和用户文档 |

## 下一阶段

以下为候选工作，按影响普通用户的程度排序。

1. **首次运行诊断**。分别模拟缺少增强功能、共享名称冲突、NAT 回环不可达和 Vulkan 初始化失败。界面应标出失败环节，给出一条能执行的修复建议。连接共享、图形服务可用和已显示首帧要分别标记。
2. **兼容性**。补测一个没有专用预设的业务程序、含中文或长路径的目录、不同缩放和全屏切换。检查启动、回传、恢复及错误提示。不同显卡上复核 Heaven 材质、深度和文字。
3. **低延迟与稳定性**。保持 1280×720 窗口条件，分别记录 Fast、回传和物理机对照的帧时间分布、连续卡顿、输入到显示延迟与内存增长。分开报告加载、菜单、战斗和录像。完成一次人工接管和一次长时间运行。
4. **分发**。在干净环境重建可公开分发的运行库，记录依赖版本与摘要，评估签名、卸载后的可选个人数据清理和版本回退。

WDDM、虚拟 PCI 设备和共享内存传输仅作研究方向。先用测量定位现有路径无法解决的限制，再决定是否投入。暂不承诺驱动兼容性、任意游戏或多台虚拟机并行。

## 历史资料

- [最初的四阶段架构草案](docs/history/architecture-v1.md)
- [阶段 1.5 与驱动调研](docs/history/stage-1.5-and-driver-spike.md)
- [长期 FPS 退化排查](docs/history/fps-degradation.md)
- [早期三角形计划](https://github.com/uppet/vboxgpu/blob/desktop-p0/PLAN-M1.1.md)和[原始自动化脚本](https://github.com/uppet/vboxgpu/tree/desktop-p0/tests/automation)可从旧标签查阅。历史命令依赖原开发机的目录和旧版渲染器。
