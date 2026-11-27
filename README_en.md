# rkflash — Rockchip Multi-Device Auto Flashing Tool

English | [简体中文](README.md)

A Windows batch flashing tool built on the core communication/image classes of [rkdeveloptool](https://github.com/rockchip-linux/rkdeveloptool). It discovers devices automatically, flashes multiple devices in parallel, and starts flashing as soon as a device is plugged in. Both a GUI and a CLI are provided.

## Screenshots

GUI (`rkflash_gui.exe`):

![GUI main window](docs/images/gui.png)

CLI help (`rkflash.exe --help`):

![CLI help](docs/images/cli-help.png)

## Features

- Polls USB and starts flashing automatically when a Maskrom / Loader device is detected
- One worker thread per device, so multiple devices can be flashed concurrently
- Flash a complete `update.img`, or write individual images by partition name or explicit LBA
- Resets the device after flashing (optional); optional full flash erase before writing
- Re-plugging a device automatically triggers flashing again

## Tested Platforms

| SoC | Storage |
| --- | --- |
| RV1106 | eMMC, SPI NAND Flash |
| RV1126B | eMMC |

Other SoCs are pending testing.

## Project Layout

```
build.ps1                 Build script
rkflash/                  rkflash sources (BatchFlash core, CLI, GUI)
rkdeveloptool/            Upstream rkdeveloptool sources (communication and image classes)
build_rk/                 Build output directory (gitignored)
fw/                       Test firmware images (gitignored)
docs/images/              README screenshots
rockusb_ioctl.md          rockusb.sys transport-layer interface notes
```

## Requirements

- Windows 64-bit
- TDM-GCC (g++), default path `D:\TDM-GCC-64\bin\g++.exe`; adjust `build.ps1` if yours differs
- Devices must be bound to the official Rockchip `rockusb.sys` driver; WinUSB / libusbK do not work in Maskrom mode

## Build

```powershell
.\build.ps1          # build everything
.\build.ps1 cli      # build rkdeveloptool.exe only
.\build.ps1 rkflash  # build rkflash.exe only
.\build.ps1 gui      # build rkflash_gui.exe only
```

Artifacts are written to `build_rk/`: `rkdeveloptool.exe`, `rkflash.exe`, `rkflash_gui.exe`.

## Usage

### GUI

Run `build_rk\rkflash_gui.exe`:

1. Select the firmware `update.img`
2. Set the settle delay after plug-in (default 1 second)
3. Optionally enable "Erase Flash before writing"
4. Click "Start"; plugging in a device flashes it automatically, and the device tree shows per-device progress and success/failure counters

### CLI

```powershell
# Flash a complete update.img
rkflash --update fw\update.img

# Loader + partition table + multiple partition images
rkflash --loader MiniLoaderAll.bin --param parameter.txt `
        --image boot:boot.img --image rootfs:rootfs.img

# Write to an explicit starting sector
rkflash --lba-image 0x4000:boot.img

# Load the flashing job from an ini file
rkflash --config flash.ini
```

Common runtime options:

| Option | Description |
| --- | --- |
| `--once` | Scan once, flash all current devices, then exit |
| `--wait <seconds>` | Stop accepting new devices after the given time and exit |
| `--interval <ms>` | Polling interval, default 1000 ms |
| `--no-reset` | Do not reset the device after flashing |
| `-h, --help` | Show help |
| `-v, --version` | Show version |

### ini Configuration

```ini
loader=MiniLoaderAll.bin
parameter=parameter.txt
image=boot:boot.img
image=rootfs:rootfs.img
# lba_image=0x4000:boot.img
reset=1
erase=1
```

Relative paths are resolved against the directory containing the ini file. Set `reset` / `erase` to `0` or `false` to disable.

## Flashing Flow

```
DownloadBoot -> WaitLoader -> EraseFlash -> WriteParameter -> WriteImage -> Reset -> Done
```

## Notes

- The transport layer uses the official Rockchip `rockusb.sys` driver and issues `DeviceIoControl` directly to the USB device interface; libusb is not required. See [rockusb_ioctl.md](rockusb_ioctl.md) for interface details.
- This project is based on [rockchip-linux/rkdeveloptool](https://github.com/rockchip-linux/rkdeveloptool); see `rkdeveloptool/license.txt` for the upstream license.

## License

This project is released under **GPL-2.0-or-later** (GNU General Public License v2.0 or later). See [LICENSE](LICENSE) for the full text.
