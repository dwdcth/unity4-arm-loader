**简体中文** | [English](README.en.md)

# patches — 可选的 AOT 对话加载加速器

游戏在城镇对话加载阶段会在 `UnityMain` 线程上对 `ClickMapTalkTypeNode` 表执行线性字符串扫描（RK3566 上实测每次进入场景耗时 6.2 秒）。仅对 `Assembly-CSharp.dll` 做 Mono AOT 编译并无改善——因为该扫描循环在 AOT 镜像中仍走解释执行 IL。

## 目录内容

- `maptalk.c` — 用 ARM32 哈希表查找（`xk_lookup`）替代原线性扫描。零 libc 依赖、无除法指令、无静态存储指针；所有读取均采用小端按字节访问。命中时返回对应节点，正常未命中返回 `NULL`，遇到任何异常则返回 `(void*)1`（调用方立即回退到原始循环）。
- `build_maptalk.py` — 基于**你自己**提取的 `Assembly-CSharp.dll` 构建 `maptalk-fast.so`：借助系统汇编器反汇编原方法、织入对 `xk_lookup` 的调用，并使用 `zig cc -target arm-linux-gnueabihf` 编译产物。

## 构建（基于你自备的提取 DLL）

```sh
pip install capstone   # build_maptalk.py 所需的反汇编库
python3 build_maptalk.py /path/to/your/game/assets/bin/Data/Managed/Assembly-CSharp.dll
# -> maptalk-fast.so
```

## 安装

将 `maptalk-fast.so` 复制到游戏目录。在默认 `[mono] aot_extra = 1` 下，加载器的 `dlopen` shim 会将其覆盖提供给镜像内的 `Assembly-CSharp.dll.so`；若镜像损坏，会自动回退至游戏自带的 AOT（或 JIT 降级路径）——最多失去加速效果，绝不会崩溃。

实测效果：对话密集场景切入耗时从 6.2 秒降至 1.5 秒。

## 设备端验证

`tools/sqsh_pack_verify.sh`（填入你本次构建的哈希后）可在私有挂载命名空间内将 `maptalk-fast.so` 绑定挂载覆盖到镜像内的 AOT 文件上，因此只需不带该文件重启即可零风险回滚。

## 法律声明

请**仅在**你合法拥有的游戏副本上运行这些工具。本仓库不附带任何游戏数据，也不提供预编译的 `maptalk-fast.so`。
