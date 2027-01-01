# VBoxGPU Desktop P0 component notes

VBoxGPU source and build instructions are available at [uppet/vboxgpu, desktop-p0](https://github.com/uppet/vboxgpu/tree/desktop-p0). The desktop binaries use the Fast rendering baseline at `9d9e047`. The project license is GNU GPL version 3. See `GPL-3.0.txt` in the packaged licenses folder.

- [DXVK](https://github.com/doitsujin/dxvk) supplies d3d11.dll and dxgi.dll. The x64 build is modified for the bridge and Win7, based on `1676dca`. See the [presenter patch](https://github.com/uppet/vboxgpu/blob/desktop-p0/tests/p0/dxvk-presenter.patch) and [Win7 patch](https://github.com/uppet/vboxgpu/blob/desktop-p0/tests/p0/dxvk-win7.patch). The x86 build comes from the project's separate Win7 runtime set. See DXVK.txt.
- [Vulkan Loader](https://github.com/KhronosGroup/Vulkan-Loader) supplies vulkan-1.dll. The Win7 build uses the loader tree at `8fdc21e`. See Vulkan-Loader.txt.
- [LZ4](https://github.com/lz4/lz4) is linked into the graphics bridge for image transfer. See LZ4.txt.
- Microsoft d3dcompiler_47.dll comes from the Windows SDK D3D Redist directories for x86 and x64. Microsoft components remain subject to their own terms.

VirtualBox, Guest Additions, games, benchmarks, save data and graphics drivers are not included.
