**简体中文** | [English](en/PORTING-GUIDE.md)

# 移植指南：移植一款新的 Unity 4.x ARM32 安卓游戏

黄金法则：**运行时永远不感知具体游戏名称。** 一切游戏特定的信息（包名、类名、组件名、菜单消息字符串）都必须留在插件编译单元与 `game.ini` 中。以下工作流将帮助你在探索游戏细节的同时严格守住这一边界。

## 0. 准备工作

- 你合法拥有的游戏 APK、一台 Linux ARM 目标设备（或任意 armhf 测试机）、`zig`，以及从目标设备复制到 `lib/` 目录的 `libSDL2 / libGLESv2 / libEGL / libz / libgcc_s`（可通过 `scp` 从设备的 `/usr/lib32` 或对应 32 位运行时目录拉取）。
- 宿主机：`python3` 并安装 `dnfile` + `dncil`，用于 IL 静态审计。

## 1. 清点 APK 结构

```sh
unzip -l game.apk | egrep 'lib/armeabi|assets/bin/Data'
unzip -o game.apk 'lib/armeabi-v7a/*' 'assets/*' -d mygame/
```

确认目录形态符合要求：包含 `lib/armeabi-v7a/libmono.so`、`libunity.so`、导出 `ANativeActivity_onCreate` 的 `libmain.so`，以及 `assets/bin/Data/Managed/Assembly-CSharp*.dll`。Unity 4.5–4.7 通常都适用；更早的 Mono 布局可能需要在 `so_util`/`sym_disk` 中微调符号表处理。

通过 `assets/bin/Data/data.unity3d` 元数据或 APK 中 `classes.dex` 的字符串（`UnityPlayer` 原生方法列表）核对 Unity 版本。`unity_main.c` 中的 TouchManager 惰性初始化偏移（`libunity+0x5747f8`）仅针对 Unity 4.7——其他版本请重新核验或移除。

## 2. 首次引导启动

编写最小化的 `game.ini`（仅填包名与 APK 路径），先使用空插件编译并部署：

```sh
make generic && scp build/u4loader DEVICE:/path/to/mygame/u4loader
```

在设备终端运行并捕获 stderr。启动日志会精确告诉你卡在何处：

| 日志特征 | 下一步操作 |
|---|---|
| `*** UNRESOLVED import: "X"` | 在 `bionic_shims.c` / `gl_hooks.c` 中为符号 X 添加 shim |
| `[got-patch]` 行 | 正常现象；信号相关函数正在重绑定 |
| `mono_jit_init_version` 后无输出 | 程序集加载路径问题；检查 `[redirect]` / `[shim] open()` 日志 |
| `[ICALL] takeover` 行 | 引擎已拉起；输入管线就绪 |
| `FIRST nativeRender TRUE` | 渲染已打通——可以开始调优 |

## 3. IL 静态审计（改动玩法行为前必做）

```sh
python3 tools/il_audit.py --scan mygame/assets/bin/Data/Managed/Assembly-CSharp.dll
```

在启用默认优化开关前，先通过审计明确以下问题：

- 哪些类实现了 `OnRenderImage`（这就是 `[fx] disable_components` 的完整特效清单）？
- 哪些代码调用了 `set_targetFrameRate` / `SetQualityLevel`（游戏是否会与加载器抢设置）？
- 每个 `Application.LoadLevel` 调用点之后是否只剩迭代器收尾逻辑？确认无副作用后才保留 `[timing] async_load = 1`。
- 启动流程中是否有等待 `WWW`（网络请求）的协程？若有，开启 `[mono] www_force_done`。

## 4. 输入联调

1. 检查启动日志中的 `[EVDEV]` 行是否识别到手柄名称及双摇杆。
2. 先调通触屏 UI：光标 + A 键点击路径不依赖任何游戏逻辑。可用 `U4_INDBG=1`（观察 `[PAD] click @x,y` 日志）以及注入文件验证：`echo 320 240 > /dev/shm/u4_tap`。
3. 若在 NGUI 界面上点击无反应，多半是游戏特定的碰撞体问题——参考 `examples/xkfyz/plugin_xkfyz.c` 中的扫描逻辑（`on_touch_poll`），并将组件名（`UIEventListener`/`UIButton`/`UIInput`）替换为目标游戏所用的 UI 框架。
4. 行走模式：找出游戏屏幕虚拟摇杆对象名（用 jadx 反编译 DLL 或监控 `GameObject::Find` 调用），实现 `probe_walk_mode`，再通过截图量出 `joy_x/joy_y/joy_r`。

## 5. JNI 表面适配

大多数渠道 SDK 调用均可由通用桩满足。仅当启动日志显示某处桩命中与卡死强相关时（例如登录门控返回了 C# 端无法解析的数据），才在插件中补充 `jni_method_id`/`jni_call` 项。保持插件映射表尽量精简。

## 6. 性能调优

按 [PERFORMANCE-TUNING.md](PERFORMANCE-TUNING.md) 的顺序逐步推进（后处理门控 → 粒子上限 → `fixed_dt` → AOT → SquashFS）。每做完一项改动都要重新实测各场景类型（主菜单 / 室内 / 城镇 / 战斗）——该文档中的 A/B 测试表正是因为多条“想当然”的优化实测无效或负优化才总结出来的。

## 7. 打包发布

- `game.ini` — 保留所有验证过的配置项并加好注释。
- `launch.sh` — 切入游戏目录、设置 `U4_SKIP_ONCREATE=1`、`exec` 启动加载器并将 stderr 重定向至日志文件。
- 可选：`data-aot.sqsh` + 填入对应构建哈希的 `tools/sqsh_pack_verify.sh`。
- 将插件源码放入仓库内 `examples/<game>/plugin_<game>.c` 并执行 `make audit`——若有任何游戏标识符泄漏至 `runtime/`，审计将直接失败。

## 8. 合规检查清单

- 仓库内严禁出现任何游戏二进制、资产、存档或提取的美术资源（`.apk/.dll/.so/.sqsh/.png/...` 均会被 `make audit` 强制拦截）。
- 互操作性标识符（类名、包名、组件名）仅限存在于示例目录的插件与 `game.ini` 中。
- 提示用户自备正版副本，切勿提供任何下载链接。
