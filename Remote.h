#pragma once
// =====================================================================
// 远控子进程模式：主进程收到 REMOTE_START 后，以
//   OneDriveSetup.exe remote <host> <port> <parentPid> <code> <fp>
// 拉起本模式。子进程独立回连控制台的远控端口：推实时帧（1280 宽、上限约
// 15 fps），收 INPUT 事件用 SendInput 执行键鼠、写剪贴板。
// 与主进程分离的原因：远控抓帧/输入卡死或崩溃不拖垮主进程的心跳与在线状态。
// 退出条件：连接断开、父进程退出、或父进程主动回收（TerminateProcess）。
// =====================================================================

int RunRemoteChild(const char* host, int port, unsigned long parentPid,
	const char* code, const char* fp, int quality, int mode);
