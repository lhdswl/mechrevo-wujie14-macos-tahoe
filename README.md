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
| **原生 Metal 3.2** (`NinpiaMTLDriver`) | `AIR → Mesa NIR → ACO GFX11.0.3` 零翻译层直出原生 ISA；**Geekbench 7.1.0 Metal 满血实测 `35,227` 分**（`0` Fault / `0` 卡死）；支持 **HTILE Hi-Z / Fast Depth Clear + Compute Expand**、**PWS 零气泡硬件屏障**、全局默认全量 GL2 写回（`hot_gl2=0` 根治 16px 壁纸/桌面条纹）+ 位通用 DCC、WindowServer 显示交换链白名单门控同步（保持 120Hz 零延迟翻页同时根治 QQ/`CGDisplayCreateImage`/录屏/远程桌面半帧竞态）、同 PDB0 尺寸分区分槽 VA、同步释放 `deallocator:nil` 零拷贝 BO、MetalFX、WMMA、MTLIO、`MTLResidencySet`、Adaptive Burst CB Coalescing、16-Slot 流水线、16-BO 合并回收（`-86.8%` 内核陷入）、512 MiB IOSurface 缓存；动态统一内存池（75% 内存，16G 机型为 **12 GiB UMA / 8 GiB 单 BO**）与按内存扩展 **16,384 / 32,768 页表池** + **`>= 2 GB` 显存上报保底** |
| **VCN 4.0.2 全硬解/硬编** (`VideoToolbox`) | 系统级 **H.264 / HEVC（8&10-bit 4K）/ VP9（8&10-bit）/ AV1（8&10-bit 4K）** 全硬件编解码与 16-Slot IOSurface GPUVM 零拷贝；实测 7 档 PSNR 评分卡 **7/7 PASS**：`AV1 8b 1080p 175.0 fps`、`AV1 10b 1080p 158.1 fps`、`AV1 10b 4K 41.9 fps`、`HEVC 8b 1080p 85.9 fps`（`stuck=0`、`MMHUB fault=0x0`） |
| **DCN 3.1.4 4 头显示** (`NinpiaDisplay`) | **真硬件 DCN OTG `VUPDATE_NO_LOCK` VBLANK 中断**（经 OSSSYS IH v6.0 1:1 零回退 + 电池 20 Hz 降频自动静音）；UEFI GOP/HUBP0 自动识别任意原生内屏分辨率与刷新率 + `DisplayProductID=0x717` + **通用纯整数 `DSCL0` 64 相位硬件 HiDPI 缩放**（16:10 / 16:9 / 3:2 全适配）+ 4 头外接 4K60；全部原生与缩放档位 **100% VMID15 零拷贝**（含 10-bit `'l10r'`、`~11 µs`、原子 `0x3B03` L1 TLB 卸载与关机 `systemWillShutdown` 纯黑 `-v` 交接 + 背光静音）；DPCD/EDID VRR 门控硬件 ProMotion DRR v2.1；零 FPU `MPCC_OGAM` Gamma LUT v2 + 4 档 `MPC_OUT0_CSC` 色彩矩阵 |
| **真硬件 S0i3 与功耗调度** (`NinpiaS0ix` + `NinpiaKMD`) | 盒盖真硬件 S0i3 待机 **`< 0.5 W`**（`98.5%` 硬件驻留 + 合盖边界开盖护栏 + `shallow` 睡前零拷贝卸载 + `display` 仅息屏模式三层防劫持/唤醒兜底），冷启动自动抓取本机任意面板 eDP S0i3 方案（`ninpiadmub edpcapture`）+ **冷启/醒后 `vcn-prime` & `DCFCLK 400/100 MHz` 降压（`VDDCR_SOC -1.65 W`，空载 APU 低至 `4.49 W`）**；0-WRMSR 空闲每核 CLPC + 内置原生 AMD CPPC MSR 引擎；AC 全速模式实测 Zen 4 AVX2 全核 **`1.077 TFLOP/s`**；电池态虚拟 E-Core 簇（`6P+2E`）+ `15 W` 静音墙 + 30s 醒后瞬时助推 + `vcn_boost=0`（重负载自动 28 W / 2400 MHz） |
| **自动化验证门禁** | `make test` 全套 **ASan+UBSan 单元测试** + 本机 Tahoe KC **100% KPI 符号校验** + **静态契约/VRAM 数学不重叠证明**（`audit_contracts.py`）+ **Clean-Room 零污染审计**（`audit_cleanroom.py`）；实机 `verify_ninpia.sh` **35/35 PASS**、`test_ninpia_hil.sh` **25/25 PASS** |

---

## 硬件支持与兼容矩阵

`NinpiaBoardProfile.hpp` 采用纯独立整数解析自动识别以下 AMD APU、ACPI FADT PM 端口及 EDID 1.4 面板能力：

| 芯片代号 | PCI Device ID | 核显型号 | CU 规模 | 状态 |
|---|---|---|---|---|
| **Phoenix1** (Ryzen 7040) | `1002:15BF` | AMD Radeon 780M / 760M | 12 CU / 8 CU | 已实机全栈验证（780M） |
| **Hawk Point** (Ryzen 8040) | `1002:15BF` (rev `0xD0+`) / `1002:1900` | AMD Radeon 780M / 760M | 12 CU / 8 CU | 自动识别架构兼容 |
| **Phoenix2** (Ryzen 7540U / 8540U) | `1002:15C8` | AMD Radeon 740M | 4 CU | 自动识别并切换 `gc_11_0_4` / `psp_13_0_11` 固件集 |

- **操作系统要求**：macOS Tahoe 26.x（`x86_64`），`Build` 编译目标 `mmacosx-version-min=15.0`。
- **关键固件要求**：需从上游 `linux-firmware/amdgpu` 提供未修改的 AMD Phoenix 微码 `.bin` 文件及本机 ACPI `VFCT` VBIOS（不随本源代码仓库分发二进制固件）。

---

## 全栈架构总览

| 层级 | 组件 | Bundle ID / 路径 | 核心职责 |
|---|---|---|---|
| **电源与调度内核** | `NinpiaS0ix.kext` | `com.ninpia.NinpiaS0ix` | 真硬件 S0i3、ACPI `PM1_EN.RTC_EN` DarkWake 屏蔽、0-WRMSR 每核 CLPC（`down_hold_us=4000` / `bg_up_hold_us=500`、RT/FG 0 µs 零迟滞）、`pmChooseCPU`、虚拟 E-Core 簇（`6P+2E`）、内置 AMD CPPC MSR 引擎、15W/28W RSMU 功耗档位 |
| **显示与加速内核** | `NinpiaDisplay.kext` | `com.ninpia.NinpiaDisplay` | 4 头 DCN 3.1.4 `IOFramebuffer`、真硬件 DCN OTG `VUPDATE_NO_LOCK` VBL、ProMotion DRR v2.1 + `vbl_relax`、MPCC OGAM v2 + 4 档硬件 CSC、VMID15 零拷贝（含 4 头 10-bit `'l10r'`、原子 `0x3B03` L1 TLB 卸载与关机 `systemWillShutdown` 排空）、本机 Tahoe KC 生成的 `IOGraphicsAccelerator2` + `AGDC` + 静默沙盒代理 |
| **GPU 内核驱动** | `NinpiaKMD.kext` | `com.ninpia.NinpiaKMD` | 模块化 AMD Phoenix KMD：4 级非连续 GPUVM（按内存自适应 **16,384 / 32,768 页表池**、空页表主动回收、`NINPIA_SEL_VM_MAP_BATCH` 16-BO 合并、`PTE_FRAG`、256 KiB 连续 BO、延迟 TLB 去重）、GFX/Compute/VCN 环调度 + IH v6.0 纯 MSI（含 DCN VBL 分发）+ `SQ_CMD` 软恢复、真实 CU 熔丝探测、SMU 13.0.4 DPM / 自适应 GFXOFF / VCN 看门狗、PSP 13.0.4 固件加载、自有 `'NPGA'` ABI |
| **原生 Metal 3.2** | `NinpiaMTLDriver.bundle` | `com.ninpia.NinpiaMTLDriver` | `NinpiaMTLDevice` 原生 Metal 3.2（`AIR → NIR → ACO GFX11.0.3`）、ARC 安全内联 16-BO 批量回收、Adaptive Burst CB Coalescing、16-Slot 流水线、512 MiB IOSurface 缓存、沙盒自适应 `.phxaco` 着色器缓存 |
| **VCN 4.0.2 硬解/硬编** | `NinpiaVADriver.bundle`<br>`NinpiaAV1VideoDecoder.bundle`<br>`NinpiaAV1VideoEncoder.bundle` | `com.ninpia.*` | VideoToolbox H.264 / HEVC（8&10-bit 4K）/ VP9（8&10-bit）/ AV1（8&10-bit 4K）全硬件编解码、递归锁防重入、零拷贝直出码流、16-Slot IOSurface GPUVM LRU 缓存 |
| **工具与零唤醒守护** | `ninpiactl`, `ninpiabringup`, `ninpiadmub`, `ninpias0ixd`, `ninpiappcd`, `ninpiahdmid`, `ninpiaboot.sh` | `/Users/Shared/ninpia/bin/` | 统一硬件 CLI、冷启动失败安全回退、DCN/DMUB 诊断、亮屏 0 唤醒 S0i3 守护、纯事件驱动 C++ 电源/CLPC/AWDL/VCN 自适应守护（`IOPS` + `kqueue`） |
| **菜单栏控制中心** | `NinpiaBar.app` | `com.ninpia.NinpiaBar` | 实时功耗/温度/显存 UMA/VCN/DRR/DSCL0/CSC HUD、可定制虚拟 E-Core 后台节能笼（`off/cloud/standard/custom` + 白/黑名单对话框）、电池 100% 遮挡应用自动隐藏、一键驱动自检修复与桌面诊断包导出 |

---

## 仓库目录结构

```text
ninpia/
├── Makefile                  # 顶层依赖/构建/测试/审计/预检入口
├── LICENSE / NOTICE          # MIT 许可证与第三方商业友好组件声明
├── LICENSES/                 # MIT, BSD-2-Clause-Patent, BSD-3-Clause, LICENSE.amdgpu
├── docs/                     # 从零安装与 OpenCore 配置指南（INSTALL.md / INSTALL_EN.md）
├── patches/                  # Mesa 26.2 macOS 静态 ACO/NIR 补丁（mesa-26.2-macos-aco.patch）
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

## 独立从零构建与安装指南

> 首次在新机安装请先阅读完整的 **[OpenCore 前置条件与从零安装指南（docs/INSTALL.md）](docs/INSTALL.md)**（涵盖 BIOS 设置、SIP/AMFI 启动参数、冲突驱动清理、多 ESP 指定、非 2880×1800 面板 S0i3 说明与应急回滚）。

### 1. 一键准备构建依赖与 AMD 固件

仅需已安装 Xcode Command Line Tools（`Apple clang`）与 `python3`，执行：

```bash
# 自动准备 MacKernelSDK、应用 patches/mesa-26.2-macos-aco.patch 并编译 Mesa 26.2 静态 NIR/ACO/Addrlib，
# 以及从上游 linux-firmware/amdgpu 下载 11 个 AMD Phoenix 微码（ninpiabringup 动态解析标准固件头，兼容任意版本）
make deps
```

（也可分步执行 `bash scripts/setup_deps.sh --macksdk` / `--mesa` / `--firmware` / `sudo ... --vbios`，或通过 `MAC_KERNEL_SDK` / `MESA_ACO_MK` / `NINPIA_FW_DIR` 指定本地路径。）

### 2. 编译、单测与零污染审计

```bash
# 1. 全量构建（自动从本机 Tahoe KernelCollections 提取 KPI ABI 头）
make build

# 2. 全套 ASan+UBSan 单元测试 + Tahoe KC 100% KPI 符号校验 + 静态契约/VRAM 证明 + Clean-Room 审计
make test

# 3. 仅运行只读安装预检（无需 sudo）
make preflight
```

### 3. 安装、从旧版本升级、回滚与实机验收

- **全新安装 / 从老仓库（`mechrevo-wujie14-macos-tahoe` 旧版 `Phx*` 驱动）一键迁移**：
  ```bash
  # 自动探测 OpenCore ESP、校验微码齐全、自动提取 ACPI VFCT VBIOS、自动禁用旧版冲突 kext/守护进程并永久留存回滚备份
  # （多 ESP 机器可显式指定 OC_EFI_DEV=/dev/diskXsY）
  sudo bash scripts/install_ninpia.sh --cutover
  ```
- **从旧版 `ninpia` 升级至最新版（`v1.1.0+`）**（无需重跑 `make deps`，直接更新代码、编译并安装）：
  ```bash
  git pull --ff-only
  make build && make test
  sudo bash scripts/install_ninpia.sh --update   # 含 kext / AuxKC 更新，完成后重启
  ```
- **仅更新用户态（Metal / VCN / 工具守护 / NinpiaBar，无需重建 AuxKC）**：
  ```bash
  sudo bash scripts/install_ninpia.sh --userspace
  ```
- **一键回滚至首次安装前备份 & 重启后全量验收**：
  ```bash
  sudo bash scripts/rollback_ninpia.sh           # 一键回滚
  bash scripts/verify_ninpia.sh                  # 基础健康检查（35/35）
  sudo bash scripts/test_ninpia_hil.sh           # 25/25 硬件在环压测
  make contracts && bash scripts/bench_ninpia_suite.sh --all
  ```

---

## 开源许可与 Clean-Room 保证

本项目主体代码采用 **MIT License**（见 [LICENSE](LICENSE)），并仅依赖商业友好的开源组件与公开硬件规范（完整署名与许可全文见 [NOTICE](NOTICE) 与 [LICENSES/](LICENSES/)）：

- **Mesa NIR / ACO / Addrlib** — MIT License（[LICENSES/MIT.txt](LICENSES/MIT.txt)）
- **UniXNU `air-to-nir`** — BSD-2-Clause-Patent（[LICENSES/BSD-2-Clause-Patent.txt](LICENSES/BSD-2-Clause-Patent.txt)）
- **Acidanthera MacKernelSDK** — BSD-3-Clause（[LICENSES/BSD-3-Clause-MacKernelSDK.txt](LICENSES/BSD-3-Clause-MacKernelSDK.txt)）
- **AMD 公开寄存器定义与 `linux-firmware` 微码声明** — MIT / AMD Firmware License（[LICENSES/LICENSE.amdgpu.txt](LICENSES/LICENSE.amdgpu.txt)）

每次发布与测试均通过 [scripts/audit_cleanroom.py](scripts/audit_cleanroom.py) 与 [scripts/export_standalone_repo.sh](scripts/export_standalone_repo.sh) 自动执行零污染、零非商业许可与零隐私泄露审计。
