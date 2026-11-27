#include "BatchFlash.h"
#include "RKComm.h"
#include "RKImage.h"
#include "RKDevice.h"
#include "RKScan.h"
#include "RKLog.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <cstddef>
#include <map>
#include <fstream>

extern UINT CRC_32(unsigned char *pData, UINT ulSize);

namespace rkflash {

namespace {

const DWORD kDefaultRwLba = 128;            // 每次读写 128 个扇区(64KB)
const DWORD kEraseChunkSectors = 1024 * 32; // 擦除时每次最多 32K 个扇区
const UINT64 kUnknownSize = 0xFFFFFFFFULL;
const DWORD kParamStartLba = 0x2000;        // parameter 固定写入位置

// 擦除进度回调桥接：底层是 C 函数指针，用 thread_local 指向当前设备的进度函数
thread_local const ProgressFn *g_eraseProgress = NULL;

void EraseProgressTrampoline(UINT deviceLayer, ENUM_PROGRESS_PROMPT promptID,
	long long totalValue, long long currentValue, ENUM_CALL_STEP emCall)
{
	if (!g_eraseProgress || !*g_eraseProgress)
		return;
	ProgressInfo p;
	p.stage = Stage::EraseFlash;
	if (totalValue > 0)
		p.percent = (int)(currentValue * 100 / totalValue);
	else
		p.percent = 0;
	if (p.percent < 0)
		p.percent = 0;
	if (p.percent > 100)
		p.percent = 100;
	p.message = (promptID == ERASEFLASH_PROGRESS) ? "erasing flash" : "erase";
	(*g_eraseProgress)(p);
}

struct PartInfo {
	UINT64 offset;  // 起始扇区
	UINT64 size;    // 扇区数，0xFFFFFFFF 表示剩余全部
};

std::string Trim(const std::string &s)
{
	size_t b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos)
		return "";
	size_t e = s.find_last_not_of(" \t\r\n");
	return s.substr(b, e - b + 1);
}

std::string ToLower(std::string s)
{
	for (size_t i = 0; i < s.size(); i++)
		s[i] = (char)tolower((unsigned char)s[i]);
	return s;
}

bool FileExists(const std::string &path)
{
	FILE *f = fopen(path.c_str(), "rb");
	if (!f)
		return false;
	fclose(f);
	return true;
}

bool IsAbsolutePath(const std::string &p)
{
	if (p.empty())
		return false;
	if (p[0] == '/' || p[0] == '\\')
		return true;
	if (p.size() > 2 && p[1] == ':' && (p[2] == '/' || p[2] == '\\'))
		return true;
	return false;
}

std::string JoinPath(const std::string &base, const std::string &file)
{
	if (file.empty() || IsAbsolutePath(file))
		return file;
	if (base.empty())
		return file;
	return base + "/" + file;
}

// 将 path 中的目录部分取出来（用于 ini 相对路径）
std::string DirName(const std::string &path)
{
	size_t pos = path.find_last_of("/\\");
	if (pos == std::string::npos)
		return "";
	return path.substr(0, pos);
}

// 按 "len@offset(name)" 解析 parameter 中的分区描述
bool ParsePartitionTrim(const std::string &item, std::map<std::string, PartInfo> *out)
{
	std::string s = Trim(item);
	if (s.empty())
		return true;
	size_t at = s.find('@');
	size_t lp = s.find('(');
	size_t rp = s.find(')');
	if (at == std::string::npos || lp == std::string::npos || rp == std::string::npos || lp < at || rp < lp)
		return true; // 忽略无法识别的项

	std::string lenStr = Trim(s.substr(0, at));
	std::string offStr = Trim(s.substr(at + 1, lp - at - 1));
	std::string name = Trim(s.substr(lp + 1, rp - lp - 1));
	if (name.empty() || name == "-")
		return true;
	// 分区名可能带属性标记，如 boot:bootable，按冒号前名称索引
	size_t flagPos = name.find(':');
	if (flagPos != std::string::npos)
		name = name.substr(0, flagPos);
	name = Trim(name);
	if (name.empty())
		return true;

	UINT64 size;
	if (lenStr == "-" || lenStr.empty())
		size = kUnknownSize;
	else
		size = (UINT64)strtoull(lenStr.c_str(), NULL, 0);

	UINT64 offset = (UINT64)strtoull(offStr.c_str(), NULL, 0);
	PartInfo info;
	info.offset = offset;
	info.size = size;
	out->insert(std::make_pair(ToLower(name), info));
	return true;
}

bool ParseParameterFile(const std::string &path, std::map<std::string, PartInfo> *out, std::string *err)
{
	std::ifstream in(path.c_str(), std::ios::in | std::ios::binary);
	if (!in) {
		if (err) *err = "can't open parameter file: " + path;
		return false;
	}
	std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	in.close();

	size_t pos = text.find("mtdparts=");
	if (pos == std::string::npos) {
		if (err) *err = "no mtdparts found in parameter file";
		return false;
	}
	pos += 9; // strlen("mtdparts=")
	size_t lineEnd = text.find('\n', pos);
	if (lineEnd == std::string::npos)
		lineEnd = text.size();
	size_t colon = text.find(':', pos);
	if (colon != std::string::npos && colon < lineEnd)
		pos = colon + 1;

	std::string spec = text.substr(pos, lineEnd - pos);
	size_t start = 0;
	while (start <= spec.size()) {
		size_t comma = spec.find(',', start);
		if (comma == std::string::npos)
			comma = spec.size();
		ParsePartitionTrim(spec.substr(start, comma - start), out);
		if (comma == spec.size())
			break;
		start = comma + 1;
	}
	if (out->empty()) {
		if (err) *err = "no partition found in parameter file";
		return false;
	}
	return true;
}

bool ReadFileHeader(const std::string &path, BYTE out[4])
{
	FILE *f = fopen(path.c_str(), "rb");
	if (!f)
		return false;
	size_t n = fread(out, 1, 4, f);
	fclose(f);
	return n == 4;
}

enum ImageType { IMAGE_RAW = 0, IMAGE_SPARSE, IMAGE_UBIFS };

ImageType DetectImageType(const std::string &path)
{
	BYTE magic[4] = { 0 };
	if (ReadFileHeader(path, magic)) {
		DWORD v = 0;
		memcpy(&v, magic, 4);
		if (v == SPARSE_HEADER_MAGIC)
			return IMAGE_SPARSE;
		if (v == UBI_HEADER_MAGIC)
			return IMAGE_UBIFS;
	}
	return IMAGE_RAW;
}

bool EraseLbaRange(CRKUsbComm *comm, DWORD offset, UINT64 sectors, std::string *err)
{
	while (sectors > 0) {
		DWORD chunk = (DWORD)(sectors > kEraseChunkSectors ? kEraseChunkSectors : sectors);
		int ret = comm->RKU_EraseLBA(offset, chunk);
		if (ret != ERR_SUCCESS) {
			if (err) {
				char buf[128];
				snprintf(buf, sizeof(buf), "erase LBA failed at 0x%08x, ret=%d", (unsigned)offset, ret);
				*err = buf;
			}
			return false;
		}
		offset += chunk;
		sectors -= chunk;
	}
	return true;
}

bool EraseUbiRange(CRKUsbComm *comm, DWORD offset, UINT64 partSectors, std::string *err)
{
	BYTE flashID[5] = { 0 };
	int ret = comm->RKU_ReadFlashID(flashID);
	if (ret == ERR_SUCCESS) {
		DWORD id = 0;
		memcpy(&id, flashID, 4);
		if (id == 0x434d4d45) // "EMMC"
			return true;
	}
	if (ret != ERR_SUCCESS) {
		if (err) *err = "read flash id failed";
		return false;
	}

	STRUCT_FLASHINFO_CMD info;
	memset(&info, 0, sizeof(info));
	UINT uiRead = 0;
	ret = comm->RKU_ReadFlashInfo((BYTE *)&info, &uiRead);
	if (ret != ERR_SUCCESS || info.usBlockSize == 0) {
		if (err) *err = "read flash info failed";
		return false;
	}
	if (partSectors == kUnknownSize) {
		if (info.uiFlashSize <= offset) {
			if (err) *err = "invalid partition size";
			return false;
		}
		partSectors = info.uiFlashSize - offset;
	}

	DWORD startBlock = offset / info.usBlockSize;
	UINT64 blocks = (partSectors + info.usBlockSize - 1) / info.usBlockSize;
	DWORD pos = startBlock;
	while (blocks > 0) {
		DWORD cnt = (DWORD)(blocks > MAX_ERASE_BLOCKS ? MAX_ERASE_BLOCKS : blocks);
		ret = comm->RKU_EraseBlock(0, pos, cnt, ERASE_FORCE);
		if (ret != ERR_SUCCESS && ret != ERR_FOUND_BAD_BLOCK) {
			if (err) {
				char buf[128];
				snprintf(buf, sizeof(buf), "erase block failed at %u, ret=%d", (unsigned)pos, ret);
				*err = buf;
			}
			return false;
		}
		pos += cnt;
		blocks -= cnt;
	}
	return true;
}

// 写入 parameter.txt 到设备 0x2000 扇区
// 将 parameter 内容封装为 "PARM" 结构并写入设备 0x2000 扇区
bool WriteParameterBuffer(CRKUsbComm *comm, const BYTE *data, size_t size, std::string *err)
{
	if (size == 0 || size > 512 * 1024) {
		if (err) *err = "invalid parameter size";
		return false;
	}

	long long total = (long long)size + 8;
	BYTE *buf = new BYTE[(size_t)total + 4];
	memset(buf, 0, (size_t)total + 4);
	memcpy(buf + 8, data, size);

	*(UINT *)buf = 0x4D524150;                 // "PARM"
	*(UINT *)(buf + 4) = (UINT)total;
	*(UINT *)(buf + total) = CRC_32(buf + 8, (UINT)size);

	DWORD sectors = (DWORD)((total + 511) / 512);
	int ret = comm->RKU_WriteLBA(kParamStartLba, sectors, buf);
	delete[] buf;
	if (ret != ERR_SUCCESS) {
		if (err) *err = "write parameter failed";
		return false;
	}
	return true;
}

bool WriteParameter(CRKUsbComm *comm, const std::string &path, std::string *err)
{
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) {
		if (err) *err = "can't open parameter file: " + path;
		return false;
	}
	_fseeki64(f, 0, SEEK_END);
	long long fileSize = _ftelli64(f);
	_fseeki64(f, 0, SEEK_SET);
	if (fileSize <= 0 || fileSize > 512 * 1024) {
		fclose(f);
		if (err) *err = "invalid parameter file size";
		return false;
	}

	BYTE *data = new BYTE[(size_t)fileSize];
	size_t readSize = fread(data, 1, (size_t)fileSize, f);
	fclose(f);
	if ((long long)readSize != fileSize) {
		delete[] data;
		if (err) *err = "read parameter file failed";
		return false;
	}
	bool ok = WriteParameterBuffer(comm, data, readSize, err);
	delete[] data;
	return ok;
}

// 从文件指定偏移开始，将 byteSize 字节按扇区写入 flash
bool WriteImageRange(CRKUsbComm *comm, DWORD startLba, const std::string &path,
	UINT64 dataOffset, UINT64 byteSize, const ProgressFn &report, int percentBase, int percentSpan, std::string *err)
{
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) {
		if (err) *err = "can't open image file: " + path;
		return false;
	}
	if (byteSize == 0) {
		fclose(f);
		if (err) *err = "invalid image range";
		return false;
	}
	_fseeki64(f, (long long)dataOffset, SEEK_SET);

	BYTE buf[SECTOR_SIZE * kDefaultRwLba];
	UINT64 written = 0;
	DWORD lba = startLba;
	while (written < byteSize) {
		memset(buf, 0, sizeof(buf));
		size_t want = (size_t)((byteSize - written) > (UINT64)sizeof(buf) ? sizeof(buf) : (byteSize - written));
		size_t got = fread(buf, 1, want, f);
		if (got != want) {
			fclose(f);
			if (err) *err = "read image file failed";
			return false;
		}
		DWORD sectors = (DWORD)((got + SECTOR_SIZE - 1) / SECTOR_SIZE);
		int ret = comm->RKU_WriteLBA(lba, sectors, buf);
		if (ret != ERR_SUCCESS) {
			fclose(f);
			if (err) {
				char msg[128];
				snprintf(msg, sizeof(msg), "write LBA failed at 0x%08x, ret=%d", (unsigned)lba, ret);
				*err = msg;
			}
			return false;
		}
		written += got;
		lba += sectors;
		if (report) {
			ProgressInfo p;
			p.stage = Stage::WriteImage;
			p.percent = percentBase + (int)(written * percentSpan / byteSize);
			report(p);
		}
	}
	fclose(f);
	return true;
}

bool WriteRawImage(CRKUsbComm *comm, DWORD startLba, const std::string &path,
	const ProgressFn &report, int percentBase, int percentSpan, std::string *err)
{
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) {
		if (err) *err = "can't open image file: " + path;
		return false;
	}
	_fseeki64(f, 0, SEEK_END);
	long long fileSize = _ftelli64(f);
	fclose(f);
	if (fileSize <= 0) {
		if (err) *err = "invalid image file: " + path;
		return false;
	}
	return WriteImageRange(comm, startLba, path, 0, (UINT64)fileSize, report, percentBase, percentSpan, err);
}

bool WriteSparseImage(CRKUsbComm *comm, DWORD startLba, UINT64 partSectors, const std::string &path,
	const ProgressFn &report, int percentBase, int percentSpan, std::string *err)
{
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) {
		if (err) *err = "can't open image file: " + path;
		return false;
	}
	sparse_header header;
	if (fread(&header, 1, sizeof(header), f) != sizeof(header) || header.magic != SPARSE_HEADER_MAGIC) {
		fclose(f);
		if (err) *err = "invalid sparse image";
		return false;
	}

	UINT64 imageBytes = (UINT64)header.blk_sz * header.total_blks;
	if (partSectors == kUnknownSize)
		partSectors = (imageBytes + SECTOR_SIZE - 1) / SECTOR_SIZE;
	if (partSectors > 0 && !EraseLbaRange(comm, startLba, partSectors, err)) {
		fclose(f);
		return false;
	}

	if (header.file_hdr_sz > sizeof(header))
		_fseeki64(f, (long long)(header.file_hdr_sz - sizeof(header)), SEEK_CUR);

	DWORD chunkHdrSz = header.chunk_hdr_sz;
	if (chunkHdrSz < sizeof(chunk_header))
		chunkHdrSz = sizeof(chunk_header);

	BYTE buf[SECTOR_SIZE * kDefaultRwLba];
	UINT64 written = 0;
	DWORD lba = startLba;

	for (UINT i = 0; i < header.total_chunks; i++) {
		chunk_header chunk;
		if (fread(&chunk, 1, sizeof(chunk), f) != sizeof(chunk)) {
			fclose(f);
			if (err) *err = "read sparse chunk failed";
			return false;
		}
		if (chunkHdrSz > (DWORD)sizeof(chunk_header))
			_fseeki64(f, (long long)(chunkHdrSz - sizeof(chunk_header)), SEEK_CUR);

		UINT64 dataSize = 0;
		switch (chunk.chunk_type) {
		case CHUNK_TYPE_RAW:
			dataSize = (UINT64)chunk.total_sz - chunkHdrSz;
			while (dataSize > 0) {
				memset(buf, 0, sizeof(buf));
				size_t want = (size_t)(dataSize > sizeof(buf) ? sizeof(buf) : dataSize);
				if (fread(buf, 1, want, f) != want) {
					fclose(f);
					if (err) *err = "read sparse data failed";
					return false;
				}
				DWORD sectors = (DWORD)((want + SECTOR_SIZE - 1) / SECTOR_SIZE);
				int ret = comm->RKU_WriteLBA(lba, sectors, buf);
				if (ret != ERR_SUCCESS) {
					fclose(f);
					if (err) *err = "write sparse data failed";
					return false;
				}
				lba += sectors;
				dataSize -= want;
				written += want;
				if (report && imageBytes) {
					ProgressInfo p;
					p.stage = Stage::WriteImage;
					p.percent = percentBase + (int)(written * percentSpan / imageBytes);
					report(p);
				}
			}
			break;
		case CHUNK_TYPE_FILL: {
			DWORD fill = 0;
			if (fread(&fill, 1, 4, f) != 4) {
				fclose(f);
				if (err) *err = "read sparse fill value failed";
				return false;
			}
			UINT64 fillBytes = (UINT64)chunk.chunk_sz * header.blk_sz;
			while (fillBytes > 0) {
				size_t want = (size_t)(fillBytes > sizeof(buf) ? sizeof(buf) : fillBytes);
				for (size_t k = 0; k + 4 <= want; k += 4)
					*(DWORD *)(buf + k) = fill;
				DWORD sectors = (DWORD)((want + SECTOR_SIZE - 1) / SECTOR_SIZE);
				int ret = comm->RKU_WriteLBA(lba, sectors, buf);
				if (ret != ERR_SUCCESS) {
					fclose(f);
					if (err) *err = "write sparse fill failed";
					return false;
				}
				lba += sectors;
				fillBytes -= want;
				written += want;
				if (report && imageBytes) {
					ProgressInfo p;
					p.stage = Stage::WriteImage;
					p.percent = percentBase + (int)(written * percentSpan / imageBytes);
					report(p);
				}
			}
			break;
		}
		case CHUNK_TYPE_DONT_CARE: {
			UINT64 skipBytes = (UINT64)chunk.chunk_sz * header.blk_sz;
			DWORD sectors = (DWORD)((skipBytes + SECTOR_SIZE - 1) / SECTOR_SIZE);
			lba += sectors;
			written += skipBytes;
			if (report && imageBytes) {
				ProgressInfo p;
				p.stage = Stage::WriteImage;
				p.percent = percentBase + (int)(written * percentSpan / imageBytes);
				report(p);
			}
			break;
		}
		case CHUNK_TYPE_CRC32: {
			DWORD crc = 0;
			fread(&crc, 1, 4, f);
			break;
		}
		default:
			fclose(f);
			if (err) *err = "unknown sparse chunk type";
			return false;
		}
	}
	fclose(f);
	return true;
}

bool FindDeviceByKey(CRKScan &scan, const std::string &key, const STRUCT_RKDEVICE_DESC &source,
	STRUCT_RKDEVICE_DESC *out, UINT timeoutMs, std::string *err)
{
	DWORD start = GetTickCount();
	while (GetTickCount() - start <= timeoutMs) {
		int count = scan.Search(RKUSB_MASKROM | RKUSB_LOADER);
		for (int i = 0; i < count; i++) {
			STRUCT_RKDEVICE_DESC dev;
			if (!scan.GetDevice(dev, i))
				continue;
			if (MatchKey(dev, key)) {
				*out = dev;
				return true;
			}
		}
		Sleep(100);
	}
	if (err) {
		char buf[128];
		snprintf(buf, sizeof(buf), "device %s not found (vid=%04x pid=%04x)",
			key.c_str(), source.usVid, source.usPid);
		*err = buf;
	}
	return false;
}

bool FindDeviceByLocation(CRKScan &scan, UINT location, STRUCT_RKDEVICE_DESC *out,
	UINT timeoutMs, std::string *err)
{
	DWORD start = GetTickCount();
	while (GetTickCount() - start <= timeoutMs) {
		int count = scan.Search(RKUSB_LOADER);
		for (int i = 0; i < count; i++) {
			STRUCT_RKDEVICE_DESC dev;
			if (!scan.GetDevice(dev, i))
				continue;
			// Maskrom -> Loader 切换时 VID/PID 会变化，只能用位置(bus/port)匹配
			if (dev.uiLocationID == location) {
				*out = dev;
				return true;
			}
		}
		Sleep(100);
	}
	if (err) {
		char buf[128];
		snprintf(buf, sizeof(buf), "device at location %u not found in loader mode", (unsigned)location);
		*err = buf;
	}
	return false;
}

// ---------- update.img（RKFW 包 / RKAF 条目表） ----------

struct UpdateEntry {
	std::string name;        // 分区名
	std::string file;        // 原始文件名（仅用于日志）
	DWORD lba;               // 起始扇区，0xFFFFFFFF 表示不对应分区（package-file/bootloader）
	DWORD sectorCount;       // 分区扇区数
	UINT64 dataOffset;       // 在 update.img 中的绝对偏移
	UINT64 byteSize;         // 数据字节数
};

struct UpdatePackage {
	std::string path;
	std::string chipCode;    // RKFW 头声明的目标芯片代号（如 F011），老固件可能为空
	UINT64 bootOffset;       // RKFW 内嵌 loader（download.bin）偏移
	UINT64 bootSize;
	UINT64 fwOffset;         // RKAF 段偏移
	UINT64 fwSize;
	std::vector<UpdateEntry> entries;

	// 设备分区布局：从包内 env.img 的 blkdevparts 解析
	struct FlashPart {
		std::string name;    // 分区名
		UINT64 offset;       // 设备字节偏移
		UINT64 size;         // 字节数，0 表示到盘尾
	};
	std::vector<FlashPart> parts;
};

std::string FieldString(const BYTE *p, size_t len)
{
	std::string s;
	for (size_t i = 0; i < len && p[i]; i++)
		s.push_back((char)p[i]);
	return s;
}

// 芯片代号只接受可打印 ASCII；老固件该字段是枚举值，不是 ASCII，视为未知
std::string ChipCodeString(const BYTE *data, size_t len)
{
	std::string chip((const char *)data, len);
	size_t end = chip.find('\0');
	if (end != std::string::npos)
		chip.erase(end);
	for (size_t i = 0; i < chip.size(); i++) {
		if ((unsigned char)chip[i] < 0x20 || (unsigned char)chip[i] > 0x7E)
			return std::string();
	}
	return chip;
}

bool ParseUpdatePackage(const std::string &path, UpdatePackage *pkg, std::string *err)
{
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) {
		if (err) *err = "can't open update image: " + path;
		return false;
	}
	_fseeki64(f, 0, SEEK_END);
	UINT64 fileSize = (UINT64)_ftelli64(f);
	_fseeki64(f, 0, SEEK_SET);

	STRUCT_RKIMAGE_HEAD head;
	memset(&head, 0, sizeof(head));
	if (fileSize < sizeof(head) || fread(&head, 1, sizeof(head), f) != sizeof(head) ||
		memcmp(&head.uiTag, "RKFW", 4) != 0) {
		fclose(f);
		if (err) *err = "not a Rockchip update image (RKFW): " + path;
		return false;
	}
	if (head.usSize < 41 || head.dwFWSize == 0 ||
		(UINT64)head.dwFWOffset + head.dwFWSize > fileSize) {
		fclose(f);
		if (err) *err = "invalid RKFW header: " + path;
		return false;
	}

	// RKAF 头 140 字节（偏移 136 为条目数），每个条目 112 字节
	const UINT kRkafHeaderSize = 140;
	const UINT kRkafEntrySize = 112;
	BYTE rkaf[kRkafHeaderSize];
	_fseeki64(f, (long long)head.dwFWOffset, SEEK_SET);
	if (fread(rkaf, 1, sizeof(rkaf), f) != sizeof(rkaf) || memcmp(rkaf, "RKAF", 4) != 0) {
		fclose(f);
		if (err) *err = "invalid RKAF section in update image";
		return false;
	}
	UINT num = *(UINT *)(rkaf + 136);
	if (num == 0 || num > 64) {
		fclose(f);
		if (err) *err = "invalid RKAF entry count";
		return false;
	}

	pkg->path = path;
	// 新固件的 RKFW 头 emSupportChip 字段直接存芯片代号 ASCII（如 F011）
	pkg->chipCode = ChipCodeString((const BYTE *)&head + offsetof(STRUCT_RKIMAGE_HEAD, emSupportChip), 4);
	pkg->bootOffset = head.dwBootOffset;
	pkg->bootSize = head.dwBootSize;
	pkg->fwOffset = head.dwFWOffset;
	pkg->fwSize = head.dwFWSize;
	pkg->entries.clear();

	BYTE ent[kRkafEntrySize];
	for (UINT i = 0; i < num; i++) {
		_fseeki64(f, (long long)(head.dwFWOffset + kRkafHeaderSize + i * kRkafEntrySize), SEEK_SET);
		if (fread(ent, 1, sizeof(ent), f) != sizeof(ent)) {
			fclose(f);
			if (err) *err = "failed to read RKAF entries";
			return false;
		}
		UpdateEntry e;
		e.name = FieldString(ent, 32);
		e.file = FieldString(ent + 32, 32);
		e.sectorCount = *(UINT *)(ent + 92);
		e.lba = *(UINT *)(ent + 100);
		e.byteSize = *(UINT *)(ent + 108);
		e.dataOffset = (UINT64)head.dwFWOffset + *(UINT *)(ent + 96);
		if (e.byteSize == 0)
			continue;
		if (e.dataOffset + e.byteSize > (UINT64)head.dwFWOffset + head.dwFWSize) {
			fclose(f);
			if (err) *err = "RKAF entry out of range: " + e.name;
			return false;
		}
		pkg->entries.push_back(e);
	}
	fclose(f);
	if (pkg->entries.empty()) {
		if (err) *err = "no usable entry in update image";
		return false;
	}
	return true;
}

// 解析 "32K" / "512K" / "10M" / "0x400000" 这类大小或偏移（二进制单位）
bool ParseSizeValue(const std::string &tok, UINT64 *bytes)
{
	std::string s = Trim(tok);
	if (s.empty())
		return false;
	UINT64 mult = 1;
	char last = (char)toupper((unsigned char)s[s.size() - 1]);
	if (last == 'K') {
		mult = 1024ULL;
		s = s.substr(0, s.size() - 1);
	} else if (last == 'M') {
		mult = 1024ULL * 1024;
		s = s.substr(0, s.size() - 1);
	} else if (last == 'G') {
		mult = 1024ULL * 1024 * 1024;
		s = s.substr(0, s.size() - 1);
	}
	if (s.empty())
		return false;
	*bytes = (UINT64)strtoull(s.c_str(), NULL, 0) * mult;
	return true;
}

// 解析 blkdevparts 的分区描述，如
// "32K(env),512K@32K(idblock),10M@4M(boot),-(reserved)"
// 未写 @偏移 的项紧接上一分区；"-" 表示占用到盘尾
bool ParseBlkdevParts(const std::string &spec, std::vector<UpdatePackage::FlashPart> *out)
{
	std::string text = Trim(spec);
	if (text.empty())
		return false;
	UINT64 cursor = 0;
	size_t start = 0;
	while (start <= text.size()) {
		size_t comma = text.find(',', start);
		if (comma == std::string::npos)
			comma = text.size();
		std::string item = Trim(text.substr(start, comma - start));
		if (!item.empty()) {
			size_t lp = item.find('(');
			size_t rp = item.find(')');
			if (lp == std::string::npos || rp == std::string::npos || rp < lp)
				return false;
			std::string name = Trim(item.substr(lp + 1, rp - lp - 1));
			size_t flag = name.find(':');   // 去掉 boot:bootable 之类的标记
			if (flag != std::string::npos)
				name = name.substr(0, flag);
			name = Trim(name);
			std::string body = Trim(item.substr(0, lp));
			if (name.empty() || body.empty())
				return false;

			// 破坏性检查：blkdevparts 后面可能还跟着别的 env 变量
			if (body.find(' ') != std::string::npos)
				break;

			UINT64 size = 0;
			bool rest = (body == "-");
			size_t at = body.find('@');
			if (at != std::string::npos) {
				std::string sizeStr = Trim(body.substr(0, at));
				UINT64 offset = 0;
				if (!ParseSizeValue(Trim(body.substr(at + 1)), &offset))
					return false;
				cursor = offset;
				if (sizeStr == "-")
					rest = true;
				else if (!ParseSizeValue(sizeStr, &size))
					return false;
			} else if (!rest && !ParseSizeValue(body, &size)) {
				return false;
			}

			UpdatePackage::FlashPart p;
			p.name = name;
			p.offset = cursor;
			p.size = rest ? 0 : size;
			out->push_back(p);
			if (rest)
				break;
			cursor += size;
		}
		if (comma == text.size())
			break;
		start = comma + 1;
	}
	return !out->empty();
}

// 从包内 env.img（U-Boot 环境）提取分区描述：
//   blkdevparts=（eMMC/SD）与 mtdparts=（SPI NAND）两种写法格式一致
// 设备端分区布局的权威来源（不依赖 parameter.txt）
bool ReadRangeToMemory(const std::string &src, UINT64 offset, UINT64 size,
	std::vector<BYTE> *out, std::string *err);

bool LoadPartsFromEnv(UpdatePackage *pkg, std::string *source, std::string *deviceName)
{
	static const char *kKeys[] = { "blkdevparts=", "mtdparts=" };
	for (size_t i = 0; i < pkg->entries.size(); i++) {
		if (ToLower(pkg->entries[i].name) != "env")
			continue;
		const UpdateEntry &e = pkg->entries[i];
		std::vector<BYTE> data;
		if (!ReadRangeToMemory(pkg->path, e.dataOffset, e.byteSize, &data, NULL) || data.empty())
			return false;

		// env 是 NUL 分隔的明文，逐条拆出变量
		std::vector<std::string> lines;
		std::string cur;
		for (size_t k = 0; k < data.size(); k++) {
			if (data[k] == 0) {
				if (!cur.empty()) {
					lines.push_back(cur);
					cur.clear();
				}
			} else {
				cur.push_back((char)data[k]);
			}
		}
		if (!cur.empty())
			lines.push_back(cur);

		for (size_t key = 0; key < sizeof(kKeys) / sizeof(kKeys[0]); key++) {
			for (size_t k = 0; k < lines.size(); k++) {
				size_t pos = lines[k].find(kKeys[key]);
				if (pos == std::string::npos)
					continue;
				std::string spec = lines[k].substr(pos + strlen(kKeys[key]));
				size_t colon = spec.find(':');
				if (colon == std::string::npos)
					continue;
				std::vector<UpdatePackage::FlashPart> parts;
				if (ParseBlkdevParts(spec.substr(colon + 1), &parts)) {
					pkg->parts = parts;
					if (source)
						*source = std::string("env.img ") + (key == 0 ? "blkdevparts" : "mtdparts");
					if (deviceName)
						*deviceName = Trim(spec.substr(0, colon));
					return true;
				}
			}
		}
		return false;
	}
	return false;
}

// 存储设备名归一化类型：spi-nand / spi-nor / nand / nor / mmc；空表示无法判断
std::string StorageTypeFromDeviceName(const std::string &deviceName)
{
	std::string n = ToLower(Trim(deviceName));
	if (n.find("spi-nand") == 0 || n.find("spinand") == 0)
		return "spi-nand";
	if (n.find("spi-nor") == 0 || n.find("spinor") == 0)
		return "spi-nor";
	if (n.find("nand") == 0)
		return "nand";
	if (n.find("nor") == 0)
		return "nor";
	if (n.find("mmcblk") == 0 || n.find("sdmmc") == 0 || n.find("sd") == 0)
		return "mmc";
	return "";
}

// 比较用的介质类别：raw（SPI NAND/NOR、并行 NAND 等裸 flash）与 mmc（eMMC/SD）
std::string StorageFamily(const std::string &type)
{
	if (type == "spi-nand" || type == "spi-nor" || type == "nand" || type == "nor")
		return "raw";
	if (type == "mmc")
		return "mmc";
	return "";
}

// 在 "mtdparts=spi-nand0:..." / "blkdevparts=mmcblk0:..." 文本中取出存储设备名
bool FindStorageDeviceName(const std::string &text, std::string *deviceName)
{
	static const char *kKeys[] = { "mtdparts=", "blkdevparts=" };
	for (size_t i = 0; i < sizeof(kKeys) / sizeof(kKeys[0]); i++) {
		size_t pos = text.find(kKeys[i]);
		if (pos == std::string::npos)
			continue;
		size_t start = pos + strlen(kKeys[i]);
		size_t end = text.find_first_of(": \t\r\n", start);
		if (end == std::string::npos)
			end = text.size();
		std::string name = Trim(text.substr(start, end - start));
		if (name.empty())
			continue;
		*deviceName = name;
		return true;
	}
	return false;
}

// 读取设备实际 flash 介质：返回归一化类型（mmc / spi-nand / spi-nor），读取失败返回空
std::string ProbeDeviceStorage(CRKUsbComm *comm, std::string *desc)
{
	BYTE fid[5] = { 0 };
	if (comm->RKU_ReadFlashID(fid) != ERR_SUCCESS)
		return std::string();

	DWORD id = 0;
	memcpy(&id, fid, 4);
	if (id == 0x434d4d45) { // "EMMC"
		*desc = "eMMC";
		return "mmc";
	}
	if (fid[0] == 'S' && fid[1] == 'D') {
		*desc = "SD";
		return "mmc";
	}

	// 其余为 SPI NOR / SPI NAND，返回的是厂商 + 器件 ID，用 flash 信息区分（页大且有 ECC 的通常是 NAND）
	STRUCT_FLASHINFO_CMD info;
	memset(&info, 0, sizeof(info));
	UINT uiRead = 0;
	char buf[160];
	if (comm->RKU_ReadFlashInfo((BYTE *)&info, &uiRead) == ERR_SUCCESS) {
		bool nand = (info.bPageSize > 1) || (info.bECCBits > 0);
		snprintf(buf, sizeof(buf), "%s(ID %02X %02X %02X %02X, page %uB, ECC %u)",
			nand ? "SPI NAND" : "SPI NOR", fid[0], fid[1], fid[2], fid[3],
			(unsigned)info.bPageSize * SECTOR_SIZE, (unsigned)info.bECCBits);
		*desc = buf;
		return nand ? "spi-nand" : "spi-nor";
	}
	snprintf(buf, sizeof(buf), "SPI flash(ID %02X %02X %02X %02X)", fid[0], fid[1], fid[2], fid[3]);
	*desc = buf;
	return "spi-nor";
}

// 读取设备实际芯片代号（ReadChipInfo 前 4 字节，如 F011）；失败返回空
std::string ProbeDeviceChip(CRKUsbComm *comm)
{
	BYTE info[CHIPINFO_LEN];
	memset(info, 0, sizeof(info));
	if (comm->RKU_ReadChipInfo(info) != ERR_SUCCESS)
		return std::string();
	return ChipCodeString(info, 4);
}

// 部分芯片（如 RV1106/RV1126B）的 maskrom 不支持 ReadChipInfo，
// 只能按 Rockchip 分配的 USB PID 识别芯片代号；未知 PID 返回空（跳过校验）
std::string ChipCodeFromPid(unsigned pid)
{
	switch (pid) {
	case 0x110C: return "6011";   // RV1106
	case 0x110F: return "F011";   // RV1126B
	}
	return std::string();
}

// 用 env.img 的分区布局定位写入起点；找不到时调用方回退到 RKAF 的 lba
bool FindPartStart(const std::vector<UpdatePackage::FlashPart> &parts, const std::string &name,
	DWORD *lba, UINT64 *sectors)
{
	std::string key = ToLower(name);
	for (size_t i = 0; i < parts.size(); i++) {
		if (ToLower(parts[i].name) != key)
			continue;
		if (parts[i].offset % SECTOR_SIZE != 0)
			return false;
		*lba = (DWORD)(parts[i].offset / SECTOR_SIZE);
		*sectors = parts[i].size ? parts[i].size / SECTOR_SIZE : kUnknownSize;
		return true;
	}
	return false;
}

std::string TempFilePath(const char *tag, const char *ext = ".tmp"){
	char dir[MAX_PATH];
	dir[0] = 0;
	GetTempPathA(MAX_PATH, dir);
	static LONG seq = 0;
	char name[64];
	// 扩展名有意义：CRKImage 只把包含 ".bin" 的文件当成纯 loader，否则按 RKFW 解析
	snprintf(name, sizeof(name), "rkflash_%s_%lu_%ld%s", tag,
		(unsigned long)GetCurrentProcessId(), (long)InterlockedIncrement(&seq), ext);
	return std::string(dir) + name;
}

bool ExtractRangeToFile(const std::string &src, UINT64 offset, UINT64 size,
	const std::string &dst, std::string *err)
{
	FILE *in = fopen(src.c_str(), "rb");
	if (!in) {
		if (err) *err = "can't open source image: " + src;
		return false;
	}
	FILE *out = fopen(dst.c_str(), "wb");
	if (!out) {
		fclose(in);
		if (err) *err = "can't create temp file: " + dst;
		return false;
	}
	_fseeki64(in, (long long)offset, SEEK_SET);
	BYTE buf[64 * 1024];
	UINT64 left = size;
	bool ok = true;
	while (left > 0) {
		size_t want = (size_t)(left > sizeof(buf) ? sizeof(buf) : left);
		size_t got = fread(buf, 1, want, in);
		if (got != want || fwrite(buf, 1, got, out) != got) {
			ok = false;
			if (err) *err = "extract image range failed";
			break;
		}
		left -= got;
	}
	fclose(in);
	fclose(out);
	return ok;
}

bool ReadRangeToMemory(const std::string &src, UINT64 offset, UINT64 size,
	std::vector<BYTE> *out, std::string *err)
{
	out->clear();
	FILE *f = fopen(src.c_str(), "rb");
	if (!f) {
		if (err) *err = "can't open source image: " + src;
		return false;
	}
	_fseeki64(f, (long long)offset, SEEK_SET);
	out->resize((size_t)size);
	bool ok = size == 0 || fread(&(*out)[0], 1, (size_t)size, f) == size;
	fclose(f);
	if (!ok) {
		out->clear();
		if (err) *err = "read image range failed";
	}
	return ok;
}

ImageType DetectRangeImageType(const std::string &path, UINT64 offset)
{
	FILE *f = fopen(path.c_str(), "rb");
	if (!f)
		return IMAGE_RAW;
	_fseeki64(f, (long long)offset, SEEK_SET);
	BYTE magic[4] = { 0 };
	size_t n = fread(magic, 1, 4, f);
	fclose(f);
	if (n == 4) {
		DWORD v = 0;
		memcpy(&v, magic, 4);
		if (v == SPARSE_HEADER_MAGIC)
			return IMAGE_SPARSE;
		if (v == UBI_HEADER_MAGIC)
			return IMAGE_UBIFS;
	}
	return IMAGE_RAW;
}

} // namespace

bool InspectUpdatePackage(const std::string &path, FirmwareInfo *info, std::string *error)
{
	if (!info)
		return false;
	*info = FirmwareInfo();

	UpdatePackage pkg;
	std::string err;
	if (!ParseUpdatePackage(path, &pkg, &err)) {
		if (error) *error = err;
		return false;
	}
	info->entryCount = (UINT)pkg.entries.size();

	// loader：优先 RKFW 内嵌 boot 段（download.bin），其次包内 bootloader 条目
	if (pkg.bootSize > 0) {
		info->hasLoader = true;
		info->loaderSize = pkg.bootSize;
		info->loaderDesc = "RKFW 内嵌 boot 段（download.bin）";
	} else {
		for (size_t i = 0; i < pkg.entries.size(); i++) {
			if (ToLower(pkg.entries[i].name) == "bootloader") {
				info->hasLoader = true;
				info->loaderSize = pkg.entries[i].byteSize;
				info->loaderDesc = "包内 bootloader 条目";
				break;
			}
		}
	}
	if (!info->hasLoader)
		info->warning = "包内未找到 loader，设备处于 Maskrom 时需要另外提供 loader";

	for (size_t i = 0; i < pkg.entries.size(); i++) {
		if (pkg.entries[i].name == "parameter") {
			info->hasParameterEntry = true;
			break;
		}
	}

	std::string envSource;
	info->partsFromEnv = LoadPartsFromEnv(&pkg, &envSource, &info->storageName);
	if (info->storageName.empty() && info->hasParameterEntry) {
		// 无 env 布局时从包内 parameter 的 mtdparts/blkdevparts 取存储设备名
		for (size_t i = 0; i < pkg.entries.size() && info->storageName.empty(); i++) {
			if (pkg.entries[i].name != "parameter")
				continue;
			std::vector<BYTE> data;
			if (ReadRangeToMemory(pkg.path, pkg.entries[i].dataOffset, pkg.entries[i].byteSize, &data, NULL)
				&& !data.empty()) {
				std::string text((const char *)&data[0], data.size());
				FindStorageDeviceName(text, &info->storageName);
			}
		}
	}
	info->storageType = StorageTypeFromDeviceName(info->storageName);
	if (info->storageType.empty()) {
		if (!info->warning.empty())
			info->warning += "；";
		info->warning += "无法判断固件目标存储介质，烧写前将跳过 flash 类型校验";
	}

	// 逐个可写分区定位：env/parameter 布局优先，其次包内 RKAF 条目自带的 lba
	std::string unresolved;
	for (size_t i = 0; i < pkg.entries.size(); i++) {
		const UpdateEntry &e = pkg.entries[i];
		if (e.name == "package-file" || e.name == "parameter" || e.name == "bootloader")
			continue;

		FirmwarePartition p;
		p.name = e.name.empty() ? e.file : e.name;
		DWORD lba = 0;
		UINT64 sec = 0;
		if (FindPartStart(pkg.parts, e.name, &lba, &sec)) {
			p.lba = lba;
			p.sectors = (sec == kUnknownSize) ? 0 : (DWORD)sec;
			p.fromLayout = true;
		} else if (e.lba != 0xFFFFFFFF) {
			// 部分厂商包会把设备实际位置直接写进条目 lba
			p.lba = e.lba;
			p.sectors = e.sectorCount;
			p.fromLayout = false;
		} else {
			if (!unresolved.empty())
				unresolved += ", ";
			unresolved += p.name;
			continue;
		}
		info->partitions.push_back(p);
	}

	if (!unresolved.empty()) {
		if (error)
			*error = "分区 " + unresolved + " 无法定位：包内没有 parameter 条目，"
				"env.img 里没有 blkdevparts/mtdparts，RKAF 条目也没有 lba；请额外指定 parameter.txt";
		return false;
	}
	if (info->partitions.empty()) {
		if (error) *error = "update image 中没有可写分区";
		return false;
	}

	if (info->partsFromEnv)
		info->layoutSource = envSource;
	else
		info->layoutSource = "RKAF 条目自带 lba";

	// 布局里定义但包内没有镜像的分区（如 vnvm、userdata），补进列表并标记
	for (size_t i = 0; i < pkg.parts.size(); i++) {
		const std::string partName = ToLower(pkg.parts[i].name);
		bool found = false;
		for (size_t j = 0; j < info->partitions.size(); j++) {
			if (ToLower(info->partitions[j].name) == partName) {
				found = true;
				break;
			}
		}
		if (found || pkg.parts[i].offset % 512 != 0)
			continue;
		FirmwarePartition p;
		p.name = pkg.parts[i].name;
		p.lba = (DWORD)(pkg.parts[i].offset / 512);
		p.sectors = pkg.parts[i].size ? (DWORD)(pkg.parts[i].size / 512) : 0;
		p.fromLayout = true;
		p.hasImage = false;
		info->partitions.push_back(p);
	}

	if (info->hasParameterEntry)
		info->layoutSource += "（包内含 parameter 条目，会先写入设备）";

	// 按设备上的实际位置排序，便于查看
	std::sort(info->partitions.begin(), info->partitions.end(),
		[](const FirmwarePartition &a, const FirmwarePartition &b) { return a.lba < b.lba; });
	return true;
}

std::string FormatLocation(UINT locationId)
{
	char buf[48];
	snprintf(buf, sizeof(buf), "bus %u port %u", (unsigned)((locationId >> 8) & 0xFF), (unsigned)(locationId & 0xFF));
	return buf;
}

std::string DeviceKey(const STRUCT_RKDEVICE_DESC &desc)
{
	char buf[24];
	snprintf(buf, sizeof(buf), "%04x:%04x@%04x", (unsigned)desc.usVid, (unsigned)desc.usPid, (unsigned)desc.uiLocationID);
	return buf;
}

bool MatchKey(const STRUCT_RKDEVICE_DESC &desc, const std::string &key)
{
	return DeviceKey(desc) == key;
}

bool LoadJobFromIni(const std::string &iniPath, FlashJob *job, std::string *error)
{
	std::ifstream in(iniPath.c_str());
	if (!in) {
		if (error) *error = "can't open config file: " + iniPath;
		return false;
	}
	std::string baseDir = DirName(iniPath);
	std::string line;
	while (std::getline(in, line)) {
		line = Trim(line);
		if (line.empty() || line[0] == '#' || line[0] == ';')
			continue;
		size_t eq = line.find('=');
		if (eq == std::string::npos)
			continue;
		std::string key = ToLower(Trim(line.substr(0, eq)));
		std::string value = Trim(line.substr(eq + 1));
		if (key == "loader") {
			job->loader = JoinPath(baseDir, value);
		} else if (key == "parameter" || key == "param") {
			job->parameter = JoinPath(baseDir, value);
			} else if (key == "reset") {
			job->reset = !(value == "0" || ToLower(value) == "false");
		} else if (key == "erase") {
			job->eraseFlash = !(value == "0" || ToLower(value) == "false");
		} else if (key == "image") {
			size_t colon = value.find(':');
			if (colon == std::string::npos) {
				if (error) *error = "invalid image line: " + line;
				return false;
			}
			ImageItem item;
			item.partition = Trim(value.substr(0, colon));
			item.file = JoinPath(baseDir, Trim(value.substr(colon + 1)));
			job->images.push_back(item);
		} else if (key == "lba_image") {
			size_t colon = value.find(':');
			if (colon == std::string::npos) {
				if (error) *error = "invalid lba_image line: " + line;
				return false;
			}
			ImageItem item;
			item.hasLba = true;
			item.lba = (DWORD)strtoul(Trim(value.substr(0, colon)).c_str(), NULL, 0);
			item.file = JoinPath(baseDir, Trim(value.substr(colon + 1)));
			job->images.push_back(item);
		}
	}
	return true;
}

bool FlashDevice(const STRUCT_RKDEVICE_DESC &descIn, const FlashJob &job, CRKLog *log,
	const ProgressFn &progress, FlashResult *result)
{
	if (!result)
		return false;
	result->ok = false;
	result->error.clear();

	std::string key = DeviceKey(descIn);
	ProgressInfo pi;
	pi.stage = Stage::WaitLoader;

	auto report = [&](Stage stage, const std::string &image, int percent, const std::string &msg) {
		if (!progress)
			return;
		pi.stage = stage;
		pi.image = image;
		pi.percent = percent;
		pi.message = msg;
		progress(pi);
	};

	// update.img（RKFW 包）模式下由包内条目决定分区与数据
	UpdatePackage pkg;
	bool useUpdate = !job.updateFile.empty();
	if (useUpdate && !ParseUpdatePackage(job.updateFile, &pkg, &result->error))
		return false;
	// 分区布局优先取包内 env.img 的 blkdevparts/mtdparts（设备端唯一权威来源）
	bool haveEnvParts = false;
	std::string envDevice;    // 固件布局声明的存储设备名，如 spi-nand0 / mmcblk0
	if (useUpdate) {
		std::string envSource;
		haveEnvParts = LoadPartsFromEnv(&pkg, &envSource, &envDevice);
		if (log)
			log->Record("%s from env.img: %s\r\n",
				envSource.empty() ? "partition layout" : envSource.c_str(),
				haveEnvParts ? "found" : "not found");
		// 无 env 布局时，从包内 parameter 的 mtdparts/blkdevparts 取存储设备名（用于介质校验）
		for (size_t i = 0; i < pkg.entries.size() && envDevice.empty(); i++) {
			if (pkg.entries[i].name != "parameter")
				continue;
			std::vector<BYTE> data;
			if (ReadRangeToMemory(pkg.path, pkg.entries[i].dataOffset, pkg.entries[i].byteSize, &data, NULL)
				&& !data.empty()) {
				std::string text((const char *)&data[0], data.size());
				FindStorageDeviceName(text, &envDevice);
			}
		}
	}
	std::string fwStorage = StorageTypeFromDeviceName(envDevice);

	// Maskrom 模式下必须先下载 loader，随后会重新枚举为 loader 模式
	if (descIn.emUsbType == RKUSB_MASKROM) {
		std::string loaderPath = job.loader;
		std::string tempLoader;
		// 未指定 loader 时，从 update.img 中取 RKFW 内嵌 boot 段（download.bin）
		if (loaderPath.empty() && useUpdate && pkg.bootSize > 0) {
			tempLoader = TempFilePath("loader", ".bin");
			if (!ExtractRangeToFile(pkg.path, pkg.bootOffset, pkg.bootSize, tempLoader, &result->error))
				return false;
			loaderPath = tempLoader;
		}
		if (loaderPath.empty() && useUpdate) {
			// 回退：使用包内名为 bootloader 的条目
			for (size_t i = 0; i < pkg.entries.size(); i++) {
				if (pkg.entries[i].name == "bootloader") {
					tempLoader = TempFilePath("loader", ".bin");
					if (!ExtractRangeToFile(pkg.path, pkg.entries[i].dataOffset,
						pkg.entries[i].byteSize, tempLoader, &result->error))
						return false;
					loaderPath = tempLoader;
					break;
				}
			}
		}
		auto cleanupTempLoader = [&]() {
			if (!tempLoader.empty()) {
				DeleteFileA(tempLoader.c_str());
				tempLoader.clear();
			}
		};
		if (loaderPath.empty()) {
			result->error = "device is in maskrom mode, loader file is required";
			return false;
		}
		if (!FileExists(loaderPath)) {
			cleanupTempLoader();
			result->error = "loader file not found: " + loaderPath;
			return false;
		}

		CRKScan scan;
		scan.SetVidPid();
		STRUCT_RKDEVICE_DESC dev;
		if (!FindDeviceByKey(scan, key, descIn, &dev, 3000, &result->error)) {
			cleanupTempLoader();
			return false;
		}

		report(Stage::DownloadBoot, "", 0, "download loader");
		bool bRet = false;
		CRKImage *image = new CRKImage(loaderPath, bRet);
		if (!bRet) {
			delete image;
			cleanupTempLoader();
			result->error = "failed to parse loader file: " + loaderPath;
			return false;
		}
		dev.emDeviceType = image->m_bootObject->SupportDevice;
		CRKUsbComm *comm = new CRKUsbComm(dev, log, bRet);
		if (!bRet) {
			delete comm;
			delete image;
			cleanupTempLoader();
			result->error = "failed to open USB device (requires rockusb.sys driver)";
			return false;
		}
		// 下载 loader 前先校验固件目标芯片：芯片不符时 loader 会 STALL，
		// 提前拦截并给出明确的“固件与芯片不匹配”，而不是 download loader failed
		if (useUpdate && !pkg.chipCode.empty()) {
			std::string devChip = ProbeDeviceChip(comm);
			if (devChip.empty())
				devChip = ChipCodeFromPid(dev.usPid);
			if (!devChip.empty() && ToLower(devChip) != ToLower(pkg.chipCode)) {
				cleanupTempLoader();
				delete comm;
				delete image;
				result->error = "chip mismatch: firmware is for " + pkg.chipCode +
					", but device chip is " + devChip;
				return false;
			}
			if (log)
				log->Record("chip check(maskrom): firmware=%s, device=%s\r\n",
					pkg.chipCode.c_str(), devChip.empty() ? "(unknown)" : devChip.c_str());
		}
		CRKDevice *device = new CRKDevice(dev);
		if (!device) {
			delete comm;
			delete image;
			cleanupTempLoader();
			result->error = "failed to create device object";
			return false;
		}
		device->SetObject(image, comm, log);
		int iRet = device->DownloadBoot();
		delete device;   // 内部释放 comm
		delete image;
		cleanupTempLoader();
		if (iRet != 0) {
			result->error = "download loader failed";
			return false;
		}
		report(Stage::DownloadBoot, "", 100, "loader downloaded");
	}

	// 注意：不能直接使用 descIn.pUsbHandle —— 该句柄来自调用方的设备列表，
	// 调用方再次枚举后可能失效。这里统一用自己的 CRKScan 重新定位设备。
	STRUCT_RKDEVICE_DESC dev;
	{
		report(Stage::WaitLoader, "", 0, "waiting for loader mode");
		CRKScan scan;
		scan.SetVidPid();
		if (descIn.emUsbType == RKUSB_LOADER) {
			if (!FindDeviceByKey(scan, key, descIn, &dev, 5000, &result->error))
				return false;
		} else {
			// 下载 loader 后设备会以新的 VID/PID 重新枚举，按位置匹配
			if (!FindDeviceByLocation(scan, descIn.uiLocationID, &dev, 30000, &result->error))
				return false;
		}
		if (dev.emUsbType != RKUSB_LOADER) {
			result->error = "device is not in loader mode";
			return false;
		}
	}

	bool bRet = false;
	CRKUsbComm *comm = new CRKUsbComm(dev, log, bRet);
	if (!bRet) {
		delete comm;
		result->error = "failed to open USB device (requires rockusb.sys driver)";
		return false;
	}

	// 烧写前校验固件目标芯片与设备实际芯片，防止刷错芯片的固件
	if (useUpdate && !pkg.chipCode.empty()) {
		std::string devChip = ProbeDeviceChip(comm);
		if (devChip.empty()) {
			if (log)
				log->Record("chip check: can't read device chip, skip\r\n");
		} else if (ToLower(devChip) != ToLower(pkg.chipCode)) {
			delete comm;
			result->error = "chip mismatch: firmware is for " + pkg.chipCode +
				", but device chip is " + devChip;
			return false;
		} else if (log) {
			log->Record("chip check: firmware=%s, device=%s, match\r\n",
				pkg.chipCode.c_str(), devChip.c_str());
		}
	}

	// 烧写前校验 flash 介质，防止把 SPI flash 固件烧到 eMMC（或反向）
	if (useUpdate) {
		if (StorageFamily(fwStorage).empty()) {
			if (log)
				log->Record("flash check: firmware storage type unknown, skip\r\n");
		} else {
			std::string devDesc;
			std::string devType = ProbeDeviceStorage(comm, &devDesc);
			if (!devType.empty() && StorageFamily(devType) != StorageFamily(fwStorage)) {
				delete comm;
				result->error = "flash type mismatch: firmware is for " + fwStorage +
					(envDevice.empty() ? "" : " (" + envDevice + ")") +
					", but device flash is " + devDesc;
				return false;
			}
			if (log)
				log->Record("flash check: firmware=%s(%s), device=%s\r\n",
					fwStorage.c_str(), envDevice.c_str(), devDesc.empty() ? "unknown" : devDesc.c_str());
		}
	}

	// 写入前整片擦除 flash；必须在写 parameter 之前，因为 parameter 区也在擦除范围内
	if (job.eraseFlash) {
		report(Stage::EraseFlash, "", 0, "erasing flash");
		CRKDevice *eraseDevice = new CRKDevice(dev);
		eraseDevice->SetObject(NULL, comm, log);   // comm 由 eraseDevice 接管并释放
		g_eraseProgress = &progress;
		eraseDevice->SetCallBackPointer(EraseProgressTrampoline);
		bool infoOk = eraseDevice->GetFlashInfo();
		int eraseRet = infoOk ? eraseDevice->EraseAllBlocks(false) : -1;
		g_eraseProgress = NULL;
		delete eraseDevice;
		comm = NULL;
		if (!infoOk) {
			result->error = "failed to read flash info";
			return false;
		}
		if (eraseRet != 0) {
			result->error = "erase flash failed";
			return false;
		}
		report(Stage::EraseFlash, "", 100, "flash erased");

		// 擦除时通信对象已随 device 一起释放，重新打开
		comm = new CRKUsbComm(dev, log, bRet);
		if (!bRet) {
			delete comm;
			result->error = "failed to reopen USB device after erase";
			return false;
		}
	}

	// parameter：update.img 内的 parameter 条目优先，其次 job.parameter 文件
	std::map<std::string, PartInfo> parts;
	bool paramWritten = false;
	if (useUpdate) {
		const UpdateEntry *pe = NULL;
		for (size_t i = 0; i < pkg.entries.size(); i++) {
			if (pkg.entries[i].name == "parameter") {
				pe = &pkg.entries[i];
				break;
			}
		}
		if (pe) {
			std::vector<BYTE> data;
			if (!ReadRangeToMemory(pkg.path, pe->dataOffset, pe->byteSize, &data, &result->error)) {
				delete comm;
				return false;
			}
			report(Stage::WriteParameter, "", 0, "write parameter");
			if (!WriteParameterBuffer(comm, &data[0], data.size(), &result->error)) {
				delete comm;
				return false;
			}
			report(Stage::WriteParameter, "", 100, "parameter written");
			paramWritten = true;
		}
	}
	// 未指定 parameter 时，尝试使用 update.img 同目录下的 parameter.txt
	std::string paramPath = job.parameter;
	if (paramPath.empty() && useUpdate) {
		std::string candidate = JoinPath(DirName(pkg.path), "parameter.txt");
		if (FileExists(candidate))
			paramPath = candidate;
	}
	if (!paramWritten && !paramPath.empty()) {
		if (!FileExists(paramPath)) {
			delete comm;
			result->error = "parameter file not found: " + paramPath;
			return false;
		}
		if (!ParseParameterFile(paramPath, &parts, &result->error)) {
			delete comm;
			return false;
		}
		report(Stage::WriteParameter, "", 0, "write parameter");
		if (!WriteParameter(comm, paramPath, &result->error)) {
			delete comm;
			return false;
		}
		report(Stage::WriteParameter, "", 100, "parameter written");
		paramWritten = true;
	}
	// 没有 parameter 与 env 分区描述时，回退使用 RKAF 条目自带的 lba（部分厂商包会填写）
	bool haveLayout = paramWritten || haveEnvParts;
	if (useUpdate && !haveLayout) {
		for (size_t i = 0; i < pkg.entries.size(); i++) {
			const UpdateEntry &e = pkg.entries[i];
			if (e.name == "package-file" || e.name == "parameter" || e.lba == 0xFFFFFFFF)
				continue;
			haveLayout = true;
			if (log)
				log->Record("no parameter/env partition layout, fallback to RKAF entry lba\r\n");
			break;
		}
	}
	if (useUpdate && !haveLayout) {
		delete comm;
		result->error = "update image has no partition layout: no parameter entry, "
			"no blkdevparts/mtdparts in env.img, and RKAF entries have no lba";
		return false;
	}
	if (useUpdate && !paramWritten && log)
		log->Record("no parameter entry in update image, partition layout comes from env.img or RKAF lba\r\n");

	bool ok = true;
	if (useUpdate) {
		int total = 0;
		for (size_t i = 0; i < pkg.entries.size(); i++) {
			const UpdateEntry &e = pkg.entries[i];
			if (e.name == "package-file" || e.name == "parameter" || e.name == "bootloader")
				continue;
			// 可定位条件：env/parameter 布局里有，或包内条目自带 lba
			DWORD lba = 0;
			UINT64 sec = 0;
			if (e.lba != 0xFFFFFFFF || FindPartStart(pkg.parts, e.name, &lba, &sec))
				total++;
		}
		if (total == 0) {
			delete comm;
			result->error = "no partition entry in update image";
			return false;
		}

		int idx = 0;
		for (size_t i = 0; i < pkg.entries.size() && ok; i++) {
			const UpdateEntry &e = pkg.entries[i];
			if (e.name == "package-file" || e.name == "parameter" || e.name == "bootloader")
				continue;
			std::string name = e.name.empty() ? e.file : e.name;

			// 写入起点：优先 env.img 的 blkdevparts/mtdparts（设备端权威布局），否则用 RKAF 的 lba
			DWORD startLba = e.lba;
			UINT64 partSectors = e.sectorCount ? e.sectorCount : kUnknownSize;
			DWORD envLba = 0;
			UINT64 envSectors = 0;
			if (FindPartStart(pkg.parts, e.name, &envLba, &envSectors)) {
				if (envLba != e.lba && log)
					log->Record("partition %s: env layout lba=0x%08x, RKAF lba=0x%08x, use env layout\r\n",
						name.c_str(), (unsigned)envLba, (unsigned)e.lba);
				startLba = envLba;
				if (envSectors)
					partSectors = envSectors;
			}
			if (startLba == 0xFFFFFFFF) {
				ok = false;
				result->error = "partition location unknown: " + name;
				break;
			}

			int pctBase = (idx * 100) / total;
			int pctSpan = 100 / total;
			idx++;
			report(Stage::WriteImage, name, pctBase, "start write " + e.file);

			ImageType type = DetectRangeImageType(pkg.path, e.dataOffset);
			bool entryOk = false;
			if (type == IMAGE_RAW) {
				entryOk = WriteImageRange(comm, startLba, pkg.path, e.dataOffset, e.byteSize,
					[&](const ProgressInfo &p) {
						report(Stage::WriteImage, name, p.percent, "writing " + e.file);
					}, pctBase, pctSpan, &result->error);
			} else {
				// 稀疏/UBIFS 镜像先抽到临时文件，复用原有写入逻辑
				std::string temp = TempFilePath("img");
				if (!ExtractRangeToFile(pkg.path, e.dataOffset, e.byteSize, temp, &result->error)) {
					ok = false;
					break;
				}
				if (type == IMAGE_SPARSE) {
					entryOk = WriteSparseImage(comm, startLba, partSectors, temp,
						[&](const ProgressInfo &p) {
							report(Stage::WriteImage, name, p.percent, "writing " + e.file);
						}, pctBase, pctSpan, &result->error);
				} else {
					entryOk = EraseUbiRange(comm, startLba, partSectors, &result->error);
					if (entryOk)
						entryOk = WriteRawImage(comm, startLba, temp,
							[&](const ProgressInfo &p) {
								report(Stage::WriteImage, name, p.percent, "writing " + e.file);
							}, pctBase, pctSpan, &result->error);
				}
				DeleteFileA(temp.c_str());
			}
			ok = entryOk;
			if (ok)
				report(Stage::WriteImage, name, pctBase + pctSpan, "written " + e.file);
		}
	} else {
		int total = (int)job.images.size();
		for (int idx = 0; idx < total && ok; idx++) {
			const ImageItem &item = job.images[idx];
			if (!FileExists(item.file)) {
				result->error = "image file not found: " + item.file;
				ok = false;
				break;
			}

			DWORD startLba = 0;
			UINT64 partSectors = kUnknownSize;
			if (item.hasLba) {
				startLba = item.lba;
			} else {
				std::map<std::string, PartInfo>::const_iterator it = parts.find(ToLower(item.partition));
				if (it == parts.end()) {
					result->error = "partition not found in parameter: " + item.partition;
					ok = false;
					break;
				}
				startLba = (DWORD)it->second.offset;
				partSectors = it->second.size;
			}

			std::string name = item.hasLba ? item.file : item.partition;
			int pctBase = total ? (idx * 100) / total : 0;
			int pctSpan = total ? 100 / total : 100;
			report(Stage::WriteImage, name, pctBase, "start write " + item.file);

			ImageType type = DetectImageType(item.file);
			if (type == IMAGE_SPARSE) {
				ok = WriteSparseImage(comm, startLba, partSectors, item.file,
					[&](const ProgressInfo &p) {
						report(Stage::WriteImage, name, p.percent, "writing " + item.file);
					}, pctBase, pctSpan, &result->error);
			} else {
				if (type == IMAGE_UBIFS) {
					if (!EraseUbiRange(comm, startLba, partSectors, &result->error)) {
						ok = false;
						break;
					}
				}
				ok = WriteRawImage(comm, startLba, item.file,
					[&](const ProgressInfo &p) {
						report(Stage::WriteImage, name, p.percent, "writing " + item.file);
					}, pctBase, pctSpan, &result->error);
			}
			if (ok)
				report(Stage::WriteImage, name, pctBase + pctSpan, "written " + item.file);
		}
	}

	if (ok && job.reset) {
		report(Stage::Reset, "", 0, "reset device");
		int ret = comm->RKU_ResetDevice(RST_NONE_SUBCODE);
		if (ret != ERR_SUCCESS)
			report(Stage::Reset, "", 0, "reset command failed, ignored");
	}

	delete comm;
	result->ok = ok;
	if (ok)
		report(Stage::Done, "", 100, "done");
	return ok;
}

} // namespace rkflash
