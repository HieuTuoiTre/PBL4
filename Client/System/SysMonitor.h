#pragma once
#include "../../Shared/Protocol.h"
#include <vector>
#include <string>
#include <cstdint>

namespace SysMonitor {
    // Gọi 1 lần lúc khởi chạy ứng dụng để lấy mốc thời gian CPU ban đầu
    void Initialize();

    // Lấy phần trăm sử dụng hiện tại của CPU, RAM và Ổ đĩa C
    Protocol::SysInfoPayload GetSystemInfo();
    // 2 hàm mới cho Task Manager
    std::vector<Protocol::ProcessInfoPayload> GetProcessList();
    bool KillProcess(uint32_t pid);

    // Kiểm tra tiến trình hệ thống được bảo vệ (theo PID và tên tệp thực thi)
    bool IsProtectedProcessName(const std::string& exeName);
    bool IsProtectedProcess(uint32_t pid, std::string* outReason = nullptr);

    // Kiểm tra Client.exe có đang chạy dưới quyền Administrator hay không
    bool IsRunningAsAdmin();
}