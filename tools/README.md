**简体中文** | [English](README.en.md)

# tools — 离线移植辅助工具

所有工具对原始游戏文件均为只读操作（除非某工具明确声明会在你自备的游戏副本旁生成**新的**派生文件）。

| 工具 | 用途 |
|---|---|
| `il_audit.py` | 对游戏的 `Assembly-CSharp.dll` 执行只读 .NET IL 审计：列出全部 `OnRenderImage` 实现类、所有画质/帧率/相机 icall 调用点及完整 IL 反汇编，用来回答“加载器该禁用哪些特效、改动某项是否安全”。需要 `dnfile` + `dncil`（`pip install dnfile dncil`）。 |
| `enable_threaded_rendering.py` | 修补游戏的 `mainData` 以开启 Unity 多线程渲染（`gfx-jobs` -> `unity_GfxJobs` 工作线程路径）。请在**你自己提取的副本**上运行并保留备份。 |
| `convert_texture.py` | 使用 `UnityPy` + `etcpak` 重打包设备 GPU 无法高效采样的 UI 纹理（如 RGBA4444 图集）。仅作用于你自备的提取资产。 |
| `sqsh_pack_verify.sh` | 针对 SquashFS 打包的 `assets/bin/Data` 镜像的设备端校验模板：将镜像与松散目录做完整文件列表及逐文件 sha256 比对，确保在替换前只读挂载与松散文件严格一致。使用前请填入你本次构建的预期哈希与文件数。 |
| `audit.sh` | 本仓库的发布防泄漏扫描脚本（`make audit`）。若检出禁止的二进制文件、`runtime/` 中混入游戏标识符或私网主机/个人路径，则直接失败。推送前必须 0 告警通过。 |

游戏特定的补丁工具（AOT 对话查找加速器）位于 `examples/xkfyz/patches/`，详见 [examples/xkfyz/patches/README.md](../examples/xkfyz/patches/README.md)。
