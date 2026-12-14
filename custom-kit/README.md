# OpenWrt 通用增强套件（BTF / DAED、本机离线 `kmods` 源、`apk` 软件源与签名全解析）

`custom-kit/` 位于 OpenWrt 源码根目录下，整理了一套**不绑定具体机型、可直接复用到任意 OpenWrt 设备（`aarch64` / `x86_64` / `riscv64` 等）**的配置片段、覆盖文件与自动化脚本，解决以下核心问题：

1. **BTF / BPF LSM 与 DAED（含 OpenClash / Nikki / TProxy）内核及模块支持**；
2. **本机离线 `/www/kmods` 软件源自动构建与按需裁剪**（彻底消除自编译固件因内核 `vermagic` 不一致无法在线安装 `kmod-*` 的问题）；
3. **`apk` 在线镜像源配置、自定义平台 `404` 屏蔽与默认官方 `dnsmasq` 配置**；
4. **`apk` 仓库索引、软件包及第三方镜像源的完整签名/验签机制**。

---

## 目录结构

```text
custom-kit/
├── README.md                                       # 本文档
├── configs/
│   ├── btf-daed.diffconfig                         # BTF / BPF LSM / DAED / 透明代理顶层 .config 片段
│   ├── kernel-btf-lsm.config                       # Linux 6.x 内核级 BTF / LSM 参考配置片段
│   └── apk-repos-and-dns.diffconfig                # PKU ImmortalWrt 源 + 默认官方 dnsmasq 片段
├── overlay/
│   └── etc/
│       ├── apk/keys/immortalwrt-snapshots.pem      # ImmortalWrt snapshots 官方公钥
│       └── uci-defaults/97-custom-apk-defaults     # 首次开机自动设置时区、中文与 http://127.0.0.1/kmods 源
└── scripts/
    ├── install-overlay.sh                          # 一键安装覆盖文件（并可选合并 diffconfig）
    ├── kmod-filter.py                              # 通用 kmod-*.apk 裁剪与完整依赖闭包计算工具
    └── build-kmods-repo.sh                         # 通用本机离线 /www/kmods 仓库构建与签名脚本
```

---

## 一、BTF / BPF LSM 与 DAED（及透明代理）支持

### 1. 为什么必须单独配置 BTF 与 LSM
- `daed`（以及现代 `eBPF CO-RE` 工具）运行依赖内核导出 `/sys/kernel/btf/vmlinux`（**BTF**）以及将 `bpf` 加入内核安全模块链表（**BPF LSM**）。
- OpenWrt 默认未启用 `DEBUG_INFO_BTF`、`BPF_LSM` 和 `SECURITY_NETWORK`，且需要主机编译工具 `pahole`（`CONFIG_DWARVES=y`）。

### 2. 配置项说明
本套件提供两份配套配置：
- 顶层配置片段：[configs/btf-daed.diffconfig](configs/btf-daed.diffconfig)
- 内核级参考片段（当需要核对 `target/linux/generic/config-6.x` 或对应平台的 `config-6.x` 时使用）：[configs/kernel-btf-lsm.config](configs/kernel-btf-lsm.config)

关键配置与核心模块作用：

| 配置项 / 模块 | 作用说明 |
|---|---|
| `CONFIG_DWARVES=y` | 编译主机端 `pahole`，负责生成内核与模块的 BTF 段 |
| `CONFIG_KERNEL_DEBUG_INFO=y`<br>`CONFIG_KERNEL_DEBUG_INFO_BTF=y`<br>`CONFIG_KERNEL_DEBUG_INFO_BTF_MODULES=y`<br>`# CONFIG_KERNEL_DEBUG_INFO_REDUCED is not set` | 生成完整 `/sys/kernel/btf/vmlinux` 与 `.ko` BTF 信息，禁止精简调试信息导致类型丢失 |
| `CONFIG_BPF_LSM=y`、`CONFIG_KERNEL_SECURITY=y`<br>`CONFIG_KERNEL_SECURITY_NETWORK=y`<br>`CONFIG_LSM="lockdown,yama,loadpin,safesetid,integrity,bpf"` | 激活 `BPF_LSM` 与网络 LSM 挂钩（`daed` 进行进程识别与分流控制必需） |
| `CONFIG_KERNEL_XDP_SOCKETS=y`、`kmod-xdp-sockets-diag` | AF_XDP 套接字及诊断接口 |
| `kmod-sched-core`、`kmod-sched-bpf`（对应内核 `NET_CLS_BPF` / `NET_ACT_BPF`） | `tc` cls_bpf / act_bpf 钩子，用于 `daed` 流量劫持与重定向 |
| `kmod-veth`、`kmod-tun` | 虚拟以太网对与 TUN 隧道接口 |
| `kmod-nft-tproxy`、`kmod-nft-socket`、`kmod-nf-tproxy`、`kmod-nf-socket`、`kmod-nf-conntrack-netlink` | OpenClash / Nikki / sing-box / TProxy 透明代理与连接追踪 |
| `kmod-inet-diag`、`kmod-netlink-diag`、`libstdcpp`、`libgomp` | 网络诊断及常见 C++/OpenMP 第三方插件运行时库 |
| `CONFIG_ALL_KMODS=y` | 全量编译当前平台所有 `kmod-*.apk`（再配合下方离线源裁剪脚本按需打包进固件，不浪费闪存又保证任何插件都能就地补全驱动） |

### 3. 在设备端自检 BTF 与 BPF LSM 是否已就绪
刷机启动后在路由器 SSH 执行：
```sh
# 1. 必须存在 vmlinux BTF 文件
ls -lh /sys/kernel/btf/vmlinux

# 2. bpf 必须出现在激活的 LSM 列表中（输出例如：lockdown,yama,loadpin,safesetid,integrity,bpf）
cat /sys/kernel/security/lsm
```

---

## 二、通用本机离线 `/www/kmods` 软件源构建方法

### 1. 原理
OpenWrt 内核模块（`kmod-*.apk`）严格校验 **`kernel vermagic`**（版本号 + 内核配置哈希）。自行修改内核配置（例如开启了 `BTF`/`BPF_LSM`）后，官方/第三方软件源里的 `kmod-*` 会因 `kernel` 签名哈希不匹配而无法安装。

将本机编出的适用 `kmod-*.apk` 及目标架构基础运行库签名打包进固件的 `/www/kmods/`，并通过设备自带的 `uhttpd` 在 **`http://127.0.0.1/kmods/packages.adb`** 提供本地 HTTP 源，即可完美离线安装所有内核模块。

### 2. 自动化构建脚本用法
确保已完整执行过至少一轮 `make -j$(nproc)` 后，在源码根目录运行：

```sh
# 通用默认模式（自动读取 .config 中的 BOARD 与 SUBTARGET，自动扫描 rootfs 内置 .ko，
# 剔除声卡/显卡/蓝牙/CAN/ISDN 等无头设备无关模块并保持依赖完全闭合）
./custom-kit/scripts/build-kmods-repo.sh
```

常用可选参数：
```sh
# 1. 全量收录当前平台所有 kmod（适合空间充裕的 x86_64 软路由或大容量闪存设备）
./custom-kit/scripts/build-kmods-repo.sh --mode all

# 2. 在默认裁剪基础上再额外排除特定驱动（按 kmod- 后的短名正则匹配）
./custom-kit/scripts/build-kmods-repo.sh --extra-drop 'mt7601u|rtl8.*|ata.*|sata-.*'

# 3. 强制保留某些驱动（优先级高于 --extra-drop）
./custom-kit/scripts/build-kmods-repo.sh --extra-keep 'wireguard|usb.*'

# 4. 指定输出到其它临时目录（例如独立挂载到 NAS/HTTP 服务器给同批次设备复用）
./custom-kit/scripts/build-kmods-repo.sh --output /tmp/my-kmods-repo
```

### 3. 重新封装进固件（⚠️ 防双重 `initramfs` 关键步骤）
生成 `<openwrt>/files/www/kmods/` 后，需要将覆盖层重新打包进固件镜像：

- **若你的目标平台同时启用了 `CONFIG_TARGET_ROOTFS_INITRAMFS=y` 与 `CONFIG_TARGET_ROOTFS_SQUASHFS=y`**（许多嵌入式平台如 SPI-NAND 设备默认如此），**二次打包前必须重置内核 `initramfs` 中间产物**，否则会把整个 `/www/kmods` 二次压入内核造成镜像异常膨胀甚至内核损坏：
  ```sh
  # 自动定位目标平台的内核构建目录 KDIR（例如 linux-6.18.64）
  BOARD=$(sed -n 's/^CONFIG_TARGET_BOARD="\([^"]*\)"/\1/p' .config | head -n 1)
  SUBTARGET=$(sed -n 's/^CONFIG_TARGET_SUBTARGET="\([^"]*\)"/\1/p' .config | head -n 1)
  TARGET_DIR=$(ls -d build_dir/target-*/linux-${BOARD}_${SUBTARGET})
  KDIR=$(ls -d "$TARGET_DIR"/linux-* | head -n 1)

  cp "$KDIR/.config.set" "$KDIR/.config"
  rm -f "$KDIR/usr/built-in.a" "$KDIR/usr/initramfs_data.cpio"* \
        "$KDIR/arch"/*/boot/Image* "$KDIR/vmlinux"* "$TARGET_DIR"/.image*

  make package/install target/linux/install checksum -j$(nproc)
  ```
- 若你的目标平台**未**同时开启 `INITRAMFS`，直接运行：
  ```sh
  make package/install target/linux/install checksum -j$(nproc)
  ```

---

## 三、`apk` 软件源配置与默认 `dnsmasq` 说明

### 1. 国内高速镜像源替换（ImmortalWrt PKU 镜像）
原版 OpenWrt 官方仅镜像正式版 `releases/`，国内镜像站（如北大 `mirrors.pku.edu.cn`）通常不提供 `openwrt/snapshots/` 会返回 `HTTP 404`；而 **ImmortalWrt `snapshots`** 在国内镜像站完整同步（见 [configs/apk-repos-and-dns.diffconfig](configs/apk-repos-and-dns.diffconfig)）：
```ini
CONFIG_IMAGEOPT=y
CONFIG_VERSIONOPT=y
CONFIG_VERSION_REPO="https://mirrors.pku.edu.cn/immortalwrt/snapshots"
```
并在固件 `/etc/uci-defaults/97-custom-apk-defaults` 中自动向 `/etc/apk/repositories.d/customfeeds.list` 写入本机源 `http://127.0.0.1/kmods/packages.adb`。

### 2. 自定义目标平台如何屏蔽不存在的远端源 `404`
如果某个新适配平台在远端镜像站并不存在 `targets/<board>/<subtarget>/packages` 与 `kmods/`，可在 [include/feeds.mk](../include/feeds.mk) 的 `FeedSourcesAppendAPK` / `FeedSourcesAppendOPKG` 中对该平台（`$(filter <你的BOARD>,$(BOARD))`）自动加上 `# ` 注释，避免 `apk update` 每次报告 `404`。此外，在 `.config` 中将未发布到公网的自定义 feed 设为 `CONFIG_FEED_<feed名>=m`（如 `CONFIG_FEED_pon_userspace=m`），也会自动注释掉该条远端源。

### 3. 默认使用官方精简版 `dnsmasq`
默认配置使用 OpenWrt 官方精简版 `dnsmasq`（见 [configs/apk-repos-and-dns.diffconfig](configs/apk-repos-and-dns.diffconfig)）：
```ini
CONFIG_PACKAGE_dnsmasq=y
# CONFIG_PACKAGE_dnsmasq-full is not set
```
如后续需要安装强制依赖 `dnsmasq-full` 的代理插件（例如 `luci-app-openclash`），可在编译前手动将配置改为 `# CONFIG_PACKAGE_dnsmasq is not set` 与 `CONFIG_PACKAGE_dnsmasq-full=y`（避免在线替换时因依赖中断引起 `127.0.0.1:53` 解析异常）。

---

## 四、软件源与软件包的签名与验签机制（重要）

OpenWrt 迁移至 **`apk`（ADB v3 格式）** 后，使用 **ECDSA (`prime256v1`) 公私钥对** 对软件源索引与安装包进行强校验。只有理解以下机制，才不会出现 `UNTRUSTED signature`、`packages.adb` 验签失败或包体损坏问题：

### 1. OpenWrt 编译树的默认签名密钥对
查看源码中 [package/Makefile](../package/Makefile) 与 [package/base-files/Makefile](../package/base-files/Makefile) 可知：
- 第一次启用 `CONFIG_USE_APK=y` 编译包时，OpenWrt 会在源码根目录自动生成一对 ECDSA `prime256v1` 密钥：
  - 私钥：`private-key.pem`（已被 `.gitignore` 忽略，**切勿提交到 Git**）
  - 公钥：`public-key.pem`
- **自动内置机制（注意 `CONFIG_BUILDBOT` 坑！）**：
  - 当**未**开启 `CONFIG_BUILDBOT`（默认本地编译）时，`package/base-files/Makefile` 会自动将根目录的 `public-key.pem` 拷贝进固件 `/etc/apk/keys/public-key.pem`，设备开机就能天然信任由本机 `private-key.pem` 签出的仓库！
  - 如果你开启了 `CONFIG_BUILDBOT=y`，`base-files` **不会**自动把 `public-key.pem` 打进固件；此时必须手动把对应公钥复制到 `files/etc/apk/keys/<自定义名>.pem`（权限 `0644`）。

### 2. 为何“只签 `packages.adb` 索引”，而不要对 `.apk` 本身跑 `adbsign`
在自定义离线源（如 `/www/kmods`）或自建 HTTP 软件源中，构造命令为：
```sh
staging_dir/host/bin/apk mkndx \
    --allow-untrusted \
    --keys-dir "$TOPDIR" \
    --sign-key "$TOPDIR/private-key.pem" \
    --output packages.adb \
    *.apk
```
必须记住三条铁律：
1. **只对索引 `packages.adb` 签名，切勿对单个 `.apk` 重复运行 `apk adbsign`**：OpenWrt 编译出来的 `apk v3` 包如果再经过某些版本 `adbsign` 改写，会把内部 `data` 块写坏；正确做法是在 `mkndx` 时让索引包含每个 `.apk` 的 SHA 校验摘要，再由 `--sign-key` 给 `packages.adb` 本身签名（这与 OpenWrt [package/Makefile](../package/Makefile) 官方逻辑一致）。
2. **`--allow-untrusted` 与 `--keys-dir` 缺一不可**：
   - `--allow-untrusted` 允许 `mkndx` 收录未独立签名的 `.apk` 文件进入索引并记录其完整性校验；
   - `--keys-dir "$TOPDIR"` 告诉 `apk` 从哪里定位签名证书上下文——**如果不传 `--keys-dir`，`apk mkndx` 有时会静默跳过写入 `# sig` 签名块！**
3. **生成后务必用 `adbdump` 验证签名块存在**：
   ```sh
   staging_dir/host/bin/apk adbdump packages.adb | grep '^# sig'
   ```
   能看到至少一行 `# sig ...` 输出，才说明索引真正签名成功。

### 3. 信任第三方软件源（如 PKU ImmortalWrt 镜像）
`apk update` 时，`apk` 会读取远端 `packages.adb` 内的 `# sig` 块及所依赖公钥指纹，并在设备本机 `/etc/apk/keys/` 中按公钥内容或文件名比对信任：
- 若缺少对应源的公钥，`apk update` 会报错 `ERROR: ...: UNTRUSTED signature` 或校验拒绝。
- 本套件已内置 [overlay/etc/apk/keys/immortalwrt-snapshots.pem](overlay/etc/apk/keys/immortalwrt-snapshots.pem)，安装后即可直接信任 ImmortalWrt `snapshots` 镜像（无需额外 `--allow-untrusted`）。
- 若日后要接入其它第三方软件源（例如 `istoreos` 或私人镜像站），只需向源维护者获取其 ECDSA 公钥 `.pem`（`-----BEGIN PUBLIC KEY-----`），以任意不冲突的名字放入 `files/etc/apk/keys/<repo-name>.pem`（`0644`）即可；在设备端可用如下命令查看一个本地 `packages.adb` 的签名详情：
  ```sh
  apk adbdump /www/kmods/packages.adb | head -n 20
  ```

### 4. 如何生成并固定使用自己的长期签名密钥（多机/CI 推荐）
每次更换编译机或重新克隆源码目录时，OpenWrt 若重新生成随机 `private-key.pem`，会导致旧固件里的设备无法直接信任新编出的增量包。团队/多设备维护时建议预先生成一对固定密钥保存好：
```sh
# 1. 生成 ECDSA prime256v1 私钥与公钥（OpenWrt apk 标准曲线）
openssl ecparam -name prime256v1 -genkey -noout -out private-key.pem
openssl ec -in private-key.pem -pubout > public-key.pem

# 2. 放入源码根目录用于编译与 build-kmods-repo.sh 签名（已由 .gitignore 忽略，不要提交）
cp private-key.pem public-key.pem /path/to/openwrt/

# 3. 额外分发一份公钥到固件覆盖层，确保即使设备换了编译环境仍能互信
install -Dm644 public-key.pem /path/to/openwrt/files/etc/apk/keys/my-custom-repo.pem
```

---

## 五、任意新设备快速接入五步指南

```sh
# 第一步：进入你的 OpenWrt 源码根目录并先选好目标设备（假设已有基础 .config）
cd /path/to/openwrt
make menuconfig   # 或 cp 你的设备 diffconfig .config

# 第二步：一键写入公钥与开机源脚本，并合并 BTF/DAED、PKU 源、官方 dnsmasq 配置
./custom-kit/scripts/install-overlay.sh --merge-config

# （可选）若在 include/feeds.mk 需要屏蔽自定义平台在公网镜像不存在的源，按第三节修改对应 $(BOARD) 判断

# 第三步：完整编译（生成所有 kmod-*.apk、host apk 工具与默认密钥）
make -j$(nproc)

# 第四步：自动检测平台并构建签名版 /www/kmods 离线源
./custom-kit/scripts/build-kmods-repo.sh

# 第五步：清理双重 initramfs 缓存（若启用了 INITRAMFS+SQUASHFS）并重新打包固件
BOARD=$(sed -n 's/^CONFIG_TARGET_BOARD="\([^"]*\)"/\1/p' .config | head -n 1)
SUBTARGET=$(sed -n 's/^CONFIG_TARGET_SUBTARGET="\([^"]*\)"/\1/p' .config | head -n 1)
TARGET_DIR=$(ls -d build_dir/target-*/linux-${BOARD}_${SUBTARGET})
KDIR=$(ls -d "$TARGET_DIR"/linux-* | head -n 1)
cp "$KDIR/.config.set" "$KDIR/.config"
rm -f "$KDIR/usr/built-in.a" "$KDIR/usr/initramfs_data.cpio"* \
      "$KDIR/arch"/*/boot/Image* "$KDIR/vmlinux"* "$TARGET_DIR"/.image*
make package/install target/linux/install checksum -j$(nproc)
```

---

## 六、刷机后路由器端实测命令

```sh
# 1. 验证 BTF 与 BPF LSM 就绪
ls -lh /sys/kernel/btf/vmlinux && cat /sys/kernel/security/lsm

# 2. 验证本机签名离线源与远端镜像源均可正常刷新（均应无 UNTRUSTED / 404 错误）
apk update

# 3. 验证核心模块与工具可离线直接安装（不需要联网即可从 127.0.0.1/kmods 安装）
apk add kmod-sched-bpf kmod-xdp-sockets-diag kmod-veth

# 4. 联网后直接安装 DAED 或其它需要 BTF/nftables 的插件
apk add luci-app-daed luci-i18n-daed-zh-cn
```
