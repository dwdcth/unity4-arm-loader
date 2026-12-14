# unity4-arm-loader -- build entry
#
#   make                = make example-xkfyz (the reference example)
#   make generic        = universal loader, zero game code (build/u4loader)
#   make example-xkfyz  = runtime + examples/xkfyz plugin (build/xkfyz_loader)
#   make test           = host unit tests (run on the build machine)
#   make audit          = publish-leak scan (must pass with 0 findings)
#
# Cross-compilation uses zig cc (-target arm-linux-gnueabihf) against the
# target device's runtime libraries (lib/ = SDL2/GLES2/EGL/zlib/libgcc
# fetched from the device, see docs/PORTING-GUIDE.md).
#
# VIDEO_BACKEND picks which display backends are compiled in (runtime-
# switchable through [display] backend / U4_VIDEO_BACKEND, see
# docs/CONFIG-REFERENCE.md and docs/DMABUF-PROTOCOL.md):
#   make VIDEO_BACKEND=all    = SDL2 + native DMA-BUF/GBM/DRM (default; the
#                               dmabuf code dlopens libgbm.so.1/libdrm.so.2
#                               from the device, no new link-time deps)
#   make VIDEO_BACKEND=sdl2   = conservative legacy build (SDL2 only,
#                               u4_display_dmabuf.c excluded entirely)
#   make VIDEO_BACKEND=dmabuf = pure DMA-BUF video build (zero SDL_INIT_VIDEO
#                               / SDL_GL_* calls; SDL still drives audio)

VIDEO_BACKEND ?= all
ifneq ($(VIDEO_BACKEND),$(filter $(VIDEO_BACKEND),all sdl2 dmabuf))
$(error VIDEO_BACKEND must be one of: all, sdl2, dmabuf)
endif

CC      := zig cc -target arm-linux-gnueabihf
HOSTCC  ?= cc
LIBDIR  ?= lib
BUILD   := build

ifeq ($(VIDEO_BACKEND),all)
BACKEND_DEFS := -DU4_HAVE_SDL2=1 -DU4_HAVE_DMABUF=1
else ifeq ($(VIDEO_BACKEND),sdl2)
BACKEND_DEFS := -DU4_HAVE_SDL2=1 -DU4_HAVE_DMABUF=0
else
BACKEND_DEFS := -DU4_HAVE_SDL2=0 -DU4_HAVE_DMABUF=1
endif

CFLAGS := -O2 -g -fPIC -fno-omit-frame-pointer -rdynamic -D_GNU_SOURCE \
    $(BACKEND_DEFS) \
    -Wno-int-conversion -Wno-incompatible-pointer-types \
    -Wno-implicit-function-declaration -Wno-comment \
    -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable

INCLUDES := -Iruntime/include -Iruntime/core -Iruntime/platform -Iruntime/unity -Iruntime/config
LDLIBS := -L$(LIBDIR) -lSDL2 -lGLESv2 -lGLESv1_CM -lEGL -lz $(LIBDIR)/libgcc_s.so.1 -ldl -lm -lpthread

RUNTIME_SRC := \
    runtime/core/so_util.c \
    runtime/core/sym_disk.c \
    runtime/core/bionic_shims.c \
    runtime/core/pthread_bridge.c \
    runtime/core/stdio_shim.c \
    runtime/core/softfp_shim.c \
    runtime/core/cpuinfo_shim.c \
    runtime/core/u4_paths.c \
    runtime/core/error.c \
    runtime/core/util.c \
    runtime/platform/android_shim.c \
    runtime/platform/egl_shim.c \
    runtime/platform/u4_display_policy.c \
    runtime/platform/opensles_shim.c \
    runtime/platform/fmod_sdl_audio.c \
    runtime/platform/gamepad_evdev.c \
    runtime/platform/touchscreen_evdev.c \
    runtime/platform/pad_frame.c \
    runtime/platform/hud_es2.c \
    runtime/platform/gl_hooks.c \
    runtime/unity/unity_main.c \
    runtime/unity/jni_base.c \
    runtime/unity/mesh_cache.c \
    runtime/unity/collider_cache.c \
    runtime/unity/fx_gate.c \
    runtime/unity/lvltime.c \
    runtime/unity/partsim.c \
    runtime/unity/prewarm_guard.c \
    runtime/config/u4_config.c

# u4_display_dmabuf.c is excluded completely from the sdl2-only build.
ifneq ($(VIDEO_BACKEND),sdl2)
RUNTIME_SRC += runtime/platform/u4_display_dmabuf.c
endif

.PHONY: all generic example-xkfyz test audit clean

all: example-xkfyz

generic: $(BUILD)/u4loader

example-xkfyz: $(BUILD)/xkfyz_loader

$(BUILD)/u4loader: $(RUNTIME_SRC) runtime/plugin_default.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^ $(LDLIBS)
	@echo "BUILD OK -> $$(file $@ | cut -d, -f1-2)"

$(BUILD)/xkfyz_loader: $(RUNTIME_SRC) examples/xkfyz/plugin_xkfyz.c examples/xkfyz/dpad_cam.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) -Iexamples/xkfyz -o $@ $^ $(LDLIBS)
	@echo "BUILD OK -> $$(file $@ | cut -d, -f1-2)"

# ---- host unit tests (no SDL / no ARM asm needed for these units) ----
TESTS := $(BUILD)/config_test $(BUILD)/fx_gate_test $(BUILD)/pad_input_test \
         $(BUILD)/dpad_cam_test \
         $(BUILD)/softfp_classify_test $(BUILD)/lvltime_test $(BUILD)/partsim_test \
         $(BUILD)/cpuinfo_test $(BUILD)/touch_test $(BUILD)/paths_test \
         $(BUILD)/collider_cache_test $(BUILD)/prewarm_guard_test \
         $(BUILD)/display_backend_test

test: $(TESTS)
	./tests/run_tests.sh

$(BUILD)/cpuinfo_test: tests/cpuinfo_test.c runtime/core/cpuinfo_shim.c runtime/config/u4_config.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -Iruntime/core -Iruntime/config -o $@ tests/cpuinfo_test.c runtime/core/cpuinfo_shim.c runtime/config/u4_config.c

$(BUILD)/touch_test: tests/touch_test.c runtime/platform/touchscreen_evdev.c runtime/config/u4_config.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -Iruntime/platform -Iruntime/config -o $@ $^ -lm

$(BUILD)/paths_test: tests/paths_test.c runtime/core/u4_paths.c runtime/config/u4_config.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -Iruntime/core -Iruntime/config -o $@ $^ -lpthread

$(BUILD)/config_test: tests/config_test.c runtime/config/u4_config.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -Iruntime/config -o $@ $^

$(BUILD)/fx_gate_test: tests/fx_gate_test.c runtime/unity/fx_gate.c runtime/config/u4_config.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -Iruntime/unity -Iruntime/config -o $@ $^

$(BUILD)/pad_input_test: tests/pad_input_test.c runtime/platform/pad_frame.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -Iruntime/platform -Iruntime/include -o $@ $^

$(BUILD)/dpad_cam_test: tests/dpad_cam_test.c examples/xkfyz/dpad_cam.c runtime/platform/pad_frame.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -Iexamples/xkfyz -Iruntime/platform -Iruntime/include -o $@ $^ -lm

$(BUILD)/softfp_classify_test: tests/softfp_classify_test.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -o $@ $< runtime/core/softfp_shim.c -lm

$(BUILD)/lvltime_test: tests/lvltime_test.c runtime/unity/lvltime.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -Iruntime/unity -o $@ $^ -lpthread

$(BUILD)/partsim_test: tests/partsim_test.c runtime/unity/partsim.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -Iruntime/unity -o $@ $^

$(BUILD)/collider_cache_test: tests/collider_cache_test.c runtime/config/u4_config.c runtime/core/u4_paths.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -Iruntime/unity -Iruntime/config -Iruntime/core -o $@ $^ -lpthread

$(BUILD)/prewarm_guard_test: tests/prewarm_guard_test.c runtime/config/u4_config.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -Iruntime/unity -Iruntime/config -Iruntime/core -o $@ $^

$(BUILD)/display_backend_test: tests/display_backend_test.c runtime/platform/u4_display_policy.c runtime/config/u4_config.c
	@mkdir -p $(BUILD)
	$(HOSTCC) -D_GNU_SOURCE -O2 -Iruntime/platform -Iruntime/config -o $@ $^

# ---- publish audit ----
audit:
	./tools/audit.sh

clean:
	rm -rf $(BUILD)
