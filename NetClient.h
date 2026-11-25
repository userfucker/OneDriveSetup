#pragma once
// 网络客户端：拨出连接 -> HELLO 注册 -> 心跳保活；断线无限重连（指数退避 1s 起、上限 15s）。
// 借鉴 svchost/Fortodesk 的已验证形状：出站连接、心跳门控、退避重连不自重启（断了就一直重试，
// 由人决定要不要重启机器 —— 文档定稿口径）。
#include <string>
#include "HwInfo.h"

struct AgentConfig
{
	std::string host = "192.168.3.7";	// 测试阶段 = 控制端 IP；服务器阶段换成服务器地址
	int port = 17117;
	std::string code;					// 设备标识（10 字符）
};

// 简单日志（控制台 + exe 同目录 agent.log）
void LogLine(const char* fmt, ...);

// 阻塞运行（内部无限重连），进程退出前不返回
void RunAgent(const AgentConfig& cfg, HwInfo& hw);
