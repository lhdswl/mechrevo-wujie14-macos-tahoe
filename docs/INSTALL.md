# ninpia 从零安装与 OpenCore 配置指南

**简体中文** | [English](INSTALL_EN.md) | [返回 README](../README.md)

本指南面向首次在 AMD Phoenix / Hawk Point 笔记本或迷你主机上部署 `ninpia` 的用户，完整覆盖 **BIOS / OpenCore 前置条件 → 一键依赖准备 → 编译单测 → 原子安装 → 重启验收 → 应急回滚**。

---

## 1. 硬件与系统前置检查

| 项目 | 要求与说明 |
|---|---|
| **核显芯片** | AMD Phoenix1（`1002:15BF`，Radeon 780M / 760M）、Hawk Point（`1002:15BF` rev `0xD0+` / `1002:1900`）与 Phoenix2（`1002:15C8`，Radeon 740M）均支持自动识别：`setup_deps.sh`、`install_ninpia.sh` 与 `ninpiabringup` 会按本机 PCI ID 自动匹配 `gc_11_0_1 / psp_13_0_4` 或 `gc_11_0_4 / psp_13_0_11` 微码集。 |
| **操作系统** | macOS Tahoe 26.x（`x86_64`），且已安装 Xcode Command Line Tools（`xcode-select --install`）与 `python3`。 |
| **BIOS 设置** | `UMA Frame Buffer Size >= 512 MB`（推荐 `512 MB` 或 `1 GB`；驱动会自动按系统内存 75% 动态分配统一显存池并向 macOS 保底上报 **`>= 2 GB` 显存**，无需在 BIOS 中强划 2–4 GB 浪费内存）；`Above 4G Decoding = Enabled`；关闭 `Secure Boot` 与 `Fast Boot`。 |
| **内置面板与 S0i3 说明** | 开机点亮、Metal 3、VCN 4.0.2、ProMotion DRR、通用 `DSCL0` 硬件 HiDPI 多档缩放与外接 HDMI/USB-C DP 均通过 UEFI GOP / HUBP0 / EDID 自动适配**任意分辨率面板**（支持 `-ninpia_scale_off` 关闭缩放、`ninpia_vram_mb=4096` 自定义显存上报）。<br>首次冷启动时 `ninpiaboot.sh` 会自动调用 `ninpiadmub edpcapture` 抓取本机原生 Pipe 0 寄存器与 DPCD 链路参数（支持 1/2/4-lane 与本机 PWM 频率），供后续真硬件 S0i3 唤醒自动使用；如个别 OEM 面板 S0i3 仍有兼容差异，可随时切换 `echo shallow > /Users/Shared/ninpia/ctl/sleep-mode` 或 `echo display > /Users/Shared/ninpia/ctl/sleep-mode`。 |

---

## 2. OpenCore `config.plist` 必要配置

在运行 `install_ninpia.sh --cutover` 之前，请先确认您的 OpenCore 引导已能正常进入 macOS Tahoe 桌面，并满足以下条件：

1. **关闭 SecureBootModel 与 SIP**（构建 `AuxiliaryKernelExtensions.kc` 及加载自签名 GPU/VCN Bundle 必需）：
   - `Misc -> Security -> SecureBootModel`: `Disabled`
   - `NVRAM -> Add -> 7C436110-AB2A-4BBB-A880-FE41995C9F82 -> csr-active-config`: `<03080000>`（并在 `NVRAM -> Delete` 对应 GUID 下加入 `csr-active-config` 与 `boot-args` 以确保重启生效）
2. **AMFI 与内核启动参数**（`NVRAM -> Add -> 7C436110-AB2A-4BBB-A880-FE41995C9F82 -> boot-args`）：
   ```text
   -v keepsyms=1 -lilubetaall revpatch=sbvmm ipc_control_port_options=0 -amfipassbeta amfi=0x80 amfi_get_out_of_my_way=0x1
   ```
   > **安全红线**：在 `amfi=0x80` 状态下，**切勿**在系统设置中开启 FileVault。
3. **基础驱动与冲突清理**（`Kernel -> Add`）：
   - 保留基础驱动：`Lilu.kext`、`VirtualSMC.kext`、`AMFIPass.kext` 以及标准 AMD Vanilla 内核补丁。
   - **冲突驱动**：`NootedRed.kext` 与 `WhateverGreen.kext` 会与 `NinpiaKMD` / `NinpiaDisplay` 冲突；运行 `install_ninpia.sh --cutover` 时脚本会**自动**在 `config.plist` 中禁用它们并保留备份。
   - 无需手动向 `EFI/OC/Kexts` 复制 `NinpiaS0ix.kext` / `NinpiaKMD.kext`，安装脚本会自动复制并写入 `config.plist`。
4. **SMBIOS 建议**：推荐使用 `MacBookPro16,1`（或 `MacPro7,1` / `iMacPro1,1`），以配合 `NinpiaDisplay` 启用系统级 AppleGVA HEVC 硬件编码。

---

## 3. 一键准备构建依赖与 AMD 固件

在仓库根目录执行：

```bash
git clone https://github.com/lhdswl/ninpia.git
cd ninpia

# 一键拉取并编译全部构建依赖与 AMD Phoenix 微码：
#   1) third_party/MacKernelSDK (BSD-3-Clause)
#   2) third_party/mesa-aco (Mesa 26.2 固定提交 85fda3b3 + patches/mesa-26.2-macos-aco.patch 静态库)
#   3) firmware/ (上游 linux-firmware/amdgpu 的 11 个 AMD Phoenix 未修改微码，由头部动态解析偏移)
make deps
```

> **提示（网络镜像与 VBIOS 提取）**：
> - 如访问 GitLab / kernel.org 较慢，可通过环境变量指定镜像：`MESA_REPO=... MKSDK_REPO=... LINUX_FW_BASE_URL=... bash scripts/setup_deps.sh --all`。
> - 也可分步执行：`bash scripts/setup_deps.sh --macksdk`、`--mesa`、`--firmware`。
> - `vbios.bin`（用于外接 HDMI/DP 与 S0i3 DMUB 冷启动）会在下一步 `sudo bash scripts/install_ninpia.sh --cutover` 时**自动从本机 ACPI `VFCT` 表提取**；如宿主机固件未暴露 `VFCT`，也可在 Linux 下执行 `sudo cp /sys/kernel/debug/dri/0/amdgpu_vbios firmware/vbios.bin` 后放入 `firmware/`。

---

## 4. 编译、单元测试与只读预检

```bash
# 全量编译（自动读取本机 macOS Tahoe KernelCollections 生成精确 KPI ABI 头）
make build

# 运行全套 ASan+UBSan 单元测试 + Tahoe KC 100% KPI 符号验证 + VRAM/契约证明 + Clean-Room 审计
make test
```

确认输出 `ALL NINPIA TESTS, KPI CHECKS, PREFLIGHT, AND CLEAN-ROOM AUDITS PASSED!` 后再进行安装。

---

## 5. 原子安装与切换

```bash
# 自动探测 OpenCore ESP，完整备份原配置，写入 AuxKC / config.plist / LaunchDaemons / Metal & VCN Bundles
sudo bash scripts/install_ninpia.sh --cutover
```

- **多 ESP 机器显式指定 OpenCore 分区**：若机器上存在多个含 `EFI/OC/config.plist` 的 ESP（例如双盘/U 盘），脚本会拒绝盲猜并列出候选分区；请显式指定：
  ```bash
  OC_EFI_DEV=/dev/disk0s1 sudo bash scripts/install_ninpia.sh --cutover
  ```
- **安装器自动保护**：
  - 在修改 AuxKC 或 `config.plist` 前，强制校验 10 个核心微码齐全；缺任何一个都会在改动系统前直接退出。
  - 自动在 OpenCore 分区保留 `EFI/OC/config.plist.bak-YYYYMMDD-HHMMSS`，并在 `/Users/Shared/ninpia-backup-origin` 永久留存首次安装前的完整备份。
- 安装完成后重启电脑即可进入完整 `ninpia` 加速环境。

### 从旧版本升级指南

#### 场景 A：从老仓库（`mechrevo-wujie14-macos-tahoe` 旧版 `Phx*` 驱动栈）迁移到 `ninpia` 最新版（`v1.1.0+`）
1. **拉取新仓库并准备构建依赖**：
   ```bash
   git clone https://github.com/lhdswl/ninpia.git
   cd ninpia
   make deps          # 若本机已有旧微码目录，也可设 NINPIA_FW_DIR=/path/to/fw 复用
   ```
2. **编译并跑完所有门禁测试**：
   ```bash
   make build && make test
   ```
3. **一键原子切换（自动接管并完整备份）**：
   ```bash
   sudo bash scripts/install_ninpia.sh --cutover
   ```
   脚本会自动完成以下迁移工作（无需手工改 `config.plist`）：
   - 永久留存 `/Users/Shared/ninpia-backup-origin`（含原 `config.plist`、原 `AuxiliaryKernelExtensions.kc`、旧 `/L/E` 驱动与旧 `LaunchDaemons`）；
   - 在 OpenCore `config.plist` 中自动禁用旧 `Phx*` / `NootedRed` / `WhateverGreen` 并启用 `NinpiaS0ix.kext` + `NinpiaKMD.kext`（保留 `-v`）；
   - 重建纯净 `AuxiliaryKernelExtensions.kc`（仅含 `NinpiaDisplay.kext` 及现有 `AppleHDA`）、清理旧 `LaunchDaemons` 与旧 AV1 插件、并将菜单栏自动切换为 `NinpiaBar.app`。
4. **重启电脑**，执行下方第 6 节验证命令确认 `35/35` 与 `25/25` 全绿（如遇任何异常可随时 `sudo bash scripts/rollback_ninpia.sh` 一键无损回退）。

#### 场景 B：从早期 `ninpia` 提交 / `v1.0.x` 升级到最新版（`v1.1.0+`）
已有 `third_party/MacKernelSDK`、`third_party/mesa-aco` 和 `firmware/` 均完全兼容，**无需重跑 `make deps`**：
```bash
cd ninpia
git pull --ff-only
make build && make test
sudo bash scripts/install_ninpia.sh --update   # 同步更新 3 个 Kext、AuxKC、Metal/VCN Bundle、守护进程与 NinpiaBar
```
> 升级完成后**请重启电脑**，使新版 `NinpiaS0ix`、`NinpiaDisplay`（真硬件 DCN OTG VBL、通用 `DSCL0` HiDPI、`0x3B03` L1 TLB 卸载与关机 VMID15 排空）与 `NinpiaKMD`（16K/32K 动态页表池 + 硬件 CU 熔丝探测）生效；重启后首次冷启动 `ninpiaboot.sh` 会自动抓取本机面板的 S0i3 eDP 方案并执行 `vcn-prime` / `dcfrelax` 降压。

### 后续日常增量更新
- **仅更新用户态（Metal 3 / VCN / 工具守护 / NinpiaBar，无需重建 AuxKC 与重启）**：
  ```bash
  make build && sudo bash scripts/install_ninpia.sh --userspace
  ```
- **完整更新（含 Kext / AuxKC）**：
  ```bash
  make build && make test && sudo bash scripts/install_ninpia.sh --update
  ```

---

## 6. 重启后全量验收

```bash
# 1. 基础健康与子系统自检（目标 0 FAIL）
bash scripts/verify_ninpia.sh

# 2. 硬件在环（HIL）全栈压测（Kext UUID 一致性 / PSP+DMUB / 零拷贝 / Metal / HEVC+AV1+VP9）
sudo bash scripts/test_ninpia_hil.sh

# 3. 实时内核 sysctl 契约校验
make contracts
```

---

## 7. 应急救援与一键回滚

`ninpiaboot.sh` 内置单次启动看门狗：如果某次冷启微码初始化异常，系统会自动写入急停标记并回退安全启动。如需手动应急或完整卸载回滚：

- **在系统内一键完整回滚**（恢复原 `config.plist`、原 `AuxiliaryKernelExtensions.kc` 与原启动项）：
  ```bash
  sudo bash scripts/rollback_ninpia.sh
  ```
- **临时关闭 `NinpiaDisplay` 启动（保留 KMD / 基本显示排查）**：
  - 在 OpenCore 启动参数中临时加入 `-ninpiadisplayoff`，或执行 `sudo nvram ninpiafb-boot=0` / `sudo touch /Users/Shared/ninpia/boot-off`。
- **无法进入 macOS 时的离线恢复**：
  - 从 OpenCore Shell / macOS 恢复模式 / Linux 挂载您的 OpenCore ESP，将自动生成的 `EFI/OC/config.plist.bak-YYYYMMDD-HHMMSS` 覆盖回 `EFI/OC/config.plist` 即可恢复原引导。

---

## 8. 常见问题与外设 FAQ

- **Q：外设驱动（Wi-Fi / 蓝牙 / 声卡 / 触摸板）包含在 `ninpia` 中吗？**
  - 不包含。`ninpia` 专注 AMD APU 图形（Metal 3）、显示（DCN 4 头 + DRR + `DSCL0` HiDPI）、硬编硬解（VCN 4.0.2）与电源/睡眠（S0i3 + CLPC + CPPC）；Wi-Fi/BT、声卡（`AppleALC` / `SimpleHDA`）与 I2C 触摸板仍由您自己的 OpenCore EFI 提供。
- **Q：如何调整 HiDPI 缩放档位、关闭缩放或指定上报显存？**
  - 安装重启后可直接在 **系统设置 → 显示器** 切换各档 HiDPI（如 16:10 面板提供 4 档 HiDPI @ 原生/60 Hz）与 1x 原生分辨率。如需禁用 `DSCL0` 硬件缩放仅保留原生分辨率，在 `boot-args` 加 `-ninpia_scale_off`；如需自定义关于本机显存容量，可加 `ninpia_vram_mb=4096`。
- **Q：遇到问题如何提交 Issue 诊断日志？**
  - 点击顶部菜单栏 `NinpiaBar` → **系统驱动体检 → 📦 一键导出诊断日志包（提 Issue 专用）**（免输密码，自动生成脱敏报告并定位到桌面），或在终端运行 `bash /Users/Shared/ninpia/bin/ninpia_diag.sh`。
