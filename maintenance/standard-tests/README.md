# MTT S30 驱动标准测试

适用于本仓库在 Arch x86_64 上运行的单卡 S30、KWin Wayland 和 DRM card0/renderD128。使用上游测试程序、清单和判据，本地代码负责选组、核验设备、记录故障和比较结果。标准套件不操控应用窗口，不安装驱动。每次启动单独的 KWin 虚拟显示，使用私有的 Wayland 套接字、临时用户目录和会话总线。测试进程不继承桌面 DISPLAY 或 WAYLAND_DISPLAY。仅确认唯一输出 Virtual-0、S30 硬件渲染及 Linux DMA-BUF 可用后才允许运行，初始化失败会停止。

## 更新后的入口

在仓库根目录、使用已登录桌面的普通用户执行。已有工具缓存时直接运行。

```bash
python3 -B maintenance/standard-tests/run.py smoke
python3 -B maintenance/standard-tests/run.py full
```

需要 kwin_wayland、qdbus6、dbus-run-session、wayland-info、flock 和可用的 mtgpu 渲染节点。测试日志保存在结果目录 virtual-*/session.log，配套 compositor.txt、wayland.txt 可核对渲染器及虚拟输出。隔离环境中的帧时间不能反映实体输出的刷新、直通扫描和真实桌面动画。

当前缓存的 glcts 没有注册 GTF-GL43，程序对照源码注册表、二进制和清单后将对应的 1,741 项记录为 blocked。不会计为通过，也不会阻断后续可执行组。Piglit 执行结果比对具体测试名，缺失的程序另报。S30 没有声明的内核同步能力保留为跳过，整组跳过按 blocked 处理。

每次升级先看 smoke 的快速结果。full 用于较长的专用测试时段，窗口只出现在虚拟显示，会产生 GPU 负载并占用磁盘，运行时间可能跨天。请先保存工作。本次启动有 GPU 故障时，full 会直接记录原因并退出。smoke 仍可在固件恢复后用于诊断，历史故障会阻止总体通过。发生新的挂死、缺页、固件重启、驱动异常或 KWin 退出会停止测试。无需通过反复开关应用来确认接口结果。

- 用 `run.py plan` 离线统计各份清单。用 `run.py smoke --only cts` 等限定一个套件，仍执行硬件探测。可选 `cts`、`piglit`、`va`、`igt` 和仅 full 可用的 `bench`。
- 在共享桌面会话的 `full` 模式下，IGT `dumb_buffer` 默认排除会故意耗尽显存的 `create-clear` OOM 探测项（避免触发 `PhysmemNewRamBackedPMR` 报错导致桌面误判）；仅在专用无桌面测试时段可加 `--allow-oom-probe` 显式开启。
- 首次准备新机器时执行 `bash maintenance/standard-tests/prepare.sh`。它下载并校验固定版本，在仓库已忽略的 `work/standard-tests-v1` 构建和解包。设置 `S30_TOOLS` 可选择其他空目录。需要 x86_64、Python 3.12+、curl、jq、bsdtar、zstd、git、Clang、CMake、Ninja、Meson、pkg-config、Wayland 开发文件及协议、libpng、libdrm、libva、EGL/GLES、vulkan-tools、FFmpeg、pacman、procps-ng、systemd journal 读取权限。运行测试无需联网。不用 sudo，不启用定时任务或 pacman 钩子。
- `python3 -B maintenance/standard-tests/test_suite.py`、`test_full_profiles.py`、`test_detached_worker.py` 和 `test_virtual_cleanup.py` 运行离线判定与清理自测。`compare.py 旧结果目录 新结果目录` 可以手动重算差异。同一输出目录下同模式、同套件的上次完整运行会被自动比较。失败版本也可作为差异参照，失败项继续报错。
- 本目录（上游接口合规层）与 `maintenance/tests/verify-release.sh`（实机桌面/扫描色彩/VA-API VPP 色彩/EGL Fence/Chrome & Electron E2E 层）互补；可使用 `./maintenance/tests/verify-release.sh --with-standard-smoke` 一次串联两层验收。

## 覆盖范围

| 套件 | smoke | full |
| --- | --- | --- |
| [Khronos VK-GL-CTS](https://github.com/KhronosGroup/VK-GL-CTS) | 依上游名称选取 EGL 信息、配置选择和上下文，GLES 能力限制、先决条件和计算着色器，GL 4.3 信息与裁剪，ES 3.2 信息，Vulkan info、api.smoke 和 WSI Wayland surface | 按下列 11 份主清单逐项核算，缺少执行模块时单独记录为 blocked，其余分批串行 |
| [Piglit](https://piglit.freedesktop.org/) | 上游 sanity | 上游 gpu，含 quick_gl 和 quick_shader |
| [IGT GPU Tools](https://drm.pages.freedesktop.org/igt-gpu-tools/) | dumb_buffer 的 create-valid-dumb 和 syncobj_basic | dumb_buffer、syncobj_basic、syncobj_wait 和 syncobj_timeline |
| [libva-utils](https://github.com/intel/libva-utils) | 初始化、能力、配置查询组 | test_va_api 全部 GoogleTest |
| [Fluster](https://github.com/fluendo/fluster) | 五条固定 ITU 码流，核对解码结果 MD5 | 同一组 AVC Baseline、Main、High 和 HEVC Main、Main 10 样本。详见 [视频说明](va/README.md) |
| [glmark2](https://github.com/glmark2/glmark2) | 跳过跑分 | 800×600 离屏 GLES2，默认场景三轮 CSV、分数中位数和变化百分比 |

全量指上表范围。[Mesa CI](https://docs.mesa3d.org/ci/index.html) 也使用 CTS、Piglit 等套件。这套本机回归流程没有执行 Khronos 认证的全部配置矩阵，没有覆盖所有码流、显存压力、休眠唤醒、热插拔和独占显示器的 KMS 测试。独占的 IGT kms_atomic、kms_flip、kms_plane 等应在独立测试席位运行，当前入口不会抢占桌面。离屏吞吐量无法直接判断桌面交互延迟、显示器实际输出或特定应用是否卡顿。

### 版本与可重复性

- [GL 4.6.8.1 和 GLES CTS 3.2.14.1 共用源码](https://github.com/KhronosGroup/VK-GL-CTS/tree/067e8832315e79817ede1c4863804e440f5d1c80)。原生 Wayland 构建使用 Mesa CI 的构建依赖调整和 Clang -O0，只用于正确性。选择 EGL 和 GLES 2/3/3.1 的 AOSP main、GL 4.3 main 及 GTF main、GLES 2/3/3.1/3.2 KHR main，共 133,827 项。固定 256×256 窗口与 RGBA8888 D24 S8 MS0。S30 的 GL 4.3 上没有 GL_KHR_robustness。在这版测试器中，gl3cTestPackages.cpp 第 121 行默认会调用空的 getGraphicsResetStatus 指针。仅 GL43 和 GL43 GTF 使用 `--deqp-terminate-on-device-lost=disable`。丢失该额外的上下文状态检查，仍依赖内核、固件、进程监测及原测试断言。未给任何失败用例设置豁免。
- Vulkan CTS 1.4.7.1 来自 Mesa CI 的 x86_64_test-vk 镜像，带三项回补，详见缓存的 `vk-research/vk-release/deqp-vk-version`。使用同镜像 vk-main.txt.zst，共 3,215,124 项。完整性依据取自固定的 OCI 层和二进制 SHA-256。清单规模不代表硬件支持程度。
- Arch 软件包只解包到测试缓存。Piglit af62c0dea 和 Waffle 1.8.1 来自 Debian trixie 的固定版本，库搜索路径只作用于各自的子进程。包名和 SHA-256 在 arch.pkgs、deb.pkgs。视频向量及上游源码校验在 va/ 下。Mesa、libva、Vulkan 和 EGL 驱动均使用主机版本。

## 读取结果

每次保存一个新目录，默认在 `work/standard-test-results`，也能通过 `S30_RESULTS` 指定父目录。`summary.json` 保留驱动版本、二进制哈希、设备身份、运行命令、各阶段结果、旧故障和新故障。TSV 可按测试名称进一步比较，QPA、Piglit JSON、GoogleTest XML 与 Fluster 日志供复核。控制台退出码 0 表示所选范围通过，1 表示发现失败，2 表示缺少条件或需要复核。存在部分跳过的组会在汇总中触发复核，整组不支持或缺失不会通过。性能变化只报告差值，未人为设定合格分数。

默认探测使用干净的 Wayland 环境。随后用仅对子进程生效的 S30 EGL vendor 和 Vulkan ICD，再核验 renderer 或设备 ID。两条路径都保留结果。软件回退、WSI 错误文本、缺失 QPA、单项失败或先前通过项丢失均不会当成完整成功。内核日志按游标分段，历史与新增故障分别记录。同一秒内多条驱动日志可能来自同一次事件。

如需停用，停止测试进程后移走新增的 maintenance/standard-tests 和独立缓存 work/standard-tests-v1 即可，结果目录可单独保留。测试准备和运行均不安装驱动包。
