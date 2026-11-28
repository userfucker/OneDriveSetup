#pragma once
// 硬件信息采集（口径与开发文档 v4.1 定稿一致）：
// CPU = 注册表 ProcessorNameString；主板 = 注册表 BIOS 键 BaseBoardManufacturer/Product
// （svchost 已验证的取法，不走 WMI）；内存 = GlobalMemoryStatusEx；
// 硬盘 = 固定磁盘（DRIVE_FIXED）逐盘：盘符 / SSD-HDD（ seek penalty 查询）/ 总容量 GB；
// 指纹三分量分开哈希：MachineGuid、物理网卡 MAC、系统盘物理序列号（重装系统不变的身份锚）。
#include <cstdint>
#include <string>
#include <vector>

struct DiskInfo
{
	char letter = 0;	// 'C'
	bool isSsd = false;
	uint32_t totalGB = 0;
};

struct HwInfo
{
	std::wstring hostname;
	std::string lanIp;				// 已弃用：局域网 IP 改由网络层在每条连接上现算（getsockname）并直接写进 HELLO
	std::wstring cpu;
	uint32_t memMB = 0;
	std::wstring mbVendor;
	std::wstring mbProduct;
	std::vector<DiskInfo> disks;
	std::string fp;					// 总指纹（三分量组合哈希，hex 16）
	std::string fpGuid;
	std::string fpMac;
	std::string fpDisk;
};

// 采集除 lanIp 外的全部字段（ lanIp 要等连接建立后才知道走哪块网卡）
void CollectHwInfo(HwInfo& hw);

// FNV-1a 64 位哈希 -> 16 位十六进制串（指纹分量/总指纹都用它）
std::string HashHex(const std::string& s);

// 宽字符串转 UTF-8（协议字符串统一 UTF-8）
std::string WideToUtf8(const std::wstring& w);
