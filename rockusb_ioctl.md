# rockusb 传输层接口说明

本文记录自研烧录工具与 Rockchip rockusb 设备通信所需的**接口事实**，包括设备枚举、IOCTL 编码、控制/批量传输约定和数据包格式。内容仅包含互操作所需的接口信息，不包含第三方驱动或官方工具的代码、反汇编及内部实现细节。

适用对象：Rockchip rockusb 驱动（测试版本 5.13.0.0，x64）。

结论：无需自行构造底层 USB 请求。用 Windows SetupAPI 枚举设备接口、`CreateFile` 打开设备，通过 `DeviceIoControl` 下发控制请求；批量数据用 `\PIPE00` / `\PIPE01` 句柄读写即可。

---

## 1. 设备发现与打开

设备接口 GUID：

```
{A5DCBF10-6530-11D2-901F-00C04FB951ED}   // GUID_DEVINTERFACE_USB_DEVICE
```

枚举与过滤流程：

1. `SetupDiGetClassDevsA(&GUID_DEVINTERFACE_USB_DEVICE, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE)`
2. `SetupDiEnumDeviceInterfaces` + `SetupDiGetDeviceInterfaceDetailA` 取得 DevicePath
3. 按 DevicePath 中的 `vid_2207&pid_110c` 过滤目标设备（VID `0x2207` / PID `0x110C`）

DevicePath 形如：

```
\\?\usb#vid_2207&pid_110c#5&cc96c2&0&4#{a5dcbf10-6530-11d2-901f-00c04fb951ed}
```

打开设备需要三个句柄，均以 `OPEN_EXISTING` 打开：

| 句柄 | 路径 | 访问权限 | share | 用途 |
|---|---|---|---|---|
| 主句柄 | 基路径 | `GENERIC_READ \| GENERIC_WRITE` | `FILE_SHARE_READ \| FILE_SHARE_WRITE` | `DeviceIoControl` |
| bulk IN | 基路径 + `\PIPE00` | `GENERIC_READ` | `FILE_SHARE_READ` | `ReadFile` |
| bulk OUT | 基路径 + `\PIPE01` | `GENERIC_WRITE` | `FILE_SHARE_WRITE` | `WriteFile` |

说明：驱动按文件名中的数字选择端点，`\PIPE00` 映射到 IN 端点、`\PIPE01` 映射到 OUT 端点。三个句柄的 share 必须按上表设置，否则会互相抢占设备。

---

## 2. IOCTL 接口

以下 IOCTL 均为 `METHOD_BUFFERED`：

| IOCTL | 语义 | 输入 | 输出/返回 |
|---|---|---|---|
| `0x8000A000` | vendor 控制请求（wIndex = `0x471`） | 数据块（单次 ≤ 4096） | `bytesReturned` = 实际传输长度 |
| `0x8000A004` | vendor 控制请求（wIndex = `0x472`） | 数据块（单次 ≤ 4096） | 同上 |
| `0x8000A008` | 复位 pipe | 1 字节 pipe 序号 | 成功返回 0 |
| `0x00220000` | 读取设备状态/描述符缓冲 | 无 | 返回缓冲数据，长度写入 Information |
| `0x00220004` | 内部转发辅助请求（状态透传） | 无 | 状态透传 |
| `0x00220008` | 单 pipe 复位 | 无 | 状态 |

要点：

- `0x8000A000` / `0x8000A004` 的输入长度需由用户态自行分块，单次不超过 4096 字节。
- 返回后必须校验 `bytesReturned == 输入长度`，否则视为失败。
- 输入缓冲使用系统缓冲即可，无需 MDL。
- `0x8000A008` 虽然传入 1 字节 pipe 序号，但驱动实际会依次复位全部 pipe，该字节无实际作用。
- `0x00220004` / `0x00220008` 属于辅助/内部转发接口，常规烧录流程一般用不到。

---

## 3. 控制传输数据格式

通过 `0x8000A000` / `0x8000A004` 发送的每一块数据，等价于一个 USB vendor 控制请求：

- `bRequest = 0x0C`，`wValue = 0`，`wIndex = 0x471` 或 `0x472`，方向为 OUT（主机→设备）
- 数据即传入的缓冲内容
- 对应的 libusb 等价调用为 `libusb_control_transfer(h, 0x40, 0x0C, 0, subcode, data, len, timeout)`

`bmRequestType` 的取值实测不影响设备功能，设备只识别 `bRequest = 0x0C` 与 `wIndex`。

---

## 4. 请求封装规则（RKU_DeviceRequest 等价行为）

自研工具在实现"设备请求"时需遵循以下规则：

1. 设备必须处于 MASKROM 或 LOADER 模式，否则返回 `ERR_DEVICE_NOT_SUPPORT`。
2. 仅支持 subcode `0x471` / `0x472`，分别映射到 IOCTL `0x8000A000` / `0x8000A004`。
3. 申请 `dwSize + 5` 字节缓冲并清零，拷入原始数据，预留尾部空间。
4. 边界特例：
   - `dwSize % 4096 == 4094`：置"补尾包"标志，最后额外发送 1 字节（值为 0）
   - `dwSize % 4096 == 4095`：`dwSize` 自增 1
5. 若调用方未提供 CRC（`bCrcAlready == 0`），在数据末尾追加 CRC：
   - 算法：CRC-CCITT，初值 `0xFFFF`
   - 字节序：高字节在前、低字节在后（先写 `pData[dwSize]`，再写 `pData[dwSize+1]`），随后 `dwSize += 2`
6. 按 4096 字节分块循环调用 `DeviceIoControl`，每次校验实际返回长度等于本块长度；不符返回 `ERR_REQUEST_FAIL`。
7. 若命中第 4 条的"补尾包"标志，再额外发送一次 1 字节（0）的 `DeviceIoControl`。

CRC 实现可直接复用本项目 `rkdeveloptool/crc.cpp` 中的 CRC-CCITT 逻辑（初值 `0xFFFF`）。

---

## 5. 批量传输

- 写入：向 `\PIPE01` 句柄 `WriteFile` 发送 31 字节 CBW，再读取数据。
- 读取：从 `\PIPE00` 句柄 `ReadFile`，先读 13 字节 CSW，再按需读取数据。
- 所有读写都要校验实际字节数。

模式限制：

- **Loader 模式**：bulk CBW/CSW 命令可用（如 `LD`、`RID`）。
- **MASKROM 模式**：bulk OUT 写 CBW 会失败（`ERROR_GEN_FAILURE`）。MASKROM 下只能通过控制通道（`0x471`/`0x472`）下载 loader，待设备进入 Loader 后再使用 bulk 命令。

---

## 6. 移植到自研工具（rkflash / BatchFlash）

保留 `rkdeveloptool` 的 `CRKDevice / CRKImage / CRKComm` 业务逻辑，只替换传输层：

1. **枚举**：`SetupDiGetClassDevsA` → `SetupDiEnumDeviceInterfaces` → `SetupDiGetDeviceInterfaceDetailA`，按 `vid_2207&pid_110c` 过滤，天然得到多设备列表。
2. **打开**：每个设备打开主句柄（IOCTL）、`\PIPE00`（bulk IN）、`\PIPE01`（bulk OUT），share 按第 1 节表格设置。
3. **控制传输**：将 `libusb_control_transfer` 替换为 `DeviceIoControl`（`0x8000A000` / `0x8000A004`），并校验返回字节数。
4. **批量传输**：`RKU_Read` → `ReadFile`，`RKU_Write` → `WriteFile`。
5. **复位**：`RKU_ResetPipe` → `DeviceIoControl(0x8000A008)`。
6. **模式判断**：`emUsbType` 由枚举/握手结果填入（MASKROM / LOADER），否则请求会被提前拒绝。
7. **协议细节**：CBW/CSW、CRC、4096 分块、4094/4095 尾包规则沿用 `RKComm.cpp` 原逻辑。

---

## 7. 实机验证要点

- 设备枚举结果为 `Rockusb Device`，service = `Rockusb`，hwid = `USB\VID_2207&PID_110C&REV_0100`。
- 主句柄、`\PIPE00`、`\PIPE01` 三个 `CreateFile` 均能成功打开。
- 读取 IOCTL `0x00220000` 可返回 USB 配置描述符，例如：

  ```
  09 02 20 00 01 01 00 80 c8 09 04 00 00 02 ff 06 ...
  ```

  说明 IOCTL 通路可用。
- Loader 模式下 `LD` / `RID` 全链路可跑通：`WriteFile(PIPE01, 31B CBW)` → `ReadFile(PIPE00, 5B)` → `ReadFile(PIPE00, 13B CSW)`，FlashID 返回 `45 4D 4D 43 20`（"EMMC "）。
- 若个别机器无法取得设备接口路径，可退用驱动类 GUID 枚举或经 USB hub 的 node connection 名称拼接路径。
