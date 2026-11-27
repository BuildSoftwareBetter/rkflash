# rkflash — Rockchip 多设备自动烧录工具

[English](README_en.md) | 简体中文

基于 [rkdeveloptool](https://github.com/rockchip-linux/rkdeveloptool) 核心通信/镜像类实现的 Windows 批量烧录工具：自动发现设备、多设备并行烧录、插入即烧。提供图形界面与命令行两种入口。

## 截图

图形界面（`rkflash_gui.exe`）：

![GUI 主界面](docs/images/gui.png)

命令行帮助（`rkflash.exe --help`）：

![命令行帮助](docs/images/cli-help.png)

## 功能特性

- 自动轮询扫描 USB，发现 Maskrom / Loader 设备后自动开始烧录
- 每台设备独立线程并行烧录，支持多设备同时进行
- 支持 `update.img` 整包烧录，或按分区名 / 指定 LBA 写入单个镜像
- 烧录完成后自动复位设备（可关闭）；可配置写入前整片擦除 Flash
- 设备拔出后重新插入可再次自动烧录

## 已验证平台

| SoC | 存储 |
| --- | --- |
| RV1106 | eMMC、SPI NAND Flash |
| RV1126B | eMMC |

其他 SoC 待测试。

## 目录结构

```
build.ps1                 构建脚本
rkflash/                  rkflash 源码（BatchFlash 核心、命令行、GUI）
rkdeveloptool/            上游 rkdeveloptool 源码（通信与镜像处理类）
build_rk/                 构建输出目录（已 gitignore）
fw/                       烧录测试固件（已 gitignore）
docs/images/              README 截图
rockusb_ioctl.md          rockusb.sys 传输层逆向结论
```

## 环境要求

- Windows 64 位
- TDM-GCC（g++），默认路径 `D:\TDM-GCC-64\bin\g++.exe`，不同环境请修改 `build.ps1`
- 设备需绑定 Rockchip 官方 `rockusb.sys` 驱动；WinUSB / libusbK 在 Maskrom 模式下不可用

## 构建

```powershell
.\build.ps1          # 构建全部
.\build.ps1 cli      # 仅构建 rkdeveloptool.exe
.\build.ps1 rkflash  # 仅构建 rkflash.exe
.\build.ps1 gui      # 仅构建 rkflash_gui.exe
```

产物位于 `build_rk/`：`rkdeveloptool.exe`、`rkflash.exe`、`rkflash_gui.exe`。

## 使用

### 图形界面

运行 `build_rk\rkflash_gui.exe`：

1. 选择固件 `update.img`
2. 设置插入后等待稳定的秒数（默认 1 秒）
3. 按需勾选“写入前清空 Flash”
4. 点击“开始”，随后插入设备即自动烧录，设备树会显示各设备进度与成功/失败统计

### 命令行

```powershell
# 整包烧录 update.img
rkflash --update fw\update.img

# 指定 loader + 分区表 + 多个分区镜像
rkflash --loader MiniLoaderAll.bin --param parameter.txt `
        --image boot:boot.img --image rootfs:rootfs.img

# 直接写入指定起始扇区
rkflash --lba-image 0x4000:boot.img

# 从 ini 配置文件读取烧录任务
rkflash --config flash.ini
```

常用运行选项：

| 选项 | 说明 |
| --- | --- |
| `--once` | 扫描一次并烧录当前所有设备后退出 |
| `--wait <seconds>` | 运行指定秒数后停止接收新设备并退出 |
| `--interval <ms>` | 轮询间隔，默认 1000ms |
| `--no-reset` | 烧录完成后不复位设备 |
| `-h, --help` | 显示帮助 |
| `-v, --version` | 显示版本 |

### ini 配置

```ini
loader=MiniLoaderAll.bin
parameter=parameter.txt
image=boot:boot.img
image=rootfs:rootfs.img
# lba_image=0x4000:boot.img
reset=1
erase=1
```

配置项相对路径以 ini 所在目录为基准。`reset` / `erase` 设为 `0` 或 `false` 可关闭。

## 烧录流程

```
DownloadBoot -> WaitLoader -> EraseFlash -> WriteParameter -> WriteImage -> Reset -> Done
```

## 说明

- 传输层使用 Rockchip 官方 `rockusb.sys`，直接对 USB 设备接口下发 `DeviceIoControl`，无需 libusb；协议细节见 [rockusb_ioctl.md](rockusb_ioctl.md)。
- 本项目基于 [rockchip-linux/rkdeveloptool](https://github.com/rockchip-linux/rkdeveloptool)，上游许可证见 `rkdeveloptool/license.txt`。

## 许可证

本项目以 **GPL-2.0-or-later**（GNU 通用公共许可证 v2.0 或更高版本）发布，完整条款见 [LICENSE](LICENSE)。
