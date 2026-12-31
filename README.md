# cmi-ios27

将 **iOS 27.3 (`24C69`, 4KB 非 PAC ARM64)** 移植至 **小米 10 Pro（代号 `cmi`，高通 SM8250 / 骁龙 865 / Adreno 650）** 的开源内核补丁、自研驱动、现代双系统引导器（UniXNU v2.0）与自动化刷机工具集合。

> **合规声明**：本仓库**仅包含纯源码、内核补丁与自动化脚本**，**不提供任何 Apple 专有系统镜像（IPSW / rootfs / dyld_shared_cache / kext）或高通私有固件（Modem / Wi-Fi / BT / ADSP / SLPI）**。用户需自行从官方渠道下载公开源码与 IPSW，并在刷机时从自己的真机现场提取本机高通固件完成组装。

---

## 一、项目特性与硬件适配矩阵

| 子系统 | 状态 | 实现说明 |
|---|---|---|
| CPU / 内存 / 存储 | 已完成 | Kryo 585 8 核满血调度、UFS 3.0 存储、统一 8 GB 内存基线（兼容 8GB/12GB 机型）、首次开机 APFS 自动扩容 |
| 显示与背光 | 已完成 | 原生 `1080x2340 @ 90Hz` AMOLED 直出、DPU VIG0 零拷贝直扫、硬件 VSYNC 锁相、DSI TPG 背光调光 |
| 触控与按键 | 已完成 | STMicroelectronics `FTS521` I2C 触控驱动、电源/音量按键、长按滑动关机（PSCI 断电） |
| 图形加速 (GPU) | 已完成 | Adreno 650（670 MHz + LLCC 系统缓存 + IO 一致性）、KMD + Turnip + `NativeAdrenoMetal`（Metal / OpenGL ES / 视频硬解） |
| Wi-Fi & 蓝牙 | 已完成 | QCA6390 原生 Wi-Fi 6（含 SSR 防护）与蓝牙 5.1（支持开关、切换网络、蓝牙音频连接） |
| 5G 基带与通话 | 已完成 | SDX55M 5G 基带：支持 5G/4G 数据上网、VoLTE 语音通话（含 ADSP 扬声器音频通路）与短信收发 |
| GPS 定位 | 已完成 | 独立 GPS 守护进程（`cmi-gpsd`），原生「地图」「天气」定位可用 |
| 影像系统 | 已完成 | 前后双摄原生驱动（后置 108MP `S5KHMX` + 光学对焦 / 前置 20MP `S5K3T2`） |
| 音频、传感与红外 | 已完成 | ADSP 扬声器音频通路、SLPI 陀螺仪/加速度/气压/光距传感器、原生红外遥控应用（`CMIRemote.app`） |
| 系统生态 | 已完成 | Apple ID 登录、iCloud 同步、App Store 浏览下载与免 Mac 本地凭据解码运行 |
| 多系统引导 | 已完成 | Mu-Silicium UEFI + UniXNU v2.0（`1080x2340` 图形菜单：iOS 27.3 / 原生 Android / Recovery / Fastboot / 关机） |
| 屏下指纹 / Face ID | 未适配 | 暂无生物识别与 Apple SEP 硬件支持 |
| 12GB 完整内存映射 | 评估中 | 12GB 机型当前统一按前 8GB 内存基线运行 |

---

## 二、仓库目录结构

```text
cmi-ios27/
├── bootloader/                 # UniXNU v2.0 图形引导器源码、主题生成脚本与 unixnu.toml 模板
│   ├── UniXNUPkg/              # 包含 ModernUi.c（Liquid Glass 菜单）与 AndroidBoot.c（原生 Android 链式引导）
│   ├── build.sh
│   ├── gen_assets.py
│   └── unixnu.toml
├── xnu/                        # XNU 内核移植补丁与构建脚本
│   ├── cmi-xnu-12377.121.6.patch  # 基于 Apple OSS xnu-12377.121.6 的完整 unified diff
│   ├── untracked/              # 新增内核驱动源码文件
│   ├── build_cmi27.sh          # XNU 增量构建脚本
│   └── linkarchives.txt        # 内核链接静态库清单
├── drivers/                    # 17 个自研内核侧/用户态驱动与守护进程纯源码
│   ├── cmi-a650-kmd/           # Adreno 650 内核态图形驱动 (KMD)
│   ├── cmi-a650-metal-plugin/  # NativeAdrenoMetal 用户态 Metal 插件
│   ├── cmi-adspd/              # ADSP 音频与 VoLTE APR 服务桥接
│   ├── cmi-bluetool/           # QCA6390 蓝牙 5.1 辅助工具
│   ├── cmi-cam-userland/       # 前后双摄用户态相机驱动
│   ├── cmi-cellular/           # SDX55M 5G 基带与通话/短信/数据守护进程
│   ├── cmi-firstboot/          # 首次开机自动解包本机固件、APFS 扩容与权限修复
│   ├── cmi-glir/               # GL/IR 辅助组件
│   ├── cmi-gpsd/               # 独立 GPS 定位守护进程
│   ├── cmi-ir-app/             # 原生红外遥控 UI 应用 (CMIRemote.app)
│   ├── cmi-ir-ctl/             # 红外发射控制与 LaunchServices 注册工具
│   ├── cmi-slpid/              # SLPI 传感器协处理器守护进程
│   ├── cmi-store26/            # App Store / AuthKit / 本地 FairPlay 解码组件
│   ├── cmi-stubs/              # 系统框架兼容桩
│   ├── cmi-ufs/                # SM8250 UFS 存储块设备驱动
│   ├── cmi-uifix/              # UI 适配（90Hz、触感反馈、禁用开机向导等）
│   └── cmi-xferd/              # USB 以太网/USBMux 调试与热更新守护进程
├── flash/                      # 跨平台中文交互双系统刷机工具
│   ├── cmi_dualboot_installer.py   # 主安装器（支持全新双系统安装 / 仅更新内核 / 还原单系统 / 诊断）
│   ├── install_linux.sh            # Linux 启动入口
│   ├── install_windows.bat         # Windows 启动入口
│   ├── cmi_dualboot_partition.sh   # LUN0 动态 50/50 分区与防 MIUI 二屏卡死格式化
│   └── cmi_extract_user_fw.sh      # TWRP 下现场提取本机 5 路高通固件 + android_boot.img + android.dtb
└── tools/                      # 内核预链接、镜像瘦身与隐私审计工具
    ├── emit_prelink_cmi.py     # 提取/预链接原厂 kext 并应用 4K/非 PAC 补丁
    ├── build_base_image_vm.sh  # 母盘无损克隆、瘦身与 zstd 压缩打包脚本
    ├── audit_release_master.sh # 零隐私与关键资产完整性审计脚本
    ├── deploy_cmi27.sh         # 内核快速部署脚本
    └── xfer2.py                # 宿主机与手机 polaris-xferd 通信工具
```

---

## 三、从零完整构建指南

要仅凭本仓库与公开官方文件复现完整可运行的双系统，需要按以下 **5 个阶段** 操作。

### 前置准备（需自行准备）

1. **构建主机**：
   - 一台 **macOS** 机器（实体 Mac 或 Linux KVM 下的 macOS 虚拟机），安装 Xcode 与 Command Line Tools，预留 **60–80 GB** 可用磁盘空间（编译 XNU、iOS 用户态二进制、处理 APFS 镜像与生成 `trustcache` 均需 macOS 环境）。
   - 若使用 Linux 宿主机，建议 Linux 端编译 UEFI/UniXNU 与刷机，macOS VM 端编译 XNU/驱动与组装 rootfs。
2. **公开上游文件（请自行从官方源下载）**：
   - Apple 官方公开的 **iOS 27.3 (`24C69`) IPSW**（提供 rootfs DMG、OS Cryptex、`dyld_shared_cache`、原厂 `apfs.kext` 等）；
   - Apple OSS 开源的 **`xnu-12377.121.6`** 源码；
   - 上游开源项目：**`Mu_Basecore`**（`release/202608`）、**`Mu-Silicium`**（用于编译 `boot-cmi.img`）与 **`Mesa Turnip`**。
3. **目标设备**：
   - 小米 10 Pro（`cmi`，8GB/12GB 均可），**已解锁 Bootloader**、**已刷入 TWRP Recovery**，建议已备份好全部数据并熟悉 Fastboot / 9008 救砖流程。

---

### 阶段一：编译 UEFI 与 UniXNU v2.0 引导器（Linux / macOS）

1. 克隆 `Mu_Basecore` 并编译 `UniXNU v2.0`（产出 `BOOTAA64.EFI` 与 `DarwinBoot.efi`）：
   ```bash
   git clone -b release/202608 https://github.com/microsoft/mu_basecore.git Mu_Basecore
   cd bootloader
   UNIXNU_EDK2=/path/to/Mu_Basecore bash build.sh
   ```
   编译产物位于 `bootloader/Build/Out/AARCH64-DEBUG/UniXNU.efi`（重命名为 `BOOTAA64.EFI`）。
2. 使用上游 `Mu-Silicium` 编译适用于 `cmi`（SM8250）的 UEFI 镜像 `boot-cmi.img`。

---

### 阶段二：打补丁并编译 XNU 内核与预链接（macOS）

1. 解压官方 `xnu-12377.121.6` 源码，应用本仓库补丁并拷入新增驱动文件：
   ```bash
   cd /path/to/xnu-12377.121.6
   git init && git add -A && git commit -m "upstream xnu-12377.121.6"
   git apply /path/to/cmi-ios27/xnu/cmi-xnu-12377.121.6.patch
   cp -R /path/to/cmi-ios27/xnu/untracked/* .
   ```
2. 编译内核侧静态库驱动（`drivers/cmi-a650-kmd`、`drivers/cmi-ufs` 等），按 `xnu/linkarchives.txt` 配置链接路径。
3. 参考 `xnu/build_cmi27.sh` 编译 `DEVELOPMENT_ARM64_BCM2837` 未剥离内核（`mach.development.bcm2837.unstripped.noctf`）。
4. 从你下载的官方 IPSW 中提取 `apfs.kext` 等必需原厂 kext，使用 `tools/emit_prelink_cmi.py` 生成最终预链接内核 `kernel.macho` 与设备树 `kernel.macho.adt`（脚本自动包含 4K 非 PAC、APFS `smr`/`purgatory_cleaner_cb` 等关键补丁）。

---

### 阶段三：编译用户态驱动与生态组件（macOS + Xcode iOS SDK）

在 macOS 上依次编译 `drivers/` 下的自研用户态组件（目标架构 `arm64`，签名使用 `--pagesize 4096`）：
- **图形栈**：`Mesa Turnip` + `drivers/cmi-a650-metal-plugin`（`NativeAdrenoMetal`）
- **硬件守护进程**：`cmi-adspd`、`cmi-slpid`、`cmi-gpsd`、`cmi-cellular`、`cmi-cam-userland`、`cmi-bluetool`
- **应用与系统工具**：`cmi-ir-app`（`CMIRemote.app`）、`cmi-ir-ctl`、`cmi-firstboot`、`cmi-uifix`（`libcmi_uifix.dylib`）、`cmi-xferd`
- **商店与认证组件**：`drivers/cmi-store26`（`libredwood26_store.dylib`、`redwood_anisetted`、`redwood_nacd`）

---

### 阶段四：从官方 IPSW 组装 APFS 基础镜像与 Trustcache（macOS）

1. 在 macOS 上创建一个空白 APFS 稀疏盘（如 `cmi-ios27-userdata.sparseimage`），挂载你下载的官方 iOS 27.3 IPSW 中的 rootfs DMG 与 OS Cryptex DMG，使用 `ditto` 合并拷入稀疏盘。
2. 对 rootfs 执行非 PAC / 无 SEP 适配：
   - 对 `dyld` 与 `dyld_shared_cache` 去 PAC 指令（**注意：必须保留 `pacga` 指令，不可 NOP**）；
   - 将 5 个无 SEP 异常迁移插件移至 `/System/Library/DataClassMigrators.disabled/`（`SystemAppMigrator`、`BuddyMigrator`、`MergeBuddyProvisioningResponse`、`MKBMigrator`、`MobileActivationMigrator`），防止内置应用变灰与弹出无法跳过的开机向导；
   - 修复 `RTTUtilities` 空指针崩溃；将需要的小组件 `.appex` 同步至 `/System/Library/ExtensionKit/Extensions/` 并登记到 `/System/Library/xpc/launchd.plist`。
3. 将阶段三编译的全部二进制、dylib、LaunchDaemons plist 与 `CMIRemote.app` 部署进镜像对应路径（`/private/var/local/bin/`、`/Library/LaunchDaemons/`、`/Applications/` 等），并对所有新增/重签二进制采集 CDHash 生成 `kernel.macho.trustcache`。
4. 运行隐私与完整性审计脚本，确认零残留：
   ```bash
   bash tools/audit_release_master.sh --check
   ```
5. 运行 `tools/build_base_image_vm.sh` 将稀疏盘无损缩容至 20 GB 并流式 `zstd` 压缩为 `cmi-ios27-base.img.zst`。

---

## 四、真机双系统刷入与食用教程（Windows / Linux）

### 1. 准备 `payloads/` 目录
将上述构建产物放入 `flash/` 同级的 `payloads/` 目录，结构如下：
```text
payloads/
├── boot-cmi.img
├── cmi-ios27-base.img.zst
├── manifest.sha256
└── esp/
    └── EFI/
        ├── BOOT/BOOTAA64.EFI
        └── UniXNU/
            ├── unixnu.toml
            └── Payloads/
                ├── DarwinBoot.efi
                ├── kernel.macho
                ├── kernel.macho.adt
                └── kernel.macho.trustcache
```

### 2. 关闭 `vbmeta` AVB 校验（双系统启动 Android 必做）
由于 `boot` 分区会被替换为 UEFI 引导器，若原厂 `vbmeta` 开启了强制校验，从 UniXNU 菜单选 Android 时 `first_stage_init` 会因 `vbmeta` 校验失败触发重启。请提前用以下任一方式关闭校验：

- **方式 A（Fastboot 下，需当前底包对应的 `vbmeta.img`）**：
  ```bash
  fastboot --disable-verity --disable-verification flash vbmeta vbmeta.img
  ```
- **方式 B（TWRP Recovery 下，无需外部文件，直接原位关闭校验位）**：
  ```bash
  adb shell "dd if=/dev/block/by-name/vbmeta of=/tmp/v.bin bs=4096 count=16 && printf '\x03' | dd of=/tmp/v.bin bs=1 seek=123 count=1 conv=notrunc && dd if=/tmp/v.bin of=/dev/block/by-name/vbmeta bs=4096 count=16 conv=fsync && rm -f /tmp/v.bin"
  ```

### 3. 执行一键双系统刷机
> **警告**：全新双系统安装会重新划分并格式化 Android `userdata`，手机内全部个人数据将被清空，请提前做好完整备份。

1. 手机重启进入 **TWRP Recovery** 并通过数据线连接电脑。
2. 运行安装器（需宿主机已安装 `python3`、`adb`、`zstd`；或自行将其放入 `tools/win/`、`tools/linux/`）：
   - **Linux**：`bash flash/install_linux.sh`
   - **Windows**：双击 `flash\install_windows.bat`
3. 按中文交互提示确认条款，选择 **模式 1（全新安装双系统）**。脚本会自动完成：
   - LUN0 动态 50/50 划分 `userdata` 与 `ios27`（若内核缓存旧分区表会自动重启一次 TWRP）并安全格式化防 MIUI 二屏卡死；
   - 流式写入并校验 `cmi-ios27-base.img.zst`（检查 APFS `NXSB` 魔数）；
   - 现场从本机提取 5 路隐私无关高通固件（Wi-Fi/BT/5G EFS/ADSP/SLPI）写入 `ios27` 尾部 256 MiB 暂存槽，同时提取原厂 `android_boot.img` 与 `android.dtb` 到 ESP；
   - 部署并逐文件 SHA-256 校验 `sda29` FAT32 ESP 分区与 `boot` 分区 UEFI。
4. 安装完成后重启，进入 **UniXNU v2.0** 菜单（6 秒默认启动 iOS 27.3，按音量键暂停倒计时切换 Android / Recovery / Fastboot / 关机）。

---

## 五、使用注意事项与已知限制

1. **首次开机流程**：刷入后首次启动 iOS 会自动从 `ios27` 尾部解包本机固件并无损扩容 APFS 至满盘，随后自动干净重启一次；首次进桌面后状态栏运营商名称若暂时显示「搜索中」，再手动重启一次即可恢复正常。
2. **Apple ID 与 App Store**：
   - 登录所用 Apple ID 需已激活 iCloud；
   - 在「设置」中登录若弹出登录动画后消失并再次持续转圈，实际后台已完成登录，手动重启一次即正常显示已登录状态（重启后打开 App Store 会自动保持登录，直接下载应用即可自动获取凭据解码运行）；
   - 因无 Apple SEP 硬件与端到端加密信任圈，使用一段时间后「设置」可能提示输入 Apple 账户密码验证，点取消一般不影响日常与 App Store 使用；在 iCloud 中关闭「密码与钥匙串」等端到端加密同步项可减少弹窗。
3. **性能与续航**：重度模糊/透明场景可在「辅助功能 -> 显示与文字大小」开启「降低透明度」以提升流畅度；整体待机功耗与发热控制仍弱于原厂 Android。
4. **触控兼容**：驱动适配原厂标配 ST `FTS521` 触控 IC，极少数自行换装汇顶触控总成的非原厂屏幕可能无法触控。
5. **MIUI 提示**：解锁 BL 后首次切回 MIUI 锁屏可能弹出「系统已被修改」提示，属正常现象。

---

## 六、免责声明与开源协议

- 本项目仅供个人学习、操作系统移植与硬件兼容性研究使用，严禁用于任何商业倒卖、非法用途或侵犯第三方合法权益。
- 刷机与分区调整存在变砖及数据丢失风险，请在操作前确保已掌握 Fastboot 与高通 9008 (EDL) 救砖流程，一切风险与后果由操作者自行承担。
- 许可证详见 [LICENSE](LICENSE)。
