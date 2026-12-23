# 联想 X1 硬件助手（Lenovo X1 Hardware Assistant for fnOS）

[![Release](https://img.shields.io/github/v/release/chs72/lenovo-x1-hw?style=flat-square&label=Release)](https://github.com/chs72/lenovo-x1-hw/releases/latest)
[![Platform](https://img.shields.io/badge/fnOS-x86__64%20UEFI-2563eb?style=flat-square)](#适用环境)
[![Backend](https://img.shields.io/badge/Backend-Pure%20C%20Static-16a34a?style=flat-square)](#核心特性)
[![License](https://img.shields.io/badge/License-MIT-64748b?style=flat-square)](LICENSE)

专为刷装 **飞牛 NAS（fnOS）** 的 **联想个人云 X1（`LENOVO CloudStorage X1` / `L-NAS201`）** 打造的纯 C 原生硬件控制应用（`.fpk`）。

无需修改 GRUB、无需编译内核模块、无需外接显示器进入 BIOS，即可在飞牛电脑端与手机端原生界面中完整接管：**0° 无前盖板真机实时渲染视图**、**前面板 LED 联动**、**双风扇智能温控**、**蜂鸣器**、**硬件传感器实时波形**，以及**无显示器盲操修改 BIOS 来电自启、双网口 WOL 网络唤醒与内置 eMMC 开关**。

---

## 界面预览

### 电脑端（桌面视图）

| 控制中心（真机实时渲染 · 双风扇温控 · 蜂鸣器 · 电源与启动设置） |
| :---: |
| ![电脑端控制中心](docs/screenshots/desktop-control.png) |

| 实时传感器（RAPL 功耗 · 多点温度 · 主板电压 · 实时趋势波形） | 硬件诊断（指示灯自检 · 蜂鸣器试响 · 机型校验信息） |
| :---: | :---: |
| ![电脑端实时传感器](docs/screenshots/desktop-sensors.png) | ![电脑端硬件诊断](docs/screenshots/desktop-diag.png) |

### 手机端（移动端视图）

<table>
  <tr>
    <th align="center">控制中心（浅色模式）</th>
    <th align="center">点击盘位详情（深色模式）</th>
    <th align="center">实时传感器</th>
  </tr>
  <tr>
    <td align="center"><img src="docs/screenshots/mobile-control.png" width="260" alt="手机端控制中心（浅色模式）" /></td>
    <td align="center"><img src="docs/screenshots/mobile-control-detail.png" width="260" alt="手机端盘位详情（深色模式）" /></td>
    <td align="center"><img src="docs/screenshots/mobile-sensors.png" width="260" alt="手机端实时传感器" /></td>
  </tr>
</table>

---

## 适用环境

- **当前版本**：`v1.5.5`
- **适用机型**：联想个人云 X1（`LENOVO CloudStorage X1`，Intel Celeron N4020 + ITE `IT8613E` + AMI BIOS `46.11`）
- **适用系统**：飞牛 NAS（fnOS `1.1.3100` 及以上，x86_64 UEFI 引导，已在 `fnOS 1.2.1202 / Linux 6.18` 实机完整验证）
- **资源开销**：纯 C 静态二进制，零外部运行库依赖，常驻内存约 `1.2 MB`，CPU 占用 `0.0%`

---

## 安装方式

前往 [**GitHub Releases**](https://github.com/chs72/lenovo-x1-hw/releases/latest) 下载最新版本的 `.fpk` 安装包（如 `lenovo_x1_hw-v1.5.5.fpk`）。

### 方式一：飞牛桌面手动安装（推荐）

1. 打开飞牛「应用中心」，点击右上角 **手动安装**；
2. 选择下载好的 `lenovo_x1_hw-v1.5.5.fpk` 完成安装；
3. 从桌面或飞牛手机 App 打开 **联想 X1 硬件助手**（仅管理员账号可见与操作）。

### 方式二：SSH 命令行安装

```bash
appcenter-cli install-fpk /path/to/lenovo_x1_hw-v1.5.5.fpk
appcenter-cli status lenovo_x1_hw
```

### 升级与卸载

- 卸载：`appcenter-cli uninstall lenovo_x1_hw`
- 覆盖升级如需保留个人温控曲线与灯光配置，请先备份 `/var/apps/lenovo_x1_hw/etc/config.json`，重装后恢复并重启应用即可。

---

## 核心特性

### 1. 控制中心
- **0° 纯正视图真机实时渲染 & 物理灯效联动**
  - 还原联想 X1 拆掉磁吸前盖板后的 5 盘位真实正立面结构，精准联动底部电源白光条与 `STATUS`、`LAN`、`DISK 1 ~ DISK 5` 共 7 颗物理 LED。
  - 默认界面保持极简克制：在位托架仅显示温度 / 休眠 / 在线状态，空槽位自动柔和压暗；**点击任意硬盘托架**按需展开查看类型（HDD/SSD）、容量与完整型号。
  - 支持面板灯总开关与状态灯模式（自动 / 常亮 / 呼吸 / 关），所有切换即时自动保存生效：
    - **状态灯自动联动**：正常白灯常亮，全部机械盘休眠时切换白灯呼吸，高温报警时切换橙灯闪烁；
    - **网络灯自动联动**：任意网口在线亮白灯，断网切换蓝灯呼吸。
- **双风扇智能温控与手动调速**
  - 按面对前面板真实物理方位展示 **左风扇** 与 **右风扇** 实时转速，并同步显示 CPU、硬盘最高温与主板温度。
  - 内置 **静音 / 均衡 / 散热** 三套策略预设（静音预设支持低温 `0 RPM` 完全停转）与可视化 SVG 温控曲线，支持自定义 5 档 CPU / 硬盘温度曲线、防抖温差与报警阈值。
  - 支持手动定速（`0 ~ 255`），从停转启动至低速时自动助推 1.5 秒，实测可稳定维持约 `200 RPM` 超低噪微风。
- **蜂鸣器控制**
  - 支持高温超阈值报警提醒、应用启动提示音独立开关。
- **电源与启动设置（无显示器安全改 BIOS）**
  - **来电自启**：支持 **关机 / 开机 / 上次状态** 三档，同步写入主板硬件电路与 BIOS 永久生效（已实机物理断电通电验证）。
  - **网络唤醒（WOL）**：一键开启 BIOS 侧唤醒开关，双千兆网口（LAN1 / LAN2）均已实测支持关机魔术包远程唤醒。
  - **内置 eMMC 存储开关**：当飞牛系统安装在 SATA 盘时，可一键屏蔽隐藏主板自带 8GB eMMC（随时可重新开启恢复）。

### 2. 实时传感器（独立页）
- 每 2 秒自动采样并绘制最近 40 点的 **处理器功耗（W）** 与 **多点温度（°C）** 实时趋势波形；
- 完整展示 Intel RAPL 4 域功耗（总功耗 / 计算核心 / 核显 / 内存）、CPU 分核温度与主频、核显温度与频率、IT8613E 主板 3.3V / 待机 3.3V / 纽扣电池电压（低于 `2.70 V` 自动预警），以及双风扇转速与在位硬盘温度（**不唤醒休眠盘**）。

### 3. 硬件诊断（独立页）
- **前面板指示灯自检**：支持 `3 / 5 / 10 秒` 单灯及全灯点亮测试，结束后自动恢复正常联动；
- **蜂鸣器测试**：内置短滴、提示双滴、报警三连及 `300 ~ 3000 Hz` 自定义频率试响；
- **设备信息与机型校验**：展示设备型号、序列号、主板版本、处理器、固件版本及校验状态。

---

## 四重安全防线（防误装损坏其他机型硬件/BIOS）

本应用面向联想个人云 X1 硬件寄存器与 AMI BIOS `46.11` 固件设计，内置四重保护：

1. **安装/升级前置拦截**：安装与升级钩子校验主板 DMI 指纹（`LENOVO` + `CloudStorage X1` + `American Megatrends`），非联想 X1 设备直接拒绝安装。
2. **守护进程启动核验**：进程访问任何硬件端口前再次校验机型指纹，不匹配立即退出，零硬件触碰。
3. **SuperIO 芯片核对**：操作风扇与电源端口前验证芯片 ID 为 `0x8613`，不符自动禁用底层端口写入。
4. **不裸刷 SPI Flash**：BIOS 修改通过一次性 UEFI `BootNext` 在进入系统前调用官方 `SetVariable` 接口写入，严格校验 `Setup` GUID、精确大小（`1573` 字节）及偏移白名单；若检测到系统运行于内置 eMMC 上会自动锁定禁止关闭 eMMC。

---

## 无显示器 BIOS 设置流程

1. **首次使用**：打开「控制中心 → 电源与启动设置」，点击 **同步状态** 并重启一次即可读回主板当前 BIOS 设置；也可直接切换目标开关，一次重启同时完成读写。
2. **生效流程**：切换开关后进入待生效队列（支持随时 **撤销**）；点击 **重启生效** 并确认后，设备会在进入飞牛前自动应用 BIOS 设置并冷复位回系统（全程约 40 秒，无需外接显示器或人工干预）。
3. **重读状态**：更换主板纽扣电池等导致 BIOS 重置后，点击卡片右上角 **同步** 即可重新读取最新真实值。

---

## 常见问题

- **为什么空盘位测试「盘位白灯」不亮？**  
  联想 X1 硬盘背板白灯回路与硬盘在位检测硬件串联，只有实际插盘的槽位能点亮白灯；盘位橙灯在空盘和插盘状态下均可点亮。
- **关闭内置 eMMC 后如何恢复？**  
  在「电源与启动设置」中重新打开 **内置 eMMC 存储** 并点击 **重启生效** 即可无损恢复。
- **读取硬盘温度会唤醒休眠的机械硬盘吗？**  
  不会。后台先通过 `hdparm -C` 检测电源状态，处于 `standby / sleeping` 时自动跳过温度读取。

---

## 目录结构

```text
lenovo-x1-hw/
├── README.md
├── LICENSE
├── docs/
│   └── screenshots/                        # 电脑端与手机端实机网页截图
├── src/
│   ├── lenovo_x1_hwd.c                     # 纯 C 硬件守护进程与 Web 服务
│   └── x1_bios_cfg.c                       # 纯 C UEFI 预启动 BIOS 配置工具
└── lenovo_x1_hw/                           # fnOS .fpk 应用打包目录
    ├── manifest                            # 应用元信息与版本号
    ├── ICON.PNG / ICON_256.PNG             # 应用图标
    ├── config/                             # 飞牛权限与资源配置
    ├── cmd/                                # 启停脚本与安装机型校验钩子
    └── app/
        ├── ui/                             # 飞牛桌面入口与网关路由配置
        └── server/static/
            ├── index.html                  # 响应式单页前端界面
            └── chassis.webp                # 0° 纯正视图无前盖板机箱底图
```

---

## 从源码编译与打包

在 Ubuntu（x86_64 或 ARM64 均可交叉编译）环境中：

```bash
# 1. 安装交叉编译工具链
sudo apt-get install -y gcc-x86-64-linux-gnu libc6-dev-amd64-cross gcc-mingw-w64-x86-64

# 2. 编译纯 C 静态后端守护进程
x86_64-linux-gnu-gcc -O2 -Wall -Wextra -static -pthread \
  src/lenovo_x1_hwd.c -o lenovo_x1_hw/app/server/lenovo_x1_hwd
x86_64-linux-gnu-strip lenovo_x1_hw/app/server/lenovo_x1_hwd

# 3. 编译 UEFI 预启动 BIOS 配置工具
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra \
  -ffreestanding -fno-stack-protector -fno-stack-check -mno-stack-arg-probe \
  -mno-red-zone -fshort-wchar -fno-builtin \
  -nostdlib -Wl,--subsystem,10 -e efi_main -Wl,--dynamicbase \
  src/x1_bios_cfg.c -o lenovo_x1_hw/app/server/x1_bios_cfg.efi
x86_64-w64-mingw32-strip --strip-unneeded lenovo_x1_hw/app/server/x1_bios_cfg.efi

# 4. 使用飞牛官方 fnpack 打包 .fpk（从 developer.fnnas.com 获取 fnpack）
fnpack build --nosign --directory lenovo_x1_hw
```

---

## 免责声明

本项目基于联想个人云 X1（AMI BIOS `46.11`）硬件接口实现，虽已内置四重机型校验与白名单保护，但修改 BIOS 设置前仍建议做好重要数据备份。请勿强行绕过机型校验在其他设备上安装使用。
