# DMA-BUF 帧输出协议（U4DB v1）

加载器（生产者）在 `dmabuf`/`dmabuf-ipc` 显示后端下，把每一帧渲染到 GPU
渲染节点（`/dev/dri/renderD128`）上的 GBM 缓冲，然后以 DMA-BUF 文件描述符的
形式通过 Unix 域套接字发给宿主（消费者，例如 DivKit 指定的全屏窗口或组件）
——全程**零 Wayland / 零 X11 / 零 DRM master**。本文是线上格式的唯一权威
定义；英文版见 [en/DMABUF-PROTOCOL.md](en/DMABUF-PROTOCOL.md)。

## 套接字

- 地址：`AF_UNIX` 路径套接字，由 `[display] dmabuf_socket` 或
  `U4_DMABUF_SOCKET` 指定；加载器是**客户端**，宿主先监听。
- 类型：宿主优先 `SOCK_SEQPACKET`（天然保留消息边界）。加载器按
  `SOCK_SEQPACKET -> SOCK_DGRAM -> SOCK_STREAM` 顺序尝试连接，三种都连不上
  则该后端初始化失败、按回退链落到 `sdl2`。
- 生命周期：宿主关闭连接（EOF）后加载器停止发送并继续渲染（帧丢弃，不再
  尝试重连）；进程退出时套接字由内核回收。

## 帧消息（64 字节定长，小端，自然对齐）

每帧一条消息，通过 `sendmsg()` 携带 `SCM_RIGHTS` 辅助数据：

```c
#define U4_DMABUF_PROTO_VERSION 1
#define U4_DMABUF_FLAG_FENCE_FD 0x1u

typedef struct {
  char     magic[4];       /* "U4DB" */
  uint32_t version;        /* 1 */
  uint32_t width;          /* 帧宽（像素） */
  uint32_t height;         /* 帧高（像素） */
  uint32_t fourcc;         /* DRM fourcc，如 0x34325258 = "XR24" (XRGB8888) */
  uint32_t stride;         /* 行距（字节） */
  uint32_t offset;         /* plane 0 在 dmabuf 内的偏移（当前恒 0） */
  uint32_t modifier_lo;    /* DRM format modifier 低 32 位 */
  uint32_t modifier_hi;    /* 高 32 位；lo=hi=0 表示未知/无效 */
  uint32_t frame_seq;      /* 帧序号，从 0 递增 */
  uint32_t flags;          /* bit0: 第二个 fd 是 native fence */
  uint32_t reserved[5];    /* 填充到 64 字节，必须为 0 */
} u4_dmabuf_frame_msg_t;   /* sizeof == 64 */
```

`SCM_RIGHTS` 中的文件描述符：

| 序号 | 含义 |
| --- | --- |
| 0 | 该帧的 DMA-BUF（GBM BO 导出；消费者可 `mmap`/导入 EGL/V4L2/KMS） |
| 1（可选） | Android native fence 同步 fd，仅当 `flags & U4_DMABUF_FLAG_FENCE_FD` |

## 同步语义

- 驱动支持 `EGL_ANDROID_native_fence_sync` 时：fence fd 在本帧全部 GL
  绘制命令之后插入。**消费者必须先 `read()`/`poll()` 该 fence fd 就绪（或
  导入自己的同步点）再读取像素**；完成后自行关闭。
- 不支持时：加载器在发送前已 `glFinish()`，fd 一到即可安全读取（此时无
  附带 fence fd）。
- 像素格式为预乘无关的直出帧缓冲内容（GL 默认窗口帧缓冲语义，原点在
  左下）。

## 缓冲生命周期与背压

加载器维护 **3 个环形槽位**，每帧推进一次；同一槽位最早也要 3 帧后才复用。
消费者收到 fd 后应尽快处理并在展示完成后 `close()`。协议 v1 没有显式的
"还回"消息——若需要限速，宿主可通过套接字缓冲水位或延迟 `recvmsg` 实现
（`SOCK_SEQPACKET` 满时加载器的 `sendmsg` 返回 `EAGAIN`，帧被丢弃并记录
日志）。

## 版本协商

- `magic != "U4DB"` 或 `version` 不认识的消费者：关闭连接即可。
- `reserved` 必须忽略（向后兼容保留）。
- 新版本只增字段语义，不改变 64 字节定长与 fd 顺序。

## 最小接收端示例（Python）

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
    for fd in fds:            # 展示完成后必须关闭
        os.close(fd)
```

## 硬件自检

`U4_DMABUF_SELFTEST=1`（可选叠加 `U4_DMABUF_SOCKET`）让加载器在引擎启动前
独立验证整条链路：GBM 设备、EGL ES2 上下文、640×480 BO、EGLImage 导入、
FBO 清屏读回校验、dmabuf 导出（`stride >= 640*4`），并向配置的套接字发送
3 帧，最后打印 `[display] DMABUF_SELFTEST PASS` 并以退出码 0 结束。

## 相关配置

| 键 | 环境变量 | 说明 |
| --- | --- | --- |
| `[display] backend = dmabuf` | `U4_VIDEO_BACKEND=dmabuf` | 请求 DMA-BUF 路线（有 socket 走 IPC，否则走 KMSDRM） |
| `[display] dmabuf_socket` | `U4_DMABUF_SOCKET` | IPC 套接字路径（`backend=auto` 时设置即优先 IPC） |
| `[display] drm_device` | `U4_DRM_DEVICE` | 渲染节点覆盖（默认 `/dev/dri/renderD128`） |
| `U4_RES` | — | 环形缓冲尺寸覆盖（默认取面板 preferred mode，再默认 640×480） |
