# Moore Threads MTT S30 Arch Linux 驱动与桌面适配套件

[![Arch Linux](https://img.shields.io/badge/Arch_Linux-Kernel_7.x-blue.svg?logo=archlinux)](https://archlinux.org/)
[![AUR package](https://img.shields.io/badge/AUR-mtgpu--s30--dkms-1793D1.svg?logo=archlinux)](https://aur.archlinux.org/packages/mtgpu-s30-dkms)
[![AUR package](https://img.shields.io/badge/AUR-mtgpu--s30--userland-1793D1.svg?logo=archlinux)](https://aur.archlinux.org/packages/mtgpu-s30-userland)
[![KDE Plasma](https://img.shields.io/badge/KDE_Plasma-6.8_Wayland-31A8FF.svg?logo=kde)](https://kde.org/)
[![License](https://img.shields.io/badge/License-Dual_MIT%2FGPL-green.svg)](LICENSE)
[![GitHub release](https://img.shields.io/github/v/release/QuietCompass/mtt-s30-arch)](https://github.com/QuietCompass/mtt-s30-arch/releases)

本项目为摩尔线程（Moore Threads）**MTT S30 [1ed5:0102]** 独立显卡在 **Arch Linux（Linux 内核 7.x+ 与 KDE Plasma 6.x Wayland）** 上的完整社区适配套件与标准软件包。

通过自动修补与协议适配桥，本项目彻底解决了上游驱动在现代 Arch Linux 上的内核编译失败、Wayland 双重释放崩溃、Plasma 桌面分发槽 NULL 异常等关键兼容性难题，让 MTT S30 能够作为全功能桌面显卡稳定运行于 Arch Linux 之上。

---

## 🌟 核心特性与实机验证能力

所有功能均在真实硬件（海光 C86-3G 平台 + MTT S30 HDMI-A-1 1080p 60Hz，Arch Linux 64位系统）上完成严苛的逐帧无错误验证：

- 🖥️ **KDE Plasma 6.8.2 Wayland 原生桌面**：
  - `plasmashell` 原生运行于 S30 Desktop OpenGL 4.3 渲染器；
  - 桌面文件夹与底部 Dock 面板全量通过硬件 DMA-BUF 零拷贝合成（300+ 硬件 presentation 帧零错误）；
  - 动态面板高度修改、状态保存与 Teardown 退出完全通过。
- ⚡ **Wayland GLES 与 Qt Quick 硬件加速**：
  - 原生 Wayland 窗口及 Qt Quick 现代应用（GLES 3.x）硬件渲染与交换退出 0 错误。
- 🎮 **Xwayland GLX 无缝兼容**：
  - X11 图形程序通过 DRI3 `/dev/dri/renderD128` 直接零拷贝硬件加速（OpenGL 3.3），无需 glamor 软件回退。
- 🎬 **硬件视频编解码（VA-API）**：
  - MTT VPU 硬件加速流畅解码 1080p60 H.264 视频流（逐帧与 CPU 参照实现 100% 像素级一致）。
- 🌋 **Vulkan 1.0 支持**：
  - 通过 `libVK_MT.so` 导出标准 Vulkan ICD，支持标准 Vulkan 图形与计算管线。
- 📊 **KDE 系统监视器（KDE System Monitor）全面原生集成**：
  - 内核 sysfs 原生导出 `gpu_busy_percent`（GPU 核心利用率百分比）、显存占用量与动态频率；
  - 深度定制 `ksystemstats_plugin_gpu.so`，系统监视器概览（Overview）页面原生支持如 CPU 一样直观呈现 MTT S30 GPU 核心使用率环形仪表盘。
- 🛡️ **防变砖与无感自动回退保障（Linux 7.3+ 容错架构）**：
  - 支持 Linux 7.3+（基于 `conftest` 特性探测适配 `dma_fence_enable_signaling` 等内核 API）；
  - GLVND / Vulkan ICD 运行时哨兵 + `systemd` 动态环境生成器：若将来内核升级导致 DKMS 失效或模块被拉黑，系统自动退避至 `simpledrm` / 核显进入完整图形桌面，绝不卡死在黑屏或登录前；
  - 配备 `dracut` 早期启动隔离、启动异常看门狗、`pacman` DKMS 漏编报警与桌面回退提醒通知，内置诊断命令行工具 `mtgpu-ctl`。
- 🎨 **桌面图标文字阴影无瑕渲染**：
  - 自动优化 Plasma 6 桌面图标标签样式，消除软件光栅化回退时的黑色半透明底色块，恢复通透纯净的原生桌面视觉。
- 🧮 **MUSA 计算与 AI 运行时**：
  - 完整保留 `mthreads-gmi` 状态监控工具与 MUSA Tensor 计算 SDK（`/usr/include/musa`、`libmusa.so`、`libmusart.so`）。

---

## 📦 软件包结构

项目按照 Arch Linux 官方打包规范拆分为两个独立的软件包：

1. **`mtgpu-s30-dkms`（内核与固件层）**
   - 包含 Linux 7.x 现代内核 DRM/VFS 适配补丁（`linux-modern.patch`）与全部 26 个硬件固件。
   - 当系统滚动更新内核时，通过 DKMS 自动触发编译，无需手动重建。
2. **`mtgpu-s30-userland`（用户态图形与计算层）**
   - 提供经过双重释放修复的 DRI 驱动、Vulkan ICD、VA-API 驱动、MUSA 库与私有 Mesa EGL 兼容桥。
   - 经过 `pacman -Qo` 全量扫描，与 Arch 官方系统包（`mesa`、`libglvnd` 等）**零文件冲突**。

---

## 🚀 快速安装

### 方案 A：一键安装预编译包（推荐）

直接使用 `pacman` 从 GitHub Releases 安装构建好的标准 `.pkg.tar.zst` 二进制包：

```bash
# 1. 确保安装了 dkms 与内核头文件
sudo pacman -S --needed dkms linux-headers

# 2. 从 GitHub Releases 一键下载并安装
sudo pacman -U \
  https://github.com/QuietCompass/mtt-s30-arch/releases/download/v3.1.0/mtgpu-s30-dkms-3.1.0-6-x86_64.pkg.tar.zst \
  https://github.com/QuietCompass/mtt-s30-arch/releases/download/v3.1.0/mtgpu-s30-userland-3.1.0-7-x86_64.pkg.tar.zst
```

---

### 方案 B：源码自动构建（AUR / makepkg）

本仓库的 `PKGBUILD` 已经配置了从 GitHub Releases 自动静默下载官方 deb 资产，**完全跳过官网的短信验证码**：

```bash
# 1. 克隆本仓库
git clone https://github.com/QuietCompass/mtt-s30-arch.git
cd mtt-s30-arch

# 2. 构建并安装内核 DKMS 包
cd maintenance/arch/mtgpu-s30-dkms
makepkg -si

# 3. 构建并安装用户态驱动包
cd ../mtgpu-s30-userland
makepkg -si
```

---

## 🛠️ 关键技术修复与架构原理

1. **WaylandSwapChain 析构函数 Double-Free 硬件修补**：
   - 官方闭源 `mtgpu_dri.so` 在 Wayland 窗口销毁时会重复调用一次基类析构，触发 `SIGSEGV`。
   - 本项目通过 `repair-mtgpu-dri.py` 在 `prepare()` 阶段将 `0x5A51A0` 和 `0x5875E0` 处的冗余 call 指令精准替换为 5 字节 NOP（`0f1f440000`），彻底消除窗口关闭时的崩溃。
2. **Wayland EGL 现代协议与 ABI 桥（Mesa 23.2.1）**：
   - 解决官方 EGL 缺少现代 Wayland DMA-BUF feedback 以及 loaderPrivate 偏移不匹配导致被识别为 X11 后端的问题。
   - 在私有目录 `/usr/lib/mthreads/egl/` 中提供兼容桥，保持系统官方 `mesa` 不受任何污染。
3. **Plasma 6.8.2 OpenGL 分发槽 NULL 异常规避**：
   - 解决 Qt 6 / Plasma 调用 `glGetGraphicsResetStatus` 时因厂商 DRI 虚表 slot 841/973 未填充而发生段错误的问题。
4. **Plasma 6 桌面图标文本软件回退底色块优化**：
   - 当 `plasmashell` 处于软件回退或阴影着色器降级时，默认在 `ShadowedLabel.qml` 中绘制了 45% 不透明度的黑色圆角矩形背景。
   - `mtgpu-s30-userland` 安装钩子自动将该降级背景框安全禁用，恢复清爽无底框的原生图标文字外观。
5. **MTT S30 硬件遥测与 KDE System Monitor 遥测管线**：
   - 反向工程闭源内核模块 `objs/x86_64/mtgpu_core.o_binary` 的 `GpuStatusExport` 内部调度器，通过 `PVRSRVGetDeviceInstanceByOSId` 原生挂载 `gpu_busy_percent` (0-100%) 与 `pp_dpm_sclk` / `pp_dpm_mclk` 实时时钟；
   - 适配开源 `ksystemstats_plugin_gpu`，让系统监视器自动识别 `0x1ed5`（Moore Threads）厂商设备并映射至标准传感器树形架构。
6. **防变砖、自动降级与启动看门狗架构（3.1.0-6）**：
   - 解决了无 `mtgpu` 内核模块时 `00_mtgpu.json` (`libEGL_mtgpu.so.0`) 在 `Xorg`/`swrast_dri.so` 下触发 `__strdup(NULL)` 段错误导致桌面瘫痪的问题：通过 C 哨兵库 `libEGL_mtgpu_guard.so` 与 `libVK_MT_guard.so` 仅在硬件和内核驱动就绪时挂载厂商栈，否则安全交由官方 Mesa (`simpledrm` + `llvmpipe` 或核显) 渲染；
   - 使用 `systemd` 动态环境/单元生成器替代静态 `/etc/environment.d/10-mtt-s30.conf`，确保回退状态下零环境变量污染；
   - 增加 `dracut` early initramfs 隔离、`modprobe` 并发安全启动看门狗、内核更新 DKMS 缺失警告钩子与桌面回退通知（可随时通过 `mtgpu-ctl status` 诊断或使用启动参数 `nomtgpu` 一键进安全桌面）。

7. **KRDP / KPipeWire 硬件编码与 VA-API 色彩修复（3.1.0-7）**：
   - 修复远程桌面（KRDP / KPipeWire）导入 MTT S30 DMA-BUF 触发 `dmabuf import failed to mmap: Function not implemented` 导致黑屏的问题：通过 `systemd` 用户单元生成器（`20-mtt-s30-unit-generator`）按需为 `app-org.kde.krdpserver.service` 与 `plasma-plasmashell.service` 注入 `libmtgpu_pipewire_guard.so`，将 `libepoxy` 落在 `Mesa Project` 上下文中的 EGL 操作重定向至 `MTT Mesa Client` 的 `EGL_PLATFORM_GBM_KHR` 显示，打通硬件 DMA-BUF 读取与 `h264_vaapi` / `DmaBufHandler` 双路径；
   - 新增开源 VA-API 包装器 `mtgpu_drv_video.so`，将上游驱动 `BGRX` / `RGBX` 及 `DRM_FORMAT_XRGB8888` / `DRM_FORMAT_XBGR8888` 表面映射为 `BGRA` / `RGBA` 与 `ARGB8888` / `ABGR8888`（`MTGPU_VA_FIX_XRGB=0` 可关闭），避免软件/硬件传输中的色彩通道异常，并同步扩展 `mtgpu-ctl doctor` 自检覆盖。

---

## 📄 许可证与合规声明

- 本仓库中由社区维护的补丁、脚本与文档遵循 **MIT** 或 **GPLv2** 许可证。
- 驱动中的预编译二进制核心与硬件固件版权归 **摩尔线程智能科技（北京）有限责任公司** 所有，保留其原始 `License.txt` 许可条款。
- 本项目为非商业性质的 Arch Linux 社区硬件兼容性适配套件。
