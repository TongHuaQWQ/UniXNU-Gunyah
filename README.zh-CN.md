# UniXNU-Gunyah

[English](README.md) | **简体中文**

面向 **UniXNU macOS** 的**高通 Gunyah EL2 全栈硬件虚拟化方案**（已在小米平板 7 / `uke`，SM7675，16 KiB XNU 宿主运行 4 KiB ARM64 Linux 6.12 与满血 Docker 27.3.1 容器实机全绿验证）。纯开源（`BSD-2-Clause-Patent`），不含任何闭源二进制资产。

## 核心组件

1. **L2 · XNU 内核控制面与 2 GiB 伪 CMA（`kext/`、`patches/xnu-12377/`）**：`UkeGunyahService` IOUserClient 与 EL2/RM/SCM 驱动（ABI v2.1：支持 4 vCPU SMP、`MEM_APPEND` 最高 2048 MiB 内存、运行时 `pool=0` 零静态预留、多路硬件 Doorbell 中断注入、零泄漏回收），配合严格白名单 `uke_cma_free_q` 2 GiB 伪 CMA 内核补丁（`gunyah-probe=1 gunyah-cma-mb=2048`）。
2. **L3 · Hypervisor 与 Apple `Virtualization.framework` 兼容层（`hv-compat/`、`vz-compat/`）**：
   - `hv-compat/libGunyahHV.dylib`：提供 Darwin Hypervisor 风格 C API（`hv_vm_create` / `hv_vm_map` / `hv_vcpu_create` / `hv_vcpu_run` / `hv_vm_destroy`）及 Gunyah Proxy-VM 扩展接口（`gh_hv_get_caps` / `gh_hv_set_dtb` / `gh_hv_get_shm` / `gh_hv_ring_doorbell`）。
   - `vz-compat/libGunyahVZ.dylib`：进程内 Apple `Virtualization.framework` Objective-C 转换层（实现 `VZVirtualMachine`、`VZVirtualMachineConfiguration`、`VZLinuxBootLoader`、`VZVirtioBlockDeviceConfiguration`、`VZVirtioNetworkDeviceConfiguration`、`VZVirtioFileSystemDeviceConfiguration`、`VZVirtioConsoleDeviceSerialPortConfiguration`、`VZVirtioSocketDeviceConfiguration`、`VZVirtioSocketDevice`、`VZVirtioSocketConnection`、`VZVirtioSocketListener`、`VZVirtioGraphicsDeviceConfiguration`、`VZVirtioGraphicsScanoutConfiguration`、`VZVirtualMachineDelegate`），绕过 Apple 闭源 `VirtualMachine.xpc` 直接对接 Gunyah EL2。
3. **L4 · 用户态 VMM、`vfkit` 启动器、原生图形窗口、3D Vulkan 直通与 Docker 桥接（`vmm/`、`vz-compat/gunyah-{vfkit,gui}.m`、`vk-passthrough/`）**：`uke-vmm` + 共享 FDT 构建器 `uke_fdt.h`，内置 VirtIO-MMIO v2 `virtio-blk`（`4–8 MiB` `restricted-dma-pool` + 64 KiB DMA 段 / `seg_max=16`，Doorbell SPI 16）、`virtio-net`（64 深度队列、`utun` + `pfctl` NAT + 离线静态主机路由）、`virtio-9p`（9P2000.L 宿主机目录直通 `--share <dir>[:tag]`）、`virtio-vsock`（Device ID 19，Guest CID 3 ↔ Host CID 2 流式套接字，`AF_UNIX` `socketpair` 桥接，64 KiB TX / 256 KiB 套接字缓冲）、`virtio-gpu`（Device ID 16，2D DRM/fbdev 显卡 + `gunyah-gui` 原生 AppKit `NSWindow` 图形启动器）、**`Gunyah-VK`（`vk-passthrough/gunyah-vkd.c` + `libvulkan_gunyah.c`）** 基于 VSOCK 将 Guest Vulkan 直通至宿主 **[TurnipDarwinWSI](https://github.com/TongHuaQWQ/TurnipDarwinWSI)**、`gunyah-vfkit`（链接 `libGunyahVZ.dylib` 的标准 `vfkit` CLI 启动器）、离线 WSL 风格启动器 `uke-linux` 以及 macOS 原生 Docker CLI 桥接 `uke-docker`（安装为 `/usr/local/bin/docker`，自动拉起 VM 与 `dockerd`、自动映射 `/Users/Shared` 挂载路径与 `127.0.0.1` 端口转发）。
4. **L5 · 可复现 Guest 构建配方（`guest/`）**：ARM64 Linux 6.12 配置片段（内建 `CONFIG_DMA_RESTRICTED_POOL=y`、`9P_FS`、`NET_9P_VIRTIO`、`VSOCKETS`、`VIRTIO_VSOCKETS`、`DRM_VIRTIO_GPU`、`DRM_FBDEV_EMULATION`、`FRAMEBUFFER_CONSOLE`、`BPF_SYSCALL`、`CGROUP_BPF`、`SECCOMP_FILTER`、`NFT_COMPAT` 及容器所需的 overlayfs / veth / bridge / netfilter）与持久化 Alpine 根镜像构建脚本。

## 全栈架构

```text
+-----------------------------------------------------------------------------+
| L5 · Guest OS（Alpine Linux 6.12 ARM64，4 KiB 页，持久化 ext4）              |
|      root=/dev/vda rw · 4 核 SMP · Docker 27.3.1 (overlay2 + cgroup2)       |
+-----------------------------------------------------------------------------+
              ^ MMIO Trap + 4 MiB MEM_SHARE DMA + 硬件 Doorbell SPI 16
+-----------------------------------------------------------------------------+
| L4 · 用户态 VMM 与 Apple VZ 转换层                                           |
|      • vmm/uke-vmm + uke-linux（离线 WSL 风格启动器 + Unix Socket 串口）     |
|      • vz-compat/libGunyahVZ.dylib（Obj-C VZVirtualMachine / VZ* 类）        |
+-----------------------------------------------------------------------------+
              ^ 直接调用 C API (hv_vm_*/hv_vcpu_* + gh_hv_*) / IOKit ABI v2.1
+-----------------------------------------------------------------------------+
| L3 · libGunyahHV.dylib（hv-compat/GunyahHV.h, GunyahHV.c）                  |
|      基于 IOKit UkeGunyahService 的 Darwin Hypervisor 风格 C ABI            |
+-----------------------------------------------------------------------------+
              ^ IOConnectCallScalarMethod / IOConnectMapMemory64
+-----------------------------------------------------------------------------+
| L2 · XNU 16 KiB 内核驱动与 2 GiB 伪 CMA（kext/ + patches/）                  |
|      gunyah-probe=1 gunyah-cma-mb=2048 · pool=0 零静态预留                  |
|      严格白名单 uke_cma_free_q：平时先吃满高 2 GiB 物理内存再压缩/Swap        |
+-----------------------------------------------------------------------------+
              ^ HVC Hypercall + Gunyah RM RPC + QTEE SCM HYP_ASSIGN
+-----------------------------------------------------------------------------+
| L1 · 高通 SM7675 Gunyah EL2 Hypervisor 与 Resource Manager 固件              |
+-----------------------------------------------------------------------------+
```

### SM7675 实机固件约束

* **主 RAM 必须为独占 `MEM_LEND`**：实机验证 SM7675 Gunyah RM 在 `VM_START` 阶段硬性拒绝将 `MEM_SHARE` 作为主镜像内存块（返回 `RM_ERROR_NORESOURCE`）。
* **零拷贝 VirtIO DMA（`restricted-dma-pool`）**：另划独立 `MEM_SHARE` 窗口（默认 **`4 MiB`**，2,048 个 SWIOTLB 槽位，碎片化时自动阶梯降级 `4M -> 2M -> 1M -> 256K`）作为 `/reserved-memory`（严禁 `no-map` 且纳入 `/memory` 线性映射），由 Linux `CONFIG_DMA_RESTRICTED_POOL=y` 承接全部 VirtIO 队列与缓冲，彻底消除 `swiotlb buffer is full` 掉包。
* **TX 队列深度**：`virtio-net` 暴露 `UKE_VNET_Q_MAX = 64`（满足 `>= 2 + MAX_SKB_FRAGS = 19`），避免 Linux `NETDEV WATCHDOG` 发送超时。
* **兼容层边界**：零售版 Gunyah 为 Proxy-VM 模型，初始 PC/DTB 由 RM 在 `VM_INIT` 阶段解析 FDT 设定；运行中任意寄存器修改（除 MMIO 读回写 `HV_REG_X0` 外）、动态 `hv_vm_unmap()`、`VZMacOSBootLoader` 及暂停/快照恢复返回 `HV_UNSUPPORTED` / `VZErrorNotSupported`。`libGunyahVZ.dylib` 支持通过 `GUNYAH_VZ_KERNEL` 环境变量透明替换 Gunyah 适配内核以启动标准发行版镜像。

### 3D GPU 硬件加速（`Gunyah-VK`）与 [TurnipDarwinWSI](https://github.com/TongHuaQWQ/TurnipDarwinWSI) 的关系和依赖

`UniXNU-Gunyah` 与 **[TongHuaQWQ/TurnipDarwinWSI](https://github.com/TongHuaQWQ/TurnipDarwinWSI)** 是配套协作仓库：前者负责 Gunyah EL2 虚拟化与 Vulkan-over-VSOCK 传输层，后者负责 macOS / UniXNU 宿主侧的高通 Adreno 原生 Vulkan 1.4 驱动栈，两者组合即可在不扩大 `MEM_SHARE` BAR、不重刷 XNU 内核的前提下，为 Linux Guest 提供真 Adreno 3D 硬件加速：

```text
Linux Guest 应用（vulkaninfo / vk_gpu_smoke / 后续 Zink OpenGL）
  -> Khronos vulkan-loader -> libvulkan_gunyah.so（UniXNU-Gunyah Guest ICD）
  -> AF_VSOCK (CID 2, 端口 5560) -> gunyah-vfkit / gunyah-gui (/tmp/gunyah-vk.sock)
  -> gunyah-vkd（UniXNU-Gunyah macOS 宿主守护进程）
  -> libvulkan_uke_wsi.dylib（TurnipDarwinWSI）-> libvulkan_freedreno_16k.dylib（Mesa Turnip）
  -> 高通 Adreno 732 真机硬件（NativeAdrenoGpuPublished，Vulkan 1.4.354）
```

* **宿主依赖要求（仅启用 `gunyah-vkd` 3D 直通时需要）**：
  1. 需在 macOS / UniXNU 宿主机先构建并安装 **[TurnipDarwinWSI](https://github.com/TongHuaQWQ/TurnipDarwinWSI)**（提供 `/usr/local/lib/libvulkan_uke_wsi.dylib`）。
  2. 宿主机需就位 Mesa Turnip Adreno Vulkan ICD（`/usr/local/lib/libvulkan_freedreno_16k.dylib`，亦可通过环境变量 `GUNYAH_VK_LIB` 指定自定义 ICD 路径）。
  3. 仅使用虚拟机核心功能、Docker、`gunyah-vfkit` 或 `VirtIO-GPU 2D`（`gunyah-gui`）时，**不依赖** `TurnipDarwinWSI`。
* **后续 OpenGL 路线**：在 `TurnipDarwinWSI` 与 `Gunyah-VK` 之上叠加 OpenGL / Zink 后，Linux Guest 可直接复用同一套 VSOCK → Turnip 宿主硬件加速链路。

## 真机与 CI 实证

* **按需 2 GiB 伪 CMA（`exp16k-r19b`，`pool=0`，8 GiB 小米平板 7）**：
  * **macOS 内存利用率与完整性**：开机 Swap 仅 `94.56 MiB`、`vm.memory_pressure=0`；`4.2 GiB` 阶梯压测下 `Pages free` 真实吃干至 `77 MiB`（Active+Inactive 拉满至 `5.38 GiB`，回读 **`VERIFY_AFTER_4200M: ERRS=0`**）；Chrome 连开 16 个重负载标签页（`+2.71 GiB` RSS）前 `+1.65 GiB` **0 压缩 / 0 Swap** 纯物理吃完高 2 GiB CMA，吃满后平滑转入压缩与 Swap。
  * **高压后按需秒起与 100% 归还**：4.2 GiB 压测释放后立刻实测，`1024 MiB` + 4 核 **3 秒**全流程通关（`30` 块），`1536 MiB` + 4 核 **3 秒**通关（`71` 块），`2048 MiB` 探测 **2 秒**动态拿满 **`1,834 MiB`**（窗口利用率 **89.5%**、`fb=0`、`comp=0`），关机后 100% 瞬间归还 macOS。
* **满血 Docker 27.3.1 与 macOS 原生 `docker` CLI**：已在 `24 GiB` APFS 稀疏 ext4 大盘（物理实占仅 `982 MiB`、可用 `20.8 GiB`）上端到端跑通 `overlay2` + `cgroup2` + 原生 `iptables` bridge + 9P `/Users/Shared` 挂载；在 macOS 终端直接执行 `docker run -d -p 18088:8080 ...` 自动拉起 4 核 VM、`dockerd` 与 `127.0.0.1:18088` 端口转发（`LOCALHOST_18088_RESP: UKE_DOCKER_OK`）。
* **4 MiB SHM 与高速 VirtIO**：`64 MiB` `dd conv=fsync` 实测 **`138.8 MB/s`**（`0.461 s`），`SWIOTLB_FULL_COUNT=0`、`TXQ_FAIL_COUNT=0`；离线本机 `utun` 静态路由（`10.0.2.15`）无需 Wi-Fi 即可 `549 ms` 响应。
* **Apple `Virtualization.framework` 转换层、`virtio-vsock`、`gunyah-vfkit`、`virtio-gpu` 2D（`gunyah-gui`）与 `Gunyah-VK` 3D（`TurnipDarwinWSI`）**：
  * `vz_selftest --mem-mb 1024 --cpus 4 --vsock-test`（`5 s`）与 `gunyah-vfkit --cpus 4 --memory 1024 --device virtio-vsock,port=5555,socketURL=...`（`4 s`）均在 SM7675 真机端到端一次全绿通关（`SMP: Total of 4 processors activated`、`4 MiB restricted DMA pool`、Guest `AF_VSOCK` ↔ Host `AF_UNIX` 双向桥接 `VFKIT_UNIX_BRIDGE_ACK:PING_FROM_GUEST`、`finalState=0`，内存 100% 归还）。
  * `gunyah-gui --width 800 --height 600 --mem-mb 1024 --cpus 4 --headless-smoke` 基于 **`8 MiB`** `restricted-dma-pool` 跑通 Linux 6.12 DRM + `virtio_gpudrmfb`（`/dev/dri/card0`、`/dev/fb0`、`44` 次刷屏，PPM 像素回读精确命中 `#2080E0` 65,248 像素 + `#40C060` 77,600 像素 + `fbcon` 文字 `#AAAAAA` 44,846 像素，零 SWIOTLB 告警，内存 100% 归还）。
  * **`Gunyah-VK` 3D 硬件直通（`gunyah-vkd` + `libvulkan_gunyah.so` → `TurnipDarwinWSI`）**：
    * 在 SM7675 真机端到端 **4 秒**全绿通关（`1024 MiB` / 4 核，内存 100% 归还）：Alpine Linux 6.12 内官方 `vulkaninfo --summary` 成功识别 **`Turnip Adreno (TM) 735`（`vendorID=0x5143`、`deviceID=0x43030b00`、`apiVersion=1.4.354`、`heap0=5520 MiB`）**，标准 Vulkan 测试 `vk_gpu_smoke` 在真实 Adreno 732 上完成 `vkCmdClearColorImage` + `vkCmdCopyImageToBuffer` 并位精确回读像素 **`0xff2080e0 (EXACT_ADRENO732_GPU_MATCH!)`**。
    * **完整 3D 光栅化管线与实时旋转立方体（`vk_cube_fb`）**：已补齐 SPIR-V `ShaderModule`、`ImageView`、`RenderPass`、`Framebuffer`、`PipelineLayout`、`GraphicsPipeline`、`PushConstants` 与 `vkCmdDraw`；`gunyah-gui` 默认自动拉起 `gunyah-vkd` 并桥接 `AF_VSOCK` 端口 `5560`。实机验证 `1024×768` 窗口（`384×288` 硬件光栅化 2× 居中刷新至 `/dev/fb0`，`30` 帧耗时 `5.64 s` / `5.3 FPS`、`85` 次刷屏、`corner=0xff121721` vs `center=0xff293c5c`、`3D_CUBE_RENDERED_OK!`）。
* **GitHub Actions CI（`.github/workflows/ci.yml`）**：自动在 Linux 跑全套 ASan/UBSan 单测（`test_virtio_blk`、`test_virtio_net`、`test_virtio_9p`、`test_virtio_vsock`、`test_virtio_gpu`、`test_hv_compat`），并在 `macos-15` 原生编译产出 `libGunyahHV.dylib`、`libGunyahVZ.dylib`、`gunyah-vfkit`、`gunyah-gui`、`gunyah-vkd`、`hv_selftest`、`vz_selftest --validate-only`、`uke-vmm` 构建产物。

## 快速上手

```sh
# 1. 宿主 ASan/UBSan 单测（Linux / macOS）
make test

# 2. 在 macOS ARM64 上原生编译、安装与自测
make macos
sudo make install
sudo ./build/hv_selftest
sudo ./build/vz_selftest --mem-mb 1024 --cpus 4

# 3. 离线可用的 WSL 风格终端启动器
uke-linux                                 # 后台静默起 VM（默认 1024 MiB / 4 核 / 4 MiB SHM）并秒进 Shell
UKE_LINUX_MEM_MB=1536 uke-linux           # 指定 1.5 GiB 内存运行 Docker
uke-linux exec "uname -a"                 # 单条命令直跑
uke-linux attach                          # 直连 Unix Socket 原始串口（Ctrl-] 脱离回 macOS）
uke-linux status                          # 查看后台 VM 状态
uke-linux stop                            # 自动 sync + 只读卸载 + 干净关机（100% 归还内存）

# 4. 原生 macOS 图形窗口 + 自动启用 Adreno 3D Vulkan 直通（需宿主机已装 TurnipDarwinWSI）
sudo gunyah-gui --width 1024 --height 768 # 自动拉起 gunyah-vkd 并桥接 vsock 5560
# 进入 Alpine Linux 窗口后直接运行：
#   vulkaninfo --summary                  # 查看透传的 Turnip Adreno GPU（Vulkan 1.4.354）
#   vk_cube_fb                            # 真实 Adreno 732 硬件渲染的 3D 旋转彩色立方体
```

接入 UniXNU format-2 设备仓请参考 `integration/feeds.example.toml`。

## 开源协议

`BSD-2-Clause-Patent` — 详见 [LICENSE](LICENSE)。
