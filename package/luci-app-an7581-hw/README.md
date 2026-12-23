# luci-app-an7581-hw

面向 **Airoha AN7581 / EN7581**（如 ZNXT ZN515XG-D）OpenWrt / PonWrt 平台的独立 LuCI 硬件状态监控页面。

安装后自动出现在 LuCI 网页端的 **状态 → 硬件状态**（`Status → Hardware Status`）菜单中。

## 功能概览

- **SoC / 四核 1.2GHz A53 负载与温度**：实时展示 `CPU0`~`CPU3` 占用率、总占用率、系统平均负载（`/proc/stat`、`/proc/loadavg`）、CPU 动态频率，以及 CPU、Die 与双频 Wi-Fi（`2.4G`/`5G`）温度传感器。
- **EN7572 BOSA 光功率 / 温度摘要**：读取 xPON 调试接口（`/sys/kernel/debug/airoha-xpon-pon0/`，不可用时自动回退 `ponctl --device pon0 status --json`）的 RX/TX 光功率、模块温度、供电电压与 ONU 注册状态（O1~O5）；未接入光纤时自动隐藏 `-40 dBm` 底噪，保留温度与电压读数。
- **双擎 PPE 与 QDMA 16K SRAM 引擎**：读取 `/sys/kernel/debug/ppe/{config,bind_rate}` 与 `/proc/net/nf_conntrack`（6 秒内存缓存，避免周期性扫描 debugfs 争抢 `ppe_lock` 自旋锁），实时展示 `PPE0`/`PPE1` 状态、5 包快速绑定门限（`L2B`/`L3`）、`16384` 条 SRAM 流表容量、活跃连接总数与 `[HW_OFFLOAD]` 硬件加速细分（`IPv4`/`IPv6`/`TCP`/`UDP`/`软加速`）、WAN 上/下行及 LAN/Wi-Fi 硬件转发吞吐（Mbps），以及四核 SMP 中断硬隔离（`CPU0 QDMA0 · CPU1 QDMA1 · CPU2 NPU/Wi-Fi · CPU3 USB`）、`RPS` 开关与 NPU 看门狗超时计数。
- **MT7916 无线硬件加速（WED1 TX + 98K NPU Direct RX）**：
  - 下行发送（`WED1`）：读取 `/sys/kernel/debug/wed1/txinfo` 与 `/sys/kernel/debug/ieee80211/phy{0,1}/mt76/tx_stats`，实时展示 `Ring0`（2.4G）与 `Ring1`（5G）硬发送 MSDU 包率（pps）、4096 Token 池、BA 失配与环索引；
  - 上行直通（`98K NPU`）：读取 `/sys/kernel/debug/ieee80211/phy1/mt76/npu_rx` 与 NPU 核心频率信息，展示 `8× RV32 @ 800MHz` 状态、PPE 建流学习计数、双频慢路径首包数、异常描述符计数与专用内存池（`PKT`/`RV32`/`BA`）。
- **物理内存与保留池摘要**：展示已用/总内存、保留内存与可用内存（`/proc/meminfo`），并从设备树 `reserved-memory` 读取 `QDMA0`/`QDMA1` 及 `NPU` 缓冲池大小。
- **物理网口实时速率（Mbps）**：展示 `PON0`、`LAN1`（自动识别 `EN8811H` 2.5G PHY 高亮）与 `LAN2`~`LAN4` 千兆网口的连接速率/双工、实时 `↓ 接收 / ↑ 发送（Mbps）` 与累计流量。
- **轻量高性能后端**：采用 OpenWrt 原生 `rpcd-mod-ucode` 插件（`ubus call luci.an7581-hw status`），常态零子进程 fork，3 秒自动轮询并支持手动刷新与浅色/深色 LuCI 主题自适应。

## 在 OpenWrt 中集成使用

### 方式一：直接放入 `package/` 目录

```bash
cd /path/to/openwrt
git clone https://github.com/czghzh/luci-app-an7581-hw.git package/luci-app-an7581-hw
```

### 方式二：通过 `feeds.conf` 引入

在 `feeds.conf` 中添加：

```text
src-git an7581_hw https://github.com/czghzh/luci-app-an7581-hw.git
```

然后更新并安装 feed：

```bash
./scripts/feeds update an7581_hw
./scripts/feeds install -a -p an7581_hw
```

### 勾选编译

运行 `make menuconfig`，在菜单中勾选：

- `LuCI` → `3. Applications` → `luci-app-an7581-hw`
- `LuCI` → `3. Applications` → `luci-i18n-an7581-hw-zh-cn`（简体中文语言包）

或在机型的 `DEVICE_PACKAGES` 中直接加入：

```makefile
luci-app-an7581-hw luci-i18n-an7581-hw-zh-cn
```

## 目录结构

```text
luci-app-an7581-hw/
├── Makefile
├── LICENSE
├── README.md
├── htdocs/luci-static/resources/view/an7581-hw/
│   ├── status.js
│   └── status.css
├── po/
│   ├── templates/an7581-hw.pot
│   └── zh_Hans/an7581-hw.po
└── root/usr/share/
    ├── luci/menu.d/luci-app-an7581-hw.json
    └── rpcd/
        ├── acl.d/luci-app-an7581-hw.json
        └── ucode/an7581-hw.uc
```
