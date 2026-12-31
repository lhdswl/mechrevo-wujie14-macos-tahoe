# ninpia — Clean-Room macOS AMD Phoenix / Hawk Point (Radeon 780M) Full-Stack Driver Suite

**简体中文** | [English](README_EN.md)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: macOS Tahoe 26.x x86\_64](https://img.shields.io/badge/macOS-Tahoe%2026.x%20(x86__64)-black.svg)](#硬件支持与兼容矩阵)
[![Architecture: RDNA 3 / GFX11.0.3](https://img.shields.io/badge/AMD-RDNA%203%20(GFX11.0.3)-red.svg)](#全栈架构总览)

> **仓库独立与更名说明**：本仓库原名为 `lhdswl/mechrevo-wujie14-macos-tahoe`。为了面向更广泛的 AMD Phoenix / Hawk Point（Radeon 780M / 760M / 740M）macOS 设备提供 **100% 独立、纯 MIT 许可、Clean-Room** 的全栈图形/视频/显示/电源驱动，本项目已从零重写并原地更名为 **`lhdswl/ninpia`**。原有 Stars、Forks、Issues 与旧链接自动重定向均完整保留。

**`ninpia`** 是一套面向 AMD Phoenix / Hawk Point APU（GFX11.0.3 / DCN 3.1.4 / VCN 4.0.2 / SMU 13.0.4 / PSP 13.0.4）的原生 macOS Tahoe 26.x 驱动全栈——涵盖内核显存与队列调度（`NinpiaKMD`）、4 头零拷贝显示与硬件 ProMotion DRR（`NinpiaDisplay`）、真硬件 S0i3 睡眠与虚拟 E-Core 调度（`NinpiaS0ix`）、原生直出 ISA 的 Metal 3.2 驱动（`NinpiaMTLDriver`）、系统级 VideoToolbox H.264/HEVC/VP9/AV1 硬件编解码（`NinpiaVADriver` / `NinpiaAV1Video*`），以及零唤醒守护进程与菜单栏控制中心（`NinpiaBar`）。

---

## 核心亮点与实测基线

> 以下指标均在实机 **MECHREVO WUJIE 14（Ryzen 7 7840HS / Radeon 780M 12 CU / 16 GiB RAM / 2880×1800@120Hz eDP / macOS Tahoe 26.7.3）** 上通过自动化门禁实测验证：

| 子系统 | 实测能力与关键指标 |
|---|---|
| **原生 Metal 3.2** (`NinpiaMTLDriver`) | `AIR → Mesa NIR → ACO GFX11.0.3` 零翻译层直出原生 ISA；支持 `WindowServer` 全局接管、MetalFX、WMMA、MTLIO、`MTLResidencySet`、Adaptive Burst CB Coalescing、16-Slot 流水线、16-BO 合并回收（`-86.8%` 内核释放陷入）、512 MiB IOSurface 缓存；可选 `NINPIA_GFX_NGG_WGP=1` RDNA 3 整 WGP 加速 |
| **VCN 4.0.2 全硬解/硬编** (`VideoToolbox`) | 系统级 **H.264 / HEVC（8&10-bit 4K）/ VP9（8&10-bit）/ AV1（8&10-bit 4K）** 全硬件编解码与 16-Slot IOSurface GPUVM 零拷贝；实测 7 档 PSNR 评分卡 **7/7 PASS**：`AV1 8b 1080p 175.0 fps`、`AV1 10b 1080p 158.1 fps`、`AV1 10b 4K 41.9 fps`、`HEVC 8b 1080p 85.9 fps`（`stuck=0`、`MMHUB fault=0x0`） |
| **DCN 3.1.4 4 头显示** (`NinpiaDisplay`) | 原生 eDP `2880×1800@120Hz` + HDMI 2.0 + 双 USB-C DP Alt Mode（4 头 4K60）；VMID15 零拷贝（含 4 头 10-bit `'l10r'` 零拷贝，单帧 `~11 µs`）；硬件 ProMotion DRR v2.1（`48↔60/120 Hz` + 空闲 20 Hz `vbl_relax`）；零 FPU `MPCC_OGAM` 硬件 Gamma LUT v2 + `MPC_OUT0_CSC` 4 档硬件色彩矩阵；`WindowServer` 全程无闪烁单次揭幕唤醒 |
| **真硬件 S0i3 与功耗调度** (`NinpiaS0ix` + `NinpiaKMD`) | 盒盖真硬件 S0i3 待机 **`< 0.5 W`**；0-WRMSR 空闲每核 CLPC + 内置原生 AMD CPPC MSR 引擎；软件定义虚拟 E-Core 簇（`6P+2E` / `7P+1E`）；电池静息 `vcn_boost=0` 零 SoC 抬升 + 剪辑/AC 自动 2400 MHz 升频；SMU 2 级轻负载轮询退避 + 10 ms 快速 GFXOFF + 惰性空页表保留（桌面 `PT_RECLAIM -99.7%`） |
| **自动化验证门禁** | `make test` 全套 **ASan+UBSan 单元测试** + 本机 Tahoe KC **100% KPI 符号校验** + **静态契约/VRAM 数学不重叠证明**（`audit_contracts.py`）+ **Clean-Room 零污染审计**（`audit_cleanroom.py`）；实机 `verify_ninpia.sh` **32/32 PASS**、`test_ninpia_hil.sh` **25/25 PASS** |

---

## 硬件支持与兼容矩阵

`NinpiaBoardProfile.hpp` 采用纯独立整数解析自动识别以下 AMD APU、ACPI FADT PM 端口及 EDID 1.4 面板能力：

| 芯片代号 | PCI Device ID | 核显型号 | CU 规模 | 状态 |
|---|---|---|---|---|
| **Phoenix1** (Ryzen 7040) | `1002:15BF` | AMD Radeon 780M / 760M | 12 CU / 8 CU | 已实机全栈验证（780M） |
| **Hawk Point** (Ryzen 8040) | `1002:15BF` (rev `0xD0+`) / `1002:1900` | AMD Radeon 780M / 760M | 12 CU / 8 CU | 自动识别架构兼容 |
| **Phoenix2** (Ryzen 7540U / 8540U) | `1002:15C8` | AMD Radeon 740M | 4 CU | 自动识别架构兼容 |

- **操作系统要求**：macOS Tahoe 26.x（`x86_64`），`Build` 编译目标 `mmacosx-version-min=15.0`。
- **关键固件要求**：需从上游 `linux-firmware/amdgpu` 提供未修改的 AMD Phoenix 微码 `.bin` 文件及本机 ACPI `VFCT` VBIOS（不随本源代码仓库分发二进制固件）。

---

## 全栈架构总览

| 层级 | 组件 | Bundle ID / 路径 | 核心职责 |
|---|---|---|---|
| **电源与调度内核** | `NinpiaS0ix.kext` | `com.ninpia.NinpiaS0ix` | 真硬件 S0i3、ACPI `PM1_EN.RTC_EN` DarkWake 屏蔽、0-WRMSR 每核 CLPC（`down_hold_us=4000` / `bg_up_hold_us=500`、RT/FG 0 µs 零迟滞）、`pmChooseCPU`、虚拟 E-Core 簇（`6P+2E`）、内置 AMD CPPC MSR 引擎、15W/28W RSMU 功耗档位 |
| **显示与加速内核** | `NinpiaDisplay.kext` | `com.ninpia.NinpiaDisplay` | 4 头 DCN 3.1.4 `IOFramebuffer`、ProMotion DRR v2.1 + `vbl_relax`、硬件 VSYNC 锁存与 OTG 相位锁、MPCC OGAM v2 + 4 档硬件 CSC 色彩矩阵、VMID15 零拷贝（含 4 头 10-bit `'l10r'`）、由本机 Tahoe `SystemKernelExtensions.kc` 生成的 `IOGraphicsAccelerator2` + `AGDC` + 静默沙盒代理 |
| **GPU 内核驱动** | `NinpiaKMD.kext` | `com.ninpia.NinpiaKMD` | 模块化 AMD Phoenix KMD：4 级非连续 GPUVM（批量 2 MiB 页表、`NINPIA_SEL_VM_MAP_BATCH` 16-BO 合并释放、`PTE_FRAG`、256 KiB 连续 BO、延迟 TLB、惰性空页表保留）、GFX/Compute/VCN 环调度 + IH v6.0 纯 MSI + `SQ_CMD` 软恢复、SMU 13.0.4 DPM 自愈 / 自适应 GFXOFF / VCN VCLK 升频与看门狗、PSP 13.0.4 固件加载、自有 `'NPGA'` IOUserClient ABI |
| **原生 Metal 3.2** | `NinpiaMTLDriver.bundle` | `com.ninpia.NinpiaMTLDriver` | `NinpiaMTLDevice` 原生 Metal 3.2（`AIR → NIR → ACO GFX11.0.3`）、ARC 安全内联 16-BO 批量回收、Adaptive Burst CB Coalescing、16-Slot 流水线、512 MiB IOSurface 缓存、沙盒自适应 `.phxaco` 着色器缓存 |
| **VCN 4.0.2 硬解/硬编** | `NinpiaVADriver.bundle`<br>`NinpiaAV1VideoDecoder.bundle`<br>`NinpiaAV1VideoEncoder.bundle` | `com.ninpia.*` | VideoToolbox H.264 / HEVC（8&10-bit 4K）/ VP9（8&10-bit）/ AV1（8&10-bit 4K）全硬件编解码、递归锁防重入、零拷贝直出码流、16-Slot IOSurface GPUVM LRU 缓存 |
| **工具与零唤醒守护** | `ninpiactl`, `ninpiabringup`, `ninpiadmub`, `ninpias0ixd`, `ninpiappcd`, `ninpiahdmid`, `ninpiaboot.sh` | `/Users/Shared/ninpia/bin/` | 统一硬件 CLI、冷启动失败安全回退、DCN/DMUB 诊断、亮屏 0 唤醒 S0i3 守护、纯事件驱动 C++ 电源/CLPC/AWDL/VCN 自适应守护（`IOPS` + `kqueue`） |
| **菜单栏控制中心** | `NinpiaBar.app` | `com.ninpia.NinpiaBar` | 实时功耗/温度/VCN/DRR/CSC HUD、可定制虚拟 E-Core 后台节能笼（`off/cloud/standard/custom` + 白/黑名单对话框）、电池 100% 遮挡应用自动隐藏、一键健康与陈旧映射检测 |

---

## 仓库目录结构

```text
ninpia/
├── Makefile                  # 顶层构建/测试/审计/预检入口
├── LICENSE / NOTICE          # MIT 许可证与第三方商业友好组件声明
├── LICENSES/                 # MIT, BSD-2-Clause-Patent, BSD-3-Clause, LICENSE.amdgpu
├── include/ninpia/           # 跨层共享 ABI、AMD 寄存器定义与多机型板级画像
├── kexts/
│   ├── NinpiaS0ix/           # 真硬件 S0i3 + 每核 CLPC + 虚拟 E-Core + 内置 CPPC
│   ├── NinpiaDisplay/        # 4 头 DCN 3.1.4 IOFramebuffer + IOAccelerator2 + AGDC
│   └── NinpiaKMD/            # 模块化 GFX/Compute/VCN/PSP/SMU/GPUVM KMD
├── metal/                    # 原生 Metal 3.2 驱动（AIR -> NIR -> ACO GFX11.0.3）
├── vcn/                      # VCN 4.0.2 VideoToolbox H.264/HEVC/VP9/AV1 硬编硬解
├── display/                  # eDP/HDMI/DP 硬件初始化脚本、模式计算与寄存器方案
├── daemons/                  # ninpias0ixd / ninpiappcd / ninpiahdmid / ninpiaboot
├── tools/                    # ninpiactl / ninpiabringup / ninpiadmub / ninpiafbcfg
├── apps/NinpiaBar/           # SwiftUI/AppKit 菜单栏控制中心
└── scripts/                  # build_all, test_all, audit_*, install, rollback, HIL & bench
```

---

## 独立从零构建指南

### 1. 准备构建依赖

1. **Xcode Command Line Tools**（`Apple clang`，支持 `-arch x86_64 -mmacosx-version-min=15.0`）与 `python3`。
2. **Acidanthera `MacKernelSDK`**（BSD-3-Clause，用于编译 3 个内核扩展）：
   ```bash
   git clone --depth 1 https://github.com/acidanthera/MacKernelSDK third_party/MacKernelSDK
   ```
   （也可通过环境变量 `MAC_KERNEL_SDK=/path/to/MacKernelSDK` 指定。）
3. **Mesa 26.2 静态 `NIR / ACO / Addrlib` 库**（MIT，固定提交 `85fda3b36405bcaea8bffc64aa4f2651dc90770d`，仅构建 `libaco.a`, `libamd_common.a`, `libaddrlib.a`, `libnir.a`, `libcompiler.a`, `libmesa_util*.a`, `libblake3.a`）：
   - 将生成的 `mesa_aco.mk` 置于 `third_party/mesa-aco/mesa_aco.mk`，或通过 `MESA_ACO_MK=/path/to/mesa_aco.mk` 传入。
4. **AMD Phoenix 微码与本机 VBIOS**（运行时需要，不提交至 Git）：
   - 从上游 `linux-firmware/amdgpu/` 获取未修改的 Phoenix 固件（`gc_11_0_1_*.bin`, `psp_13_0_*.bin`, `sdma_6_0_1.bin`, `dcn_3_1_4_dmcub.bin`, `vcn_4_0_2.bin`）与本机 ACPI `VFCT` 导出的 `vbios.bin`，放入 `firmware/` 目录或通过 `NINPIA_FW_DIR=/path/to/fw` 交给安装脚本。

### 2. 编译、单测与零污染审计

```bash
# 1. 全量构建（自动从本机 Tahoe KernelCollections 提取 KPI ABI 头）
make build

# 2. 全套 ASan+UBSan 单元测试 + Tahoe KC 100% KPI 符号校验 + 静态契约/VRAM 证明 + Clean-Room 审计
make test

# 3. 仅运行只读安装预检（无需 sudo）
make preflight
```

### 3. 安装、热更新、回滚与实机验收

```bash
# 纯用户态热更新（Metal / VCN / 工具守护 / NinpiaBar，更新后重启受影响应用即可生效）
sudo bash scripts/install_ninpia.sh --userspace

# 完整安装或更新（含 kext、AuxKC 与 OpenCore EFI 自动备份，支持一键回滚）
sudo bash scripts/install_ninpia.sh --update

# 一键回滚至最近备份
sudo bash scripts/rollback_ninpia.sh

# 重启后全量验收（32/32 基础健康 + 25/25 硬件在环 HIL + 性能/功耗基准 + 实时契约校验）
bash scripts/verify_ninpia.sh
sudo bash scripts/test_ninpia_hil.sh
make contracts
bash scripts/bench_ninpia_suite.sh --all
```

---

## 开源许可与 Clean-Room 保证

本项目主体代码采用 **MIT License**（见 [LICENSE](LICENSE)），并仅依赖商业友好的开源组件与公开硬件规范（完整署名与许可全文见 [NOTICE](NOTICE) 与 [LICENSES/](LICENSES/)）：

- **Mesa NIR / ACO / Addrlib** — MIT License（[LICENSES/MIT.txt](LICENSES/MIT.txt)）
- **UniXNU `air-to-nir`** — BSD-2-Clause-Patent（[LICENSES/BSD-2-Clause-Patent.txt](LICENSES/BSD-2-Clause-Patent.txt)）
- **Acidanthera MacKernelSDK** — BSD-3-Clause（[LICENSES/BSD-3-Clause-MacKernelSDK.txt](LICENSES/BSD-3-Clause-MacKernelSDK.txt)）
- **AMD 公开寄存器定义与 `linux-firmware` 微码声明** — MIT / AMD Firmware License（[LICENSES/LICENSE.amdgpu.txt](LICENSES/LICENSE.amdgpu.txt)）

每次发布与测试均通过 [scripts/audit_cleanroom.py](scripts/audit_cleanroom.py) 与 [scripts/export_standalone_repo.sh](scripts/export_standalone_repo.sh) 自动执行零污染、零非商业许可与零隐私泄露审计。
