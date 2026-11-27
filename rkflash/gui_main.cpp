/*
 * rkflash_gui - Rockchip 自动烧录工具（Win32 GUI）
 *
 * 功能：
 *   - 选择完整固件 update.img
 *   - 树状显示 rockusb 设备（Hub -> Port -> 完整 USB 节点）
 *   - 在设备行上绘制烧录进度条
 *   - 开始/停止自动烧录
 *   - 统计成功/失败数量
 *   - 可选烧录前清空 flash
 *
 * 烧录流程复用 rkflash::BatchFlash（rockusb.sys 传输层）。
 */

#include "BatchFlash.h"
#include "RKLog.h"
#include "RKScan.h"

#include <windows.h>
#include <winioctl.h>
#include <commctrl.h>
#include <commdlg.h>
#include <cfgmgr32.h>
#include <setupapi.h>
#include <usbioctl.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

const wchar_t *kClassName = L"RkFlashGuiWindow";
const wchar_t *kTitle = L"Rockchip 自动烧录工具";

const int kIdLblFw    = 1001;
const int kIdFwEdit   = 1002;
const int kIdBtnSel   = 1003;
const int kIdChkErase = 1004;
const int kIdBtnStart = 1005;
const int kIdBtnStop  = 1006;
const int kIdStatus   = 1007;
const int kIdTree     = 1008;
const int kIdLblSettle = 1009;
const int kIdEdSettle  = 1010;

const UINT_PTR kTimerRefresh = 1;
const DWORD kScanIntervalMs = 500;
const DWORD kDefaultSettleMs = 1000;         // 插入后等待 USB 稳定的默认时间
const DWORD kTopoRefreshMs = 1000;           // USB 拓扑重新枚举间隔

DWORD g_settleMs = kDefaultSettleMs;         // 当前等待时间（由界面输入框决定）

// GUID_DEVINTERFACE_USB_HUB / GUID_DEVINTERFACE_USB_DEVICE
const GUID kGuidUsbHub = { 0xf18a0e88, 0xc30c, 0x11d0,
	{ 0x88, 0x15, 0x00, 0xa0, 0xc9, 0x06, 0xbe, 0xd8 } };
const GUID kGuidUsbDeviceInterface = { 0xa5dcbf10, 0x6530, 0x11d2,
	{ 0x90, 0x1f, 0x00, 0xc0, 0x4f, 0xb9, 0x51, 0xed } };

struct DeviceInfo {
	UINT key = 0;
	STRUCT_RKDEVICE_DESC desc;
	DWORD appearedTick = 0;                  // 首次检测到设备的时间（GetTickCount）
	std::thread th;
	std::atomic<bool> running{false};
	std::atomic<bool> done{false};
	std::atomic<bool> ok{false};
	std::atomic<int> percent{0};
	std::atomic<int> stageInt{0};
	std::mutex mtx;              // 保护下面的字符串
	std::string image;
	std::string error;
	HTREEITEM item = NULL;
	HTREEITEM itemPath = NULL;
	HTREEITEM itemState = NULL;
	bool treeBound = false;                  // 是否已在 USB 树上挂好（重建树后需重新挂）
	std::wstring titleText;
	std::wstring pathText;
	std::wstring stateText;
};

// USB 全量拓扑：Hub 行 / 端口行
struct UsbPortRow {
	int index = 0;
	HTREEITEM item = NULL;
	std::wstring text;
};

struct UsbHubRow {
	std::string instanceId;                  // 设备实例 ID（USB\VID_xxx&PID_xxx\...）
	std::string parentId;                    // 父节点实例 ID（根 Hub 为 PCI 控制器）
	std::string location;                    // Port_#000X.Hub_#000Y
	int ports = 0;                           // 端口数（来自 hub IOCTL）
	bool isRoot = false;
	std::wstring name;
	HTREEITEM item = NULL;
	std::vector<UsbPortRow> portRows;
};

// 系统里枚举到的 USB 设备（含 rockusb 与非 rockusb）
struct UsbDeviceEntry {
	std::string usbPath;                     // 设备接口路径
	std::string instanceId;
	std::string parentId;                    // 父 Hub 实例 ID
	std::string service;
	int port = 0;                            // 所在端口号
	unsigned vid = 0, pid = 0;
	std::wstring name;
};

HWND g_hwnd = NULL;
HWND g_lblFw = NULL;
HWND g_edFw = NULL;
HWND g_btnSel = NULL;
HWND g_chkErase = NULL;
HWND g_btnStart = NULL;
HWND g_btnStop = NULL;
HWND g_lblStatus = NULL;
HWND g_lblSettle = NULL;
HWND g_edSettle = NULL;
HWND g_tree = NULL;
HFONT g_font = NULL;
HTREEITEM g_root = NULL;

std::vector<UsbHubRow> g_usbHubs;            // 当前 USB 拓扑（含空端口）
std::vector<UsbDeviceEntry> g_usbDevices;    // 当前枚举到的 USB 设备
std::map<std::string, int> g_hubIndex;       // 实例 ID -> g_usbHubs 下标
std::string g_usbTopoSig;                    // 拓扑签名，变化时重建树
DWORD g_lastTopoRefresh = 0;                 // 上次拓扑枚举时间

std::map<UINT, DeviceInfo *> g_devs;
std::atomic<int> g_okCount{0};
std::atomic<int> g_failCount{0};

std::string g_fwPath;                        // 当前选择的 update.img（UTF-8）
std::shared_ptr<rkflash::FlashJob> g_job;    // 开始烧录时构建
bool g_armed = false;                        // 是否处于自动烧录模式

CRKScan *g_scan = NULL;
CRKLog *g_log = NULL;                        // 由 g_scan 析构时释放
std::thread g_scanThread;
std::atomic<bool> g_scanStop{false};
HANDLE g_scanWake = NULL;
std::mutex g_snapMutex;
std::vector<STRUCT_RKDEVICE_DESC> g_snap;

// UTF-8 -> UTF-16（界面显示）
std::wstring U8(const std::string &s)
{
	if (s.empty())
		return std::wstring();
	int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
	if (n <= 0)
		return std::wstring();
	std::wstring w((size_t)n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
	return w;
}

std::wstring U8(const char *s)
{
	return s ? U8(std::string(s)) : std::wstring();
}

// UTF-16 -> UTF-8（传给烧录接口）
std::string U8FromW(const std::wstring &s)
{
	if (s.empty())
		return std::string();
	int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0, NULL, NULL);
	if (n <= 0)
		return std::string();
	std::string out((size_t)n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n, NULL, NULL);
	return out;
}

// 系统 ANSI 字符串（SetupAPI 属性等）-> UTF-16
std::wstring WFromA(const std::string &s)
{
	if (s.empty())
		return std::wstring();
	int n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), NULL, 0);
	if (n <= 0)
		return std::wstring();
	std::wstring w((size_t)n, L'\0');
	MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), &w[0], n);
	return w;
}

const char *ModeName(const STRUCT_RKDEVICE_DESC &d)
{
	if (d.emUsbType == RKUSB_MASKROM)
		return "MASKROM";
	if (d.emUsbType == RKUSB_LOADER)
		return "LOADER";
	if (d.emUsbType == RKUSB_MSC)
		return "MSC";
	return "UNKNOWN";
}

const char *StageName(rkflash::Stage s)
{
	switch (s) {
	case rkflash::Stage::DownloadBoot:   return "下载 loader";
	case rkflash::Stage::WaitLoader:     return "等待 loader";
	case rkflash::Stage::EraseFlash:     return "擦除 flash";
	case rkflash::Stage::WriteParameter: return "写分区表";
	case rkflash::Stage::WriteImage:     return "写镜像";
	case rkflash::Stage::Reset:          return "复位设备";
	case rkflash::Stage::Done:           return "完成";
	}
	return "?";
}

// uiLocationID = (hub << 8) | port
std::string LowerAscii(const std::string &s)
{
	std::string out = s;
	for (size_t i = 0; i < out.size(); i++) {
		if (out[i] >= 'A' && out[i] <= 'Z')
			out[i] = (char)(out[i] - 'A' + 'a');
	}
	return out;
}

// 从 LocationInformation（如 "Port_#0004.Hub_#0002"）取端口号
int ParsePortFromLocation(const std::string &loc)
{
	std::string lo = LowerAscii(loc);
	size_t p = lo.find("port_#");
	if (p == std::string::npos)
		return 0;
	return (int)strtoul(lo.c_str() + p + 6, NULL, 10);
}

// 从实例 ID / 设备路径解析 VID/PID
bool ParseVidPid(const std::string &text, unsigned *vid, unsigned *pid)
{
	std::string lo = LowerAscii(text);
	size_t v = lo.find("vid_");
	size_t p = lo.find("pid_");
	if (v == std::string::npos || p == std::string::npos)
		return false;
	*vid = (unsigned)strtoul(lo.c_str() + v + 4, NULL, 16);
	*pid = (unsigned)strtoul(lo.c_str() + p + 4, NULL, 16);
	return (*vid != 0 && *pid != 0);
}

bool GetInstanceIdString(HDEVINFO hInfo, SP_DEVINFO_DATA *di, std::string *out)
{
	char buf[MAX_DEVICE_ID_LEN + 1];
	DWORD need = 0;
	if (!SetupDiGetDeviceInstanceIdA(hInfo, di, buf, sizeof(buf), &need))
		return false;
	*out = buf;
	return true;
}

bool GetPropString(HDEVINFO hInfo, SP_DEVINFO_DATA *di, DWORD prop, std::string *out)
{
	std::vector<BYTE> buf(512);
	for (int i = 0; i < 4; i++) {
		DWORD need = 0;
		if (SetupDiGetDeviceRegistryPropertyA(hInfo, di, prop, NULL,
				&buf[0], (DWORD)buf.size(), &need)) {
			*out = std::string((const char *)&buf[0]);
			return true;
		}
		if (need > buf.size())
			buf.resize(need);
		else
			return false;
	}
	return false;
}

bool GetParentInstanceId(DEVINST devInst, std::string *out)
{
	DEVINST parent = 0;
	if (CM_Get_Parent(&parent, devInst, 0) != CR_SUCCESS)
		return false;
	char buf[MAX_DEVICE_ID_LEN + 1];
	if (CM_Get_Device_IDA(parent, buf, sizeof(buf), 0) != CR_SUCCESS)
		return false;
	*out = buf;
	return true;
}

HTREEITEM InsertItem(HTREEITEM parent, const std::wstring &text, LPARAM lp = 0)
{
	TVINSERTSTRUCTW tv;
	memset(&tv, 0, sizeof(tv));
	tv.hParent = parent;
	tv.hInsertAfter = TVI_LAST;
	tv.item.mask = TVIF_TEXT | TVIF_PARAM;
	tv.item.pszText = const_cast<wchar_t *>(text.c_str());
	tv.item.lParam = lp;
	return (HTREEITEM)SendMessageW(g_tree, TVM_INSERTITEMW, 0, (LPARAM)&tv);
}

void SetItemTextIfChanged(HTREEITEM item, std::wstring &cache, const std::wstring &text)
{
	if (item == NULL || cache == text)
		return;
	cache = text;
	TVITEMW tv;
	memset(&tv, 0, sizeof(tv));
	tv.mask = TVIF_TEXT | TVIF_HANDLE;
	tv.hItem = item;
	tv.pszText = const_cast<wchar_t *>(text.c_str());
	SendMessageW(g_tree, TVM_SETITEMW, 0, (LPARAM)&tv);
}

std::wstring DeviceTitle(const DeviceInfo *info)
{
	char buf[192];
	snprintf(buf, sizeof(buf), "%s   %04X:%04X   [ID 0x%08X]",
		ModeName(info->desc), (unsigned)info->desc.usVid, (unsigned)info->desc.usPid,
		(unsigned)info->key);
	return U8(buf);
}

std::wstring DevicePathText(const DeviceInfo *info)
{
	return L"节点: " + U8(std::string(info->desc.usbPath));
}

// 由设备状态生成一行中文字说明（UTF-8）
std::string DeviceStateText(DeviceInfo *info)
{
	if (info->running.load()) {
		char buf[320];
		int pct = info->percent.load();
		std::lock_guard<std::mutex> lock(info->mtx);
		if (info->image.empty())
			snprintf(buf, sizeof(buf), "%s %d%%", StageName((rkflash::Stage)info->stageInt.load()), pct);
		else
			snprintf(buf, sizeof(buf), "%s %d%%  (%s)", StageName((rkflash::Stage)info->stageInt.load()), pct,
				info->image.c_str());
		return buf;
	}
	if (info->done.load()) {
		if (info->ok.load())
			return "烧录成功";
		std::lock_guard<std::mutex> lock(info->mtx);
		return "烧录失败: " + (info->error.empty() ? std::string("unknown error") : info->error);
	}
	if (g_armed) {
		// 插入后先等 USB 枚举稳定，避免还没准备好就开始烧录
		DWORD elapsed = GetTickCount() - info->appearedTick;
		if (elapsed < g_settleMs) {
			char buf[64];
			snprintf(buf, sizeof(buf), "等待USB稳定 %u 秒",
				(unsigned)((g_settleMs - elapsed + 999) / 1000));
			return buf;
		}
		return "等待开始";
	}
	return "待机（点击“开始”后烧录）";
}

// 设备插入后需等待数秒，等 USB 枚举稳定再开始烧录
bool UsbSettled(const DeviceInfo *info)
{
	return (GetTickCount() - info->appearedTick) >= g_settleMs;
}

// 启动单个设备的烧录线程
void LaunchWorker(DeviceInfo *info)
{
	if (info->running.load() || !g_job)
		return;
	if (info->th.joinable())
		info->th.join();          // 上一轮线程已结束
	STRUCT_RKDEVICE_DESC desc = info->desc;
	std::shared_ptr<rkflash::FlashJob> job = g_job;
	info->done = false;
	info->ok = false;
	info->percent = 0;
	info->stageInt = 0;
	{
		std::lock_guard<std::mutex> lock(info->mtx);
		info->image.clear();
		info->error.clear();
	}
	info->running = true;
	info->th = std::thread([info, desc, job]() {
		rkflash::FlashResult result;
		bool ok = rkflash::FlashDevice(desc, *job, g_log,
			[info](const rkflash::ProgressInfo &p) {
				info->percent.store(p.percent);
				info->stageInt.store((int)p.stage);
				std::lock_guard<std::mutex> lock(info->mtx);
				info->image = p.image;
			}, &result);
		{
			std::lock_guard<std::mutex> lock(info->mtx);
			info->error = ok ? std::string() :
				(result.error.empty() ? std::string("unknown error") : result.error);
		}
		info->ok.store(ok);
		info->done.store(true);
		info->running.store(false);
		if (ok)
			g_okCount.fetch_add(1);
		else
			g_failCount.fetch_add(1);
	});
}

// 后台扫描线程：只负责枚举，快照交给界面线程处理
void ScannerThread()
{
	std::vector<STRUCT_RKDEVICE_DESC> list;
	while (!g_scanStop.load()) {
		list.clear();
		int count = g_scan->Search(RKUSB_MASKROM | RKUSB_LOADER);
		for (int i = 0; i < count; i++) {
			STRUCT_RKDEVICE_DESC d;
			memset(&d, 0, sizeof(d));
			if (g_scan->GetDevice(d, i))
				list.push_back(d);
		}
		{
			std::lock_guard<std::mutex> lock(g_snapMutex);
			g_snap.swap(list);
		}
		WaitForSingleObject(g_scanWake, kScanIntervalMs);
	}
}

// ===== USB 全量拓扑（Hub / 端口 / 设备） =====

// 通过 hub IOCTL 读取端口数量
bool OpenHubPortCount(const std::string &ifPath, int *ports)
{
	HANDLE h = CreateFileA(ifPath.c_str(), GENERIC_WRITE,
		FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		h = CreateFileA(ifPath.c_str(), 0,
			FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return false;

	USB_NODE_INFORMATION ni;
	memset(&ni, 0, sizeof(ni));
	DWORD outLen = 0;
	bool ok = DeviceIoControl(h, IOCTL_USB_GET_NODE_INFORMATION,
		&ni, sizeof(ni), &ni, sizeof(ni), &outLen, NULL) != FALSE;
	if (ok)
		*ports = (int)ni.u.HubInformation.HubDescriptor.bNumberOfPorts;
	CloseHandle(h);

	if (*ports > 64)
		*ports = 64;
	return ok && *ports > 0;
}

// 枚举系统里所有 USB Hub（含根 Hub）
void EnumerateUsbHubs(std::vector<UsbHubRow> &hubs)
{
	HDEVINFO hInfo = SetupDiGetClassDevsA(&kGuidUsbHub, NULL, NULL,
		DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	if (hInfo == INVALID_HANDLE_VALUE)
		return;

	for (DWORD idx = 0; ; idx++) {
		SP_DEVICE_INTERFACE_DATA ifData;
		memset(&ifData, 0, sizeof(ifData));
		ifData.cbSize = sizeof(ifData);
		if (!SetupDiEnumDeviceInterfaces(hInfo, NULL, &kGuidUsbHub, idx, &ifData))
			break;

		DWORD need = 0;
		SetupDiGetDeviceInterfaceDetailA(hInfo, &ifData, NULL, 0, &need, NULL);
		if (need == 0)
			continue;
		std::vector<BYTE> buf(need);
		PSP_DEVICE_INTERFACE_DETAIL_DATA_A detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_A)&buf[0];
		detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
		SP_DEVINFO_DATA devInfo;
		memset(&devInfo, 0, sizeof(devInfo));
		devInfo.cbSize = sizeof(devInfo);
		if (!SetupDiGetDeviceInterfaceDetailA(hInfo, &ifData, detail, need, NULL, &devInfo))
			continue;

		UsbHubRow hub;
		if (!GetInstanceIdString(hInfo, &devInfo, &hub.instanceId))
			continue;

		int ports = 0;
		if (!OpenHubPortCount(std::string(detail->DevicePath), &ports))
			continue;

		hub.ports = ports;
		hub.isRoot = LowerAscii(hub.instanceId).find("root_hub") != std::string::npos;
		GetParentInstanceId(devInfo.DevInst, &hub.parentId);
		std::string location, name;
		GetPropString(hInfo, &devInfo, SPDRP_LOCATION_INFORMATION, &location);
		hub.location = location;
		if (GetPropString(hInfo, &devInfo, SPDRP_FRIENDLYNAME, &name))
			hub.name = WFromA(name);
		hubs.push_back(hub);
	}
	SetupDiDestroyDeviceInfoList(hInfo);
}

// 枚举系统里所有 USB 设备（Hub 单独显示，这里跳过）
void EnumerateUsbDevices(const std::vector<UsbHubRow> &hubs, std::vector<UsbDeviceEntry> &devs)
{
	std::set<std::string> hubIds;
	for (size_t i = 0; i < hubs.size(); i++)
		hubIds.insert(LowerAscii(hubs[i].instanceId));

	HDEVINFO hInfo = SetupDiGetClassDevsA(&kGuidUsbDeviceInterface, NULL, NULL,
		DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	if (hInfo == INVALID_HANDLE_VALUE)
		return;

	for (DWORD idx = 0; ; idx++) {
		SP_DEVICE_INTERFACE_DATA ifData;
		memset(&ifData, 0, sizeof(ifData));
		ifData.cbSize = sizeof(ifData);
		if (!SetupDiEnumDeviceInterfaces(hInfo, NULL, &kGuidUsbDeviceInterface, idx, &ifData))
			break;

		DWORD need = 0;
		SetupDiGetDeviceInterfaceDetailA(hInfo, &ifData, NULL, 0, &need, NULL);
		if (need == 0)
			continue;
		std::vector<BYTE> buf(need);
		PSP_DEVICE_INTERFACE_DETAIL_DATA_A detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_A)&buf[0];
		detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
		SP_DEVINFO_DATA devInfo;
		memset(&devInfo, 0, sizeof(devInfo));
		devInfo.cbSize = sizeof(devInfo);
		if (!SetupDiGetDeviceInterfaceDetailA(hInfo, &ifData, detail, need, NULL, &devInfo))
			continue;

		UsbDeviceEntry d;
		d.usbPath = detail->DevicePath;
		if (!GetInstanceIdString(hInfo, &devInfo, &d.instanceId))
			continue;
		if (hubIds.find(LowerAscii(d.instanceId)) != hubIds.end())
			continue;
		if (!GetParentInstanceId(devInfo.DevInst, &d.parentId))
			continue;

		GetPropString(hInfo, &devInfo, SPDRP_SERVICE, &d.service);
		std::string location, name;
		GetPropString(hInfo, &devInfo, SPDRP_LOCATION_INFORMATION, &location);
		d.port = ParsePortFromLocation(location);
	 if (d.port <= 0)
			continue;
		ParseVidPid(d.usbPath, &d.vid, &d.pid);
		GetPropString(hInfo, &devInfo, SPDRP_FRIENDLYNAME, &name);
		if (name.empty())
			GetPropString(hInfo, &devInfo, SPDRP_DEVICEDESC, &name);
		d.name = WFromA(name);
		devs.push_back(d);
	}
	SetupDiDestroyDeviceInfoList(hInfo);
}

int FindHubIndex(const std::string &instanceId)
{
	std::map<std::string, int>::iterator it = g_hubIndex.find(instanceId);
	return it == g_hubIndex.end() ? -1 : it->second;
}

UsbPortRow *FindPortRow(UsbHubRow &hub, int port)
{
	for (size_t i = 0; i < hub.portRows.size(); i++) {
		if (hub.portRows[i].index == port)
			return &hub.portRows[i];
	}
	return NULL;
}

int FindChildHub(const std::string &hubId, int port)
{
	for (size_t i = 0; i < g_usbHubs.size(); i++) {
		if (g_usbHubs[i].parentId == hubId &&
			ParsePortFromLocation(g_usbHubs[i].location) == port)
			return (int)i;
	}
	return -1;
}

const UsbDeviceEntry *FindPortDevice(const std::string &hubId, int port)
{
	for (size_t i = 0; i < g_usbDevices.size(); i++) {
		if (g_usbDevices[i].parentId == hubId && g_usbDevices[i].port == port)
			return &g_usbDevices[i];
	}
	return NULL;
}

const UsbDeviceEntry *FindDeviceByPath(const std::string &usbPath)
{
	std::string lo = LowerAscii(usbPath);
	for (size_t i = 0; i < g_usbDevices.size(); i++) {
		if (LowerAscii(g_usbDevices[i].usbPath) == lo)
			return &g_usbDevices[i];
	}
	return NULL;
}

std::wstring PortLabel(const std::string &hubId, int port)
{
	char buf[192];
	int childHub = FindChildHub(hubId, port);
	if (childHub >= 0) {
		unsigned vid = 0, pid = 0;
		ParseVidPid(g_usbHubs[childHub].instanceId, &vid, &pid);
		snprintf(buf, sizeof(buf), "Port %d   %04X:%04X   USB Hub", port, vid, pid);
		return U8(buf);
	}
	const UsbDeviceEntry *d = FindPortDevice(hubId, port);
	if (d) {
		unsigned vid = d->vid, pid = d->pid;
		if (!vid || !pid)
			ParseVidPid(d->instanceId, &vid, &pid);
		snprintf(buf, sizeof(buf), "Port %d   %04X:%04X", port, vid, pid);
		std::wstring t = U8(buf);
		if (!d->name.empty())
			t += L"   " + d->name;
		return t;
	}
	snprintf(buf, sizeof(buf), "Port %d   未连接", port);
	return U8(buf);
}

void AttachDeviceRows(DeviceInfo *info, HTREEITEM parentItem)
{
	info->item = InsertItem(parentItem, DeviceTitle(info), (LPARAM)info);
	info->itemPath = InsertItem(info->item, DevicePathText(info));
	info->itemState = InsertItem(info->item, L"状态: 待机");
	info->treeBound = true;
	info->titleText.clear();
	info->pathText.clear();
	info->stateText.clear();
	// 端口行此前可能是空行，展开无效；挂上设备后需再次展开父节点，保证设备节点可见
	TreeView_Expand(g_tree, parentItem, TVE_EXPAND);
	TreeView_Expand(g_tree, info->item, TVE_EXPAND);
}

// 把还没挂到树上的 rockusb 设备挂到对应的 Hub 端口下
void EnsureDevicesAttached()
{
	for (std::map<UINT, DeviceInfo *>::iterator it = g_devs.begin(); it != g_devs.end(); ++it) {
		DeviceInfo *info = it->second;
		if (info->treeBound)
			continue;
		HTREEITEM parentItem = NULL;
		const UsbDeviceEntry *d = FindDeviceByPath(std::string(info->desc.usbPath));
		if (d) {
			int hi = FindHubIndex(d->parentId);
			if (hi >= 0) {
				UsbPortRow *row = FindPortRow(g_usbHubs[hi], d->port);
				if (row)
					parentItem = row->item;
			}
		} else if (GetTickCount() - info->appearedTick < 3000) {
			continue;                  // 等下一轮拓扑枚举后再定位
		}
		if (!parentItem)
			parentItem = g_root;       // 定位失败时直接挂在根节点，避免设备不可见
		AttachDeviceRows(info, parentItem);
	}
}

bool IsTopLevelHub(size_t idx)
{
	const std::string &parentId = g_usbHubs[idx].parentId;
	if (parentId.empty())
		return true;
	for (size_t i = 0; i < g_usbHubs.size(); i++) {
		if (i != idx && g_usbHubs[i].instanceId == parentId)
			return false;
	}
	return true;
}

// 该 Hub 分支下（含子 Hub）是否存在 rockusb 设备
bool HubHasRockusb(int hubIdx)
{
	const std::string &hubId = g_usbHubs[hubIdx].instanceId;
	for (size_t i = 0; i < g_usbDevices.size(); i++) {
		if (g_usbDevices[i].parentId == hubId &&
			LowerAscii(g_usbDevices[i].service) == "rockusb")
			return true;
	}
	for (size_t i = 0; i < g_usbHubs.size(); i++) {
		if (g_usbHubs[i].parentId == hubId && HubHasRockusb((int)i))
			return true;
	}
	return false;
}

// 只建立通往 rockusb 设备的分支，空端口与非 rockusb 设备不显示
void CreateHubSubtree(int hubIdx, HTREEITEM parentItem, int *hubNo)
{
	UsbHubRow &hub = g_usbHubs[hubIdx];
	*hubNo += 1;
	char buf[64];
	snprintf(buf, sizeof(buf), "Hub #%d", *hubNo);
	std::wstring label = U8(buf);
	if (hub.isRoot)
		label += L"   (Root)";
	if (!hub.name.empty())
		label += L"   " + hub.name;
	hub.item = InsertItem(parentItem, label);
	g_hubIndex[hub.instanceId] = hubIdx;

	// 收集需要显示的端口：有 rockusb 设备的端口 + 子 Hub 分支含 rockusb 设备的端口
	std::vector<int> ports;
	for (size_t i = 0; i < g_usbDevices.size(); i++) {
		const UsbDeviceEntry &d = g_usbDevices[i];
		if (d.parentId != hub.instanceId || d.port <= 0)
			continue;
		if (LowerAscii(d.service) != "rockusb")
			continue;
		ports.push_back(d.port);
	}
	for (size_t i = 0; i < g_usbHubs.size(); i++) {
		if (g_usbHubs[i].parentId != hub.instanceId)
			continue;
		int port = ParsePortFromLocation(g_usbHubs[i].location);
		if (port > 0 && HubHasRockusb((int)i))
			ports.push_back(port);
	}
	std::sort(ports.begin(), ports.end());
	ports.erase(std::unique(ports.begin(), ports.end()), ports.end());

	hub.portRows.clear();
	for (size_t i = 0; i < ports.size(); i++) {
		int p = ports[i];
		UsbPortRow row;
		row.index = p;
		row.text = PortLabel(hub.instanceId, p);
		row.item = InsertItem(hub.item, row.text);
		hub.portRows.push_back(row);

		int childHub = FindChildHub(hub.instanceId, p);
		if (childHub >= 0)
			CreateHubSubtree(childHub, row.item, hubNo);
		TreeView_Expand(g_tree, row.item, TVE_EXPAND);
	}
	TreeView_Expand(g_tree, hub.item, TVE_EXPAND);
}

// 重建整棵 USB 树（Hub 变化时），并重新挂接 rockusb 设备
void RebuildUsbTree()
{
	for (std::map<UINT, DeviceInfo *>::iterator it = g_devs.begin(); it != g_devs.end(); ++it) {
		DeviceInfo *info = it->second;
		info->item = NULL;
		info->itemPath = NULL;
		info->itemState = NULL;
		info->treeBound = false;
		info->titleText.clear();
		info->pathText.clear();
		info->stateText.clear();
	}

	HTREEITEM child = TreeView_GetChild(g_tree, g_root);
	while (child) {
		HTREEITEM next = TreeView_GetNextSibling(g_tree, child);
		TreeView_DeleteItem(g_tree, child);
		child = next;
	}

	g_hubIndex.clear();
	for (size_t i = 0; i < g_usbHubs.size(); i++) {
		g_usbHubs[i].item = NULL;
		g_usbHubs[i].portRows.clear();
	}

	int hubNo = 0;
	for (size_t i = 0; i < g_usbHubs.size(); i++) {
		if (!IsTopLevelHub(i) || !HubHasRockusb((int)i))
			continue;
		CreateHubSubtree((int)i, g_root, &hubNo);
	}
	// 父节点不是 USB Hub 的（异常情况）且在 rockusb 分支下，也显示出来，避免漏节点
	for (size_t i = 0; i < g_usbHubs.size(); i++) {
		if (!g_usbHubs[i].item && HubHasRockusb((int)i))
			CreateHubSubtree((int)i, g_root, &hubNo);
	}

	TreeView_Expand(g_tree, g_root, TVE_EXPAND);
}

void UpdatePortTexts()
{
	for (size_t i = 0; i < g_usbHubs.size(); i++) {
		UsbHubRow &hub = g_usbHubs[i];
		for (size_t j = 0; j < hub.portRows.size(); j++) {
			UsbPortRow &row = hub.portRows[j];
			SetItemTextIfChanged(row.item, row.text, PortLabel(hub.instanceId, row.index));
		}
	}
}

// 定期重新枚举 USB 拓扑；拓扑变化时重建树
void RefreshUsbTopology()
{
	DWORD now = GetTickCount();
	if (g_lastTopoRefresh != 0 && now - g_lastTopoRefresh < kTopoRefreshMs)
		return;
	g_lastTopoRefresh = now;

	std::vector<UsbHubRow> hubs;
	EnumerateUsbHubs(hubs);
	std::vector<UsbDeviceEntry> devs;
	EnumerateUsbDevices(hubs, devs);

	// 排序后再做签名，避免枚举顺序抖动导致无谓重建
	std::sort(hubs.begin(), hubs.end(),
		[](const UsbHubRow &a, const UsbHubRow &b) { return a.instanceId < b.instanceId; });
	std::sort(devs.begin(), devs.end(),
		[](const UsbDeviceEntry &a, const UsbDeviceEntry &b) { return a.usbPath < b.usbPath; });

	std::string sig;
	char tmp[96];
	for (size_t i = 0; i < hubs.size(); i++) {
		snprintf(tmp, sizeof(tmp), "|%d|", hubs[i].ports);
		sig += hubs[i].instanceId + "|" + hubs[i].parentId + "|" + hubs[i].location + tmp + "\n";
	}
	for (size_t i = 0; i < devs.size(); i++) {
		snprintf(tmp, sizeof(tmp), "|%d|%u|%u|", devs[i].port, devs[i].vid, devs[i].pid);
		sig += devs[i].usbPath + "|" + devs[i].parentId + "|" + devs[i].service + tmp + "\n";
	}

	bool changed = (sig != g_usbTopoSig);
	g_usbTopoSig = sig;
	g_usbDevices = devs;
	if (changed) {
		g_usbHubs.swap(hubs);
		RebuildUsbTree();
	} else {
		UpdatePortTexts();
	}
	EnsureDevicesAttached();
}

// 把扫描快照同步到树控件（新增设备、移除已拔出设备）
void ReconcileDevices()
{
	std::vector<STRUCT_RKDEVICE_DESC> snap;
	{
		std::lock_guard<std::mutex> lock(g_snapMutex);
		snap = g_snap;
	}

	std::set<UINT> present;
	for (size_t i = 0; i < snap.size(); i++) {
		const STRUCT_RKDEVICE_DESC &d = snap[i];
		present.insert(d.uiLocationID);
		std::map<UINT, DeviceInfo *>::iterator it = g_devs.find(d.uiLocationID);
		if (it == g_devs.end()) {
			DeviceInfo *info = new DeviceInfo();
			info->key = d.uiLocationID;
			info->desc = d;
			info->appearedTick = GetTickCount();
			g_devs[info->key] = info;     // 行由拓扑刷新后挂到对应 Hub 端口下
		} else {
			// 设备重枚举后模式/路径可能变化
			it->second->desc = d;
		}
	}

	// 已拔出且烧录已结束的设备：回收线程并删除节点
	for (std::map<UINT, DeviceInfo *>::iterator it = g_devs.begin(); it != g_devs.end(); ) {
		DeviceInfo *info = it->second;
		if (present.find(it->first) == present.end() && !info->running.load()) {
			if (info->th.joinable())
				info->th.join();
			if (info->item)
				TreeView_DeleteItem(g_tree, info->item);
			delete info;
			it = g_devs.erase(it);
		} else {
			++it;
		}
	}

	EnsureDevicesAttached();
}

// 自动模式：给尚未烧录过的在线设备启动烧录
void AutoStartPending()
{
	if (!g_armed || !g_job)
		return;
	for (std::map<UINT, DeviceInfo *>::iterator it = g_devs.begin(); it != g_devs.end(); ++it) {
		DeviceInfo *info = it->second;
		if (info->running.load() || info->done.load())
			continue;
		if (!UsbSettled(info))
			continue;
		LaunchWorker(info);
	}
}

void UpdateStatusLabel()
{
	int running = 0;
	for (std::map<UINT, DeviceInfo *>::iterator it = g_devs.begin(); it != g_devs.end(); ++it) {
		if (it->second->running.load())
			running++;
	}
	const char *state = g_armed ? "自动烧录中" :
		(running > 0 ? "已停止（等待正在烧录的设备完成）" : "未开始");
	wchar_t buf[256];
	wsprintfW(buf, L"成功: %d    失败: %d    运行中: %d    状态: %s",
		g_okCount.load(), g_failCount.load(), running, U8(state).c_str());
	SetWindowTextW(g_lblStatus, buf);
}

// 计算进度条矩形（位于设备行右侧；树使用 TVS_FULLROWSELECT，行宽为整行）
bool ComputeBarRect(DeviceInfo *info, RECT *bar)
{
	RECT ir, cr;
	if (!TreeView_GetItemRect(g_tree, info->item, &ir, TRUE))
		return false;
	GetClientRect(g_tree, &cr);

	const int width = 180;
	const int height = 15;
	int left = ir.right - 12 - width;
	if (left < ir.left + 24)
		left = ir.left + 24;
	if (left + 60 > ir.right - 4)
		return false;

	bar->left = left;
	bar->right = ir.right - 12;
	bar->top = ir.top + ((ir.bottom - ir.top) - height) / 2;
	bar->bottom = bar->top + height;
	if (bar->bottom > ir.bottom)
		bar->bottom = ir.bottom;
	return true;
}

// 每 200ms 刷新树上的文本与进度条
void RefreshDevices()
{
	ReconcileDevices();
	RefreshUsbTopology();
	AutoStartPending();
	for (std::map<UINT, DeviceInfo *>::iterator it = g_devs.begin(); it != g_devs.end(); ++it) {
		DeviceInfo *info = it->second;
		if (!info->running.load() && info->th.joinable())
			info->th.join();

		SetItemTextIfChanged(info->item, info->titleText, DeviceTitle(info));
		SetItemTextIfChanged(info->itemPath, info->pathText, DevicePathText(info));
		SetItemTextIfChanged(info->itemState, info->stateText, L"状态: " + U8(DeviceStateText(info)));

		// 仅重绘进度条所在区域，避免整行频繁刷新
		if (info->running.load() || info->done.load()) {
			RECT bar;
			if (ComputeBarRect(info, &bar)) {
				InflateRect(&bar, 2, 2);
				InvalidateRect(g_tree, &bar, FALSE);
			}
		}
	}
	UpdateStatusLabel();
}

// 在设备行右侧绘制进度条（行内绘制，选中高亮不会覆盖）
void DrawDeviceProgress(LPNMTVCUSTOMDRAW cd, DeviceInfo *info)
{
	RECT bar;
	if (!ComputeBarRect(info, &bar))
		return;

	HDC hdc = cd->nmcd.hdc;

	bool success = info->done.load() && info->ok.load();
	bool failed = info->done.load() && !info->ok.load();
	int pct = info->percent.load();
	if (success || failed)
		pct = 100;
	if (pct < 0) pct = 0;
	if (pct > 100) pct = 100;

	HBRUSH bg = CreateSolidBrush(RGB(236, 236, 236));
	if (bg) {
		FillRect(hdc, &bar, bg);
		DeleteObject(bg);
	}

	COLORREF color = success ? RGB(46, 160, 67) : (failed ? RGB(200, 50, 50) : RGB(0, 120, 215));
	RECT fill = bar;
	fill.right = bar.left + (bar.right - bar.left) * pct / 100;
	if (fill.right > fill.left) {
		HBRUSH fb = CreateSolidBrush(color);
		if (fb) {
			FillRect(hdc, &fill, fb);
			DeleteObject(fb);
		}
	}
	FrameRect(hdc, &bar, (HBRUSH)GetStockObject(GRAY_BRUSH));

	wchar_t text[16];
	wsprintfW(text, L"%d%%", pct);
	COLORREF oldText = SetTextColor(hdc, pct >= 50 ? RGB(255, 255, 255) : RGB(32, 32, 32));
	int oldBk = SetBkMode(hdc, TRANSPARENT);
	RECT tr = bar;
	DrawTextW(hdc, text, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
	SetBkMode(hdc, oldBk);
	SetTextColor(hdc, oldText);
}

LRESULT TreeCustomDraw(LPNMTVCUSTOMDRAW cd)
{
	switch (cd->nmcd.dwDrawStage) {
	case CDDS_PREPAINT:
		return CDRF_NOTIFYITEMDRAW;
	case CDDS_ITEMPREPAINT: {
		DeviceInfo *info = (DeviceInfo *)cd->nmcd.lItemlParam;
		if (info && (info->running.load() || info->done.load()))
			return CDRF_NOTIFYPOSTPAINT;
		return CDRF_DODEFAULT;
	}
	case CDDS_ITEMPOSTPAINT: {
		DeviceInfo *info = (DeviceInfo *)cd->nmcd.lItemlParam;
		if (info)
			DrawDeviceProgress(cd, info);
		return CDRF_DODEFAULT;
	}
	}
	return CDRF_DODEFAULT;
}

// 字节数转易读文本
std::wstring FmtSize(UINT64 bytes)
{
	wchar_t buf[64];
	if (bytes >= 1024ULL * 1024)
		wsprintfW(buf, L"%u MB", (unsigned)(bytes / (1024ULL * 1024)));
	else if (bytes >= 1024)
		wsprintfW(buf, L"%u KB", (unsigned)(bytes / 1024));
	else
		wsprintfW(buf, L"%u 字节", (unsigned)bytes);
	return buf;
}

// 固件目标存储介质的中文名
std::wstring StorageTypeName(const std::string &type)
{
	if (type == "spi-nand") return L"SPI NAND";
	if (type == "spi-nor") return L"SPI NOR";
	if (type == "nand") return L"并行 NAND";
	if (type == "nor") return L"NOR";
	if (type == "mmc") return L"eMMC / SD";
	return L"未知";
}

// 校验 update.img 并生成提示文本；返回 false 表示固件不可解析
bool FirmwareReport(const std::string &path, std::wstring *title, std::wstring *body)
{
	rkflash::FirmwareInfo fi;
	std::string err;
	if (!rkflash::InspectUpdatePackage(path, &fi, &err)) {
		*title = L"固件校验失败";
		*body = L"该文件不是可烧录的 update.img，或无法解析分区信息：\r\n\r\n" + U8(err);
		return false;
	}

	*title = L"固件校验通过";
	std::wstring msg = L"固件合法，可解析分区：Rockchip update.img (RKFW)\r\n\r\n";
	wchar_t line[512];
	if (fi.hasLoader) {
		wsprintfW(line, L"loader：%s，%s\r\n", U8(fi.loaderDesc).c_str(), FmtSize(fi.loaderSize).c_str());
		msg += line;
	} else {
		wsprintfW(line, L"loader：无\r\n");
		msg += line;
	}
	unsigned writable = 0;
	for (size_t i = 0; i < fi.partitions.size(); i++)
		if (fi.partitions[i].hasImage)
			writable++;
	wsprintfW(line, L"RKAF 条目：%u 个，可写分区：%u 个，布局分区：%u 个\r\n",
		fi.entryCount, writable, (unsigned)fi.partitions.size());
	msg += line;
	msg += L"分区布局：" + U8(fi.layoutSource) + L"\r\n";

	// 存储介质：固件目标类型 + 布局中的设备名
	std::wstring storage = L"存储介质：" + StorageTypeName(fi.storageType);
	if (!fi.storageName.empty())
		storage += L"（" + U8(fi.storageName) + L"）";
	storage += L"\r\n";
	msg += storage;

	if (!fi.warning.empty())
		msg += L"提示：" + U8(fi.warning) + L"\r\n";

	msg += L"\r\n分区（起始扇区 / 大小）：\r\n";
	for (size_t i = 0; i < fi.partitions.size(); i++) {
		const rkflash::FirmwarePartition &p = fi.partitions[i];
		std::wstring sz = p.sectors ? FmtSize((UINT64)p.sectors * 512) : std::wstring(L"到盘尾");
		if (!p.hasImage)
			sz += L"  （布局定义，包内无镜像，不烧写）";
		wsprintfW(line, L"  %-12s 0x%08X  %s\r\n", U8(p.name).c_str(), (unsigned)p.lba, sz.c_str());
		msg += line;
	}
	*body = msg;
	return true;
}

// 根据当前界面状态构建烧录任务
void BuildJob()
{
	std::shared_ptr<rkflash::FlashJob> job = std::make_shared<rkflash::FlashJob>();
	job->updateFile = g_fwPath;
	job->reset = true;
	job->eraseFlash = (SendMessageW(g_chkErase, BM_GETCHECK, 0, 0) == BST_CHECKED);
	g_job = job;
}

void ChooseFirmware()
{
	wchar_t path[MAX_PATH + 1];
	memset(path, 0, sizeof(path));

	OPENFILENAMEW ofn;
	memset(&ofn, 0, sizeof(ofn));
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = g_hwnd;
	ofn.lpstrFilter = L"固件镜像 (*.img)\0*.img\0所有文件 (*.*)\0*.*\0";
	ofn.lpstrFile = path;
	ofn.nMaxFile = MAX_PATH;
	ofn.lpstrTitle = L"选择要烧录的 update.img";
	ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
	if (!GetOpenFileNameW(&ofn))
		return;

	// 选择即校验：合法且能解析分区才接受，否则清空避免误烧
	std::wstring title, body;
	if (!FirmwareReport(U8FromW(std::wstring(path)), &title, &body)) {
		MessageBoxW(g_hwnd, body.c_str(), title.c_str(), MB_OK | MB_ICONERROR);
		g_fwPath.clear();
		SetWindowTextW(g_edFw, L"");
		g_job.reset();
		return;
	}
	MessageBoxW(g_hwnd, body.c_str(), title.c_str(), MB_OK | MB_ICONINFORMATION);

	g_fwPath = U8FromW(std::wstring(path));
	SetWindowTextW(g_edFw, path);
	BuildJob();
}

void SetUiRunning(bool armed)
{
	EnableWindow(g_btnStart, armed ? FALSE : TRUE);
	EnableWindow(g_btnStop, armed ? TRUE : FALSE);
	EnableWindow(g_btnSel, armed ? FALSE : TRUE);
	EnableWindow(g_chkErase, armed ? FALSE : TRUE);
}

void OnStart()
{
	if (g_fwPath.empty()) {
		MessageBoxW(g_hwnd, L"请先选择要烧录的 update.img 固件。", L"提示", MB_OK | MB_ICONINFORMATION);
		return;
	}
	WIN32_FILE_ATTRIBUTE_DATA fad;
	if (!GetFileAttributesExW(U8(g_fwPath).c_str(), GetFileExInfoStandard, &fad)) {
		MessageBoxW(g_hwnd, L"固件文件不存在或无法访问。", L"提示", MB_OK | MB_ICONWARNING);
		return;
	}
	// 手动输入的路径也做一次解析校验，避免开始后才发现不可烧
	std::wstring title, body;
	if (!FirmwareReport(g_fwPath, &title, &body)) {
		MessageBoxW(g_hwnd, body.c_str(), title.c_str(), MB_OK | MB_ICONERROR);
		return;
	}

	BuildJob();
	g_armed = true;
	SetUiRunning(true);

	// 已在树上的设备：待机设备立即开始，失败的设备重试
	for (std::map<UINT, DeviceInfo *>::iterator it = g_devs.begin(); it != g_devs.end(); ++it) {
		DeviceInfo *info = it->second;
		if (info->running.load())
			continue;
		if (info->done.load() && info->ok.load())
			continue;
		if (!UsbSettled(info))
			continue;
		LaunchWorker(info);
	}
	UpdateStatusLabel();
}

void OnStop()
{
	// 停止接收新设备；正在烧录的设备会继续完成（避免写 flash 中途中断损坏设备）
	g_armed = false;
	SetUiRunning(false);
	UpdateStatusLabel();
}

void LayoutControls()
{
	RECT rc;
	GetClientRect(g_hwnd, &rc);
	const int pad = 10;
	int w = rc.right - pad * 2;
	if (w < 200)
		w = 200;
	int y = 10;

	MoveWindow(g_lblFw, pad, y + 4, 120, 20, TRUE);
	int editW = w - 124 - 108;
	if (editW < 100)
		editW = 100;
	MoveWindow(g_edFw, pad + 124, y, editW, 26, TRUE);
	MoveWindow(g_btnSel, rc.right - pad - 100, y, 100, 26, TRUE);

	y += 36;
	MoveWindow(g_chkErase, pad + 124, y, 170, 26, TRUE);
	MoveWindow(g_btnStart, pad + 306, y, 90, 26, TRUE);
	MoveWindow(g_btnStop, pad + 404, y, 90, 26, TRUE);
	MoveWindow(g_lblSettle, pad + 506, y + 5, 62, 20, TRUE);
	MoveWindow(g_edSettle, pad + 570, y + 1, 48, 24, TRUE);
	int sx = pad + 630;
	int sw = rc.right - pad - sx;
	if (sw < 80)
		sw = 80;
	MoveWindow(g_lblStatus, sx, y + 5, sw, 20, TRUE);

	y += 36;
	int treeH = rc.bottom - y - pad;
	if (treeH < 50)
		treeH = 50;
	MoveWindow(g_tree, pad, y, w, treeH, TRUE);
}

void ApplyFont(HWND h)
{
	SendMessageW(h, WM_SETFONT, (WPARAM)g_font, TRUE);
}

// 读取输入框里的等待秒数（输入非法时按 0 处理）
void UpdateSettleFromEdit()
{
	if (!g_edSettle)
		return;
	wchar_t buf[32];
	GetWindowTextW(g_edSettle, buf, 32);
	int sec = _wtoi(buf);
	if (sec < 0)
		sec = 0;
	if (sec > 3600)
		sec = 3600;
	g_settleMs = (DWORD)sec * 1000;
}

void CreateControls()
{
	HINSTANCE inst = (HINSTANCE)GetWindowLongPtrW(g_hwnd, GWLP_HINSTANCE);

	g_font = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
		OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
		DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
	if (!g_font)
		g_font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);

	g_lblFw = CreateWindowW(L"STATIC", L"固件 (update.img):", WS_CHILD | WS_VISIBLE,
		0, 0, 0, 0, g_hwnd, (HMENU)kIdLblFw, inst, NULL);
	g_edFw = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
		WS_CHILD | WS_VISIBLE | ES_READONLY | ES_AUTOHSCROLL,
		0, 0, 0, 0, g_hwnd, (HMENU)kIdFwEdit, inst, NULL);
	g_btnSel = CreateWindowW(L"BUTTON", L"选择固件...", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
		0, 0, 0, 0, g_hwnd, (HMENU)kIdBtnSel, inst, NULL);
	g_chkErase = CreateWindowW(L"BUTTON", L"写入前清空 Flash",
		WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
		0, 0, 0, 0, g_hwnd, (HMENU)kIdChkErase, inst, NULL);
	g_btnStart = CreateWindowW(L"BUTTON", L"开始", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
		0, 0, 0, 0, g_hwnd, (HMENU)kIdBtnStart, inst, NULL);
	g_btnStop = CreateWindowW(L"BUTTON", L"停止", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
		0, 0, 0, 0, g_hwnd, (HMENU)kIdBtnStop, inst, NULL);
	EnableWindow(g_btnStop, FALSE);
	g_lblSettle = CreateWindowW(L"STATIC", L"等待(秒):", WS_CHILD | WS_VISIBLE | SS_LEFT,
		0, 0, 0, 0, g_hwnd, (HMENU)kIdLblSettle, inst, NULL);
	g_edSettle = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"1",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER | ES_CENTER,
		0, 0, 0, 0, g_hwnd, (HMENU)kIdEdSettle, inst, NULL);
	g_lblStatus = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT,
		0, 0, 0, 0, g_hwnd, (HMENU)kIdStatus, inst, NULL);

	g_tree = CreateWindowExW(WS_EX_CLIENTEDGE, WC_TREEVIEWW, L"",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | TVS_HASBUTTONS | TVS_HASLINES |
		TVS_LINESATROOT | TVS_SHOWSELALWAYS | TVS_FULLROWSELECT,
		0, 0, 0, 0, g_hwnd, (HMENU)kIdTree, inst, NULL);

	SendMessageW(g_chkErase, BM_SETCHECK, BST_CHECKED, 0);

	ApplyFont(g_lblFw);
	ApplyFont(g_edFw);
	ApplyFont(g_btnSel);
	ApplyFont(g_chkErase);
	ApplyFont(g_btnStart);
	ApplyFont(g_btnStop);
	ApplyFont(g_lblSettle);
	ApplyFont(g_edSettle);
	ApplyFont(g_lblStatus);
	ApplyFont(g_tree);

	g_root = InsertItem(TVI_ROOT, L"rockusb 设备");
	LayoutControls();
	UpdateStatusLabel();
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_CREATE:
		g_hwnd = hwnd;
		CreateControls();
		SetTimer(hwnd, kTimerRefresh, 200, NULL);
		return 0;

	case WM_SIZE:
		if (g_tree)
			LayoutControls();
		return 0;

	case WM_GETMINMAXINFO: {
		MINMAXINFO *mmi = (MINMAXINFO *)lp;
		mmi->ptMinTrackSize.x = 940;
		mmi->ptMinTrackSize.y = 420;
		return 0;
	}

	case WM_TIMER:
		if (wp == kTimerRefresh)
			RefreshDevices();
		return 0;

	case WM_NOTIFY: {
		LPNMHDR nh = (LPNMHDR)lp;
		if (nh && nh->idFrom == kIdTree && nh->code == NM_CUSTOMDRAW)
			return TreeCustomDraw((LPNMTVCUSTOMDRAW)lp);
		return 0;
	}

	case WM_COMMAND:
		switch (LOWORD(wp)) {
		case kIdBtnSel:
			ChooseFirmware();
			return 0;
		case kIdBtnStart:
			OnStart();
			return 0;
		case kIdBtnStop:
			OnStop();
			return 0;
		case kIdChkErase:
			if (!g_armed)
				BuildJob();
			return 0;
		}
		if (LOWORD(wp) == kIdEdSettle && HIWORD(wp) == EN_CHANGE) {
			UpdateSettleFromEdit();
			return 0;
		}
		return 0;

	case WM_CLOSE: {
		int running = 0;
		for (std::map<UINT, DeviceInfo *>::iterator it = g_devs.begin(); it != g_devs.end(); ++it) {
			if (it->second->running.load())
				running++;
		}
		if (running > 0) {
			MessageBoxW(hwnd, L"仍有设备正在烧录，请等待完成后再关闭窗口。",
				L"提示", MB_OK | MB_ICONWARNING);
			return 0;
		}

		// 停止扫描线程，再回收所有设备线程
		g_scanStop = true;
		if (g_scanWake)
			SetEvent(g_scanWake);
		if (g_scanThread.joinable())
			g_scanThread.join();

		KillTimer(hwnd, kTimerRefresh);
		if (g_scan) {
			delete g_scan;          // 同时释放 g_log
			g_scan = NULL;
			g_log = NULL;
		}
		for (std::map<UINT, DeviceInfo *>::iterator it = g_devs.begin(); it != g_devs.end(); ++it) {
			DeviceInfo *info = it->second;
			if (info->th.joinable())
				info->th.join();
			delete info;
		}
		g_devs.clear();

		DestroyWindow(hwnd);
		return 0;
	}

	case WM_DESTROY:
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow)
{
	INITCOMMONCONTROLSEX icc;
	icc.dwSize = sizeof(icc);
	icc.dwICC = ICC_TREEVIEW_CLASSES | ICC_STANDARD_CLASSES;
	InitCommonControlsEx(&icc);

	WNDCLASSEXW wc;
	memset(&wc, 0, sizeof(wc));
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = WndProc;
	wc.hInstance = hInstance;
	wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
	wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
	wc.lpszClassName = kClassName;
	if (!RegisterClassExW(&wc))
		return 1;

	g_hwnd = CreateWindowExW(0, kClassName, kTitle, WS_OVERLAPPEDWINDOW,
		CW_USEDEFAULT, CW_USEDEFAULT, 1100, 660, NULL, NULL, hInstance, NULL);
	if (!g_hwnd)
		return 1;
	ShowWindow(g_hwnd, nCmdShow);
	UpdateWindow(g_hwnd);

	// 扫描线程与扫描对象（g_scan 析构时释放 g_log）
	g_scanWake = CreateEventW(NULL, FALSE, FALSE, NULL);
	g_scan = new CRKScan();
	g_scan->SetVidPid();
	g_log = new CRKLog("", "", false);
	g_scan->SetLogObject(g_log);

	g_scanStop = false;
	g_scanThread = std::thread(ScannerThread);

	MSG msg;
	while (GetMessageW(&msg, NULL, 0, 0)) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	return 0;
}
