**简体中文** | [English](en/PERFORMANCE-TUNING.md)

# RK3566 / Panfrost / 1 GB 平台性能调优

以下所有结论均在 Powkiddy X35S（RK3566、4×A55、Mali-G52 Panfrost、640×480、ROCKNIX、glibc 2.40）上通过 `GLSTATS` / `PERF` 计数器逐项控制变量实测得出。基准场景分为四类：主菜单、逍遥谷居室、城镇室外（M0005）、战斗/开场（level 26）。

## 行之有效的优化顺序（每步叠加于前一步之上）

| 步骤 | 改动 | 实测效果 |
|---|---|---|
| 0 | 基线（仅打通输入与渲染） | 主菜单 59；城镇 M0005 ~38.6；level 26 开场 35–41 |
| 1 | 多相机后处理禁用（`[fx] disable_components`，每 ~30 帧扫描所有活跃相机） | 城镇 38.6 → **52+**（+14 FPS） |
| 2 | 粒子上限 `[particles] max=150`（+ 发射速率缩放 + 一次性清理存量积压） | level 26 开场稳定 52–55；雪景/雾效场景不再打满顶点构建 |
| 3 | `[timing] fixed_dt=0.04` | 战斗场景 46.5–47.5 → 48.9–49.8（战斗类场景唯一有效的提升） |
| 4 | 在 `[fx] trim_level` 调用 `malloc_trim(0)` | 开场加载缓冲释放后回收约 40–80 MB 内存；1 GB 设备后续卡顿明显减少 |
| 5 | 开屏视口拉伸 `[video] splash_fix` | 无需分辨率拉锯战即可实现全屏开屏（原理见下文） |
| 6 | AOT 镜像 + SquashFS | 场景切换：多对话城镇 6.2 s → 1.5 s（配合 maptalk 补丁）；Data 挂载为只读 |

## 实测无效或负优化的路线（无新证据前不要重走）

- **修改 `SetQualityLevel` / MSAA**：会导致肉眼可见的画面闪烁；且在该图形栈上切换画质等级会在帧中途重建窗口。下文对应的单项微调开关则安全无副作用。
- **`blendWeights` / `shadowDistance` / `pixelLightCount` / `farClipPlane` / `LODBias`**（对应 `U4_*` 环境变量开关）：在该游戏各场景中逐项实测均无收益。作为 A/B 测试杠杆保留，默认全部关闭。
- **将 `UnityMain` 绑核到单个 A55**：反而饿死了 `UnityWorker` 线程池，对话加载期间帧率从 ~46 骤降至 29 FPS。已回退；况且四颗核心同为 A55。
- **跳过 `copytex`（丢弃 `glCopyTexSubImage2D`）**：破坏了其下游依赖的场景初始化管线（开场帧率从 55 跌至 31 FPS）。瓶颈并不在拷贝本身，而在其消费者。
- **Mesh-cache 顶点属性镜像（缓存属性状态以省去查询）**：Unity 会通过 `eglGetProcAddress` 解析部分 GL 函数，绕过导入表，导致镜像状态过期，进而把 VBO 偏移量误判为客户端指针引发 `SIGSEGV`。`mesh_cache.c` 坚持使用权威的 `glGetVertexAttribiv` 查询。
- **在 Mesh-cache 命中路径上使用 CRC 指纹**：每次查表都强制执行整块数据的软件哈希，在 Cortex-A55 上反而慢于 NEON `memcmp`。而且由于 Unity 会在同一指针上覆写新内容，全字节比对也是唯一**正确**的命中判定方式。

## 开屏全屏修复（为何看起来像“黑科技”）

实测启动时序如下：游戏先读取 `Screen`（此时引擎仍报告 128×128 启动默认尺寸）→ 选择画布 → 调用 `SetResolution` → 再次读取 `Screen` 来排版开屏画面 → 执行绘制。引擎原生窗口尺寸要晚得多才生效，因此排版读取会把开屏画缩到屏幕角落。为此采用两项协同修复：

1. **`Screen.get_width/height` icall 覆盖**：在观测到游戏调用 `SetResolution` 之后、且真实 icall 仍返回启动默认尺寸期间，上报实际面板尺寸（而在 `SetResolution` 之前仍返回原始启动尺寸，以免影响画布选择）。
2. **视口拉伸**：在前约 720 帧内，将窗口表面（FB0）内界子矩形视口拉伸至全屏——包括渲染线程通过 `dlsym("glViewport")` 获取的路径，这正是 `gl_hooks.c` 对 `dlsym` 本身进行包装的原因。

日志特征：`[splash-vp 0.00] 0,0 128x128 -> 0,0,640,480`。

## `fixed_dt` 取值依据

Unity 默认 `fixedDeltaTime=0.02` 即 50 Hz 的 `FixedUpdate` / PhysX 步进。目标游戏是回合制战棋，经 IL 审计确认战斗循环无物理依赖；改为 `0.04` 可将固定步长开销减半。实测 `0.05` 相比 `0.04` 无额外收益。由于游戏自身可能改回该字段，加载器以约 30 帧为周期重新应用；设置 `U4_FIXEDDT_REPORT=1` 可打印实时值以验证生效（`[dt] fixedDeltaTime=0.0400`）。

## 粒子上限机制

仅降低 `maxParticles` 时，已生成的存量粒子仍会活完整个生命周期；仅缩放 `emissionRate` 则无法排空已经饱和的粒子系统。因此本通道三管齐下：钳制上限、按 `max_cap/maxp` 等比缩放发射速率（保持视觉填充时间不变），并执行一次 `Internal_Clear` 清空存量积压。约 5 秒后的校验列表会打印粒子数下降结果（`[ps-verify] systems=N`）。

## 音频

FMOD 输出运行在带显式字节目标的 SDL2 队列之上（`blocks × frames`，钳制在 2–4 个缓冲块之间）——Android `AudioTrack.write` 的阻塞背压语义与 SDL 回调模型格格不入，显式上限可避免延迟失控。OpenSL ES 播放器则经过环形缓冲 shim（每个播放器 512 KiB；实测 4 MiB 环形缓冲在 1 GB 设备上纯粹浪费 BSS 内存，且对欠载率没有任何改善）。

## 数据路径

将 `assets/bin/Data` 放入只读 SquashFS 挂载点（位于私有命名空间内，使用 `tools/sqsh_pack_verify.sh` 做逐字节一致性校验），可在场景切换时避免约 1 GB 的页缓存抖动；AOT 镜像则通过 `dlopen` shim 从可写游戏目录提供（Mono 会在只读挂载点中探测 `<dll>.so`；镜像缺失或损坏时静默降级为 JIT）。
