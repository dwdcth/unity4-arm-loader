# DMA-BUF Frame Output Protocol (U4DB v1)

Under the `dmabuf` / `dmabuf-ipc` display backend the loader (producer)
renders every frame into a GBM buffer on the GPU render node
(`/dev/dri/renderD128`) and ships it to the host (consumer — e.g. a DivKit
fullscreen window or component) as a DMA-BUF file descriptor over a Unix
domain socket — with **zero Wayland / zero X11 / zero DRM master**. This
document is the authoritative wire format; the Chinese original lives at
[../DMABUF-PROTOCOL.md](../DMABUF-PROTOCOL.md).

## Socket

- Address: `AF_UNIX` path socket named by `[display] dmabuf_socket` or
  `U4_DMABUF_SOCKET`; the loader is the **client**, the host listens first.
- Type: hosts should use `SOCK_SEQPACKET` (natural message framing). The
  loader tries `SOCK_SEQPACKET -> SOCK_DGRAM -> SOCK_STREAM` in that order;
  when none connect, the backend fails its initialization and the fallback
  chain lands on `sdl2`.
- Lifetime: after the host closes the connection (EOF) the loader stops
  sending and keeps rendering (frames dropped, no reconnect attempts).

## Frame message (fixed 64 bytes, little-endian, naturally aligned)

One message per frame, delivered via `sendmsg()` with `SCM_RIGHTS`:

```c
#define U4_DMABUF_PROTO_VERSION 1
#define U4_DMABUF_FLAG_FENCE_FD 0x1u

typedef struct {
  char     magic[4];       /* "U4DB" */
  uint32_t version;        /* 1 */
  uint32_t width;          /* frame width in pixels */
  uint32_t height;         /* frame height in pixels */
  uint32_t fourcc;         /* DRM fourcc, e.g. 0x34325258 = "XR24" (XRGB8888) */
  uint32_t stride;         /* bytes per row */
  uint32_t offset;         /* plane 0 offset inside the dmabuf (always 0 now) */
  uint32_t modifier_lo;    /* DRM format modifier, low 32 bits */
  uint32_t modifier_hi;    /* high 32 bits; lo=hi=0 = unknown/invalid */
  uint32_t frame_seq;      /* frame counter, increments from 0 */
  uint32_t flags;          /* bit0: a second fd (native fence) is attached */
  uint32_t reserved[5];    /* pads to 64 bytes, must be 0 */
} u4_dmabuf_frame_msg_t;   /* sizeof == 64 */
```

File descriptors in the `SCM_RIGHTS` cmsg:

| index | meaning |
| --- | --- |
| 0 | the frame's DMA-BUF (exported GBM BO; `mmap` it or import into EGL/V4L2/KMS) |
| 1 (optional) | Android native fence sync fd, only when `flags & U4_DMABUF_FLAG_FENCE_FD` |

## Synchronization

- When the driver supports `EGL_ANDROID_native_fence_sync`: the fence fd is
  inserted after all GL drawing for the frame. **The consumer must wait for
  the fence fd to signal (or import it into its own sync point) before
  reading pixels**, then close it.
- Otherwise the loader already `glFinish()`ed before sending — the dmabuf is
  safe to read as soon as it arrives (no fence fd is attached).
- Pixel data is the plain window-framebuffer contents (default GL window
  semantics, origin at the bottom-left).

## Buffer lifetime and backpressure

The loader keeps a **3-slot ring** advanced once per frame, so a slot is not
reused for at least 3 frames. Consumers should process promptly and
`close()` the fds when done presenting. v1 has no explicit "return"
message — hosts that need throttling can delay `recvmsg` or watch the
socket buffer level (when the `SOCK_SEQPACKET` queue is full the loader's
`sendmsg` fails with `EAGAIN`; that frame is dropped and logged).

## Versioning

- A consumer that sees `magic != "U4DB"` or an unknown `version` may simply
  close the connection.
- Ignore `reserved` (kept for forward compatibility).
- Future versions only add field semantics; the 64-byte size and the fd
  order never change.

## Minimal receiver (Python)

```python
import array, os, socket, struct

PATH = "/tmp/u4_divkit_test.sock"
if os.path.exists(PATH):
    os.unlink(PATH)
srv = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
srv.bind(PATH)
srv.listen(1)
conn, _ = srv.accept()

while True:
    data, ancdata, _flags, _addr = conn.recvmsg(64, socket.CMSG_SPACE(2 * 4))
    if not data:
        break
    magic, ver, w, h, fourcc, stride, off, mlo, mhi, seq, flags = struct.unpack(
        "<4s10I", data[:44])
    fds = []
    for lvl, typ, dat in ancdata:
        if lvl == socket.SOL_SOCKET and typ == socket.SCM_RIGHTS:
            fds += list(array.array("i", dat[:len(dat) - len(dat) % 4]))
    extra = f" fence_fd={fds[1]}" if len(fds) > 1 else ""
    print(f"frame {seq}: {w}x{h} fourcc={fourcc:#x} stride={stride} "
          f"dmabuf_fd={fds[0]}{extra}")
    for fd in fds:            # close after presenting
        os.close(fd)
```

## Hardware self-test

`U4_DMABUF_SELFTEST=1` (optionally combined with `U4_DMABUF_SOCKET`) makes
the loader validate the whole chain standalone, before the engine starts:
GBM device, EGL ES2 context, a 640x480 BO, EGLImage import, FBO
clear-and-readback verification, dmabuf export (`stride >= 640*4`), plus 3
frames sent to the configured socket. It prints
`[display] DMABUF_SELFTEST PASS` and exits with status 0.

## Related configuration

| key | env var | meaning |
| --- | --- | --- |
| `[display] backend = dmabuf` | `U4_VIDEO_BACKEND=dmabuf` | request the DMA-BUF route (IPC when a socket is set, KMSDRM otherwise) |
| `[display] dmabuf_socket` | `U4_DMABUF_SOCKET` | IPC socket path (with `backend=auto`, setting this prioritizes IPC) |
| `[display] drm_device` | `U4_DRM_DEVICE` | render-node override (default `/dev/dri/renderD128`) |
| `U4_RES` | — | ring size override (default: panel preferred mode, then 640x480) |
