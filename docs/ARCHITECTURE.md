**简体中文** | [English](en/ARCHITECTURE.md)

# 系统架构

`unity4-arm-loader` 能够在 Linux ARM（armhf）系统上原生运行 Unity 4.x / ARM32（`armeabi-v7a`）安卓游戏动态库：加载器将游戏的 `.so` 调用链映射至 RWX 内存区域，通过 shim 兼容层满足其 Bionic / Android 依赖，并以与真实 Android 一致的生命周期驱动引擎——其中窗口、音频与输入由 SDL2 提供，渲染交由宿主机 GLES2 驱动执行。

```
            ┌────────────────────────────────────────────────────────┐
            │                    game plugin (per game)               │
            │  examples/xkfyz/plugin_xkfyz.c  /  plugin_default.c     │
            │  渠道 SDK 伪 JNI · 菜单消息 · 碰撞体修复 · 行走模式       │
            └───────────────▲────────────────────────────────────────┘
                            │ u4_plugin_t (weak symbol override)
┌───────────────────────────┴─────────────────────────────────────────────┐
│ runtime/unity — Unity 4.x 引擎驱动（游戏无关）                           │
│  unity_main: 动态库链加载 · icall 捕获 · 虚拟输入管线                     │
│              渲染循环 · /dev/shm 注入器 · 优化通道                        │
│  jni_base:   伪造 JNIEnv/JavaVM 虚表 · RegisterNatives 捕获              │
│  mesh_cache: 客户端数组 -> VBO LRU 缓存（32/64 槽位，字节预算控制）       │
│  fx_gate · lvltime · partsim: 分关卡后处理门控 + 性能采样器               │
├──────────────────────────────────────────────────────────────────────────┤
│ runtime/platform — 设备与操作系统适配层                                   │
│  egl_shim: EGL -> SDL2 GLES2（上下文协商、光标/HUD 叠加层）               │
│  gl_hooks: GL 导入表 + 视口钳制/开屏拉伸 + GLSTATS 统计                   │
│  opensles_shim / fmod_sdl_audio: OpenSL ES + FMOD -> SDL2 音频           │
│  gamepad_evdev + pad_frame: evdev 手柄 -> 逐帧输入状态机                  │
│  android_shim: 伪造 ANativeActivity/native_app_glue/ALooper/NDK 桩        │
├──────────────────────────────────────────────────────────────────────────┤
│ runtime/core — ELF32 ARM 加载器与 Bionic 兼容层                           │
│  so_util: PT_LOAD 内存区 · R_ARM_* 重定位 · 符号覆盖解析                  │
│  sym_disk: 从磁盘 .so 解析各模块 .dynsym                                  │
│  bionic_shims: C++ EABI · 信号/信号量/sysconf · 虚拟 libandroid           │
│  pthread_bridge: bionic pthread 存储槽 -> glibc 真实对象                  │
│  softfp_shim: 为每次浮点边界调用提供 pcs("aapcs") 包装                    │
│  stdio_shim: __sF FILE 数组 · ctype 表 · 存档 fsync                       │
├──────────────────────────────────────────────────────────────────────────┤
│ runtime/config — u4_config: 零依赖 INI 解析 + U4_* 环境变量覆盖           │
└──────────────────────────────────────────────────────────────────────────┘
```

## 启动流程

1. **配置加载（config）** — 解析游戏目录下的 `game.ini`；所有配置项均按 `U4_<SECTION>_<KEY>` 环境变量优先、其次 INI、最后默认值的顺序查找。
2. **伪造运行环境（fake environment）** — `android_shim_init()` 构建伪造的 `ANativeActivity`（挂载伪造的 JNI `JavaVM`/`JNIEnv`），并通过 EGL shim 的 GLES 协商创建 SDL2 窗口。
3. **动态库链加载（library chain）** — `so_load` 将各个动态库的 `PT_LOAD` 段映射进 `mmap` 分配的 RWX 内存区（`libmono` 48 MB → `libunity` 256 MB → `libmain` 32 MB），执行 `R_ARM_*` 重定位，并按以下合并表解析 `UNDEF` 导入符号：框架覆盖 + bionic shims + pthread 桥接层，其次 softfp 桥接层，最后 `dlsym(RTLD_DEFAULT)`。每个库加载完成后都会快照其导出的 `.dynsym` 并合入下一个库的符号提供表，从而使 `libunity` 解析自 `libmono`，`libmain` 解析自前两者。
4. **GOT 二次重绑定（GOT re-binding）** — 再次遍历各模块的 `REL` 表，将 signal / pthread / sem 家族以及 `mono_add_internal_call` 改写为我们的 shim（`libmono` 加载时 shim 链尚未完全建立；若残留 glibc 绑定，会把 bionic 的 `pthread_t` 当作 glibc 线程结构解引用并导致崩溃）。
5. **引擎启动（engine start）** — 在主线程按链执行 `JNI_OnLoad`（同时捕获 `RegisterNatives`），随后根据配置进入经典 `ANativeActivity_onCreate` 胶水路径，或在 `U4_SKIP_ONCREATE=1` 下直接驱动 UnityPlayer JNI 生命周期：`nativeFile(apk) → initJni → nativeInitWWW → nativeRecreateGfxState → nativeResize → nativeSetDefaultDisplay → nativeResume`，然后在独立线程中启动 `nativeRender`。

## 虚拟输入管线

Unity 4.7 引擎内置的触控分发机制在伪造环境下无法完整走通，因此加载器在 `mono_add_internal_call` 层面接管了 `UnityEngine.Input` 的相关 icall：

- `gamepad_evdev` 以 125 Hz 频率采样手柄状态并写入 `U4PadState`（光标位置、按键计数、摇杆、十字键）。
- 渲染线程每帧推进一次冻结快照 `U4PadFrame`——从而确保同一帧内的所有 icall 读到完全一致的按键边沿状态。
- `Input.GetTouch` / `touchCount` / `mousePosition` / `GetMouseButton*` / `GetKey*Int` 均由该帧快照提供服务；`Mouse0`（KeyCode 323）即虚拟触控通道，`Mouse1` 为独立的取消键。
- 原生事件注入并行生效：`/dev/shm/u4_tap`（`"x y"`）通过 `nativeInjectEvent` 触发一次 `MotionEvent`（DOWN→MOVE→MOVE→UP），`/dev/shm/u4_key` 注入 `KeyEvent`，`/dev/shm/u4_msg`（`"GameObject|Method"`）触发 `UnitySendMessage`。
- 行走模式（walk mode）：当游戏插件确认屏幕虚拟摇杆对象存在时，左摇杆与十字键会围绕 `[input] joy_x/joy_y/joy_r` 合成摇杆拖拽事件（BEGAN→MOVED/STATIONARY→ENDED），光标则仅由右摇杆控制。

## ABI 桥接层（为何需要这么多桥接）

| 边界 | 问题 | 桥接方案 |
|---|---|---|
| 游戏代码 → 宿主机 libc / libm / GLES | 游戏使用 `softfp`（AAPCS base），宿主机为 `hardfp` | `softfp_shim.c` 为每个含浮点参数的导入函数提供 `pcs("aapcs")` 包装；icall 浮点数以原始 `uint32_t` 位模式跨越边界 |
| 游戏 pthread 对象 vs glibc | bionic 的 mutex/cond 体积更小，glibc 直接写入会越界破坏内存 | `pthread_bridge.c` 将 bionic 存储区视作指针槽，按需惰性分配真实的 glibc 对象 |
| Unity TLS 上下文中的 `setjmp` | glibc `setjmp` 会向调用方仅 268 字节的上下文写入 392 字节布局 | `b_setjmp` / `b_longjmp` 裸函数仅保存 104 字节的 AAPCS 寄存器状态 |
| Mono 基于 `SIGSEGV` 的 `NullReferenceException` | 必须送达 Mono 处理；软件重新抛出的信号不能死循环 | `u4_sigaction` 执行双向结构体转换，并为 `SIGSEGV`/`SIGILL` 包装基于 `write(2)` 的信号安全现场转储 |
| `__gnu_Unwind_Find_exidx` | 自定义 RWX 内存区对 `dl_iterate_phdr` 不可见 | 委托给宿主机实现；游戏自身的异常处理依赖 `setjmp` 桥接层 |
| `sysconf(39)` | bionic 的 `_SC_PAGESIZE` 与 glibc 编号 39 不一致 | 在 `u4_sysconf` 中转换（返回脏值会破坏 `mono_pagesize`） |
| `sem_t` 内存布局 | bionic 为 16 字节，glibc 为 32 字节 | 基于 futex 重新实现 |

## 优化通道（逐帧执行、配置驱动）

- **后处理门控（fx gate）** — 在每个游戏关卡中，通过自校验的 `Camera.allCameras` 遍历所有活跃相机，禁用 `[fx] disable_components` 中列出的组件；在 `[fx] trim_level` 指定关卡加载完成后调用 `malloc_trim(0)` 归还加载缓冲区内存。
- **粒子上限（particle cap）** — 通过 `FindObjectsOfType(ParticleSystem)`（回退方案：去重后的相机根节点树遍历）将 `maxParticles` 钳制至 `[particles] max`，按比例缩放发射速率以保持填充时长，并通过一次 `Internal_Clear` 清理已积压的存量粒子；约 5 秒后执行一次校验遍历重新统计粒子系统。
- **开屏画面拉伸（splash stretch）** — 在引擎仍报告 128×128 启动默认分辨率期间，`Screen.get_width/height` 返回面板实际尺寸，并将窗口表面内界子矩形视口拉伸至全屏（同时覆盖导入表与 `libunity` 渲染线程使用的 `dlsym("glViewport")` 路径）。
- **网格缓存（mesh cache）** — Unity 4.x 会在不同网格间复用客户端数组指针，而 Panfrost 每次绘制都会按属性逐一暂存整段交错顶点数据。`mesh_cache.c` 将符合条件的客户端数据镜像到 VBO，采用 32 顶点 / 64 索引槽位的 LRU 缓存并设总字节预算，同时使用全字节 NEON 比较校验命中（因为同一指针会被写入新内容；在 Cortex-A55 上实测 CRC 捷径反而慢于 NEON `memcmp`）。
- **时序控制（timing）** — `[timing] fixed_dt` 持续重设 `Time.fixedDeltaTime`（`0.04` 可将回合制游戏的 `FixedUpdate` 频率减半），`target_fps` 设置 `Application.targetFrameRate`，`async_load` 将同步 `Application.LoadLevel` 切换至异步工作线程路径（启用前务必先做 IL 审计！）。

## 性能分析钩子（按需开启）

- `U4_LVLTIME=1`（+ `U4_THRSAMP=200`） — 场景加载起止时间戳与基于 `/proc` 的线程 CPU 采样器，用于区分“UnityMain 计算”、“其他线程工作”和“等待存储 I/O”。
- `U4_PARTICLE_TRACE=1` — 输出 `[PARTSIM]` 汇总，记录 `ParticleSystem.Internal_Simulate/Play/Clear` 调用情况。
- `U4_GLSTATS=1`（+ `U4_DRAW_TOP=1`） — 在 `SwapBuffers` 中每秒统计一次 GL 调用计数（draw 数、顶点数、FBO 绑定、copyTex/readPx、mesh-cache 命中率）。
- `[PERF]` 日志行 — 由渲染呈现层每 5 秒窗口输出一次 FPS 与平均/最大帧耗时。
