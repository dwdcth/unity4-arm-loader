**简体中文** | [English](en/CONFIG-REFERENCE.md)

# 配置参考

加载器在启动时一次性读取 `<游戏目录>/game.ini`。所有配置项的查找优先级均为：

1. 环境变量 `U4_<SECTION>_<KEY>`（全大写，只要非空即生效）
2. INI 文件中的配置值
3. 文档中列出的默认值

节名与键名不区分大小写；支持 `;` / `#` 注释、空白字符及 CRLF 换行。支持的类型包括：字符串、布尔值（`0/false/no/off` 视为 `false`）、整数、浮点数以及逗号分隔列表。

## [game]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `package` | `com.example.game` | 伪造 JNI 返回的包名（`getPackageName` / `getPackName`） |
| `obb_version` | `1` | `GetStaticIntField(OBB_VERSIONCODE)` 返回值 |
| `apk` | `game_core.apk` | 传给 `nativeFile` 的 APK 路径（相对路径基于游戏目录） |
| `assets_dir` | `assets` | `AAssetManager` shim 对外提供服务的基础目录 |
| `skip_oncreate` | `1` | `1` = 直接驱动 UnityPlayer JNI 生命周期（跳过 `ANativeActivity_onCreate` 及 NativeActivity ALooper/SDL 输入泵，输入完全由 `gamepad_evdev` 接管）；`0` = 运行经典 NativeActivity 胶水路径 |

## [display]

显示后端选择与回退链。后端在初始化失败时按链自动降级并在日志中说明原因
（例如 Sway 运行时 `kmsdrm` 拿不到 DRM master，自动落到 `sdl2`/Wayland，
无任何视觉损伤）。链由 `runtime/platform/u4_display_policy.c` 纯逻辑规划，
主机单测覆盖（`tests/display_backend_test.c`）。

| 键名 | 默认值 | 说明 |
|---|---|---|
| `backend` | `auto` | 起始后端：`auto` / `dmabuf` / `kmsdrm` / `wayland` / `x11` / `sdl2`。`auto` 规则：配置了 `dmabuf_socket` 且固件含 dmabuf → `[dmabuf-ipc, sdl2]`；无 Wayland/X11 且固件含 dmabuf → `[kmsdrm, sdl2-kmsdrm, sdl2]`；否则 `[sdl2]`（或仅 `[kmsdrm]`，当固件不含 SDL2）。`U4_VIDEO_BACKEND` 覆盖此键；未知名称按 `auto` 处理（strict 时视为配置错误，直接失败） |
| `strict_backend` | `0` | `1` = 只尝试请求的后端，禁用回退链 |
| `dmabuf_socket` | *(空)* | DMA-BUF IPC 套接字路径（DivKit 类外部硬件层宿主）。设置后 `auto` 优先走 IPC。线上格式见 [DMABUF-PROTOCOL.md](DMABUF-PROTOCOL.md)；`U4_DMABUF_SOCKET` 覆盖 |
| `drm_device` | *(空)* | DRM 设备覆盖：kmsdrm 后端的 KMS 卡（默认扫描 `/dev/dri/card0..3`），dmabuf-ipc 后端的渲染节点（默认 `/dev/dri/renderD128`）。`U4_DRM_DEVICE` 覆盖 |

编译期可用性由 `make VIDEO_BACKEND=all|sdl2|dmabuf` 决定（默认 `all`，双后端
齐备且运行时可切换；dmabuf 代码在运行时 `dlopen` 设备上的 `libgbm.so.1` /
`libdrm.so.2`，不新增链接期依赖）。`sdl2` 构建不含原生 DMA-BUF 代码；
`dmabuf` 构建不含任何 `SDL_INIT_VIDEO` / `SDL_GL_*` 调用（SDL 仍负责音频）。

## [video]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `splash_fix` | `1` | 当引擎仍报告启动默认分辨率时将开屏画面拉伸至全屏；同时在前约 720 帧内钳制窗口子矩形视口 |

## [fx]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `disable_components` | *(空)* | 逗号分隔的组件类型名列表，在每个游戏关卡的所有活跃相机上禁用这些组件（后处理特效黑名单） |
| `keep_effects` | `0` | 硬总开关：设为 `1` 时绝不禁用任何特效组件 |
| `occlusion_culling` | `0` | `Camera.useOcclusionCulling` 三态：`-1` 不改动游戏默认；`0` 在相机清扫时强制关闭 Umbra CPU 软件遮挡剔除；`1` 强制开启。默认 `0` 以实测为准：城镇 M0005（Save0 槽 1 直读，交错 A/B 两对）稳态 +2.06/+2.17 FPS，每帧 draw call 仅 +3%、顶点 +3.8%（Panfrost 完全吸收多出的几何量，场景为 CPU 瓶颈；战斗场景 Umbra 亦为 UnityMain 第一大热点 ~2 ms/帧）；关闭剔除只会"多画"而非漏画，无几何缺失风险。经官方 icall `Camera::set_useOcclusionCulling`（整数布尔走 `r1`，与 `Behaviour::set_enabled` 同一 ABI）应用，仅对标志位实际变化的相机记录一行日志（`[fx] cam "main" useOcclusionCulling -> 0`）。受 `keep_effects` 与 fx 门控约束 |
| `all` | `1` | 对所有游戏关卡（`>= 2`）启用门控；`0` = 传统单关卡模式 |
| `legacy` | `0` | 传统模式：仅对 `legacy_level` 执行门控 |
| `legacy_level` | `7` | 传统模式下受门控的关卡编号 |
| `opening_level` | *(未设置)* | 传统模式下额外常驻门控的关卡编号 |
| `trim_level` | `0` | 加载完成后执行 `malloc_trim(0)` 的关卡编号（`0` = 从不执行） |

## [particles]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `max` | `150` | `ParticleSystem.maxParticles` 上限钳制 + 发射速率等比缩放 + 一次性清理存量积压；`0` 表示禁用该通道 |
| `skip_prewarm` | `1` | 跳过 Shuriken `Play()` 自动预热（`prewarm=1 && dt=0` 的 `Simulate(0.0f, true)`）：原调用只算出 `maxLifetime`，重活在其后的固定步长模块循环里（按 `fixedDeltaTime=0.02s` 逐曲线求值，60s 请求 = 每系统 12,000 次迭代）。跳过时把传回的时长清零，令该循环 0 次迭代、下一帧正常播放；描述符时长下限 `0.001s`（短循环系统照常命中），skip 臂上任何 `>= 5s` 的直通请求也会被清零兜底。诊断（`out_dt` 统计、`BIG` 逐条与逐调用日志）在两个开关状态下都输出。X35S 实测（4B，lvl26 交错 A/B ×2 对，暖 collider cache）：`skip=1` 跳过 22/22 次调用（`out_dt_sum` 270s→0s；Phase 4 漏掉的 4×60s 大请求根因是旧 `len<1.0s` 下限拒掉了 `len=0.3s` 的循环系统），`lvl 1->26` 加载帧 6460.9→1799.3ms / 6651.8→1825.3ms（约快 4.7s），稳态 FPS 与城镇 M0005（0 次预热调用）不变。代价：开预热标志的循环粒子开局从 t=0 爬坡而非进入稳态中段。`0` 恢复引擎行为 |

## [timing]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `target_fps` | `60` | 每次进入关卡时重新应用的 `Application.targetFrameRate` |
| `fixed_dt` | `0` | 持续重新应用的 `Time.fixedDeltaTime`（`0` = 保留引擎默认的 `0.02`；`0.04` 可将固定步长频率减半） |
| `async_load` | `1` | 将同步 `Application.LoadLevel` 切换至异步工作线程路径（启用前请先对调用点做 IL 审计！） |

## [audio]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `sample_rate` | `0` | `AudioSettings.outputSampleRate`（经官方 icall `get_/set_outputSampleRate` 应用，每次进入关卡的清扫点重申）。`0` = 保留引擎默认；`8000..48000` 范围内的值降低 FMOD 混音采样率。带 `get() != set()` 守卫：引擎实际值已一致时绝不重复设置（避免无谓地重置 FMOD）。实测数据（M0005 城镇稳态成对 A/B）：引擎默认为 `24000`，`22050` 生效确认（`[audio] outputSampleRate 24000 -> 22050`）但 FPS 差 -0.21（方差内）——掌机上 FMOD 混音不在瓶颈路径，保持默认 `0`，仅作已验证可用的选配开关 |

## [perf]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `force_neon` | `1` | 为游戏虚拟化 `/proc/cpuinfo`：`Features` 行替换为按本进程 compat `AT_HWCAP` 位推导的 32 位令牌名。修复**仅依赖 `/proc/cpuinfo`** 的 NEON 探测（内嵌 DSP/解码器探针对前 512 字节做 `strstr("neon")`，以及 Mono / 第三方 cpuinfo 解析器）在 AArch64 内核上的误判——内核打印 64 位令牌 `asimd` 而非 32 位的 `neon`（lvl26 交错 A/B 实测 +1.4–1.6 FPS）。引擎自身的蒙皮/顶点 NEON 分发经 `android_getCpuFeatures()` → `getauxval(AT_HWCAP)` 解析，与 `/proc/cpuinfo` 无关——该路径无论是否启用本 shim 均已激活。仅当宿主确实报告 NEON 时启用（否则照常提供真实文件，零行为差异）；`0` = 完全关闭 |
| `collider_cache` | `1` | PhysX 碰撞网格 cook 缓存：在 libunity 的 `.text` 里模式匹配 `CookCollisionMesh` 内对 `NxCookConvexMesh` / `NxCookTriangleMesh` 的两处调用（零硬编码偏移，其它 Unity 4.x 构建扫描不到即自动禁用），按描述符全部标量 + 顶点/索引/材质索引字节的 128 位内容哈希缓存 cooked 输出。进入场景不再重复付费（参考游戏 lvl26 加载期 PhysX Cooking 占 83.5%/70.4% CPU 达 ~2.0 s，每次进场景重跑）。命中时把缓存字节经原 `NxStream::storeBuffer` 原样回放，未命中经 tee 透传捕获——纯整数寄存器 ABI，softfp 安全。描述符不可安全哈希（空指针/退化步长/`pmap`）或捕获 OOM 时干净旁路；`0` = 完全关闭 |
| `collider_cache_mb` | `16` | L1 内存缓存字节预算（MB，0–512）。超预算按 LRU 逐出；单条 cooked 数据超过总预算时只落磁盘 |
| `collider_cache_disk` | `1` | L2 持久化磁盘缓存（`0` = 仅内存）。文件 `<dir>/<32位十六进制哈希>.u4cc`，头部含魔数/版本/哈希/长度/CRC32，读取时逐项校验，任一不符即删除重 cook；写入走 `<名>.tmp.<pid>.<序号>` + `rename()`，突然断电也不会留下残缺碰撞体文件 |
| `collider_cache_dir` | （空） | 磁盘缓存目录覆盖。默认：配置了 `[paths] save_dir` 时为 `<save_dir>/collider_cache`，否则 `./collider_cache`（当前工作目录即游戏目录）。环境变量 `U4_PERF_COLLIDER_CACHE_DIR` 可直接覆盖 |

## [paths]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `save_dir` | （空） | 可写目录隔离：配置后游戏的可写路径（JNI `getFilesDir` / `getExternalFilesDir` / `getCacheDir` / `getStorageDir`、`ANativeActivity.internalDataPath/externalDataPath`、`/data/data/<pkg>/...` 等绝对前缀）全部重定向到该目录（启动时自动 `mkdir -p`），游戏目录即可保持 100% 只读。同时自动接线 `MESA_SHADER_CACHE_DIR = <save_dir>/shader_cache`（Mesa 在 GLES2 上下文创建时读取一次——本初始化早于 `SDL_Init`，时机正确；用户已设置该变量时永远尊重用户值，未配置 `save_dir` 时完全不动它，保持逐字节历史行为），只读挂载上着色器编译结果得以跨重启保留。环境变量 `U4_SAVE_DIR`（简短别名）与 `U4_PATHS_SAVE_DIR` 均可覆盖。**留空 = 逐字节保持历史行为**（写入门留在游戏目录内） |
| `save_rel` | （空） | 可选：游戏自身使用的相对存档目录名（如 `SaveData`）。配置后 `./<save_rel>/...` 相对写入也移入 `save_dir`；仅当该名字作为**完整路径段**出现时匹配（`SaveData2` 不会误命中） |

## [input]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `swap_ab` | `0` | 互换 A / B（东 / 南键）映射 |
| `walk` | `1` | 行走模式：左摇杆合成游戏虚拟摇杆拖拽（由插件判定生效时机），右摇杆控制光标 |
| `joy_x` / `joy_y` | `83` / `73` | 虚拟摇杆中心在游戏输入坐标系中的位置（行走模式） |
| `joy_r` | `40` | 虚拟摇杆拖拽半径 |
| `touchscreen` | `1` | 实体触屏支持（evdev 多点触控 `ABS_MT_POSITION_X/Y` + `BTN_TOUCH`，或单点 `ABS_X/Y` + `BTN_TOUCH`）。手指按下期间触屏以最高优先级接管统一触控通道（同时驱动 `Input` icall 与 `nativeInjectEvent` MotionEvent）；手柄光标 / A 键冻结并在抬手后干净恢复。无触屏设备自动空转（零开销） |
| `touch_swap_xy` | `0` | 触屏坐标轴交换（横屏安装的竖屏面板） |
| `touch_invert_x` / `touch_invert_y` | `0` / `0` | 触屏 X / Y 轴反向 |
| `dpad_camera` | `1` | 3D 场景十字键相机控制（运行时通用机制）：插件每帧探测当前 `Camera.main` 上是否有 3D 相机控制器接管十字键；接管期间左摇杆独占行走、右摇杆控光标、十字键控相机，2D/UI 场景（无 3D 控制器）自动回退普通十字键行为。具体驱动方式由游戏插件决定——`examples/xkfyz` 在城镇/大世界直接写游戏 `OrbitCam` 的 `Rotation`/`Distance`/`Tilt` 公共字段（其 LateUpdate 原生应用阻尼/钳制/穿墙检测），并对锁死的缩放/俯仰区间（`Min==Max` 的城镇预制体）按当前值一次性解锁加宽；战斗场景启用游戏 `CameraControl` 自带的 `enableKeyRotate`/`enableMouseWheelZoom` 并注入 KeyCode Q/E + Mouse ScrollWheel。`0` 完全禁用 |
| `dpad_camera_speed` | `90` | 十字键左右旋转 yaw 的速度（度/秒，钳制 10..360）；写入哪个字段由插件决定（`examples/xkfyz` 为 `OrbitCam.Rotation`，360° 全周限位连续环绕无暗墙） |
| `dpad_camera_vertical` | `zoom` | 十字键上/下的功能：`zoom` = 拉近拉远；`tilt` = 俯仰（速度为 yaw 的一半）。`examples/xkfyz` 中城镇分别写 `OrbitCam.Distance` / `OrbitCam.Tilt`，战斗场景无俯仰、仍为滚轮缩放 |
| `dpad_camera_zoom_speed` | `12` | 缩放速度（世界单位/秒，钳制 1..60；`examples/xkfyz` 为 `OrbitCam.Distance` 步长） |

## [mono]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `www_force_done` | `0` | 强制将 `WWW.isDone` 设为 `true`（让等待网络的启动协程通过错误分支结束，避免卡死） |
| `aot_extra` | `1` | 当 Mono 在只读数据挂载点内探测 `<dll>.so` 时，改为从游戏目录提供本地构建的 AOT 镜像 |

## 仅限运行时的环境变量（无对应 INI 键）

输入 / UI：
- `U4_MOUSE_SOURCE=1` — 注入事件上报 `SOURCE_MOUSE` / `TOOL_TYPE_MOUSE`（部分 UI 仅读取 `Input.mousePosition`）。
- `U4_SKIP_ONCREATE=0|1` — `[game] skip_oncreate` 的简短环境变量覆盖（默认 `1`，直接驱动 UnityPlayer JNI 生命周期；`0` 重新启用 NativeActivity 胶水路径）。

GL 协商（`egl_shim`）：
- `U4_RES=WxH` — 强制指定窗口分辨率（否则自动检测）。
- `U4_GLVER=2|3` — 强制指定 GLES 版本（默认先尝试 2 再尝试 3）。
- `U4_EXCL_FS=1` — 使用独占全屏而非无边框桌面全屏。
- `U4_NO_FORCE_GLES=1`、`U4_ALLOW_DESKTOP_GL=1` — 面向特殊图形栈的逃生开关。
- `U4_SWAPINT=N` — 强制指定交换间隔（swap interval）。

显示后端（`[display]`，详见上文）：
- `U4_VIDEO_BACKEND=<auto|dmabuf|kmsdrm|wayland|x11|sdl2>` — 覆盖 `[display] backend`（`launch.sh` 亦提供 `--backend=<...>` / `--strict-backend`）。
- `U4_VIDEO_STRICT=1` — 等价 `[display] strict_backend = 1`。
- `U4_DMABUF_SOCKET=<path>` — 等价 `[display] dmabuf_socket`。
- `U4_DMABUF_SELFTEST=1` — 启动即执行 DMA-BUF 硬件自检（GBM+EGL+640×480 BO+FBO 清屏读回+dmabuf 导出，可选向 `U4_DMABUF_SOCKET` 发 3 帧），打印 PASS 后以退出码 0 退出。

诊断与性能分析：
- `U4_DEBUG=1` — 将详细的 `debugPrintf` 输出至 `debug.log`。
- `U4_INDBG=1` — 输出手柄 / SDL / GL 事件追踪。
- `U4_GLLOG` / `U4_GLERR` / `U4_VPLOG` / `U4_COPYTEX_DIAG` — 各类 GL 调用日志。
- `U4_GLSTATS=1`（+ `U4_DRAW_TOP=1`） — 在 `SwapBuffers` 中每秒输出 GL 计数器。
- `U4_PERFLOG=1` / `U4_VERBOSE_LOG=1` — 5 秒 FPS 统计窗口 / ALOG 转储。
- `U4_LVLTIME=1`（+ `U4_LVLFRAME=<ms>`、`U4_THRSAMP=<ms>`） — 场景加载耗时分段 + 线程 CPU 采样器。
- `U4_PARTICLE_TRACE=1` — 粒子 icall 调用汇总。
- `U4_MB_LIST=1` / `U4_MB_OFF=A,B` — `MonoBehaviour` 普查列表 / 批量禁用。
- `U4_PARTICLE_LIST=1` / `U4_PARTICLE_SCALE=f` — 粒子系统清单 / 仅缩放发射速率。

注入文件（由帧泵消费，可由用户或脚本写入）：
- `/dev/shm/u4_tap` — 写入 `"x y"` 触发一次虚拟触控（DOWN→MOVE→UP）。
- `/dev/shm/u4_key` — 写入 `"<keycode>"` 触发一次按键按下。
- `/dev/shm/u4_msg` — 写入 `"GameObject|Method"` 通过 `UnitySendMessage` 调用 C# 处理函数。
- `/dev/shm/u4_dpad` — 写入 `"<hx> <hy> <frames>"`（如 `"1 0 20"` = 十字键右按 20 帧）在主线程输入轮询中覆盖物理十字键 N 帧，用于自动验证 D-Pad 相机控制。
- `touch /dev/shm/u4_shot` — 将后缓冲（backbuffer）转储至 `/dev/shm/u4_shot.raw` + `.txt`。

## 手柄映射（`gamepad_evdev`，固定布局）

| 输入 | 动作 |
|---|---|
| 左摇杆 / 十字键 | 移动光标（行走模式下为虚拟摇杆拖拽）；开启 `[input] dpad_camera` 后 3D 场景中十字键改为控制相机，左摇杆独占行走 |
| 右摇杆 | 移动光标（快速，1.6×） |
| A（东）/ R2 | 点击（虚拟触控） |
| B（南） | 取消（插件可注入 Esc / 关闭弹窗） |
| X（北）/ Y（西） | 技能 1 / 技能 2 |
| R1 / L1 | 技能 3 / 下一项 |
| 按住 L2 | 慢速光标（精细点击小 UI 目标） |
| R3 | 光标回中 |
| START | 插件菜单序列（如打开设置面板） |
| 按住 SELECT + START | 退出 |
