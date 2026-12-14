# Third-Party Notices

> **中文说明**：本文件包含第三方头文件与工具依赖的开源许可声明，法律正文以英文为准。`runtime/include/` 中仅包含用于交叉编译的公开头文件（SDL2、Khronos GLES2/KHR、zlib），不包含目标机运行时库本身；`tools/` 中的 Python 工具依赖（`dnfile`、`dncil`、`UnityPy`、`etcpak`）由用户按需自行安装。

`runtime/include/` ships a minimal set of cross-compilation headers so the
loader can be built with `zig cc -target arm-linux-gnueabihf` against the
target device's runtime libraries, without requiring a full sysroot. Their
origins and licenses:

| Directory / file | Project | License | Notes |
|---|---|---|---|
| `include/SDL2/` | Simple DirectMedia Layer 2 (SDL2), https://www.libsdl.org/ | zlib license | Public API headers (SDL 2.32.x release) used to compile against the device's `libSDL2.so`. Only headers are distributed; the SDL2 library itself is NOT part of this project. |
| `include/GLES2/`, `include/KHR/` | Khronos OpenGL ES Registry / EGL Registry, https://www.khronos.org/registry/ | MIT (Khronos specification headers) | `gl2.h`, `gl2platform.h`, `khrplatform.h` — API constants/types needed for the GLES2 hooks. |
| `include/zlib.h`, `include/zconf.h` | zlib, https://zlib.net/ | zlib license | Headers for linking the Bionic-side zlib imports to the device `libz.so`. |
| `loader lib/` runtime libraries | SDL2, Mesa (libEGL/libGLESv2/libGLESv1_CM), zlib, libgcc |各自的 upstream licenses | NOT distributed in this repository — fetched from the target device (`/usr/lib32`) by the porter. See docs/PORTING-GUIDE.md. |

Python tooling (`tools/`) declares its dependencies inline:
- `il_audit.py` uses `dnfile` + `dncil` (MIT license) for read-only .NET IL
  inspection of the user's own game DLLs.
- `convert_texture.py` optionally uses `UnityPy` / `etcpak` for texture
  repacking of the user's own game assets.

The `maptalk.c` dialog-lookup accelerator in `examples/xkfyz/patches/` is
original code (public-domain-style hash table, no third-party code).
