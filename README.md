# 机械革命 无界 14（Ryzen 7 7840HS / Radeon 780M）— macOS Tahoe 26.7.3 全栈开源驱动与适配

<p align="center">
  <strong>简体中文</strong> | <a href="README_EN.md">English</a>
</p>

[![macOS](https://img.shields.io/badge/macOS-Tahoe%2026.7.3%20(x86__64)-black?logo=apple)](https://www.apple.com/macos/)
[![NativeMetal](https://img.shields.io/badge/PhxNativeMetal-Zero%20Vulkan%20%7C%20GB7%2031%2C304%20(%2B26.3%25)-ED1C24?logo=amd)](https://browser.geekbench.com/v7/gpu/538940)
[![VCN](https://img.shields.io/badge/VCN%204.0.2-H.264%20%7C%20HEVC%20%7C%20VP9%20%7C%20%E7%B3%BB%E7%BB%9F%E7%BA%A7%20AV1-2ea44f)](#3-vcn-402-全格式硬件编解码含系统级原生-av1)
[![S0i3](https://img.shields.io/badge/%E7%9C%9F%E7%A1%AC%E4%BB%B6%20S0i3-0.34%E2%80%930.42%20W%20(99.95%25)-0969da)](#4-真硬件-s0i3-深度睡眠与运行期低功耗)
[![SSV](https://img.shields.io/badge/%E7%B3%BB%E7%BB%9F%E5%8D%B7-%E9%9B%B6%20SSV%20%E6%94%B9%E5%8A%A8-brightgreen)](#架构边界与绝对红线)
[![License](https://img.shields.io/badge/License-MIT%20%2F%20BSD%20%2F%20PolyForm--NC%201.0-blue)](LICENSE)

本仓库基于 [`luuumi-dev/nullarc`](https://github.com/luuumi-dev/nullarc)、[`QiRanChenk/nullarc`](https://github.com/QiRanChenk/nullarc) 与 [`nullmoth/nvidia-macos-driver`](https://github.com/nullmoth/nvidia-macos-driver)，仅保留并完整开源 **机械革命 无界 14（Ryzen 7 7840HS / Radeon 780M `1002:15bf`、BIOS 默认 512 MiB UMA、内屏 `2880×1800 @ 120Hz`）** 在 **macOS Tahoe 26.7.3 (`25G342`, `x86_64`)** 上的纯 macOS 驱动源码、脱敏 OpenCore 配置、定制 ACPI SSDT、已签名产物与配套应用，全程 **零修改 macOS 密封系统卷（SSV）**。

---

## 核心实测成果一览

| 模块 | 现役核心组件 / 版本 | 实机验收结果（无界 14 · macOS Tahoe `26.7.3`） |
|---|---|---|
| **自研原生 Metal 3 驱动 (`PhxNativeMetal` M0–M9E，零 Vulkan)** | `native-metal/` + 预编译已签名 `scripts/macos/build-out/native-metal/NVMTLDriver.bundle`（直出 AMD GFX11.0.3 PM4 + `air-to-nir` + 静态 Mesa ACO/NIR，**零 Vulkan / 零 RADV / 零 LLVM 链接**）+ `switch_metal_driver.sh` A/B 无损秒切 | **Geekbench 7.1.0 Metal `11/11` 全通 — `31,304` 分**（[在线成绩](https://browser.geekbench.com/v7/gpu/538940)，**反超原厂 RADV `24,780` 达 `+26.3%`**）；**全接管 `WindowServer`**（16/16 真实系统图标像素达标）；**Metal 3 高级特性全通**（M9A ICB / M9B Sparse 64 KiB PRT / M9C GPU Tessellation / M9D 原生 Mesh & Object Shaders / M9E RDNA 3 硬件光追 `bvh64_intersect_ray_amd`）；**Blender 4.5 EEVEE Next**、**CoreImage / Photo Booth `.cikernel`**（补齐 `air.stitching_info` / `bitCodeHash` / `MTLTextureUsageUnknown`，修复 Issue #1）、**ToDesk 远程硬解渲染**（对齐 Apple `_MTLCommandBuffer` 回调完成时序）与 **OpenGL-over-Metal** 全通 |
| **原厂 RADV 兼容基线（随时秒切回退）** | `PhxBringup` **Build 70** + `PhxAccel` + `NVMTLDriver.new`（GFX 环内 VM flush + `PFP_SYNC_ME` + 无锁等待 + 按队列隔离 VMID 回收根治多客户端远程接入卡死、SPIR-V 全局屏障修复、上游 perf pack `PR #67/#68/#73/#74/#75 P2`：RADV 去弱绑定、LLVM `air.static_init` DCE、Compute PSO 缓存、IH v6.0 硬件 MSI、S0i3 醒后 GFXHUB/双队列 `RELEASE_MEM` 活检与多波次 Hang 自愈） | `2880×1800 @ 120Hz` 桌面 **`114.4 FPS`**；Geekbench 7.1.0 Metal `24,780`（[在线成绩](https://browser.geekbench.com/v7/gpu/532221)）；24 进程并发 VMID 抖动 + 全格式 VCN 编解码零卡死零 Fault；RADV 冷启 `dlopen` `210.5 ms → 2.13 ms`（快 99×）；硬件 MSI 命中 **`99.98%`**；系统设置「显示器」`1.27s` 秒进；4K HEIC 缩略图提速 `6–7.5×` |
| **四屏 4K@60Hz HiDPI 与硬件零拷贝送显** | `PhxAccel.kext`（4 头 `DCN_VM_CONTEXT15` 硬件零拷贝 + 离主线程 VSYNC 锁存异步翻页 + `DSCL0` 硬件缩放 HiDPI + `120/60Hz` 切换 + `brightness-probe` 1:1 亮度滑块同步 + 熄屏/亮屏零闪屏）+ `dmubboot` / `ddcbb` / `local.hdmid` | 内屏 `2880×1800@120Hz` + HDMI 2.0 + 双 USB-C DP 全通 **4K@60Hz Retina HiDPI**；零拷贝翻页耗时 **`1–6 µs/帧`**（对比 CPU SSE `766 µs` 快 **128–766×**），`zc_faults=0`；背光滑块 1:1 满亮度同步（`0xc000fa00`）；自动熄屏/亮屏与 `l10r` 切换零黑屏闪烁、零拖影 |
| **VCN 4.0.2 全格式硬编解码（含完整固件/拉起脚本与系统级 AV1）** | `hardware-profile/linux-firmware-wujie14/vcn_4_0_2.bin` + `scripts/macos/runtime/vcnup/` + **`scripts/macos/install_vcn.sh`** 一键部署 + `PhxVADriver.bundle` / `AMDRadeonVADriver2.bundle` / `PhxAV1VideoDecoder.bundle` + `PhxAV1Decoder.appex` + `phx_av1` CLI | **一键补齐固件、拉起守护 `local.vcnboot` 与三套 VideoToolbox 插件**；**H.264** 1080p/4K 硬编硬解（含自定义 4×4/8×8 缩放矩阵 `.MOV` **120/120 帧比特级无损**）；**HEVC 8-bit & 10-bit P010** 硬编硬解（1080p `90–103 fps` / 4K `52.5 fps`）；**VP9 8-bit & 10-bit** MD5 精确（`309 / 227 fps`）；**AV1 8-bit & 10-bit** 官方 AOM **59/59 帧 MD5 精确** + **Safari / Chrome / QuickTime / AVFoundation 原生 `'av01'` 硬解** |
| **真硬件 S0i3 深度睡眠（单屏 & 三屏）** | `PhxS0ix.kext` **v21.5.0** + `SSDT-DEEPIDLE.aml` + `PhxBringup` **Build 70** + `local.phxs0ixd` + `edp-on.sh`（唤醒健康快照） | 纯电池合盖 **`0.34–0.42 W`**（真硬件 S0i3 占比 **`99.945%`**）；三屏真 S0i3 连续 **`141.84 s`**（`WakeTime 0.54–0.74 s`）；醒后无条件 `RELEASE_MEM` 队列活检 + GFXHUB TLB/CP_DEBUG 恢复防停帧；纯黑幕布单次揭幕零闪屏；纯 ACPI `PM1_EN` 拦截后台 RTC DarkWake（不碰 HPET IRQ 8）；根治插电 `0xAC` 硬锁死；醒后约 `8 s` 单信道自动重连 Wi-Fi |
| **Zen 4 功耗管理、CPPC 与电池冷启防锁频** | `PhxS0ix.kext` **v21.5.0**（电池自适应 C2/CC6、插电原生 C1、`+2.5s` 电池 RSMU ALIB、AX200 ASPM L1.2）+ `PhxCPPC.kext` **1.0.3** + `GFXOFF/CG` + `local.phxcppcd` | 彻底根治不插电冷启动锁死 `400/545 MHz` PROCHOT/EDC 故障（`phxboot` `54–69s → 8s`，`throttler=0x0`，单核提速 **36×**）；纯电池整包待机下探 **`3.68–4.03 W`**；Geekbench 7 CPU 单核 **`2069`** / 多核 **`10027`** |
| **原生 Wi-Fi / 隔空投送 / 个人热点 / 音频 / 外设** | `ForbiddenItlwm 0.7.0-beta.4` + `BTLEAdvFixup 0.9.13` + `BlueToolFixup` + `SimpleHDA` + SN6140 `AppleALC` + `XHCILagFix.kext` + `WujieBar.app` | 原生 `en0` + `awdl0` AirDrop 与 iPhone 个人热点直连（推荐 `beta.4` + `0.9.13`，修复 `beta.2` Intel LAR / 过期队列导致的 Wi-Fi 掉线，`bluetoothd` 零崩溃）；扬声器/麦克风 48 kHz 正常；`XHCILagFix` Ring 0 路由将 1K 回报率无线鼠标延迟降低 **1000–4000×**；自带原生菜单栏控制中心 `WujieBar.app` |

---

## 实机硬件与系统配置

| 项目 | 规格详情 |
|---|---|
| **机型** | 机械革命 无界 14（MECHREVO WUJIE 14） |
| **CPU / 核显** | AMD Ryzen 7 7840HS（Zen 4 / Phoenix，8 核 16 线程）· AMD Radeon 780M（`1002:15bf`, rev `0xc7`, subsys `1e50:8018`, 12 CU） |
| **内存 / BIOS UMA** | 16 GiB LPDDR5-6400 · **原厂默认 512 MiB BIOS UMA**（无需改 BIOS 显存大小） |
| **内屏** | 14 英寸 eDP `2880×1800 @ 120.00 Hz`（`3040×1889` OTG0 时序，支持 `60/120 Hz` 与 `DSCL0` 硬件缩放 HiDPI） |
| **四路显示拓扑** | Head 0 `eDP` · Head 1 `HDMI 2.0`（`HPD1 0x53dc`）· Head 2 `USB-C DP #1`（`HPD2 0x53e4`）· Head 3 `USB-C DP #2`（`HPD3 0x53ec`） |
| **无线 / 蓝牙 / 声卡** | Intel AX200（`8086:2723` / `8087:0029`）· Senary SN6140（`0x14F11F87`, `layout-id=21`） |
| **触控板** | I2C HID `PNP0C50:00 093A:0255`（挂载在 `AMDI0010:00`） |
| **系统环境** | macOS Tahoe `26.7.3`（`25G342`, `x86_64`），OpenCore 独立驻留专用 ESP 分区，**零 SSV 系统卷改动** |

---

## 四大核心工程突破详解

### 1. 自研原生 Metal 3 驱动 `PhxNativeMetal`（M0–M9E，零 Vulkan，GB7 `31,304` 分）与 512 MiB UMA 底座
- **独立零 Vulkan/RADV/LLVM 驱动栈**（[native-metal/](native-metal/)，预编译已签名产物见 [scripts/macos/build-out/native-metal/NVMTLDriver.bundle](scripts/macos/build-out/native-metal/NVMTLDriver.bundle)）：基于 `air-to-nir` + 静态链接 Mesa NIR/ACO/Addrlib 直接为 Radeon 780M（GFX11.0.3）生成硬件 ISA 与 PM4 命令包，**彻底摆脱 Vulkan Loader、Mesa RADV、SPIR-V 翻译层与 `libLLVM.dylib`**。实测 Geekbench 7.1.0 Metal **`31,304` 分**（反超原厂 RADV `+26.3%`），完整覆盖 `WindowServer` 系统桌面与图标、剪映、Photoshop、**Blender 4.5 EEVEE Next**、**CoreImage / Photo Booth `.cikernel`**（Issue #1：`air.stitching_info` + `bitCodeHash` + `MTLTextureUsageUnknown`）、**ToDesk 远程硬解渲染**（对齐 Apple `_MTLCommandBuffer` 回调时序）、**OpenGL-over-Metal**（百度网盘 / Electron），并打通 **Metal 3 全部高级特性（M9A ICB / M9B 64 KiB PRT Sparse Textures / M9C GPU Tessellation / M9D 原生 Mesh & Object Shaders / M9E RDNA 3 硬件光追 `bvh64_intersect_ray_amd`）**，内置预编译 `MTLB` 内核零 `metalfe` 磁盘写，完美兼容强 Seatbelt 沙盒。
- **512 MiB UMA 适配与非连续 4K GPUVM 页表池**（[PhxBringup_wujie14.cpp](scripts/macmini/PhxBringup_wujie14.cpp) Build 70）：将 PSP / TMR / SMU 遥测表全部避让至 `2880×1800` GOP 帧缓冲之外；移除 64 KiB 连续物理内存限制，扩展至 4,096 张非连续 4K 页表（约 `8 GiB` VA）并支持空页表自动回收（`kVisTotal=2048 MiB`、`kGttCap=4096 MiB`）；GFX 队列 `gq[1]` 完整实现 Linux 级环内 VM 刷新（`pipeline_sync` + `WRITE_DATA(PFP|WR_CONFIRM)` + `WAIT_REG_MEM(PFP, ENG0)` + `PACKET3_PFP_SYNC_ME` + `ACQUIRE_MEM`，`debug.phx_gfx_ringflush=7`），提交与 VMID 回收改为释放 `gpuLock` 后按队列独立等待（`HwVmid::lastSeq[3]`），彻底消除 15+ 客户端并发 / ToDesk 远程接入时的 GFX 队列锁死与 `WindowServer` 40 秒 watchdog 雪崩；同时包含 OSSSYS IH v6.0 硬件 PCI MSI 围栏中断（`99.98%` 命中）+ 内核 IH 溢出自愈 + 循环脉冲 `SQ_CMD` 多波次 GPU Hang 软恢复 + 只读宿主页 `kIODirectionOut` 零拷贝（`kPteSysRoFlags`）+ S0i3 醒后 `gcS0i3RestoreIfReset()` GFXHUB 恢复与双队列 `RELEASE_MEM` 活检（`debug.phx_wake_fence_ok`）。
- **SPIR-V 无 LDS 全局内存屏障修复**（[nvmtl_vk_wujie14.c](scripts/macmini/nvmtl_vk_wujie14.c)）：定位到 `libnvmtl_translate.dylib` 对包装函数调用的 `@air.wg.barrier(i32 %0, i32 1)`（如 Geekbench 7 ORB 的 `sort_keypoints`、`face_descriptors`、`find_min_and_max`）一律降级为仅同步 LDS 的 `OpControlBarrier(..., 0x108)`，导致 RADV/ACO 在 RDNA3 上漏发 `s_waitcnt_vscnt(0)` / `vmcnt(0)` 而产生跨 wave 数据竞态。新增 `nvmtl_spirv_fix_wg_dev_barrier()` 仅为「无 `Workgroup` (LDS) 变量 + 含可写 SSBO」的计算着色器分配全新 SPIR-V ID 补齐 `UniformMemory (0x40)`（对含 LDS 的 GEMM/卷积着色器零触碰零开销），直接把 Geekbench 7.1.0 Metal 从 `10/11 (8,663)` 拉升至 **`11/11 (24,780)`**。
- **进程内 Compute PSO 复用、上游性能包与多平面视频宿主页 DMA**（[NVMTLDevice_wujie14.m](scripts/macmini/NVMTLDevice_wujie14.m)、[NVMTLLibraryLoad_wujie14.m](scripts/macmini/NVMTLLibraryLoad_wujie14.m)、[NVMTLObjects_wujie14.m](scripts/macmini/NVMTLObjects_wujie14.m)、[strip_radv_flat_binds.py](scripts/macos/strip_radv_flat_binds.py)）：新增有界 Compute PSO 缓存（`countLimit=96`）、SHA-256 二进制函数常量备忘、设备共享 `VkPipelineCache`、NV12/P010 多平面 `IOSurface` 按平面页导入与只读 `CoreAnimation` 宿主页 `mach_vm_read_overwrite` 防护；并合入上游 `luuumi-dev/nullarc` 性能包（`PR #67/#68/#73/#74/#75 P2`）：纯 Python 剥离 `libvulkan_radeon.dylib` 内 `6,601` 条 `flat-namespace` 弱绑定（`bind_size 292,776 → 712 B`，冷启 `dlopen` **`210.5 ms → 2.13 ms`，快 99×**）、进程内 `libLLVM.dylib` 对 `air.static_init` 函数常量预特化并 DCE（熔断开关 `NVMTL_NO_FC_DCE=1`）、修复不可变 `__NSCFString` 上 `nvmtl_air_state` / `visible-link` 缓存失效、集显 UMA 默认关闭 `res2` LRU 迁移抖动并将 VRAM headroom 归零、以及异步命令缓冲内 `IOSurface` 宿主页上传（`nvmtl_vk_cmd_image_host_upload()`）。将 4K HEIC 缩略图提速 `6–7.5×`，系统设置「显示器」进页从 `~14–30s` 降至 **`1.27s`**。

### 2. 四屏 4K@60Hz HiDPI、DCN 3.1.4 硬件零拷贝与零闪屏唤醒
- `PhxAccel.kext`（[phxfb_wujie14.cpp](scripts/macmini/phxfb_wujie14.cpp)、[phxagdc_wujie14.cpp](scripts/macmini/phxagdc_wujie14.cpp)、[nvrm_accel_wujie14.cpp](scripts/macmini/nvrm_accel_wujie14.cpp)）实现了 4 头 `DCN_VM_CONTEXT15` 硬件零拷贝直扫零散 `IOSurface` 内存页（`1–6 µs/帧`）、离主线程 VSYNC 锁存异步翻页（`gIopAsyncFlipVblSeq`）、`DSCL0` 硬件缩放 HiDPI（`1280×800 / 1440×900 / 1680×1050 / 1920×1200`）、S0i3 四寄存器 BLON 防预闪门控，以及基于 `EARLIEST_INUSE` 的零闪屏亮屏同步（`+7 ms` 硬件锁存）。

### 3. VCN 4.0.2 全格式硬件编解码（含完整固件、开机拉起与系统级原生 AV1）
- **完整开箱即用套件（已补齐全部 VCN 组件）**：
  - 官方微码：[hardware-profile/linux-firmware-wujie14/vcn_4_0_2.bin](hardware-profile/linux-firmware-wujie14/vcn_4_0_2.bin)（`SHA-256` 校验见 `SHA256SUMS.txt`）
  - VCN 4.0.2 拉起与开机自启守护：[scripts/macos/runtime/vcnup/](scripts/macos/runtime/vcnup/)（含 `vcn_up.sh`、`vcn_phx_gen.py`、`vcnboot.sh`、`vcnwake.sh`、`local.vcnboot.plist`、`vcn/vcn0_{area,ram}.bin` 与 `diag/*`）
  - 一键安装与回滚脚本：**[scripts/macos/install_vcn.sh](scripts/macos/install_vcn.sh)**（自动部署微码、`/Users/Shared/gpu/vcnup/`、三套 VideoToolbox 插件与 `local.vcnboot` 守护，并当场拉起 VCN 4.0.2）
- 全套纯 C VCN 4.0.2 VideoToolbox 驱动源码位于 [scripts/macmini/phxva/](scripts/macmini/phxva/)，已签名产物位于 [scripts/macos/build-out/phxva/](scripts/macos/build-out/phxva/)，部署于 `/System/Volumes/Data` 可写 firmlink 路径 `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/`（落入 Safari `com.apple.WebKit.GPUProcess.sb` 沙盒白名单，**零修改 SSV**）：
  - **`PhxVADriver.bundle` / `AMDRadeonVADriver2.bundle`**：支持 H.264（含自定义 4×4/8×8 缩放矩阵 Zigzag→Raster 修复）、HEVC 8-bit & 10-bit P010 硬解硬编、VP9 8-bit & 10-bit 硬解与多路并发 `stream_handle` 隔离。
  - **系统级原生 `'av01'` 硬件解码突破**：纯 C 实现原生 `VTVideoDecoder` 插件 `PhxAV1VideoDecoder.bundle`（[phx_av1_vt_decoder.c](scripts/macmini/phxva/phx_av1_vt_decoder.c)，支持 8-bit NV12、10-bit P010 与 HDR CICP 元数据透传），由 `NVMTLDriver.bundle`（含自研 `PhxNativeMetal` 与原厂 RADV 双版本）在各媒体/浏览器进程内自动以 `VTRating=1000` 注册（跳过 `WindowServer`，严格校验 4 级父目录属主为 `root`），配合 `PhxAccel.kext` 可热开关的 `debug.phx_av1_cap`（`IOAVDAV1DecodeCapabilities`，启动开关 `-phx_no_av1_cap`）与 `phxcppcd.sh` 联动，实现 **Safari (`WKWebView` / `com.apple.WebKit.GPU`)、Google Chrome（默认开启 GPU 沙盒）、QuickTime / AVFoundation 及裸 CLI 首调全自动 VCN 4.0.2 硬解**（AOM 官方一致性 **59/59 帧 MD5 精确**）。

### 4. 真硬件 S0i3 深度睡眠与运行期低功耗
- `PhxS0ix.kext` **v21.5.0**（[PhxS0ix.cpp](scripts/macmini/phxs0ix/PhxS0ix.cpp)）+ `SSDT-DEEPIDLE.aml`：
  - 基于 AMD PMC `OS_HINT` + CC6 进入真硬件 S0i3（纯电池合盖 `0.34–0.42 W`，三屏连续 `141.84 s`），仅清 ACPI `PM1_EN.RTC_EN` 拦截后台 RTC DarkWake（绝不触碰归属 HPET 的 IOAPIC IRQ 8）。
  - 通过 `debug.phxs0ix_trace_awake=0`（消除唤醒期多核并发访问 Bank 0 CMOS `0x70/0x71` 与 `AppleRTC` 竞态）、`dc_dirty` 门控（插电冷启/休眠完整保留 BIOS 原生 `msg=0x49` 状态，电池冷启 `+2.5 s` 自动下发 `28 W / 0x12 DC` 防止锁死 `400/545 MHz`）与 `ctl/idle-cstate=auto`（插电原生 C1、电池自适应 C2/CC6 保持 `3.68–4.03 W` 待机），根治插电 S0i3 唤醒 `0xAC` 硬锁死问题。

---

## 仓库目录结构

```text
.
├── README.md                          # 中文主说明（本文件）
├── README_EN.md                       # 英文完整说明
├── LICENSE / NOTICE / LICENSES/       # 多协议声明（MIT/GPL-2.0、BSD-2-Clause-Patent、PolyForm-NC 1.0、AMD 固件许可）
├── native-metal/                      # 自研零 Vulkan/RADV/LLVM AMD GFX11.0.3 原生 Metal 3 驱动源码（M0–M9E）
├── apps/
│   ├── WujieBar/                      # 原生菜单栏控制中心源码与已签名 .app（含一键健康自检修复桥）
│   └── PhxMediaExtensions/            # 沙盒 MEVideoDecoder 宿主与 PhxAV1Decoder.appex
├── hardware-profile/
│   ├── panel_summary.json             # 内屏 2880x1800@120Hz 规格描述
│   ├── panel_edid.bin                 # 内屏原始 EDID
│   └── linux-firmware-wujie14/        # Radeon 780M + VCN 4.0.2 (`vcn_4_0_2.bin`) 官方微码 + SHA256SUMS
└── scripts/
    ├── macmini/                       # 纯 macOS 核心内核/用户态驱动源码
    │   ├── PhxBringup_wujie14.cpp     # PhxBringup Build 69
    │   ├── phxfb_wujie14.cpp          # PhxAccel 4 头零拷贝、HiDPI、异步翻页与零闪屏
    │   ├── phxagdc_wujie14.cpp        # PhxAGDC 4 头显示放行
    │   ├── nvrm_accel_wujie14.cpp     # NMXAccel + debug.phx_hevc_boardid + debug.phx_av1_cap
    │   ├── NVMTL*_wujie14.*           # 原厂 RADV 路径 NVMTLDriver 源码
    │   ├── nvmtl_vk_wujie14.c         # 780M RADV 匹配、SPIR-V 屏障修复与 VkPipelineCache
    │   ├── phxva/                     # 纯 C VCN 4.0.2 全格式 VideoToolbox 驱动源码
    │   ├── phxs0ix/                   # PhxS0ix.kext v21.5.0 源码
    │   ├── phxcppc/                   # PhxCPPC.kext v1.0.3 源码
    │   └── phx{bringup,accel}-harness/# 本地 MacKernelSDK 构建工程
    └── macos/
        ├── custom-efi/                # 脱敏 config.sanitized.plist、定制 SSDT、定制 Kext（含 XHCILagFix / USBPorts / PhxCPPC）、必备 Kext 清单
        ├── build-out/                 # 最新已签名正式版 kext / VideoToolbox 三件套 / PhxNativeMetal (`native-metal/NVMTLDriver.bundle`) / RADV 产物
        ├── ext-display/               # 多屏与 S0i3 运行时守护（phxs0ixd / dmubboot / ddcbb / hdmid / edp-on）
        ├── runtime/                   # /Users/Shared/gpu 运行时脚本（phxboot / kinst / phx_av1 / vcnup/ VCN 4.0.2 全套拉起脚本 / LaunchDaemons）
        ├── install_vcn.sh             # VCN 4.0.2 全栈一键安装/回滚（vcn_4_0_2.bin + vcnup + 三套 VideoToolbox 插件 + 开机自启）
        ├── switch_metal_driver.sh     # PhxNativeMetal（零 Vulkan）与原厂 RADV 无损 A/B 切换与热升级脚本
        ├── verify_native_metal_release.sh # 4 门禁全栈发布验收脚本（签名/零 Vulkan/M7C/16 系统图标/VCN/GPU 健康）
        ├── strip_radv_flat_binds.py   # Mesa RADV flat-namespace 弱绑定剥离工具（冷启 dlopen 快 99×）
        ├── fix_restrictevents_cpuname.sh # 禁用 revpatch=cpuname 修复 Tahoe AppleSystemInfo SIGBUS
        ├── install_upstream_perf_pack.sh # 上游 GPU 性能包免重启热部署（PR #67/#68/#73/#74/#75 P2）
        └── install_*.sh / rollback_*.sh # 现役 macOS 部署与一键回滚脚本
```

---

## 使用前须知与免责声明

> ⚠️ **请务必先阅读再动手**
> - 本项目属于高级黑苹果 / 自研内核驱动工程，仅供 **非商业研究与个人学习使用**（其中源自 NullMoth 的部分遵守 PolyForm Noncommercial 1.0.0）。修改 OpenCore EFI 或重建 AuxKC 前，请务必保留可用的 Linux/Windows 引导或备用 U 盘恢复 EFI。
> - **未打包在本仓库的第三方组件（需自行从官方渠道获取）**：
>   1. **OpenCore 与通用第三方 Kext**（`Lilu`、`VirtualSMC`、`AppleALC`、`SimpleHDA`、`ForbiddenItlwm`、`BTLEAdvFixup`、`BlueToolFixup`、`IntelBluetoothFirmware`、`NVMeFix`、`VoodooI2C` 等）：详见 [scripts/macos/custom-efi/REQUIRED_KEXTS.md](scripts/macos/custom-efi/REQUIRED_KEXTS.md)。
>   2. **Vulkan / 着色器翻译运行时**：Mesa RADV（`libvulkan_radeon.dylib`）、Vulkan Loader 与 `libnvmtl_translate.dylib`（`v3.2` 及 `air-runtime/`）请直接从上游 [`luuumi-dev/nullarc`](https://github.com/luuumi-dev/nullarc) / [`nullmoth/nvidia-macos-driver`](https://github.com/nullmoth/nvidia-macos-driver) Release 获取。
>   3. **原厂 VBIOS（`vbios.bin`，仅外接多屏时需要）**：本仓库不分发 OEM BIOS 提取文件；可在 Linux 下读取 `/sys/firmware/acpi/tables/VFCT` 提取本机内嵌 AMD VBIOS 并放到 `/Users/Shared/gpu/hdmi/vbios.bin`。
>   4. **三码（SMBIOS）**：[scripts/macos/custom-efi/config.sanitized.plist](scripts/macos/custom-efi/config.sanitized.plist) 已彻底清除序列号（`REDACTED-*` / 零值 `ROM` 与 `SystemUUID`），引导前请务必用 [GenSMBIOS](https://github.com/corpnewt/GenSMBIOS) 生成属于你自己的 `MacBookPro16,1` 唯一三码。

---

## 常用部署命令

（适用于已按上游 `nullarc` 点亮 macOS Tahoe 的无界 14 环境，所有脚本均内置预检、自动备份与 `--rollback` / `rollback_*.sh` 一键回滚）

```bash
# 1) 部署 4 个核心内核驱动（PhxBringup B69 / PhxAccel / PhxS0ix v21.5.0 / PhxCPPC 1.0.3）
sudo bash scripts/macos/install_kernel_hardening_b68_v21_4.sh
sudo bash scripts/macos/install_phxs0ix_v21_5.sh              # 升级 PhxS0ix v21.5.0 + idle-cstate=auto
sudo bash scripts/macos/install_s0i3_wake_backlight_fix.sh    # 升级 PhxBringup + PhxAccel 亮度滑块修复 + 唤醒健康快照
sudo bash scripts/macos/install_phxbringup_b70.sh             # 升级 PhxBringup Build 70（GFX 环内 VM flush + 无锁等待防远程/多客户端卡死）

# 2) 一键部署 VCN 4.0.2 全套硬解/硬编（含 vcn_4_0_2.bin、runtime/vcnup、三套 VideoToolbox 插件与开机自启，零 SSV 改动）
sudo bash scripts/macos/install_vcn.sh                # 一键安装 H.264 / HEVC 8&10b / VP9 / AV1 硬解 + local.vcnboot
sudo bash scripts/macos/install_av1_phxaccel.sh       # 确认 PhxAccel debug.phx_av1_cap + phxcppcd 已开启（需重启一次）

# 3) 启用自研原生 Metal 3 驱动 PhxNativeMetal（零 Vulkan / GB7 31,304，随时可一键秒切回原厂 RADV）
sudo bash scripts/macos/switch_metal_driver.sh --install       # 校验并部署预编译签名 PhxNativeMetal（不动原厂 RADV）
sudo bash scripts/macos/switch_metal_driver.sh --native        # 安全试水（仅 App 生效，WindowServer 保持原厂）
sudo bash scripts/macos/switch_metal_driver.sh --upgrade-ws    # 全系统启用（含 WindowServer 接管，重启后全局统一）
bash scripts/macos/verify_native_metal_release.sh --quick      # 一键 4 门禁快速体检
# 如需随时回退原厂 RADV：sudo bash scripts/macos/switch_metal_driver.sh --radv

# 4) （可选）若保留原厂 RADV 路径，可安装上游 GPU 性能包（PR #67/#68/#73/#74/#75 P2）
sudo bash scripts/macos/install_upstream_perf_pack.sh

# 5) 修复 Tahoe AppleSystemInfo SIGBUS（系统设置 / 关于本机 / system_profiler 闪退，Acidanthera #2575，需重启）
sudo bash scripts/macos/fix_restrictevents_cpuname.sh

# 6) 原生菜单栏控制中心 WujieBar.app + local.phxcppcd 守护进程（含一键健康修复）
sudo bash scripts/macos/install_wujiebar.sh
```

### 救砖与秒级熔断开关

```bash
# 紧急回退软件帧缓冲（GOP 模式，安全进桌面排障）
sudo touch /Users/Shared/gpu/phxboot-off && sudo nvram -d phxfb-boot && sudo reboot

# 免重启运行时秒级熔断（local.phxcppcd 2 秒内自动生效）
echo 1 > /Users/Shared/gpu/ctl/surf-sync          # 异步翻页切回同步
echo 0 > /Users/Shared/gpu/ctl/irq-fence          # MSI 硬件中断切回轮询
sudo touch /Users/Shared/gpu/av1-hw-off           # 临时关闭系统级 AV1 硬解
sudo touch /Users/Shared/gpu/nvmtl-no-barrier-fix # 临时关闭 SPIR-V 屏障修复
sudo touch /Users/Shared/gpu/nvmtl-no-pso-cache   # 临时关闭 Compute PSO 缓存
touch /Users/Shared/gpu/zerocopy-off              # 临时关闭 DCN 硬件零拷贝
touch /Users/Shared/gpu/hdmi/off                  # 暂停外接显示守护进程
```

---

## 架构边界与绝对红线

- **零 SSV 系统卷修改**：所有用户态 Metal / VideoToolbox 插件均落盘在可写 Data 卷 firmlink `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/`，并软链至 `/Library/GPUBundles/` 与 `/Library/Video/Plug-Ins/`。
- **macOS OTA 系统升级提醒**：系统升级前请务必在 OpenCore `config.plist` 中移除所有 `-btleadv*` 启动参数；在 `amfi=0x80` 下请勿在系统设置界面触碰 FileVault。
- **硬件与系统不变量（切勿回退）**：
  - 必须保持 `debug.phx_pm_dcn_s0i3=127`（降为 `123` 会去掉 `phy_ref_clk_off` 阻塞 SMU `DISPLAY` idlemask 导致无法进 S0i3）。
  - 严禁屏蔽或修改 `IOAPIC IRQ 8`（无界 14 上 IRQ 8 归属 `HPET`，而非 `AppleRTC`）。
  - 必须保持 `debug.phxs0ix_trace_awake=0` 与 `debug.phx_wake_cmos=0`（避免唤醒期多核写 Bank 0 CMOS `0x70/0x71` 与 `AppleRTC` 发生竞态）。
  - macOS Tahoe 上必须保持 `revpatch=sbvmm` 且 `revcpu=0`（避免开启 `revpatch=cpuname` 导致长时运行 / S0i3 压力后 APFS `_apfs_vnop_verify` 触发 `AppleSystemInfo` `SIGBUS` 崩溃）。

---

## 致谢与开源协议

完整协议文本与第三方归属见 [`LICENSE`](LICENSE)、[`NOTICE`](NOTICE) 与 [`LICENSES/`](LICENSES/)：
- [`luuumi-dev/nullarc`](https://github.com/luuumi-dev/nullarc) — AMD RDNA 3 / Phoenix macOS Metal 3 与 `PhxBringup` / `PhxAccel` 基础架构
- [`QiRanChenk/nullarc`](https://github.com/QiRanChenk/nullarc) — VCN 4.0.2 Unified Ring 与 MMHUB 支持参考
- [`nullmoth/nvidia-macos-driver`](https://github.com/nullmoth/nvidia-macos-driver) — `NVMTLDriver` / `PhxAccel` 基础架构（**PolyForm Noncommercial 1.0.0**，`Copyright (c) 2026 NullMoth Systems`）
- [`retropineaple/ForbiddenItlwm`](https://github.com/retropineaple/ForbiddenItlwm) — Intel AX200 Tahoe 原生 AWDL 隔空投送与个人热点直连
- [Acidanthera](https://github.com/acidanthera) — OpenCore、Lilu、VirtualSMC、AppleALC、BlueToolFixup、NVMeFix、BrightnessKeys 等生态基石
