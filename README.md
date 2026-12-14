**简体中文** | [English](README.en.md)

# unity4-arm-loader

在 Linux ARM 掌机（RK3566 / Mali-G52 (Panfrost) / ROCKNIX 等约 1 GB 内存设备）上**原生运行 Unity 4.x / ARM32 (`armeabi-v7a`) 安卓游戏**的轻量 C `so-loader` 运行时，并附带一个完整、零游戏资产的移植示例（《侠客风云传》，实测 50–60 FPS，支持完整手柄操控）。

无需 Android、无需容器、无需模拟：加载器将游戏自身的 `libmono.so → libunity.so → libmain.so` 调用链直接载入 RWX 内存区域，由 shim 兼容层满足其 Bionic / Android / JNI 依赖，通过 SDL2 提供窗口、音频与输入，并由宿主机的 GLES2 驱动直接渲染。

## 工作原理（30 秒速览）

```
game plugin (per game, e.g. examples/xkfyz)   ← 所有游戏特定逻辑
        ▲ u4_plugin_t (weak-symbol override)
runtime/unity    引擎驱动：icall 拦截、虚拟输入、渲染循环、分关卡优化通道
runtime/platform EGL→SDL2 GLES2、OpenSL/FMOD→SDL2 音频、evdev 手柄/触屏、
                伪造 ANativeActivity/NDK surface、GL hooks
runtime/core     ELF32 ARM 加载器、Bionic↔glibc ABI 桥接层
runtime/config   game.ini（INI 配置 + U4_* 环境变量覆盖）
```

完整原理见 **[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)**（启动流程、基于逐帧冻结手柄状态接管的六个 `UnityEngine.Input` icall、`softfp`/`pthread`/`setjmp` ABI 桥接层，以及配置驱动的优化通道）。

输入与存储同样可配置：实体 evdev 触屏与手柄光标在统一触控通道上共存（坐标轴交换/反转均有开关）；`[paths] save_dir` 可将全部存档与可写路径隔离到游戏目录之外（游戏目录保持 100% 只读）；`[perf] force_neon` 为 AArch64 内核上仅依赖 `/proc/cpuinfo` 的 32 位 NEON 探测提供兼容视图（引擎自身的 NEON 蒙皮路径经 `AT_HWCAP` 分发，不受影响）；`[perf] collider_cache` 按内容哈希缓存 PhysX 碰撞网格的 cooked 输出（内存 LRU + 带校验的磁盘持久层），进场景不再重复支付 cook 开销；`[particles] skip_prewarm` 跳过 Shuriken `Play()` 的自动预热快进（X35S `lvl26` 进场景帧 6.5 s → 1.8 s，与 `collider_cache` 叠加后 8.1 s → 1.8 s / −78%）；`[fx] occlusion_culling = 0` 关闭 Umbra 3 的 CPU 遮挡剔除（X35S 城镇 M0005 交错 A/B +2.1 FPS）；`[input] dpad_camera` 由插件在十字键上驱动 3D 相机（360° 旋转 + 缩放/俯仰，左摇杆专职行走、右摇杆专职光标）；`[display] backend` 支持 `auto | dmabuf | kmsdrm | wayland | x11 | sdl2` 运行时切换并自动回退（零 Wayland/X11 的 `dmabuf-ipc` 已在 X35S 实测 60 FPS）。全部配置项见 [docs/CONFIG-REFERENCE.md](docs/CONFIG-REFERENCE.md)。

## 仓库目录结构

| 路径 | 内容 |
|---|---|
| `runtime/` | 游戏无关的通用运行时（由 `make audit` 强制校验） |
| [`examples/xkfyz/`](examples/xkfyz/README.md) | 完整的《侠客风云传》移植示例：游戏插件、`game.ini`、启动脚本、AOT 对话加速补丁与玩家指南 |
| [`tools/`](tools/README.md) | 离线移植辅助工具：IL 静态审计、多线程渲染补丁、纹理重打包、SquashFS 校验、发布合规审计 |
| `tests/` | 宿主机单元测试（`make test`） |
| `docs/` | [架构文档](docs/ARCHITECTURE.md)、[移植指南](docs/PORTING-GUIDE.md)、[性能调优](docs/PERFORMANCE-TUNING.md)、[配置参考](docs/CONFIG-REFERENCE.md)、[DMA-BUF 显示协议](docs/DMABUF-PROTOCOL.md) |

## 快速开始

```sh
# 1. 从目标设备拉取 32 位运行时动态库（仅需一次）
scp DEVICE:/usr/lib32/{libSDL2*,libGLESv2*,libEGL*,libz*,libgcc_s*} lib/

# 2. 编译与校验
make generic          # 通用加载器     -> build/u4loader
make example-xkfyz    # 附带游戏插件   -> build/xkfyz_loader
make test             # 宿主机单元测试
make audit            # 发布防泄漏审计（必须 0 告警）

# 显示后端编译开关（默认 all，运行时经 [display] backend 切换）：
make VIDEO_BACKEND=all     # SDL2 + 原生 DMA-BUF/GBM/DRM（默认，运行时可切换）
make VIDEO_BACKEND=sdl2    # 保守传统构建（仅 SDL2）
make VIDEO_BACKEND=dmabuf  # 纯 DMA-BUF 视频构建（零 SDL_INIT_VIDEO/SDL_GL_*）

# 3. 将你自备的正版《侠客风云传》APK 一键打包为掌机 SquashFS 目录
./examples/xkfyz/pack_from_apk.sh /path/to/your.apk ./game-dist
```

将 `./game-dist/` 复制到掌机并运行 `./launch.sh`（自动在私有挂载命名空间内只读挂载 `data.sqsh`，若无镜像则自动回退到松散的 `assets/` 目录）。完整安装说明见 [examples/xkfyz/README.md](examples/xkfyz/README.md)；若要移植其他游戏，请阅读 [docs/PORTING-GUIDE.md](docs/PORTING-GUIDE.md)。

## 实测性能（Powkiddy X35S，640×480，默认配置）

| 场景 | FPS |
|---|---|
| 主菜单 | ~59 |
| 逍遥谷居室 | ~59.6 |
| 城镇室外（M0005） | ~52–55 |
| 战斗 / 开场（level 26） | ~52–55 |

进场景加载同样大幅缩短：`level 26` 进入帧 **8.1 s → 1.8 s**（`[perf] collider_cache` + `[particles] skip_prewarm` 叠加，−78%）。

每项帧率提升的来源（以及哪些“看似显然”的优化实测无效甚至负优化）详见 [docs/PERFORMANCE-TUNING.md](docs/PERFORMANCE-TUNING.md)。

## 支持平台

- **目标设备**：Linux armhf（glibc ≥ 2.31；基于 ROCKNIX glibc 2.40 开发验证）、SDL2、GLES2/EGL（已验证 Mali Panfrost；EGL shim 会自动协商 ES2→ES3 并拒绝桌面 OpenGL 上下文）、evdev 手柄。可选原生显示后端：`kmsdrm`（GBM+DRM 直接扫描输出，需 DRM master，运行合成器时自动回退 SDL2）与 `dmabuf-ipc`（渲染节点出帧、DMA-BUF fd 经 Unix 套接字交给外部宿主，零 Wayland/X11，协议见 [docs/DMABUF-PROTOCOL.md](docs/DMABUF-PROTOCOL.md)）——两者在运行时 `dlopen` 设备自带的 `libgbm.so.1` / `libdrm.so.2`，不新增链接依赖。
- **构建宿主机**：支持 `zig cc -target arm-linux-gnueabihf` 的任意系统（macOS / Linux）。宿主机单元测试只需标准 C 编译器即可运行。
- **目标游戏**：Unity 4.x Mono `armeabi-v7a` NativeActivity 游戏（基于 Unity 4.7.2f1 开发）。Unity 4.7 特有偏移量已隔离并在移植指南中单独说明。

## 许可证与致谢

本项目采用 GPL-3.0-or-later 许可证，详见 [LICENSE](LICENSE)。项目构建在 NextOS sonic4ep2 so-loader 框架（GPL-3，Krosu777/NextOS）、syberia_arm64/lswtcs_arm64 fake-JNI 方案（mtojek，Apache-2.0）以及 max_arm64 `so_util` 谱系（Jaakko Lukkari / fgsfds / Andy Nguyen）之上；完整谱系见 [NOTICE](NOTICE)，随附交叉编译头文件（SDL2、GLES2/KHR、zlib）的许可声明见 [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)。

**本仓库不包含任何商业游戏资产**：无 APK、DLL、存档或美术素材。示例目录中出现的游戏名称仅作互操作性说明；用户须使用自己合法拥有的游戏副本进行移植。
