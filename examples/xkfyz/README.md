**简体中文** | [English](README.en.md)

# 《侠客风云传》(Tale of Wuxia) — Unity 4.7 ARM32 掌机移植示例

面向 `unity4-arm-loader` 运行时的完整、零游戏资产移植示例：可在 Powkiddy X35S 级别掌机（RK3566 / Mali-G52 Panfrost / ROCKNIX / 640×480 / 1 GB 内存）上以 50–60 FPS 原生运行，支持完整手柄操控。

> **请先合法拥有本游戏。** 本仓库不包含任何游戏数据。本移植属于互操作性工程：加载的是**你自己的正版副本**中的动态库与资源文件。请勿在此索要或分发 APK、DLL、存档或美术素材。

## 1. 准备条件

- 合法获取的安卓版 APK（TapTap 渠道，`com.bianfeng.xkdj.taptap`，Unity 4.7.2f1 Mono，`armeabi-v7a`）。
- 支持 SDL2 + GLES2/EGL、约 1 GB 内存的 Linux ARM（armhf）掌机。开发与实测机型：Powkiddy X35S、ROCKNIX（glibc 2.40）、640×480 屏幕、RK3566（4×A55）+ Mali-G52（Panfrost）。
- `zig`（用于 `zig cc -target arm-linux-gnueabihf`）以及放入 `lib/` 目录的目标机运行时库（参见[主 README](../../README.md) 与 [移植指南](../../docs/PORTING-GUIDE.md)）。

## 2. 编译

在仓库根目录执行：

```sh
make example-xkfyz                      # 默认 VIDEO_BACKEND=all：SDL2 + 原生 DMA-BUF/GBM/DRM
make VIDEO_BACKEND=sdl2 example-xkfyz   # 保守传统构建（仅 SDL2）
make VIDEO_BACKEND=dmabuf example-xkfyz # 纯 DMA-BUF 视频构建（零 SDL_INIT_VIDEO/SDL_GL_*）
```

显示后端不必在编译期定死：运行时用 `./launch.sh --backend=<auto|dmabuf|kmsdrm|wayland|x11|sdl2>` 或 `game.ini` 的 `[display] backend` 切换，任一后端初始化失败都会沿链自动回退（最终兜底 SDL2）。

## 3. 准备游戏目录（推荐：一键 SquashFS 打包脚本）

使用**你自己**的正版 APK 运行打包脚本（需要 `python3`、`unzip` 与 `mksquashfs`；原始 APK 保持原样不修改）：

```sh
./examples/xkfyz/pack_from_apk.sh /path/to/your-xkfyz.apk ./xkfyz-dist
```

脚本会自动编译 `build/xkfyz_loader`（若尚未编译），生成开启多线程渲染（MT）的 `game_core.apk`，提取 `lib/armeabi-v7a/{libunity,libmono,libmain}.so`，将全部约 16,500 个 `assets/bin/Data/` 文件（含已开启多线程渲染的 `mainData`）打包为单个 LZ4 压缩的 SquashFS 镜像（`data.sqsh`），保留空的 `assets/bin/Data/` 挂载点并将可写的 `assets/Config/` 放在镜像外，最后复制 `xkfyz_loader`、`game.ini` 与 `launch.sh`：

```
xkfyz-dist/
  xkfyz_loader            # 来自 make example-xkfyz
  game.ini                # 复制自 examples/xkfyz/game.ini
  launch.sh               # 在私有命名空间内自动挂载 data.sqsh
  game_core.apk           # 开启多线程渲染的 APK（原始 APK 原样保留）
  data.sqsh               # assets/bin/Data/ 的 LZ4 SquashFS 镜像
  lib/armeabi-v7a/        # libmono.so, libunity.so, libmain.so
  assets/bin/Data/        # data.sqsh 的空挂载点
  assets/Config/          # 镜像之外的可写配置与存档目录
```

将 `xkfyz-dist/` 复制到掌机（如 `/storage/roms/ports/xkfyz/`）后运行 `./launch.sh`。当目录中存在 `data.sqsh` 时，`launch.sh` 会在 `unshare -m --propagation private` 中以只读方式挂载该镜像（若存在 `maptalk-fast.so` 也会一并绑定挂载），退出时不会污染宿主机命名空间；若不存在 `data.sqsh`，`launch.sh` 会自动回退到松散的 `assets/bin/Data/` 文件。

手动松散文件部署（如不想使用 SquashFS）：

```sh
python3 tools/enable_threaded_rendering.py /path/to/your-xkfyz.apk /storage/roms/ports/xkfyz/game_core.apk
unzip -o /storage/roms/ports/xkfyz/game_core.apk 'lib/armeabi-v7a/*' 'assets/*' -d /storage/roms/ports/xkfyz/
```

可选性能增强件（缺失时均为安全无副作用的回退）：

- `UnityEngine.dll.so`、`Assembly-CSharp-firstpass.dll.so` — 通过 `./xkfyz_loader . --aot-assembly <dll>` 构建的 AOT 镜像（需 `[mono] aot_extra = 1`，默认开启）。
- `maptalk-fast.so` — 对话加载加速器，详见 [patches/README.md](patches/README.md)（场景切入耗时 6.2 s → 1.5 s）。
- `tools/sqsh_pack_verify.sh` — 将已有松散文件安装迁移至 SquashFS 时的设备端完整性校验脚本。

## 4. 手柄键位（X35S 布局）

| 输入 | 功能 |
|---|---|
| 左摇杆 | 移动虚拟光标；在城镇场景（行走模式）下通过屏幕虚拟摇杆控制角色移动 |
| 十字键 | 3D 场景中控制相机（`[input] dpad_camera` 可关）：左右持续旋转，覆盖完整 360°；上下为缩放（`dpad_camera_vertical = tilt` 改为俯仰）。城镇中被游戏锁定的距离/俯仰范围会自动解锁，墙体碰撞仍走游戏原生逻辑；2D/UI 场景中与左摇杆一同移动光标 |
| 右摇杆 | 移动光标（快速指针） |
| A（东） | 点击 / 确认（在光标处触发虚拟触控） |
| B（南） | 取消 —— 战斗选目标时注入 Esc，并关闭最顶层打开的模态面板（设置、存取档、人物、背包、任务、武学、商店等） |
| X / Y（北 / 西） | 技能快捷键（映射游戏内技能栏） |
| L1 / R1 | 下一项 / 切换标签 |
| L2 | 按住减速光标，便于点选小 UI 目标 |
| R2 | 备用确认键（无需移动右手拇指即可点击） |
| R3（按下右摇杆） | 光标回中 |
| START | 打开游戏内设置/存档面板（先自动隐藏引导遮罩） |
| SELECT + START | 退出游戏（按住 SELECT ≥80 ms 后按 START，或任意顺序同时按住 ≥280 ms） |
| L/R 肩键 + ESC（键盘） | 退出（前端回退方式） |

START 呼出菜单、B 键注入 Esc 与十字键相机控制属于游戏插件行为（`plugin_xkfyz.c`），如需其他布局可在该文件中重新映射。十字键接管相机期间，左摇杆仍专职行走、右摇杆仍专职移动光标，三者互不抢占。

## 5. 实测性能（X35S，640×480，`game.ini` 默认配置）

| 场景 | FPS（移植版） | 说明 |
|---|---|---|
| 启动开屏 | — | 由 `[video] splash_fix` 实现全屏（日志中可见 `[splash-vp] ... -> 0,0,640,480`） |
| 主菜单 | ~59 | 强制 `WWW.isDone`（`[mono] www_force_done`）使版本检测协程快速结束 |
| 逍遥谷居室（存档 2） | ~59.6 | |
| 城镇室外 M0005（存档 1） | ~52–55 | 后处理禁用列表 + `fixed_dt=0.04` 生效 |
| 洛阳开场（level 26） | ~52–55 | 粒子上限 `max=150` 生效（日志可见 `[ps] clamped` 行） |

各开关的单独实测收益：`[fx] occlusion_culling = 0` 城镇 M0005 交错 A/B +2.1 FPS；`[perf] force_neon = 1` +1.4 FPS；`[perf] collider_cache = 1` 进场景 −1.2 s（热命中率 100%）；`[particles] skip_prewarm = 1` `lvl26` −4.7 s——`level 26` 进场景帧合计 **8.1 s → 1.8 s**。

每项开关的优化依据与 A/B 实测证据详见 [docs/PERFORMANCE-TUNING.md](../../docs/PERFORMANCE-TUNING.md)。

## 6. 故障排查与回退方案

- **黑屏有声音** — GL 上下文协商失败；查看 `u4exec.txt` 中的 `egl_shim:` 日志。依次尝试 `U4_GLVER=2`，再试 `U4_NO_FORCE_GLES=1`。
- **开屏后启动卡死** — 确认 `[mono] www_force_done = 1`（默认开启），并检查日志中是否出现 `[ICALL] takeover` 行。
- **按键无响应** — 手柄核心在启动时会输出 `[EVDEV] ...`；若无该日志说明未匹配到 evdev 设备（设备名须包含 `joypad`/`gamepad`/`retrogame` 并具备 `ABS_X`/`ABS_Y` 轴）。
- **场景加载慢** — 补齐 AOT 镜像和/或 SquashFS 数据镜像（第 3 步）；两者缺失时均会平滑降级。
- **其他问题** — 完整引导排查见 [docs/PORTING-GUIDE.md](../../docs/PORTING-GUIDE.md)，全部配置项列表见 [docs/CONFIG-REFERENCE.md](../../docs/CONFIG-REFERENCE.md)。

## 7. 仓库边界

所有游戏特定代码均收拢于本目录。运行时（`runtime/`）在设计上完全游戏无关，并由 `make audit` 强制守护。若要移植**另一款** Unity 4.x 游戏，请从 `runtime/plugin_default.c` 与你自己的 `game.ini` 起步——详见 [docs/PORTING-GUIDE.md](../../docs/PORTING-GUIDE.md)。
