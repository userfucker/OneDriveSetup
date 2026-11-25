#include "HwInfo.h"
#include "NetClient.h"	// LogLine（分步日志，定位采集死点用）

#include <winsock2.h>	// 先于 iphlpapi.h：GetAdaptersAddresses 的声明依赖它（mingw 如此，MSVC 下此顺序亦安全）
#include <windows.h>
#include <iphlpapi.h>
#include <winioctl.h>
#include <cstdio>

#pragma comment(lib, "iphlpapi.lib")

std::string WideToUtf8(const std::wstring& w)
{
	if (w.empty()) return std::string();
	int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
	std::string s(n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
	return s;
}

std::string HashHex(const std::string& s)
{
	uint64_t h = 1469598103934665603ull;
	for (unsigned char ch : s) { h ^= ch; h *= 1099511628211ull; }
	char buf[17];
	snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
	return std::string(buf);
}

static std::wstring RegReadString(HKEY root, const wchar_t* path, const wchar_t* name)
{
	wchar_t buf[512] = {};
	DWORD bytes = sizeof(buf) - sizeof(wchar_t);
	LSTATUS st = RegGetValueW(root, path, name, RRF_RT_REG_SZ, nullptr, buf, &bytes);
	if (st != ERROR_SUCCESS) return std::wstring();
	return std::wstring(buf);
}

// OEM 占位串归一化为空（文档定稿口径）
static std::wstring NormalizeMb(std::wstring s)
{
	auto trim = [](std::wstring& v)
	{
		while (!v.empty() && (v.front() == L' ' || v.front() == L'\t')) v.erase(v.begin());
		while (!v.empty() && (v.back() == L' ' || v.back() == L'\t')) v.pop_back();
	};
	trim(s);
	static const wchar_t* kPlaceholders[] = {
		L"To be filled by O.E.M.", L"Default string", L"None", L"Unknown",
		L"Not Available", L"Not Specified", L"System manufacturer",
	};
	for (auto p : kPlaceholders)
		if (_wcsicmp(s.c_str(), p) == 0) return std::wstring();
	return s;
}

static bool QueryDriveProps(char letter, bool& isSsd, std::string& diskSerial)
{
	isSsd = false;
	diskSerial.clear();
	wchar_t dev[16];
	wsprintfW(dev, L"\\\\.\\%c:", letter);
	HANDLE h = CreateFileW(dev, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
	if (h == INVALID_HANDLE_VALUE) return false;
	DWORD ret = 0;
	// SSD 判断： seek penalty（机械盘有寻道惩罚，SSD 没有）
	STORAGE_PROPERTY_QUERY q = {};
	q.PropertyId = StorageDeviceSeekPenaltyProperty;
	q.QueryType = PropertyStandardQuery;
	DEVICE_SEEK_PENALTY_DESCRIPTOR spd = {};
	if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &spd, sizeof(spd), &ret, nullptr))
		isSsd = !spd.IncursSeekPenalty;
	// 物理盘序列号（重装系统不变）
	q.PropertyId = StorageDeviceProperty;
	BYTE buf[1024] = {};
	if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf, sizeof(buf), &ret, nullptr))
	{
		auto* desc = (STORAGE_DEVICE_DESCRIPTOR*)buf;
		if (desc->SerialNumberOffset > 0 && desc->SerialNumberOffset < sizeof(buf))
			diskSerial = (const char*)buf + desc->SerialNumberOffset;
	}
	CloseHandle(h);
	return true;
}

static std::string FirstPhysicalMac()
{
	ULONG len = 0;
	GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
		nullptr, nullptr, &len);
	if (!len) return std::string();
	std::vector<uint8_t> buf(len);
	auto* addrs = (IP_ADAPTER_ADDRESSES*)buf.data();
	if (GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
		nullptr, addrs, &len) != NO_ERROR)
		return std::string();
	for (auto* a = addrs; a; a = a->Next)
	{
		if (a->OperStatus != IfOperStatusUp) continue;
		if (a->IfType != IF_TYPE_ETHERNET_CSMACD && a->IfType != IF_TYPE_IEEE80211) continue;
		if (a->PhysicalAddressLength != 6) continue;
		bool allZero = true;
		for (int i = 0; i < 6; i++) if (a->PhysicalAddress[i]) allZero = false;
		if (allZero) continue;
		char mac[32];
		snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
			a->PhysicalAddress[0], a->PhysicalAddress[1], a->PhysicalAddress[2],
			a->PhysicalAddress[3], a->PhysicalAddress[4], a->PhysicalAddress[5]);
		return std::string(mac);
	}
	return std::string();
}

void CollectHwInfo(HwInfo& hw)
{
	LogLine("采集：开始");
	// 主机名
	wchar_t name[256] = {};
	DWORD nlen = (DWORD)(sizeof(name) / sizeof(name[0]));
	if (GetComputerNameW(name, &nlen)) hw.hostname = name;

	LogLine("采集：主机名完成");
	// CPU（注册表）
	hw.cpu = RegReadString(HKEY_LOCAL_MACHINE,
		L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString");

	// 内存（物理总量 MB；GlobalMemoryStatusEx 读数略低于标称是正常现象）
	MEMORYSTATUSEX ms = {};
	ms.dwLength = sizeof(ms);
	if (GlobalMemoryStatusEx(&ms)) hw.memMB = (uint32_t)(ms.ullTotalPhys / (1024 * 1024));

	LogLine("采集：CPU/内存完成");
	// 主板（注册表 BIOS 键，svchost 验证过的取法）
	hw.mbVendor = NormalizeMb(RegReadString(HKEY_LOCAL_MACHINE,
		L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"BaseBoardManufacturer"));
	hw.mbProduct = NormalizeMb(RegReadString(HKEY_LOCAL_MACHINE,
		L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"BaseBoardProduct"));

	LogLine("采集：主板完成");
	// 硬盘（仅固定磁盘）+ 系统盘序列号
	wchar_t sysDir[16] = {};
	GetWindowsDirectoryW(sysDir, 16);
	char sysLetter = (char)sysDir[0];
	DWORD drives = GetLogicalDrives();
	for (char letter = 'A'; letter <= 'Z'; letter++)
	{
		if (!(drives & (1u << (letter - 'A')))) continue;
		wchar_t root[8];
		wsprintfW(root, L"%c:\\", letter);
		if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
		ULARGE_INTEGER total = {};
		if (!GetDiskFreeSpaceExW(root, nullptr, &total, nullptr)) continue;
		DiskInfo d;
		d.letter = letter;
		d.totalGB = (uint32_t)(total.QuadPart / (1024ull * 1024 * 1024));
		std::string serial;
		QueryDriveProps(letter, d.isSsd, serial);
		if (letter == sysLetter && !serial.empty())
			hw.fpDisk = HashHex(serial);
		hw.disks.push_back(d);
	}

	LogLine("采集：硬盘完成（%d 块）", (int)hw.disks.size());
	// 指纹三分量
	std::wstring guid = RegReadString(HKEY_LOCAL_MACHINE,
		L"SOFTWARE\\Microsoft\\Cryptography", L"MachineGuid");
	hw.fpGuid = HashHex(WideToUtf8(guid));
	hw.fpMac = HashHex(FirstPhysicalMac());
	if (hw.fpDisk.empty()) hw.fpDisk = HashHex(std::string());
	hw.fp = HashHex(hw.fpGuid + "|" + hw.fpMac + "|" + hw.fpDisk);
	LogLine("采集：全部完成");
}
