[简体中文](README.md) | **English**

# tools -- offline porting helpers

All tools are read-only with respect to the game's files (except where a
tool explicitly writes a NEW derived file next to the game copy you own).

| Tool | Purpose |
|---|---|
| `il_audit.py` | Read-only .NET IL audit of the game's `Assembly-CSharp.dll`: every OnRenderImage implementor, every quality/framerate/camera icall call site, full-IL dumps. Answers "what should the loader disable, and is flipping X safe?" Needs `dnfile` + `dncil` (`pip install dnfile dncil`). |
| `enable_threaded_rendering.py` | Patches the game's `mainData` to enable Unity's multithreaded rendering (`gfx-jobs` -> `unity_GfxJobs` worker path). Run on YOUR OWN extracted copy before packaging; keep a backup. |
| `convert_texture.py` | Repacks UI textures the device GPU cannot sample efficiently (e.g. RGBA4444 atlases) using UnityPy + etcpak. Operates on your own extracted assets. |
| `sqsh_pack_verify.sh` | Device-side verification template for a SquashFS-packed `assets/bin/Data` image: full file-list + per-file sha256 diff against the loose directory, so a read-only mount is provably identical to the loose files before you swap it in. Fill in the expected hashes/count for your build. |
| `audit.sh` | Publish-leak scan for THIS repository (`make audit`). Fails on forbidden binaries, game identifiers in `runtime/`, private hosts/paths. Must pass with 0 findings before pushing. |

`examples/xkfyz/patches/` carries the game-specific patch tooling
(AOT dialog-lookup accelerator); see [examples/xkfyz/patches/README.en.md](../examples/xkfyz/patches/README.en.md).
