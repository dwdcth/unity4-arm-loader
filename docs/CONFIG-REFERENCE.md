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

## [video]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `splash_fix` | `1` | 当引擎仍报告启动默认分辨率时将开屏画面拉伸至全屏；同时在前约 720 帧内钳制窗口子矩形视口 |

## [fx]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `disable_components` | *(空)* | 逗号分隔的组件类型名列表，在每个游戏关卡的所有活跃相机上禁用这些组件（后处理特效黑名单） |
| `keep_effects` | `0` | 硬总开关：设为 `1` 时绝不禁用任何特效组件 |
| `all` | `1` | 对所有游戏关卡（`>= 2`）启用门控；`0` = 传统单关卡模式 |
| `legacy` | `0` | 传统模式：仅对 `legacy_level` 执行门控 |
| `legacy_level` | `7` | 传统模式下受门控的关卡编号 |
| `opening_level` | *(未设置)* | 传统模式下额外常驻门控的关卡编号 |
| `trim_level` | `0` | 加载完成后执行 `malloc_trim(0)` 的关卡编号（`0` = 从不执行） |

## [particles]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `max` | `150` | `ParticleSystem.maxParticles` 上限钳制 + 发射速率等比缩放 + 一次性清理存量积压；`0` 表示禁用该通道 |

## [timing]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `target_fps` | `60` | 每次进入关卡时重新应用的 `Application.targetFrameRate` |
| `fixed_dt` | `0` | 持续重新应用的 `Time.fixedDeltaTime`（`0` = 保留引擎默认的 `0.02`；`0.04` 可将固定步长频率减半） |
| `async_load` | `1` | 将同步 `Application.LoadLevel` 切换至异步工作线程路径（启用前请先对调用点做 IL 审计！） |

## [input]

| 键名 | 默认值 | 说明 |
|---|---|---|
| `swap_ab` | `0` | 互换 A / B（东 / 南键）映射 |
| `walk` | `1` | 行走模式：左摇杆合成游戏虚拟摇杆拖拽（由插件判定生效时机），右摇杆控制光标 |
| `joy_x` / `joy_y` | `83` / `73` | 虚拟摇杆中心在游戏输入坐标系中的位置（行走模式） |
| `joy_r` | `40` | 虚拟摇杆拖拽半径 |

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
- `touch /dev/shm/u4_shot` — 将后缓冲（backbuffer）转储至 `/dev/shm/u4_shot.raw` + `.txt`。

## 手柄映射（`gamepad_evdev`，固定布局）

| 输入 | 动作 |
|---|---|
| 左摇杆 / 十字键 | 移动光标（行走模式下为虚拟摇杆拖拽） |
| 右摇杆 | 移动光标（快速，1.6×） |
| A（东）/ R2 | 点击（虚拟触控） |
| B（南） | 取消（插件可注入 Esc / 关闭弹窗） |
| X（北）/ Y（西） | 技能 1 / 技能 2 |
| R1 / L1 | 技能 3 / 下一项 |
| 按住 L2 | 慢速光标（精细点击小 UI 目标） |
| R3 | 光标回中 |
| START | 插件菜单序列（如打开设置面板） |
| 按住 SELECT + START | 退出 |
