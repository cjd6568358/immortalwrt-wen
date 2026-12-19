<div align="center">

# PonWrt (ImmortalWrt) for ZTE ZX279131 / ZX279132 / ZX279133 & Airoha AN7581

**面向 ZTE ZX279131 / ZX279132 / ZX279133 与 Airoha AN7581 系列 PON 光猫平台的开源固件仓库**

[![SoC](https://img.shields.io/badge/SoC-ZX279131%20%7C%20ZX279132%20%7C%20ZX279133%20%7C%20AN7581-blue.svg)](#芯片平台支持矩阵)
[![Arch](https://img.shields.io/badge/Arch-AArch64%20(Cortex--A53)-orange.svg)](#核心特性与驱动支持)
[![Base](https://img.shields.io/badge/Base-ImmortalWrt%20(apk)-brightgreen.svg)](#编译指南)
[![License](https://img.shields.io/badge/License-GPL--2.0-lightgrey.svg)](#许可协议)

</div>

---

## ⚠️ 免责声明

本项目仅用于开源研究与技术学习。刷写固件或修改 PON 相关参数存在变砖、数据丢失或无法注册的风险，操作前请务必完整备份原厂闪存及校准/身份分区数据。使用者应自行确保相关操作符合当地法律法规及运营商要求，切勿用于未经授权的网络接入或冒用他人设备身份。

---

## 项目简介

本仓库基于 **ImmortalWrt**（Linux `6.18` / `apk` 包管理器），面向 **ZTE ZX279131 / ZX279132 / ZX279133** 以及 **Airoha AN7581** 系列 ARM64 PON 光猫平台进行深度开源适配与持续维护。

默认系统信息：
- **默认主机名**：`PonWrt`（管理地址 `http://192.168.1.1`，用户名 `root`，默认无密码）
- **默认 Wi-Fi 名称**：`PonWrt-2.4G` / `PonWrt-5G`

仓库实现了完整的主线化外设驱动、xPON 光模块与 OMCI/OAM 协议栈、有线/无线全链路硬件卸载加速（`PP` / `NP (PPU)` / `WOE v1 & v2` / `PPE + WED + NPU`）、专属 LuCI 硬件状态页、安全双分区 BootWeb 切换以及 `custom-kit` 增强工具套件。

---

## 芯片平台支持矩阵

| SoC 型号 | 架构 | 适配状态 | 核心能力说明 |
| :--- | :--- | :---: | :--- |
| **ZTE ZX279131** | ARM64 (Cortex-A53) | ✅ 已支持 | 10G PON、`PP` 硬件流卸载、双 PCIe Wi-Fi、USB 3.0/2.0、`luci-app-zx279131-hw` |
| **ZTE ZX279132** | ARM64 (Cortex-A53) | ✅ 已支持 | GPON、`NP (PPU)` 硬件流卸载、`WOE v1` 无线硬件加速、PVT 温度传感、`luci-app-zx279132-hw` |
| **ZTE ZX279133** | ARM64 (Cortex-A53) | ✅ 已支持 | 10G XG-PON / GPON、`NP (PPU)` 硬件流卸载、`WOE v2` 无线硬件加速、PVT 温度传感、`luci-app-zx279133-hw` |
| **Airoha AN7581** | ARM64 (Cortex-A53) | ✅ 已支持 | 10G PON、`PPE` 硬件流卸载、MT7916 `WED + NPU` 无线硬件加速 |

---

## 已适配设备列表

| 品牌 / 型号 | Target Profile | SoC | 内存 / 闪存 | 网络与扩展接口 | 适配状态 |
| :--- | :--- | :--- | :--- | :--- | :---: |
| **ZTE F7610U / F4610U** | `zte_f7610u` | ZX279131 | 512MB RAM / SPI-NAND | 10G PON + 1×2.5GbE + 3×1GbE + MT7916 Wi-Fi 6 + USB 3.0 + USB 2.0 | ✅ 已支持 |
| **ZTE F7610M0** | `zte_f7610m0` | ZX279131 | 512MB RAM / SPI-NAND | 10G PON + 1×2.5GbE + 3×1GbE + MT7916 Wi-Fi 6 + USB 3.0 + USB 2.0 | ✅ 已支持 |
| **ZTE ZXHN G7615 (CMCC)** | `zte_g7615-cmcc` | ZX279132 | 512MB RAM / SPI-NAND | GPON + 1×2.5GbE + 3×1GbE + MT7916 Wi-Fi 6 + USB 3.0 | ✅ 已支持 |
| **ZTE HX5-FM1Pro** | `zte_hx5-fm1pro` | ZX279132 | 512MB RAM / SPI-NAND | GPON + 1×2.5GbE + 3×1GbE + MT7916 Wi-Fi 6 + USB 3.0 | ✅ 已支持 |
| **ZTE ZXHN G7615AV5** | `zte_g7615av5` | ZX279133 | 512MB RAM / SPI-NAND | 10G PON + 1×2.5GbE + 3×1GbE + MT7916 Wi-Fi 6 + USB 3.0 | ✅ 已支持 |
| **ZTE ZXHN G7611V2** | `zte_g7611v2` | ZX279133 | 512MB RAM / SPI-NAND | 10G PON + 4×1GbE + MT7916 Wi-Fi 6 + USB 3.0 | ✅ 已支持 |
| **ZNXT ZN515XG-D** | `znxt_zn515xg-d` | AN7581 | 512MB/1GB RAM / SPI-NAND | 10G PON + 1×2.5GbE + 3×1GbE + MT7916 Wi-Fi 6 (WED/NPU) + USB 3.0 | ✅ 已支持 |

> 💡 同时保留了 ImmortalWrt 上游 `airoha` 子目标（`en7523` / `an7581` / `an7583`）中的原有设备定义。欢迎提交更多设备硬件信息、DTS 或 Pull Request。

---

## 核心特性与驱动支持

### 1. 基础平台与外设驱动
- **时钟、总线与外设**：完整支持时钟控制器、UART 串口、I2C 控制器、GPIO 与移位寄存器 GPIO（如 G7615AV5）、PCIe、USB 3.0 (DWC3) / USB 2.0 (DWC2) 存储与外设。
- **存储与闪存**：内置 SPI-NAND 驱动（兼容常见闪存颗粒），支持 UBI 卷管理与 `sysupgrade` 在线升级。
- **按键、LED 与温控**：支持 Reset / Wi-Fi / LED 开关按键、全套状态指示灯，以及 ZX279132/ZX279133 片上 PVT 温度传感器。
- **原厂参数读取**：开机自动解析 `parameter-tags` / 原厂校准分区读取 MAC 地址与无线校准数据。

### 2. 有线 / 无线全链路硬件加速
- **ZX279131**：`zx279131_eth` + `zx279131_pp_offload`（`PP` 硬件流卸载）。
- **ZX279132 / ZX279133**：`zx279132_eth` + `zx279132_np_offload`（`NP PPU + SE_SMMU0`）+ `zx279132_woe`（`WOE v1 / WOE v2` 无线 TX 硬件卸载，已修复 ZX279133 `QMG`/`RED`/`TKPLA` 大流量缓冲回收问题）。
- **Airoha AN7581**：`PPE` 硬件流卸载 + MT7916 `WED + NPU`（98K 固件）无线加速。
- **统一网络加速接口**：原生对接 `firewall4` / `nftables` Flowtable 与网桥流表加速（支持 IPv4 / IPv6、PPPoE、VLAN、Wi-Fi 转发），集成 FullCone NAT。

### 3. xPON 光猫协议栈与 Web 管理
- **内核光猫驱动**：内置 `kmod-zx279131-xpon`、`kmod-zx279132-xpon`、`kmod-zx279133-xpon` 与 `pon_drivers`（`kmod-airoha-xpon`），支持 Semtech GN28L95 / GN28L96 / GN28L97 等 BOSA 光前端监控与控制。
- **用户态与 LuCI 管理**：集成 [`pon_userspace`](https://github.com/czghzh/openwrt-pon-userspace)（`airoha-pond`、`airoha-ponctl`、`luci-app-pon`），可在 LuCI 网页直接配置运营商注册码、SN、PON 模式、OMCC 版本、PON MAC 覆盖及华为扩展 OMCI ME。

### 4. 专属 LuCI 硬件状态页
- `luci-app-zx279131-hw` / `luci-app-zx279132-hw` / `luci-app-zx279133-hw`：在 LuCI 实时查看 `PP` / `NP` / `WOE` 硬件流表计数、端口硬件吞吐、光模块状态、芯片温度及系统信息。

### 5. 安全双系统引导与进阶工具套件
- **分区只读保护与 BootWeb 切换**：DTS 默认只读保护 `u-boot` 与 `kernel1`，内置 `zx-boot`（`zx_bootweb_ctl`）支持在 PonWrt 与 BootWeb 刷机/救砖环境间安全切换。
- **进阶增强套件 [`custom-kit/`](custom-kit/README.md)**：提供 **BTF / BPF LSM（支持 `daed` 等 eBPF 应用）**、**本机离线签名 `/www/kmods` `apk` 软件源构建** 与 **国内镜像源优化** 脚本，并自动屏蔽公网镜像不存在的自定义源条目。

---

## 编译指南

### 1. 安装编译依赖

建议使用 **Ubuntu 22.04 / 24.04** 或 **Debian 12**（64 位区分大小写文件系统，**请勿使用 `root` 用户直接编译**）：

```bash
sudo apt update -y
sudo apt install -y ack antlr3 asciidoc autoconf automake autopoint binutils bison build-essential \
  bzip2 ccache clang cmake cpio curl device-tree-compiler ecj fastjar flex gawk gettext gcc-multilib \
  g++-multilib git gnutls-dev gperf haveged help2man intltool lib32gcc-s1 libc6-dev-i386 libelf-dev \
  libglib2.0-dev libgmp3-dev libltdl-dev libmpc-dev libmpfr-dev libncurses-dev libpython3-dev \
  libreadline-dev libssl-dev libtool libyaml-dev libz-dev lld llvm lrzsz mkisofs msmtp nano \
  ninja-build p7zip p7zip-full patch pkgconf python3 python3-pip python3-ply python3-docutils \
  python3-pyelftools qemu-utils re2c rsync scons squashfs-tools subversion swig texinfo uglifyjs \
  upx-ucl unzip vim wget xmlto xxd zlib1g-dev zstd
```

或使用 ImmortalWrt 官方一键依赖安装脚本：

```bash
sudo bash -c 'bash <(curl -s https://build-scripts.immortalwrt.org/init_build_environment.sh)'
```

### 2. 拉取源码并更新 Feeds

```bash
git clone https://github.com/czghzh/immortalwrt-wen.git
cd immortalwrt-wen

./scripts/feeds update -a
./scripts/feeds install -a
```

### 3. 配置目标平台与设备

```bash
make menuconfig
```

在菜单中选择对应的 **Target System** 与 **Target Profile**：
- `ZTE ZX279131 (Cortex-A53)`：`zte_f7610u` / `zte_f7610m0`
- `ZTE ZX279132 (Cortex-A53)`：`zte_g7615-cmcc` / `zte_hx5-fm1pro`
- `ZTE ZX279133 (Cortex-A53)`：`zte_g7615av5` / `zte_g7611v2`
- `Airoha ARMv8`（`an7581`）：`znxt_zn515xg-d`

> 💡 如需开启 **BTF / BPF LSM（`daed` 依赖）** 或生成本机离线签名 `/www/kmods` 软件源，可执行：
> ```bash
> ./custom-kit/scripts/install-overlay.sh --merge-config
> ```
> 详见 [`custom-kit/README.md`](custom-kit/README.md)。

### 4. 下载源码与编译

```bash
make download -j$(nproc)
make -j$(nproc)
```

若编译遇到报错，可使用单线程详细输出定位问题：

```bash
make -j1 V=s
```

### 5. 编译产物说明

编译产物位于 `bin/targets/<target>/<subtarget>/`（如 `bin/targets/zx279133/generic/`、`bin/targets/airoha/an7581/`）：

| 文件后缀 | 说明 |
| :--- | :--- |
| `*-factory-ubi.bin` | UBI 工厂镜像，用于首次通过 BootWeb 刷入目标分区 |
| `*-sysupgrade.bin` | Sysupgrade 升级包，用于通过 LuCI 或 `sysupgrade` 在线保留配置升级 |
| `*-initramfs-uImage.itb` | 内存启动调试镜像 |

---

## 相关仓库

- **BootWeb 引导与救砖**：[czghzh/ZTE-BootWeb](https://github.com/czghzh/ZTE-BootWeb)
- **PON 用户态与 LuCI 管理**：[czghzh/openwrt-pon-userspace](https://github.com/czghzh/openwrt-pon-userspace)
- **PON 内核驱动**：[czghzh/openwrt-pon-drivers](https://github.com/czghzh/openwrt-pon-drivers)
- **ImmortalWrt 上游**：[immortalwrt/immortalwrt](https://github.com/immortalwrt/immortalwrt)
- **PonWrt 上游参考**：[pbs05/ponwrt](https://github.com/pbs05/ponwrt)

---

## 许可协议

本项目遵循 **GPL-2.0-only** 开源许可协议，详见 [COPYING](COPYING) 与 [LICENSES](LICENSES)。
