#ifndef BATCHFLASH_HEADER
#define BATCHFLASH_HEADER

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <string>
#include <vector>
#include <functional>

class CRKLog;

#include "DefineHeader.h"

namespace rkflash {

// 一个固件分区镜像
struct ImageItem {
	std::string partition;   // 分区名（与 parameter 中的一致），为空时使用 lba
	std::string file;        // 镜像文件路径
	bool hasLba = false;
	DWORD lba = 0;           // 显式起始扇区
};

// 一次烧录任务
struct FlashJob {
	std::string loader;      // MiniLoaderAll.bin，设备处于 Maskrom 时必填
	std::string parameter;   // parameter.txt，可选（用于写分区表及按分区名定位）
	std::string updateFile;  // update.img（RKFW 打包镜像），设置后忽略 images 列表
	std::vector<ImageItem> images;
	bool reset = true;       // 烧录完成后是否复位设备
	bool eraseFlash = true;  // 写入前是否整片擦除 flash（ini: erase=0 可关闭）
};

enum class Stage {
	DownloadBoot,
	WaitLoader,
	EraseFlash,
	WriteParameter,
	WriteImage,
	Reset,
	Done
};

struct ProgressInfo {
	Stage stage = Stage::DownloadBoot;
	std::string image;
	int percent = 0;
	std::string message;
};

using ProgressFn = std::function<void(const ProgressInfo &)>;

struct FlashResult {
	bool ok = false;
	std::string error;
};

// update.img 校验结果（选择固件时用来判断是否合法、能否解析分区）
struct FirmwarePartition {
	std::string name;      // 分区名
	DWORD lba = 0;         // 写入起始扇区
	DWORD sectors = 0;     // 扇区数，0 表示到盘尾
	bool fromLayout = false; // true: 来自 env/parameter 布局；false: 来自包内 RKAF 条目 lba
	bool hasImage = true;    // false: 布局里定义但包内没有镜像数据（不烧写）
};

struct FirmwareInfo {
	UINT entryCount = 0;             // RKAF 条目总数
	bool hasLoader = false;          // 是否含可下载的 loader
	UINT64 loaderSize = 0;
	std::string loaderDesc;          // loader 来源说明
	bool hasParameterEntry = false;  // 包内是否含 parameter 条目
	bool partsFromEnv = false;       // 分区布局是否来自 env.img
	std::string layoutSource;        // 布局来源描述（env.img mtdparts / RKAF lba 等）
	std::string storageName;         // 固件布局声明的存储设备，如 spi-nand0 / mmcblk0
	std::string storageType;         // 归一化类型：spi-nand / spi-nor / nand / mmc，空表示未知
	std::vector<FirmwarePartition> partitions; // 可写分区
	std::string warning;             // 非致命提示
};

// 校验 update.img：能解析返回 true 并填充 info，否则返回 false 并给出 error
bool InspectUpdatePackage(const std::string &path, FirmwareInfo *info, std::string *error);

// 从 ini 配置文件加载烧录任务（相对路径以 ini 所在目录为基准）
bool LoadJobFromIni(const std::string &iniPath, FlashJob *job, std::string *error);

// 设备唯一标识：bus/port（对应 uiLocationID）
std::string DeviceKey(const STRUCT_RKDEVICE_DESC &desc);
std::string FormatLocation(UINT locationId);
bool MatchKey(const STRUCT_RKDEVICE_DESC &desc, const std::string &key);

// 对单个设备执行完整烧录流程（线程安全，可在每个设备的工作线程中调用）
bool FlashDevice(const STRUCT_RKDEVICE_DESC &desc, const FlashJob &job, CRKLog *log,
	const ProgressFn &progress, FlashResult *result);

}

#endif
