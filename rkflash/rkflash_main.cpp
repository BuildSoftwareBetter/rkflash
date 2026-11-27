/*
 * rkflash - 多设备自动发现、自动烧录控制台工具
 *
 * 基于 rkdeveloptool (https://github.com/rockchip-linux/rkdeveloptool)
 * 核心通信/镜像类，配合 rkflash::BatchFlash 实现：
 *   - 自动轮询发现插入的 Rockchip Maskrom/Loader 设备
 *   - 每台设备独立线程并行烧录（多设备同时烧录）
 *   - 烧录完成后设备拔出再插入可自动重新烧录
 *
 * 驱动要求：设备必须绑定 Rockchip 官方 Rockusb 驱动（rockusb.sys）。
 */

#include "BatchFlash.h"
#include "RKLog.h"
#include "RKScan.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

std::mutex g_outMutex;
std::atomic<bool> g_stop(false);

void PrintLine(const char *fmt, ...)
{
	std::lock_guard<std::mutex> lock(g_outMutex);
	va_list args;
	va_start(args, fmt);
	vprintf(fmt, args);
	va_end(args);
	fflush(stdout);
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
	case rkflash::Stage::DownloadBoot: return "download boot";
	case rkflash::Stage::WaitLoader: return "wait loader";
	case rkflash::Stage::EraseFlash: return "erase flash";
	case rkflash::Stage::WriteParameter: return "write parameter";
	case rkflash::Stage::WriteImage: return "write image";
	case rkflash::Stage::Reset: return "reset";
	case rkflash::Stage::Done: return "done";
	}
	return "?";
}

struct DevState {
	std::thread th;
	std::atomic<bool> running;
	bool finished;
	bool ok;
	int percent;
	int lastStage;

	DevState() : running(false), finished(false), ok(false), percent(-1), lastStage(-1) {}
};

struct Options {
	std::string config;
	std::string loader;
	bool hasLoader = false;
	std::string param;
	bool hasParam = false;
	std::string update;
	bool hasUpdate = false;
	std::vector<rkflash::ImageItem> cliImages;
	bool noReset = false;
	bool once = false;
	int waitSeconds = -1;
	int intervalMs = 1000;
};

void Usage()
{
	printf(
		"\n"
		"rkflash - Rockchip 多设备自动烧录工具\n"
		"\n"
		"用法: rkflash [选项]\n"
		"\n"
		"配置:\n"
		"  -c, --config <file>       从 ini 读取烧录任务\n"
		"      --loader <file>       MiniLoaderAll.bin（Maskrom 模式必需）\n"
		"      --param <file>        parameter.txt（写入分区表并按分区名定位）\n"
		"      --image <name:file>   分区镜像，可重复，如 --image rootfs:rootfs.img\n"
		"      --lba-image <lba:file> 直接写到指定起始扇区，可重复，如 --lba-image 0x4000:boot.img\n"
		"      --update <file>       update.img（RKFW 打包镜像），一次写入其中所有分区\n"
		"      --no-reset            烧录完成后不复位设备\n"
		"\n"
		"运行:\n"
		"      --once                扫描一次并烧录当前所有设备后退出\n"
		"      --wait <seconds>      运行指定秒数后停止接收新设备并退出\n"
		"      --interval <ms>       轮询间隔，默认 1000ms\n"
		"  -h, --help                显示帮助\n"
		"  -v, --version             显示版本\n"
		"\n"
		"ini 示例:\n"
		"  loader=MiniLoaderAll.bin\n"
		"  parameter=parameter.txt\n"
		"  image=boot:boot.img\n"
		"  image=rootfs:rootfs.img\n"
		"  reset=1\n"
		"\n");
}

std::string NowString()
{
	char buf[16];
	time_t now = time(NULL);
	struct tm tmv;
	localtime_s(&tmv, &now);
	snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
	return buf;
}

BOOL WINAPI CtrlHandler(DWORD type)
{
	if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
		g_stop = true;
		printf("\n收到中断，等待正在烧录的设备完成...\n");
		fflush(stdout);
		return TRUE;
	}
	return FALSE;
}

UINT PhysKey(const STRUCT_RKDEVICE_DESC &d)
{
	return d.uiLocationID;
}

std::string DescText(const STRUCT_RKDEVICE_DESC &d)
{
	char buf[128];
	snprintf(buf, sizeof(buf), "%s %04x:%04x", rkflash::FormatLocation(d.uiLocationID).c_str(),
		(unsigned)d.usVid, (unsigned)d.usPid);
	return buf;
}

void PrintProgress(const STRUCT_RKDEVICE_DESC &desc, DevState *st, const rkflash::ProgressInfo &p)
{
	bool show = false;
	{
		std::lock_guard<std::mutex> lock(g_outMutex);
		if ((int)p.stage != st->lastStage) {
			st->lastStage = (int)p.stage;
			st->percent = -1;
			show = true;
		}
		if (p.percent >= st->percent + 10 || p.percent >= 100) {
			st->percent = p.percent;
			show = true;
		}
	}
	if (!show)
		return;
	PrintLine("[%s] <%s> %s %d%% %s\n", NowString().c_str(), DescText(desc).c_str(),
		StageName(p.stage), p.percent, p.image.c_str());
}

void StartWorker(const STRUCT_RKDEVICE_DESC &desc, const std::shared_ptr<rkflash::FlashJob> &job,
	CRKLog *log, DevState *st)
{
	st->running = true;
	STRUCT_RKDEVICE_DESC descCopy = desc;
	st->th = std::thread([descCopy, job, log, st]() {
		PrintLine("[%s] <%s> 开始烧录\n", NowString().c_str(), DescText(descCopy).c_str());
		rkflash::FlashResult result;
		bool ok = rkflash::FlashDevice(descCopy, *job, log,
			[&](const rkflash::ProgressInfo &p) { PrintProgress(descCopy, st, p); },
			&result);
		{
			std::lock_guard<std::mutex> lock(g_outMutex);
			st->finished = true;
			st->ok = ok;
			if (ok) {
				printf("[%s] <%s> 烧录成功\n", NowString().c_str(), DescText(descCopy).c_str());
			} else {
				printf("[%s] <%s> 烧录失败: %s\n", NowString().c_str(), DescText(descCopy).c_str(),
					result.error.empty() ? "unknown error" : result.error.c_str());
			}
			fflush(stdout);
		}
		st->running = false;
	});
}

bool ParseLba(const std::string &s, DWORD *out)
{
	char *end = NULL;
	unsigned long v = strtoul(s.c_str(), &end, 0);
	if (end == s.c_str())
		return false;
	*out = (DWORD)v;
	return true;
}

bool ParseArgs(int argc, char **argv, Options *opt)
{
	for (int i = 1; i < argc; i++) {
		std::string a = argv[i];
		auto needValue = [&](const char **val) -> bool {
			if (i + 1 >= argc) {
				fprintf(stderr, "选项 %s 缺少参数\n", a.c_str());
				return false;
			}
			*val = argv[++i];
			return true;
		};

		if (a == "-h" || a == "--help") {
			Usage();
			exit(0);
		} else if (a == "-v" || a == "--version") {
			printf("rkflash 1.0 (基于 rkdeveloptool 1.32)\n");
			exit(0);
		} else if (a == "-c" || a == "--config") {
			const char *v = NULL;
			if (!needValue(&v)) return false;
			opt->config = v;
		} else if (a == "--loader") {
			const char *v = NULL;
			if (!needValue(&v)) return false;
			opt->loader = v;
			opt->hasLoader = true;
		} else if (a == "--param" || a == "--parameter") {
			const char *v = NULL;
			if (!needValue(&v)) return false;
			opt->param = v;
			opt->hasParam = true;
		} else if (a == "--image") {
			const char *v = NULL;
			if (!needValue(&v)) return false;
			std::string s = v;
			size_t sep = s.find(':');
			if (sep == std::string::npos) {
				fprintf(stderr, "--image 需要 <分区名:文件> 格式\n");
				return false;
			}
			rkflash::ImageItem item;
			item.partition = s.substr(0, sep);
			item.file = s.substr(sep + 1);
			opt->cliImages.push_back(item);
		} else if (a == "--lba-image") {
			const char *v = NULL;
			if (!needValue(&v)) return false;
			std::string s = v;
			size_t sep = s.find(':');
			if (sep == std::string::npos) {
				fprintf(stderr, "--lba-image 需要 <LBA:文件> 格式\n");
				return false;
			}
			rkflash::ImageItem item;
			item.hasLba = true;
			if (!ParseLba(s.substr(0, sep), &item.lba)) {
				fprintf(stderr, "无效的 LBA: %s\n", s.substr(0, sep).c_str());
				return false;
			}
			item.file = s.substr(sep + 1);
			opt->cliImages.push_back(item);
		} else if (a == "--no-reset") {
			opt->noReset = true;
		} else if (a == "--update") {
			const char *v = NULL;
			if (!needValue(&v)) return false;
			opt->update = v;
			opt->hasUpdate = true;
		} else if (a == "--once") {
			opt->once = true;
		} else if (a == "--wait") {
			const char *v = NULL;
			if (!needValue(&v)) return false;
			opt->waitSeconds = atoi(v);
			if (opt->waitSeconds <= 0) {
				fprintf(stderr, "--wait 需要正整数秒数\n");
				return false;
			}
		} else if (a == "--interval") {
			const char *v = NULL;
			if (!needValue(&v)) return false;
			opt->intervalMs = atoi(v);
			if (opt->intervalMs < 100)
				opt->intervalMs = 100;
		} else {
			fprintf(stderr, "未知选项: %s\n\n", a.c_str());
			Usage();
			return false;
		}
	}
	return true;
}

} // namespace

int main(int argc, char **argv)
{
	Options opt;
	if (!ParseArgs(argc, argv, &opt))
		return 1;

	std::shared_ptr<rkflash::FlashJob> job = std::make_shared<rkflash::FlashJob>();
	if (!opt.config.empty()) {
		std::string err;
		if (!rkflash::LoadJobFromIni(opt.config, job.get(), &err)) {
			fprintf(stderr, "读取配置文件失败: %s\n", err.c_str());
			return 1;
		}
	}
	if (opt.hasLoader)
		job->loader = opt.loader;
	if (opt.hasParam)
		job->parameter = opt.param;
	if (opt.hasUpdate)
		job->updateFile = opt.update;
	if (opt.noReset)
		job->reset = false;
	for (size_t i = 0; i < opt.cliImages.size(); i++)
		job->images.push_back(opt.cliImages[i]);

	if (!job->updateFile.empty() && !job->images.empty()) {
		printf("已指定 --update，忽略 --image 列表\n");
		job->images.clear();
	}
	if (job->images.empty() && job->updateFile.empty()) {
		fprintf(stderr, "没有配置任何镜像文件（使用 --update、--config 或 --image/--lba-image）\n");
		return 1;
	}
	if (job->loader.empty() && job->updateFile.empty())
		printf("警告: 未指定 loader，处于 Maskrom 模式的设备将被跳过\n");

	SetConsoleCtrlHandler(CtrlHandler, TRUE);

	CRKLog *log = new CRKLog("", "", false);
	CRKScan *scan = new CRKScan();
	scan->SetVidPid();
	scan->SetLogObject(log);   // CRKScan 析构时会 delete log

	printf("rkflash 已启动，每 %d ms 扫描一次 USB 设备（Ctrl+C 退出）\n", opt.intervalMs);
	printf("loader: %s\n", job->loader.empty() ? (job->updateFile.empty() ? "(未设置)" : "(取自 update.img)") : job->loader.c_str());
	printf("parameter: %s\n", job->parameter.empty() ? "(未设置)" : job->parameter.c_str());
	if (!job->updateFile.empty())
		printf("update: %s\n", job->updateFile.c_str());
	printf("擦除 flash: %s\n", job->eraseFlash ? "开启" : "关闭");
	if (!job->images.empty()) {
		printf("镜像 %d 个:\n", (int)job->images.size());
		for (size_t i = 0; i < job->images.size(); i++) {
			if (job->images[i].hasLba)
				printf("  LBA 0x%08x <- %s\n", (unsigned)job->images[i].lba, job->images[i].file.c_str());
			else
				printf("  %s <- %s\n", job->images[i].partition.c_str(), job->images[i].file.c_str());
		}
	}
	fflush(stdout);

	std::map<UINT, std::unique_ptr<DevState> > states;
	std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	int startedCount = 0;
	int okCount = 0;
	int failCount = 0;
	bool accepting = true;
	bool onceDone = false;

	while (!g_stop) {
		if (opt.waitSeconds > 0 && accepting) {
			double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			if (elapsed >= opt.waitSeconds) {
				accepting = false;
				printf("已达到运行时长，不再接收新设备\n");
			}
		}

		int count = scan->Search(RKUSB_MASKROM | RKUSB_LOADER);
		std::set<UINT> present;
		for (int i = 0; i < count; i++) {
			STRUCT_RKDEVICE_DESC desc;
			if (!scan->GetDevice(desc, i))
				continue;
			present.insert(PhysKey(desc));

			UINT key = PhysKey(desc);
			auto it = states.find(key);
			if (it == states.end()) {
				if (!accepting || (opt.once && onceDone))
					continue;
				std::unique_ptr<DevState> st(new DevState());
				DevState *raw = st.get();
				states.insert(std::make_pair(key, std::move(st)));
				printf("[%s] <%s> 发现设备 %s\n", NowString().c_str(), DescText(desc).c_str(),
					ModeName(desc));
				fflush(stdout);
				// Maskrom 需要 loader：未设置时只有 update.img 能提供（从 boot 段抽取）
				if (desc.emUsbType == RKUSB_MASKROM && job->loader.empty() && job->updateFile.empty()) {
					printf("[%s] <%s> Maskrom 设备缺少 loader，跳过\n", NowString().c_str(),
						DescText(desc).c_str());
					fflush(stdout);
					raw->finished = true;
					raw->ok = false;
					raw->running = false;
				} else {
					StartWorker(desc, job, log, raw);
					startedCount++;
				}
			}
		}

		// 清理已拔出的设备记录（以便重新插入后再次自动烧录）
		for (auto it = states.begin(); it != states.end(); ) {
			if (present.find(it->first) == present.end()) {
				if (it->second->running) {
					++it;
					continue;
				}
				if (it->second->th.joinable())
					it->second->th.join();
				if (it->second->finished) {
					if (it->second->ok)
						okCount++;
					else
						failCount++;
				}
				it = states.erase(it);
			} else {
				++it;
			}
		}

		// 回收已完成线程
		bool anyRunning = false;
		for (auto it = states.begin(); it != states.end(); ++it) {
			if (it->second->running)
				anyRunning = true;
			else if (it->second->th.joinable())
				it->second->th.join();
		}

		if (opt.once) {
			if (count > 0)
				onceDone = true;
			if (onceDone && !anyRunning) {
				for (auto it = states.begin(); it != states.end(); ++it) {
					if (it->second->th.joinable())
						it->second->th.join();
					if (it->second->finished) {
						if (it->second->ok) okCount++;
						else failCount++;
					}
				}
				break;
			}
		}

		if (!accepting && !anyRunning)
			break;

		Sleep(opt.intervalMs);
	}

	// 退出前等待所有正在烧录的设备
	for (auto it = states.begin(); it != states.end(); ++it) {
		if (it->second->th.joinable())
			it->second->th.join();
	}

	// 释放扫描对象（同时释放内部 log）
	delete scan;
	printf("\n结束：启动 %d 台，成功 %d 台，失败 %d 台\n", startedCount, okCount, failCount);
	fflush(stdout);
	return failCount == 0 ? 0 : 1;
}
