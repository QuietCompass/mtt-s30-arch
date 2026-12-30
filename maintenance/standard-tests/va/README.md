# MTT S30 的 VA-API 上游测试

在本目录用 `bash prepare.sh` 取固定版本源码、构建测试程序并校验五个 ITU 压缩包。依赖 Bash、Python 3、curl、Meson、Ninja、C++ 编译器、libdrm、libva，解码另需支持 VA-API 的 `/usr/bin/ffmpeg`。准备步骤不启动 GPU 测试，也不安装到系统。

```bash
bash prepare.sh
./run-va.sh api "$PWD/run-1/api"
./run-va.sh avc-high "$PWD/run-1/avc-high"
```

每次选择一个模式，使用新输出目录。启动前检查唯一渲染节点为 `/dev/dri/renderD128`、PCI ID 为 `1ed5:0102`、驱动为 `mtgpu`。环境变量只作用于本次进程。输出目录中有设备身份、原始日志、退出码和 `result.json`。实机运行前请结合现有系统日志和驱动声明决定模式。任一阶段出现 GPU 复位、桌面异常或内核错误时停止后续测试。

| 模式 | 上游用例 | 覆盖 |
|---|---|---|
| api | libva-utils GoogleTest 筛选组 | DRM 显示、初始化、厂商、能力上限、按 profile 查询入口 |
| api-full | libva-utils GoogleTest 全组 | 另含错误路径、配置、表面、上下文和缓冲区等，限 240 秒 |
| avc-base | JVT-AVC_V1 / BASQP1_Sony_C | H.264 Constrained Baseline，I，4 帧 |
| avc-main | JVT-AVC_V1 / CABA2_SVA_B | H.264 Main，I/P，17 帧 |
| avc-high | JVT-FR-EXT / HCAFR1_HHI_C | H.264 High，含 B 帧，共 10 帧 |
| hevc-main | JCT-VC-HEVC_V1 / AMP_A_Samsung_7 | HEVC Main，非对称运动划分 |
| hevc-main10 | JCT-VC-HEVC_V1 / DBLK_A_MAIN10_VIXS_4 | HEVC Main 10，去块滤波 |

[libva-utils 2.24.0](https://github.com/intel/libva-utils/tree/2.24.0/test) 的测试程序自行枚举 DRM 节点。其 `skipTest` 会记录 `skipped` 属性和日志，有些跳过项计入 GoogleTest 打印的通过数。此处从 XML 和日志单独统计跳过项。接口测试的预期错误返回也属于合格结果，因此接口通过数不能当作支持的视频格式数量。

[Fluster 原版](https://github.com/fluendo/fluster/tree/4deabd8d4c7dbce0d02c0995bda4597211c1b8aa) 每次使用一个工作进程，对一个指定向量执行上游 MD5 比对。归档先核对固定 SHA-256 与上游源文件摘要。H.264 用 ITU 压缩包的参考 YUV 再算 MD5，HEVC 用包内 .md5 文件，两者均须与上游结果一致。未用待测设备生成参考值。

本地 `strict-bin/ffmpeg` 只在本次 Fluster 运行中生效。它为上游 FFmpeg 命令加入指定设备、`-hwaccel_output_format vaapi`、`-xerror` 和 [hwdownload](https://ffmpeg.org/ffmpeg-filters.html#hwdownload) 后的 NV12 或 P010 转换。软件帧不能直接经此过滤链完成。实际命令保存在 `command.json`。通过要求上游退出成功、明确报告 1/1、硬件路径参数存在、输出摘要匹配。若驱动走其他内部实现，单凭 VA-API 日志无法区分硬件单元的实际占用。结果只覆盖所选流和回读转换链，不能据此认定完整认证通过、桌面呈现无误或硬件编码可用。
