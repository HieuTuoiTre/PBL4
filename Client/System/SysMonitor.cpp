#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <algorithm>
#include <cctype>
#include "SysMonitor.h"

namespace {
    // Các biến toàn cục ẩn dùng để lưu mốc thời gian CPU lần đo trước đó
    FILETIME g_prevIdleTime;
    FILETIME g_prevKernelTime;
    FILETIME g_prevUserTime;
    bool g_isInitialized = false;

    // Hàm phụ trợ đổi định dạng thời gian của Windows sang số nguyên 64-bit để dễ làm phép trừ
    uint64_t FileTimeToInt64(const FILETIME& ft) {
        return (((uint64_t)ft.dwHighDateTime) << 32) | ((uint64_t)ft.dwLowDateTime);
    }

    std::string ToLowerAscii(std::string s) {
        for (char& ch : s) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return s;
    }

    std::string LookupProcessExeName(uint32_t pid) {
        HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (hSnap == INVALID_HANDLE_VALUE) return "";
        PROCESSENTRY32W pe = {};
        pe.dwSize = sizeof(pe);
        std::string foundName;
        if (Process32FirstW(hSnap, &pe)) {
            do {
                if (pe.th32ProcessID == pid) {
                    char utf8Buf[MAX_PATH * 3] = {0};
                    WideCharToMultiByte(CP_UTF8, 0, pe.szExeFile, -1, utf8Buf, sizeof(utf8Buf) - 1, NULL, NULL);
                    foundName = utf8Buf;
                    break;
                }
            } while (Process32NextW(hSnap, &pe));
        }
        CloseHandle(hSnap);
        return foundName;
    }
}

namespace SysMonitor {

    void Initialize() {
        // Tuân thủ nguyên tắc đặc quyền tối thiểu: không tự động bật SeDebugPrivilege
        // Lấy mốc thời gian CPU hiện tại lưu vào biến toàn cục
        GetSystemTimes(&g_prevIdleTime, &g_prevKernelTime, &g_prevUserTime);
        g_isInitialized = true;
    }

    Protocol::SysInfoPayload GetSystemInfo() {
        Protocol::SysInfoPayload payload = { 0 };

        // ==========================================
        // 1. LẤY PHẦN TRĂM RAM SỬ DỤNG
        // ==========================================
        MEMORYSTATUSEX memInfo;
        memInfo.dwLength = sizeof(MEMORYSTATUSEX);
        if (GlobalMemoryStatusEx(&memInfo)) {
            // memInfo.dwMemoryLoad trả về thẳng số % RAM đang bị chiếm dụng
            payload.ramUsage = (uint8_t)memInfo.dwMemoryLoad; 
        }

        // ==========================================
        // 2. LẤY PHẦN TRĂM Ổ ĐĨA C: SỬ DỤNG
        // ==========================================
        ULARGE_INTEGER freeBytes, totalBytes, totalFreeBytes;
        if (GetDiskFreeSpaceExA("C:\\", &freeBytes, &totalBytes, &totalFreeBytes) && totalBytes.QuadPart > 0) {
            uint64_t usedBytes = totalBytes.QuadPart - totalFreeBytes.QuadPart;
            payload.diskUsage = (uint8_t)((usedBytes * 100) / totalBytes.QuadPart);
        }

        // ==========================================
        // 3. LẤY PHẦN TRĂM CPU SỬ DỤNG
        // ==========================================
        if (!g_isInitialized) {
            Initialize();
        } else {
            FILETIME idleTime, kernelTime, userTime;
            // Lấy mốc thời gian CPU ở thời điểm hiện tại
            if (GetSystemTimes(&idleTime, &kernelTime, &userTime)) {
                
                uint64_t curIdle   = FileTimeToInt64(idleTime);
                uint64_t curKernel = FileTimeToInt64(kernelTime);
                uint64_t curUser   = FileTimeToInt64(userTime);

                uint64_t prevIdle   = FileTimeToInt64(g_prevIdleTime);
                uint64_t prevKernel = FileTimeToInt64(g_prevKernelTime);
                uint64_t prevUser   = FileTimeToInt64(g_prevUserTime);

                // Tính tổng thời gian hệ thống đã trôi qua
                uint64_t sysTimeDelta = (curKernel - prevKernel) + (curUser - prevUser);
                // Tính thời gian CPU rảnh rỗi (idle)
                uint64_t idleTimeDelta = curIdle - prevIdle;

                if (sysTimeDelta > 0) {
                    // Thời gian CPU thực sự làm việc = Tổng thời gian - Thời gian nghỉ
                    // Kiểm tra an toàn idleTimeDelta < sysTimeDelta để chống lỗi underflow số nguyên không dấu
                    if (idleTimeDelta < sysTimeDelta) {
                        uint64_t activeTime = sysTimeDelta - idleTimeDelta;
                        payload.cpuUsage = (uint8_t)((activeTime * 100) / sysTimeDelta);
                    } else {
                        payload.cpuUsage = 0;
                    }
                }

                // Cập nhật lại mốc thời gian cho lần đo tiếp theo
                g_prevIdleTime = idleTime;
                g_prevKernelTime = kernelTime;
                g_prevUserTime = userTime;
            }
        }

        return payload;
    }

    // ==========================================
    // 4. LẤY DANH SÁCH TIẾN TRÌNH ĐANG CHẠY
    // ==========================================
    std::vector<Protocol::ProcessInfoPayload> GetProcessList() {
        std::vector<Protocol::ProcessInfoPayload> processList;
        
        HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (hSnapshot == INVALID_HANDLE_VALUE) return processList;

        PROCESSENTRY32 pe32;
        pe32.dwSize = sizeof(PROCESSENTRY32);

        if (Process32First(hSnapshot, &pe32)) {
            do {
                Protocol::ProcessInfoPayload pInfo = {0};
                pInfo.pid = pe32.th32ProcessID;

                // Copy tên file .exe
                WideCharToMultiByte(CP_UTF8, 0, pe32.szExeFile, -1, pInfo.name, sizeof(pInfo.name), NULL, NULL);
                // Mở process để lấy dung lượng RAM
                HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe32.th32ProcessID);
                if (hProcess) {
                    PROCESS_MEMORY_COUNTERS pmc;
                    if (GetProcessMemoryInfo(hProcess, &pmc, sizeof(pmc))) {
                        pInfo.ramUsageMB = (uint32_t)(pmc.WorkingSetSize / (1024 * 1024));
                    }
                    CloseHandle(hProcess);
                }
                
                pInfo.diskUsageMB = 0;
                processList.push_back(pInfo);
            } while (Process32Next(hSnapshot, &pe32));
        }
        
        CloseHandle(hSnapshot);
        return processList;
    }

    bool IsProtectedProcessName(const std::string& exeName) {
        if (exeName.empty()) return false;
        std::string lower = ToLowerAscii(exeName);
        static const char* const kProtected[] = {
            "system idle process", "system", "registry", "memory compression",
            "smss.exe", "csrss.exe", "wininit.exe", "winlogon.exe",
            "services.exe", "lsass.exe", "lsaiso.exe", "svchost.exe",
            "dwm.exe", "fontdrvhost.exe", "sihost.exe", "explorer.exe",
            "taskhostw.exe", "ctfmon.exe", "conhost.exe", "audiodg.exe",
            "spoolsv.exe", "msmpeng.exe", "securityhealthservice.exe",
            "client.exe"
        };
        for (const char* name : kProtected) {
            if (lower == name) return true;
        }
        return false;
    }

    bool IsProtectedProcess(uint32_t pid, std::string* outReason) {
        if (pid <= 4) {
            if (outReason) *outReason = "system_core_pid";
            return true;
        }
        if (pid == GetCurrentProcessId()) {
            if (outReason) *outReason = "self_process";
            return true;
        }
        std::string exeName = LookupProcessExeName(pid);
        if (IsProtectedProcessName(exeName)) {
            if (outReason) *outReason = "protected_name:" + exeName;
            return true;
        }
        return false;
    }

    bool IsRunningAsAdmin() {
        BOOL isAdmin = FALSE;
        PSID adminGroup = NULL;
        SID_IDENTIFIER_AUTHORITY ntAuthority = SECURITY_NT_AUTHORITY;
        if (AllocateAndInitializeSid(&ntAuthority, 2,
                                     SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
                                     0, 0, 0, 0, 0, 0, &adminGroup)) {
            CheckTokenMembership(NULL, adminGroup, &isAdmin);
            FreeSid(adminGroup);
        }
        return isAdmin != FALSE;
    }

    // ==========================================
    // 5. BUỘC DỪNG TIẾN TRÌNH THEO PID (ĐẶC QUYỀN TỐI THIỂU)
    // ==========================================
    bool KillProcess(uint32_t pid) {
        if (IsProtectedProcess(pid)) return false;

        // Chỉ xin quyền tối thiểu PROCESS_TERMINATE, không fallback sang PROCESS_ALL_ACCESS
        HANDLE hProcess = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
        if (hProcess == NULL) return false;

        bool result = TerminateProcess(hProcess, 0) != FALSE;
        CloseHandle(hProcess);
        return result;
    }
}
