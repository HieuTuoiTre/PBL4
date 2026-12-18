#include "FileExplorerWindow.h"
#include "UiIcons.h"

#include "../../Shared/AppIcon.h"
#include "../../Shared/Utils.h"
#include "../../Shared/CRC32.h"
#include "../../Shared/PathSanitizer.h"
#include "../FileTransfer/FileManager.h"

#include <commctrl.h>
#include <gdiplus.h>
#include <objbase.h>
#include <shlobj.h>
#include <commdlg.h>
#include <filesystem>
#include <thread>
#include <chrono>
#include <atomic>
#include <sstream>
#include <vector>
#include <string>
#include <cwchar>
#include <cmath>
#include <fstream>

#define WM_FILE_DRIVE_LIST      (WM_APP + 201)
#define WM_FILE_DIR_LIST        (WM_APP + 202)
#define WM_FILE_START_DL        (WM_APP + 203)
#define WM_FILE_CHUNK_DL        (WM_APP + 204)
#define WM_FILE_END_DL          (WM_APP + 205)
#define WM_FILE_BATCH_START_MSG (WM_APP + 206)
#define WM_FILE_BATCH_END_MSG   (WM_APP + 207)
#define WM_FILE_CANCEL_MSG       (WM_APP + 208)
#define WM_FILE_ERROR_MSG        (WM_APP + 209)
#define WM_FILE_DISCONNECTED_MSG (WM_APP + 210)

#define IDC_FILE_LIST           2001
#define IDC_FILE_ROOT           2002
#define IDC_FILE_UP             2003
#define IDC_FILE_REFRESH        2004
#define IDC_FILE_DOWNLOAD       2005
#define IDC_FILE_ADDR           2006
#define IDC_FILE_PROGRESS       2007
#define IDC_FILE_STATUS         2008
#define IDC_FILE_UPLOAD_FILE    2009
#define IDC_FILE_UPLOAD_DIR     2010
#define IDC_FILE_CANCEL         2011

namespace {

    HWND g_hFileWnd = NULL;
    HWND g_hFileList = NULL;
    HWND g_hBtnRoot = NULL;
    HWND g_hBtnUp = NULL;
    HWND g_hBtnRefresh = NULL;
    HWND g_hBtnDownload = NULL;
    HWND g_hBtnUploadFile = NULL;
    HWND g_hBtnUploadDir = NULL;
    HWND g_hBtnCancel = NULL;
    HWND g_hStatusLabel = NULL;
    HWND g_hHeader = NULL;
    WNDPROC g_oldHeaderProc = NULL;
    HWND g_hHoveredBtn = NULL;
    RECT g_listBoxRc = {};
    RECT g_progressRc = {};
    bool g_showProgress = false;
    int g_progressPct = 0;
    int g_navSepX = 0;
    constexpr UINT_PTR TIMER_STATUS_RESET_ID = 301;
    std::wstring g_idleStatusText = L"Sẵn sàng  •  Hỗ trợ tải tệp & cây thư mục hoàn chỉnh với kiểm tra toàn vẹn CRC32";
    HIMAGELIST g_hImageList = NULL;
    TcpClient* g_client = nullptr;

    std::string g_curPath = "";
    std::string g_prevPath = "";
    FileManager g_fileMgr;
    std::string g_downloadingFile = "";
    uint64_t g_totalFileSize = 0;
    uint64_t g_downloadedBytes = 0;

    std::atomic<bool> g_transferActive(false);
    std::atomic<bool> g_transferCancelled(false);
    std::atomic<bool> g_downloadInBatch(false);
    std::atomic<bool> g_uploadHadError(false);
    std::atomic<uint32_t> g_dirSyncSeq(0);
    std::thread g_uploadThread;
    std::string g_batchRootName = "";
    uint32_t g_batchTotalFiles = 0;
    uint32_t g_batchCurrentFileIdx = 0;
    uint64_t g_batchTotalBytes = 0;
    uint64_t g_batchTransferredBytes = 0;
    uint64_t g_transferStartTimeMs = 0;
    uint32_t g_lastFinalCrc = 0;
    bool g_lastCrcValid = true;
    std::string g_lastErrorMessage = "";
    std::string g_pendingSavePath = "";
    std::string g_downloadBaseDir = "";
    std::string g_lastSavedPath = "";
    std::string g_lastUploadDest = "";

    CRITICAL_SECTION g_fileCs;
    bool g_csInit = false;
    std::string g_pendingDriveContent;
    std::string g_pendingDirContent;

    HFONT g_hFontNormal = NULL;
    HFONT g_hFontBtn = NULL;
    HBRUSH g_hBgBrush = NULL;

    float GetDpiScale(HWND hwnd) {
        typedef UINT (WINAPI *PFN_GetDpiForWindow)(HWND);
        static PFN_GetDpiForWindow pGetDpiForWindow = (PFN_GetDpiForWindow)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
        UINT dpi = 96;
        if (pGetDpiForWindow && hwnd) {
            dpi = pGetDpiForWindow(hwnd);
        } else {
            HDC hdc = GetDC(hwnd);
            if (hdc) {
                dpi = GetDeviceCaps(hdc, LOGPIXELSY);
                ReleaseDC(hwnd, hdc);
            }
        }
        if (dpi == 0) dpi = 96;
        return (float)dpi / 96.0f;
    }

    void AddRoundRectPath(Gdiplus::GraphicsPath& path, const Gdiplus::RectF& rect, float radius) {
        float d = radius * 2.0f;
        if (d > rect.Width) d = rect.Width;
        if (d > rect.Height) d = rect.Height;
        path.Reset();
        path.AddArc(rect.X, rect.Y, d, d, 180.0f, 90.0f);
        path.AddArc(rect.X + rect.Width - d, rect.Y, d, d, 270.0f, 90.0f);
        path.AddArc(rect.X + rect.Width - d, rect.Y + rect.Height - d, d, d, 0.0f, 90.0f);
        path.AddArc(rect.X, rect.Y + rect.Height - d, d, d, 90.0f, 90.0f);
        path.CloseFigure();
    }

    std::wstring FormatBytes(uint64_t bytes) {
        wchar_t buf[64];
        if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
            swprintf(buf, 64, L"%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
        } else if (bytes >= 1024ULL * 1024ULL) {
            swprintf(buf, 64, L"%.2f MB", (double)bytes / (1024.0 * 1024.0));
        } else if (bytes >= 1024ULL) {
            swprintf(buf, 64, L"%.1f KB", (double)bytes / 1024.0);
        } else {
            swprintf(buf, 64, L"%llu B", bytes);
        }
        return buf;
    }

    std::wstring FormatSpeed(double bytesPerSec) {
        wchar_t buf[64];
        if (bytesPerSec >= 1024.0 * 1024.0) {
            swprintf(buf, 64, L"%.2f MB/s", bytesPerSec / (1024.0 * 1024.0));
        } else if (bytesPerSec >= 1024.0) {
            swprintf(buf, 64, L"%.1f KB/s", bytesPerSec / 1024.0);
        } else {
            swprintf(buf, 64, L"%.0f B/s", bytesPerSec);
        }
        return buf;
    }

    std::string GetDefaultDownloadsDir() {
        wchar_t exePath[MAX_PATH] = { 0 };
        DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            std::filesystem::path p(exePath);
            std::filesystem::path dl = p.parent_path() / L"downloads";
            return Utils::WideToUtf8(dl.wstring());
        }
        return "downloads";
    }

    void ReportTransferError(const std::string& msg) {
        g_transferActive = false;
        g_downloadInBatch = false;
        g_uploadHadError = true;
        if (g_csInit) {
            EnterCriticalSection(&g_fileCs);
            g_lastErrorMessage = msg;
            g_pendingSavePath.clear();
            g_fileMgr.AbortAndCleanup();
            LeaveCriticalSection(&g_fileCs);
        }
        if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_ERROR_MSG, 0, 0);
    }

    std::wstring PickFile(HWND hParent) {
        wchar_t szFile[1024] = { 0 };
        OPENFILENAMEW ofn = { 0 };
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = hParent;
        ofn.lpstrFile = szFile;
        ofn.nMaxFile = sizeof(szFile) / sizeof(wchar_t);
        ofn.lpstrFilter = L"Mọi tệp tin (*.*)\0*.*\0";
        ofn.nFilterIndex = 1;
        ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn)) {
            return szFile;
        }
        return L"";
    }

    std::wstring PickSaveFile(HWND hParent, const std::wstring& defaultName) {
        wchar_t szFile[1024] = { 0 };
        wcsncpy_s(szFile, defaultName.c_str(), _TRUNCATE);

        std::wstring initDirW = Utils::Utf8ToWide(GetDefaultDownloadsDir());
        try {
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(initDirW), ec);
        } catch (...) {}

        OPENFILENAMEW ofn = { 0 };
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = hParent;
        ofn.lpstrFile = szFile;
        ofn.nMaxFile = sizeof(szFile) / sizeof(wchar_t);
        ofn.lpstrInitialDir = initDirW.c_str();
        ofn.lpstrFilter = L"Mọi tệp tin (*.*)\0*.*\0";
        ofn.nFilterIndex = 1;
        ofn.lpstrTitle = L"Chọn vị trí lưu tệp tin";
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetSaveFileNameW(&ofn)) {
            return szFile;
        }
        return L"";
    }

    std::wstring PickFolder(HWND hParent, const wchar_t* title = L"Chọn thư mục để tải lên máy từ xa:") {
        std::wstring folderPath;
        wchar_t prevCwd[1024] = { 0 };
        DWORD prevLen = GetCurrentDirectoryW(1024, prevCwd);
        HRESULT hrCom = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

        BROWSEINFOW bi = { 0 };
        bi.hwndOwner = hParent;
        bi.lpszTitle = title;
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
        if (pidl) {
            wchar_t path[1024] = { 0 };
            if (SHGetPathFromIDListW(pidl, path)) {
                folderPath = path;
            }
            CoTaskMemFree(pidl);
        }

        if (SUCCEEDED(hrCom)) CoUninitialize();
        if (prevLen > 0 && prevLen < 1024) SetCurrentDirectoryW(prevCwd);
        return folderPath;
    }

    LRESULT CALLBACK HeaderSubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
        if (uMsg == WM_NCPAINT) return 0;
        if (uMsg == WM_ERASEBKGND) return 1;

        if (uMsg == HDM_LAYOUT) {
            LRESULT res = CallWindowProcW(g_oldHeaderProc, hWnd, uMsg, wParam, lParam);
            HDLAYOUT* pLayout = (HDLAYOUT*)lParam;
            if (pLayout && pLayout->prc && pLayout->pwpos) {
                float scale = GetDpiScale(g_hFileWnd ? g_hFileWnd : hWnd);
                int hdrH = (int)std::round(34.0f * scale);
                int top = pLayout->pwpos->y;
                pLayout->pwpos->cy = hdrH;
                pLayout->prc->top = top + hdrH;
            }
            return res;
        }

        if (uMsg == WM_PAINT) {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hWnd, &ps);

            RECT rc;
            GetClientRect(hWnd, &rc);
            int width = rc.right - rc.left;
            int height = rc.bottom - rc.top;
            if (width <= 0 || height <= 0) {
                EndPaint(hWnd, &ps);
                return 0;
            }

            HDC memDC = CreateCompatibleDC(hdc);
            HBITMAP memBmp = CreateCompatibleBitmap(hdc, width, height);
            HGDIOBJ oldBmp = SelectObject(memDC, memBmp);

            {
                float scale = GetDpiScale(g_hFileWnd ? g_hFileWnd : hWnd);
                Gdiplus::Graphics g(memDC);
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

                Gdiplus::SolidBrush headerBg(Gdiplus::Color(255, 248, 250, 252));
                g.FillRectangle(&headerBg, 0, 0, width, height);

                Gdiplus::Pen borderPen(Gdiplus::Color(255, 226, 232, 240), 1.0f);
                g.DrawLine(&borderPen, 0, height - 1, width, height - 1);

                int itemCount = Header_GetItemCount(hWnd);
                Gdiplus::FontFamily fontFamily(L"Segoe UI");
                Gdiplus::Font fontHeader(&fontFamily, 12.0f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 51, 65, 85));

                for (int i = 0; i < itemCount; i++) {
                    RECT itemRc;
                    Header_GetItemRect(hWnd, i, &itemRc);

                    if (i == 0) {
                        float itemH = (float)(itemRc.bottom - itemRc.top);
                        float iconSz = 16.0f * scale;
                        float iconX = (float)itemRc.left + 10.0f * scale;
                        float iconY = (float)itemRc.top + (itemH - iconSz) / 2.0f;
                        UiIcons::Draw(g, g_curPath.empty() ? UiIcons::ICON_DISK : UiIcons::ICON_FOLDER, iconX, iconY, iconSz, iconSz);

                        std::wstring addrText = g_curPath.empty() ? L"Danh sách ổ đĩa" : Utils::Utf8ToWide(g_curPath);
                        Gdiplus::StringFormat sfPath;
                        sfPath.SetAlignment(Gdiplus::StringAlignmentNear);
                        sfPath.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                        sfPath.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
                        sfPath.SetTrimming(Gdiplus::StringTrimmingEllipsisPath);

                        float textX = (float)itemRc.left + 34.0f * scale;
                        float textW = (float)(itemRc.right - itemRc.left) - 44.0f * scale;
                        if (textW > 1.0f) {
                            Gdiplus::RectF pathRect(textX, (float)itemRc.top, textW, itemH);
                            g.DrawString(addrText.c_str(), -1, &fontHeader, pathRect, &sfPath, &textBrush);
                        }
                    } else {
                        wchar_t textBuf[128] = {0};
                        HDITEMW hdi = {};
                        hdi.mask = HDI_TEXT | HDI_FORMAT;
                        hdi.pszText = textBuf;
                        hdi.cchTextMax = 127;
                        Header_GetItem(hWnd, i, &hdi);

                        Gdiplus::RectF textRect((float)itemRc.left + 10.0f * scale, (float)itemRc.top, (float)(itemRc.right - itemRc.left) - 20.0f * scale, (float)(itemRc.bottom - itemRc.top));
                        Gdiplus::StringFormat sf;
                        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                        sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
                        if (hdi.fmt & HDF_RIGHT) {
                            sf.SetAlignment(Gdiplus::StringAlignmentFar);
                        } else if (hdi.fmt & HDF_CENTER) {
                            sf.SetAlignment(Gdiplus::StringAlignmentCenter);
                        } else {
                            sf.SetAlignment(Gdiplus::StringAlignmentNear);
                        }

                        g.DrawString(textBuf, -1, &fontHeader, textRect, &sf, &textBrush);
                    }

                    if (i < itemCount - 1) {
                        Gdiplus::Pen sepPen(Gdiplus::Color(255, 226, 232, 240), 1.0f);
                        g.DrawLine(&sepPen, (float)itemRc.right - 1.0f, (float)itemRc.top + 6.0f * scale, (float)itemRc.right - 1.0f, (float)itemRc.bottom - 6.0f * scale);
                    }
                }
            }

            BitBlt(hdc, 0, 0, width, height, memDC, 0, 0, SRCCOPY);
            SelectObject(memDC, oldBmp);
            DeleteObject(memBmp);
            DeleteDC(memDC);

            EndPaint(hWnd, &ps);
            return 0;
        }

        return CallWindowProcW(g_oldHeaderProc, hWnd, uMsg, wParam, lParam);
    }

    void InsertFileRow(int index, const std::wstring& name, const std::wstring& type, const std::wstring& size) {
        LVITEMW lvi = {};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = index;
        lvi.pszText = (LPWSTR)name.c_str();
        SendMessageW(g_hFileList, LVM_INSERTITEMW, 0, (LPARAM)&lvi);

        lvi.iSubItem = 1;
        lvi.pszText = (LPWSTR)type.c_str();
        SendMessageW(g_hFileList, LVM_SETITEMTEXTW, index, (LPARAM)&lvi);

        lvi.iSubItem = 2;
        lvi.pszText = (LPWSTR)size.c_str();
        SendMessageW(g_hFileList, LVM_SETITEMTEXTW, index, (LPARAM)&lvi);
    }

    void RefreshAddressHeader() {
        if (g_hHeader && IsWindow(g_hHeader)) {
            InvalidateRect(g_hHeader, NULL, FALSE);
            UpdateWindow(g_hHeader);
        }
    }

    void SetProgressState(HWND hwnd, bool show, int percent) {
        if (percent < 0) percent = 0;
        if (percent > 100) percent = 100;
        bool visibilityChanged = (show != g_showProgress);
        g_showProgress = show;
        g_progressPct = percent;
        if (!hwnd || !IsWindow(hwnd)) return;
        if (visibilityChanged) {
            RECT rc = {};
            GetClientRect(hwnd, &rc);
            SendMessageW(hwnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(rc.right, rc.bottom));
        } else if (g_showProgress && g_progressRc.right > g_progressRc.left) {
            InvalidateRect(hwnd, &g_progressRc, FALSE);
        }
    }

    void SetStatusText(HWND hwnd, const std::wstring& text, bool isIdle = false, UINT autoResetMs = 0) {
        if (isIdle) g_idleStatusText = text;
        if (hwnd && IsWindow(hwnd)) {
            KillTimer(hwnd, TIMER_STATUS_RESET_ID);
            if (autoResetMs > 0) {
                SetTimer(hwnd, TIMER_STATUS_RESET_ID, autoResetMs, NULL);
            }
        }
        if (g_hStatusLabel) SetWindowTextW(g_hStatusLabel, text.c_str());
    }

    void NavigateRoot(HWND hwnd) {
        if (!g_client) return;
        g_prevPath = g_curPath;
        g_curPath = "";
        RefreshAddressHeader();
        SetWindowTextW(hwnd, L"LanRemote - Trình duyệt tệp (Danh sách ổ đĩa)");
        g_client->SendPacket(Protocol::MSG_DRIVE_LIST_REQUEST, nullptr, 0);
    }

    void NavigateUp(HWND hwnd) {
        if (!g_client) return;

        if (g_curPath.length() <= 3) {
            NavigateRoot(hwnd);
        } else {
            g_prevPath = g_curPath;

            if (g_curPath.back() == '\\' || g_curPath.back() == '/') g_curPath.pop_back();

            size_t pos = g_curPath.find_last_of("\\/");
            if (pos != std::string::npos) {
                g_curPath = g_curPath.substr(0, pos);
                if (g_curPath.length() == 2 && g_curPath[1] == ':') g_curPath += "\\";
            }
            RefreshAddressHeader();
            SetWindowTextW(hwnd, (L"LanRemote - Trình duyệt tệp (" + Utils::Utf8ToWide(g_curPath) + L")").c_str());

            g_client->SendPacket(Protocol::MSG_DIR_REQUEST, g_curPath.c_str(), (int)g_curPath.size());
        }
    }

    void RefreshCurrent(HWND hwnd) {
        if (!g_client) return;
        if (g_curPath.empty()) {
            g_client->SendPacket(Protocol::MSG_DRIVE_LIST_REQUEST, nullptr, 0);
        } else {
            g_client->SendPacket(Protocol::MSG_DIR_REQUEST, g_curPath.c_str(), (int)g_curPath.size());
        }
    }

    void StartDownloadItem(HWND hwnd, const std::wstring& nameW, bool isDir) {
        if (!g_client) return;
        if (g_transferActive.load()) {
            MessageBoxW(hwnd, L"Đang có một tiến trình truyền tải khác đang chạy. Vui lòng đợi hoặc bấm 'Hủy tải'.", L"Thông báo", MB_OK | MB_ICONINFORMATION);
            return;
        }

        std::string itemName = Utils::WideToUtf8(nameW);
        std::string fullPath = g_curPath;
        if (!fullPath.empty() && fullPath.back() != '\\' && fullPath.back() != '/') fullPath += "\\";
        fullPath += itemName;

        if (!isDir) {
            std::wstring saveW = PickSaveFile(hwnd, nameW);
            if (saveW.empty()) return;
            std::string saveUtf8 = Utils::WideToUtf8(saveW);
            EnterCriticalSection(&g_fileCs);
            g_pendingSavePath = saveUtf8;
            g_downloadBaseDir = GetDefaultDownloadsDir();
            g_lastSavedPath = saveUtf8;
            LeaveCriticalSection(&g_fileCs);
            g_downloadInBatch = false;
        } else {
            std::wstring dirW = PickFolder(hwnd, L"Chọn thư mục để lưu:");
            if (dirW.empty()) return;
            std::string dirUtf8 = Utils::WideToUtf8(dirW);
            EnterCriticalSection(&g_fileCs);
            g_pendingSavePath.clear();
            g_downloadBaseDir = dirUtf8;
            g_lastSavedPath = dirUtf8;
            LeaveCriticalSection(&g_fileCs);
            g_downloadInBatch = true;
        }

        g_transferCancelled = false;
        SetStatusText(hwnd, L"● Đang gửi yêu cầu tải về: " + nameW + L"...");
        if (!g_client->SendPacket(Protocol::MSG_FILE_DOWNLOAD_REQ, fullPath.c_str(), (int)fullPath.size())) {
            ReportTransferError("Không thể gửi yêu cầu tải về (mất kết nối với máy khách)!");
        }
    }

    void TriggerActionOnSelected(HWND hwnd) {
        if (!g_hFileList || !g_client) return;
        int sel = (int)SendMessageW(g_hFileList, LVM_GETNEXTITEM, -1, LVNI_SELECTED);
        if (sel == -1) return;

        wchar_t nameBuf[1024] = {0}, typeBuf[128] = {0};
        LVITEMW lvi = {};
        lvi.iSubItem = 0; lvi.pszText = nameBuf; lvi.cchTextMax = 1024;
        SendMessageW(g_hFileList, LVM_GETITEMTEXTW, sel, (LPARAM)&lvi);
        lvi.iSubItem = 1; lvi.pszText = typeBuf; lvi.cchTextMax = 128;
        SendMessageW(g_hFileList, LVM_GETITEMTEXTW, sel, (LPARAM)&lvi);

        std::string itemName = Utils::WideToUtf8(nameBuf);
        std::wstring itemType = typeBuf;

        if (itemName == "..") {
            NavigateUp(hwnd);
        } else if (itemType == L"[Ổ ĐĨA]") {
            g_prevPath = g_curPath;
            g_curPath = itemName;
            RefreshAddressHeader();
            SetWindowTextW(hwnd, (L"LanRemote - Trình duyệt tệp (" + Utils::Utf8ToWide(g_curPath) + L")").c_str());
            g_client->SendPacket(Protocol::MSG_DIR_REQUEST, g_curPath.c_str(), (int)g_curPath.size());
        } else if (itemType == L"[THƯ MỤC]") {
            g_prevPath = g_curPath;
            if (!g_curPath.empty() && g_curPath.back() != '\\' && g_curPath.back() != '/') g_curPath += "\\";
            g_curPath += itemName;
            RefreshAddressHeader();
            SetWindowTextW(hwnd, (L"LanRemote - Trình duyệt tệp (" + Utils::Utf8ToWide(g_curPath) + L")").c_str());
            g_client->SendPacket(Protocol::MSG_DIR_REQUEST, g_curPath.c_str(), (int)g_curPath.size());
        } else {
            StartDownloadItem(hwnd, nameBuf, false);
        }
    }

    void TriggerDownloadSelected(HWND hwnd) {
        if (!g_hFileList || !g_client) return;
        int sel = (int)SendMessageW(g_hFileList, LVM_GETNEXTITEM, -1, LVNI_SELECTED);
        if (sel == -1) {
            MessageBoxW(hwnd, L"Vui lòng chọn một tệp tin hoặc thư mục trong danh sách trước khi bấm tải về!", L"Thông báo", MB_OK | MB_ICONINFORMATION);
            return;
        }

        wchar_t nameBuf[1024] = {0}, typeBuf[128] = {0};
        LVITEMW lvi = {};
        lvi.iSubItem = 0; lvi.pszText = nameBuf; lvi.cchTextMax = 1024;
        SendMessageW(g_hFileList, LVM_GETITEMTEXTW, sel, (LPARAM)&lvi);
        lvi.iSubItem = 1; lvi.pszText = typeBuf; lvi.cchTextMax = 128;
        SendMessageW(g_hFileList, LVM_GETITEMTEXTW, sel, (LPARAM)&lvi);

        if (wcscmp(typeBuf, L"[TẬP TIN]") == 0) {
            StartDownloadItem(hwnd, nameBuf, false);
        } else if (wcscmp(typeBuf, L"[THƯ MỤC]") == 0) {
            StartDownloadItem(hwnd, nameBuf, true);
        } else {
            MessageBoxW(hwnd, L"Mục được chọn là ổ đĩa. Vui lòng chọn một tệp tin hoặc thư mục cụ thể!", L"Thông báo", MB_OK | MB_ICONINFORMATION);
        }
    }

    void WaitForRemoteRefreshAck(const std::string& remoteDir) {
        if (!g_client) return;
        uint32_t seqBefore = g_dirSyncSeq.load();
        bool sent = false;
        if (remoteDir.empty()) {
            sent = g_client->SendPacket(Protocol::MSG_DRIVE_LIST_REQUEST, nullptr, 0);
        } else {
            sent = g_client->SendPacket(Protocol::MSG_DIR_REQUEST, remoteDir.c_str(), (int)remoteDir.size());
        }
        if (!sent) return;
        for (int i = 0; i < 300; ++i) {
            if (g_dirSyncSeq.load() != seqBefore || g_uploadHadError.load() || g_transferCancelled.load()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    void UploadSingleFile(const std::wstring& localPathW, const std::string& remoteDir) {
        if (!g_client) return;
        g_transferActive = true;
        g_transferCancelled = false;
        g_uploadHadError = false;

        std::filesystem::path p(localPathW);
        std::string fileName = Utils::WideToUtf8(p.filename().wstring());
        uint64_t fSize = 0;
        try {
            std::error_code ec;
            fSize = std::filesystem::file_size(p, ec);
        } catch (...) {}

        uint32_t fileCrc = 0;
        {
            std::ifstream in(localPathW.c_str(), std::ios::binary);
            if (!in.is_open()) {
                ReportTransferError("Không thể mở tệp nguồn để tải lên: " + fileName);
                return;
            }
            std::vector<char> buf(Protocol::FILE_CHUNK_SIZE);
            while (in.good()) {
                in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
                std::streamsize bytes = in.gcount();
                if (bytes > 0) {
                    fileCrc = CRC32::Update(fileCrc, buf.data(), static_cast<size_t>(bytes));
                }
            }
        }

        EnterCriticalSection(&g_fileCs);
        g_downloadingFile = fileName;
        g_totalFileSize = fSize;
        g_downloadedBytes = 0;
        g_transferStartTimeMs = GetTickCount64();
        g_lastUploadDest = remoteDir.empty() ? "uploads (cạnh Client.exe)" : remoteDir;
        LeaveCriticalSection(&g_fileCs);

        if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_START_DL, 0, 0);

        if (!remoteDir.empty()) {
            if (!g_client->SendPacket(Protocol::MSG_FILE_UPLOAD_REQ, remoteDir.c_str(), (int)remoteDir.size())) {
                ReportTransferError("Không thể gửi thư mục đích tải lên (mất kết nối)!");
                return;
            }
        }

        Protocol::FileHeaderPayload header = { 0 };
        header.fileSize = fSize;
        header.expectedCrc32 = fileCrc;
        header.totalChunks = (fSize == 0) ? 0 : static_cast<uint32_t>((fSize + Protocol::FILE_CHUNK_SIZE - 1) / Protocol::FILE_CHUNK_SIZE);
        header.isDirectory = 0;
        strncpy_s(header.relativePath, fileName.c_str(), sizeof(header.relativePath) - 1);

        if (!g_client->SendPacket(Protocol::MSG_FILE_INFO, (const char*)&header, sizeof(header))) {
            ReportTransferError("Không thể gửi thông tin tệp tin (mất kết nối)!");
            return;
        }

        std::ifstream fileStream(localPathW.c_str(), std::ios::binary);
        if (!fileStream.is_open()) {
            ReportTransferError("Không thể mở tệp nguồn để đọc: " + fileName);
            return;
        }

        std::vector<char> chunkBuf(Protocol::FILE_CHUNK_SIZE + sizeof(Protocol::FileChunkHeader));
        Protocol::FileChunkHeader* chkHdr = (Protocol::FileChunkHeader*)chunkBuf.data();
        char* dataPtr = chunkBuf.data() + sizeof(Protocol::FileChunkHeader);

        uint32_t chunkIdx = 0;
        uint32_t runningCrc = 0;
        bool sendFailed = false;

        while (fileStream.good() && !g_transferCancelled) {
            fileStream.read(dataPtr, Protocol::FILE_CHUNK_SIZE);
            std::streamsize bytesRead = fileStream.gcount();
            if (bytesRead > 0) {
                chkHdr->chunkIndex = chunkIdx++;
                chkHdr->dataLength = static_cast<uint32_t>(bytesRead);
                runningCrc = CRC32::Update(runningCrc, dataPtr, static_cast<size_t>(bytesRead));

                int pktLen = (int)(sizeof(Protocol::FileChunkHeader) + bytesRead);
                if (!g_client->SendPacket(Protocol::MSG_FILE_CHUNK, chunkBuf.data(), pktLen)) {
                    sendFailed = true;
                    break;
                }

                EnterCriticalSection(&g_fileCs);
                g_downloadedBytes += static_cast<uint64_t>(bytesRead);
                LeaveCriticalSection(&g_fileCs);

                if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_CHUNK_DL, 0, 0);
            }
        }
        fileStream.close();

        if (sendFailed) {
            if (!g_transferCancelled) {
                ReportTransferError("Mất kết nối trong lúc tải tệp lên!");
            }
            return;
        }

        if (g_transferCancelled) {
            Protocol::FileEndPayload endP = { 0, runningCrc, Protocol::FILE_STATUS_CANCEL };
            g_client->SendPacket(Protocol::MSG_FILE_END, (const char*)&endP, sizeof(endP));
            g_transferActive = false;
            return;
        }

        Protocol::FileEndPayload endP = { 0, runningCrc, Protocol::FILE_STATUS_SUCCESS };
        if (!g_client->SendPacket(Protocol::MSG_FILE_END, (const char*)&endP, sizeof(endP))) {
            ReportTransferError("Không thể hoàn tất tải tệp lên (mất kết nối)!");
            return;
        }

        WaitForRemoteRefreshAck(remoteDir);
        g_transferActive = false;
        if (!g_transferCancelled && !g_uploadHadError && g_hFileWnd) {
            PostMessageW(g_hFileWnd, WM_FILE_END_DL, (WPARAM)1, (LPARAM)1);
        }
    }

    void UploadFolder(const std::wstring& localFolderW, const std::string& remoteDir) {
        if (!g_client) return;
        g_transferActive = true;
        g_transferCancelled = false;
        g_uploadHadError = false;

        std::filesystem::path rootP(localFolderW);
        std::string folderName = Utils::WideToUtf8(rootP.filename().wstring());
        if (folderName.empty()) {
            folderName = Utils::WideToUtf8(rootP.parent_path().filename().wstring());
        }

        struct LocalItem {
            std::string relPath;
            std::wstring fullPathW;
            uint64_t size;
            uint32_t crc;
            bool isDir;
        };

        std::vector<LocalItem> items;
        if (!folderName.empty()) {
            items.push_back({ folderName, localFolderW, 0, 0, true });
        }
        uint64_t totalBytes = 0;
        uint32_t totalFiles = 0;

        try {
            std::filesystem::path canonicalRoot = std::filesystem::canonical(rootP);

            for (const auto& entry : std::filesystem::recursive_directory_iterator(canonicalRoot, std::filesystem::directory_options::skip_permission_denied)) {
                try {
                    auto rel = std::filesystem::relative(entry.path(), canonicalRoot);
                    std::string relStr = Utils::WideToUtf8(rel.wstring());
                    for (char& c : relStr) {
                        if (c == '\\') c = '/';
                    }

                    LocalItem item;
                    item.relPath = folderName + "/" + relStr;
                    item.fullPathW = entry.path().wstring();
                    if (entry.is_directory()) {
                        item.isDir = true;
                        item.size = 0;
                        item.crc = 0;
                    } else if (entry.is_regular_file()) {
                        item.isDir = false;
                        std::error_code ec;
                        item.size = std::filesystem::file_size(entry.path(), ec);
                        totalBytes += item.size;
                        totalFiles++;

                        uint32_t fcrc = 0;
                        std::ifstream in(item.fullPathW.c_str(), std::ios::binary);
                        if (in.is_open()) {
                            std::vector<char> b(Protocol::FILE_CHUNK_SIZE);
                            while (in.good()) {
                                in.read(b.data(), static_cast<std::streamsize>(b.size()));
                                std::streamsize cnt = in.gcount();
                                if (cnt > 0) fcrc = CRC32::Update(fcrc, b.data(), static_cast<size_t>(cnt));
                            }
                        }
                        item.crc = fcrc;
                    } else {
                        continue;
                    }
                    items.push_back(item);
                } catch (...) {}
            }
        } catch (...) {}

        EnterCriticalSection(&g_fileCs);
        g_downloadingFile = folderName + " (Thư mục)";
        g_totalFileSize = totalBytes;
        g_downloadedBytes = 0;
        g_batchTotalFiles = totalFiles;
        g_batchTotalBytes = totalBytes;
        g_batchTransferredBytes = 0;
        g_transferStartTimeMs = GetTickCount64();
        g_lastUploadDest = remoteDir.empty() ? "uploads (cạnh Client.exe)" : remoteDir;
        LeaveCriticalSection(&g_fileCs);

        if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_START_DL, 0, 0);

        if (!remoteDir.empty()) {
            if (!g_client->SendPacket(Protocol::MSG_FILE_UPLOAD_REQ, remoteDir.c_str(), (int)remoteDir.size())) {
                ReportTransferError("Không thể gửi thư mục đích tải lên (mất kết nối)!");
                return;
            }
        }

        Protocol::FileBatchStartPayload batch = { 0 };
        batch.totalFiles = totalFiles;
        batch.totalBytes = totalBytes;
        strncpy_s(batch.rootName, folderName.c_str(), sizeof(batch.rootName) - 1);
        if (!g_client->SendPacket(Protocol::MSG_FILE_BATCH_START, (const char*)&batch, sizeof(batch))) {
            ReportTransferError("Không thể bắt đầu tải thư mục lên (mất kết nối)!");
            return;
        }

        bool sendFailed = false;
        uint32_t fileIdx = 0;
        for (const auto& item : items) {
            if (g_transferCancelled || g_uploadHadError) break;

            Protocol::FileHeaderPayload header = { 0 };
            header.fileSize = item.size;
            header.expectedCrc32 = item.crc;
            header.totalChunks = (item.size == 0) ? 0 : static_cast<uint32_t>((item.size + Protocol::FILE_CHUNK_SIZE - 1) / Protocol::FILE_CHUNK_SIZE);
            header.isDirectory = item.isDir ? 1 : 0;
            strncpy_s(header.relativePath, item.relPath.c_str(), sizeof(header.relativePath) - 1);

            if (!g_client->SendPacket(Protocol::MSG_FILE_INFO, (const char*)&header, sizeof(header))) {
                sendFailed = true;
                break;
            }

            if (item.isDir) continue;

            std::ifstream fileStream(item.fullPathW.c_str(), std::ios::binary);
            if (!fileStream.is_open()) continue;

            std::vector<char> chunkBuf(Protocol::FILE_CHUNK_SIZE + sizeof(Protocol::FileChunkHeader));
            Protocol::FileChunkHeader* chkHdr = (Protocol::FileChunkHeader*)chunkBuf.data();
            char* dataPtr = chunkBuf.data() + sizeof(Protocol::FileChunkHeader);

            uint32_t chunkIdx = 0;
            uint32_t runningCrc = 0;

            while (fileStream.good() && !g_transferCancelled && !g_uploadHadError) {
                fileStream.read(dataPtr, Protocol::FILE_CHUNK_SIZE);
                std::streamsize bytesRead = fileStream.gcount();
                if (bytesRead > 0) {
                    chkHdr->chunkIndex = chunkIdx++;
                    chkHdr->dataLength = static_cast<uint32_t>(bytesRead);
                    runningCrc = CRC32::Update(runningCrc, dataPtr, static_cast<size_t>(bytesRead));

                    int pktLen = (int)(sizeof(Protocol::FileChunkHeader) + bytesRead);
                    if (!g_client->SendPacket(Protocol::MSG_FILE_CHUNK, chunkBuf.data(), pktLen)) {
                        sendFailed = true;
                        break;
                    }

                    EnterCriticalSection(&g_fileCs);
                    g_downloadedBytes += static_cast<uint64_t>(bytesRead);
                    g_batchTransferredBytes += static_cast<uint64_t>(bytesRead);
                    LeaveCriticalSection(&g_fileCs);

                    if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_CHUNK_DL, 0, 0);
                }
            }
            fileStream.close();

            if (sendFailed) break;

            if (g_transferCancelled) {
                Protocol::FileEndPayload endP = { fileIdx, runningCrc, Protocol::FILE_STATUS_CANCEL };
                g_client->SendPacket(Protocol::MSG_FILE_END, (const char*)&endP, sizeof(endP));
                break;
            }

            Protocol::FileEndPayload endP = { fileIdx, runningCrc, Protocol::FILE_STATUS_SUCCESS };
            if (!g_client->SendPacket(Protocol::MSG_FILE_END, (const char*)&endP, sizeof(endP))) {
                sendFailed = true;
                break;
            }
            fileIdx++;
        }

        if (sendFailed) {
            if (!g_transferCancelled) {
                ReportTransferError("Mất kết nối trong lúc tải thư mục lên!");
            }
            return;
        }

        if (!g_transferCancelled) {
            g_client->SendPacket(Protocol::MSG_FILE_BATCH_END, nullptr, 0);
        }

        WaitForRemoteRefreshAck(remoteDir);
        g_transferActive = false;
        if (!g_transferCancelled && !g_uploadHadError && g_hFileWnd) {
            PostMessageW(g_hFileWnd, WM_FILE_END_DL, (WPARAM)1, (LPARAM)1);
        }
    }

    LRESULT CALLBACK FileWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        float scale = GetDpiScale(hwnd);

        switch (msg) {

            case WM_CREATE: {
                g_hFileWnd = hwnd;

                g_hBtnRoot = CreateWindowExW(0, L"BUTTON", L"Ổ đĩa",
                    WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_FILE_ROOT, GetModuleHandle(NULL), NULL);

                g_hBtnUp = CreateWindowExW(0, L"BUTTON", L"Lên cấp",
                    WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_FILE_UP, GetModuleHandle(NULL), NULL);

                g_hBtnRefresh = CreateWindowExW(0, L"BUTTON", L"Làm mới",
                    WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_FILE_REFRESH, GetModuleHandle(NULL), NULL);

                g_hBtnDownload = CreateWindowExW(0, L"BUTTON", L"Tải về",
                    WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_FILE_DOWNLOAD, GetModuleHandle(NULL), NULL);

                g_hBtnUploadFile = CreateWindowExW(0, L"BUTTON", L"Tải lên Tệp",
                    WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_FILE_UPLOAD_FILE, GetModuleHandle(NULL), NULL);

                g_hBtnUploadDir = CreateWindowExW(0, L"BUTTON", L"Tải lên Thư mục",
                    WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_FILE_UPLOAD_DIR, GetModuleHandle(NULL), NULL);

                g_hBtnCancel = CreateWindowExW(0, L"BUTTON", L"Hủy tải",
                    WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_FILE_CANCEL, GetModuleHandle(NULL), NULL);

                g_hFileList = CreateWindowExW(0, L"SysListView32", L"",
                    WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_FILE_LIST, GetModuleHandle(NULL), NULL);

                SendMessageW(g_hFileList, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                    LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);

                g_hImageList = ImageList_Create(1, (int)std::round(32.0f * scale), ILC_COLOR32, 1, 1);
                ListView_SetImageList(g_hFileList, g_hImageList, LVSIL_SMALL);

                g_hHeader = ListView_GetHeader(g_hFileList);
                if (g_hHeader) {
                    SetWindowLongPtrW(g_hHeader, GWL_STYLE, (GetWindowLongPtrW(g_hHeader, GWL_STYLE) & ~(HDS_BUTTONS | WS_BORDER)) | HDS_FLAT);
                    g_oldHeaderProc = (WNDPROC)SetWindowLongPtrW(g_hHeader, GWLP_WNDPROC, (LONG_PTR)HeaderSubclassProc);
                }

                LVCOLUMNW lvc = { LVCF_FMT | LVCF_WIDTH | LVCF_TEXT | LVCF_SUBITEM, LVCFMT_LEFT, (int)(340 * scale), (LPWSTR)L"", 0, 0 };
                SendMessageW(g_hFileList, LVM_INSERTCOLUMNW, 0, (LPARAM)&lvc);
                lvc.cx = (int)(120 * scale); lvc.pszText = (LPWSTR)L"Phân loại"; SendMessageW(g_hFileList, LVM_INSERTCOLUMNW, 1, (LPARAM)&lvc);
                lvc.cx = (int)(130 * scale); lvc.fmt = LVCFMT_RIGHT; lvc.pszText = (LPWSTR)L"Kích thước"; SendMessageW(g_hFileList, LVM_INSERTCOLUMNW, 2, (LPARAM)&lvc);

                g_showProgress = false;
                g_progressPct = 0;
                g_progressRc = {};

                g_idleStatusText = L"Sẵn sàng  •  Hỗ trợ tải tệp & cây thư mục hoàn chỉnh với kiểm tra toàn vẹn CRC32";

                g_hStatusLabel = CreateWindowExW(0, L"STATIC", g_idleStatusText.c_str(),
                    WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE | SS_PATHELLIPSIS,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_FILE_STATUS, GetModuleHandle(NULL), NULL);

                g_hFontNormal = CreateFontW((int)(-12.5f * scale), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
                g_hFontBtn = CreateFontW((int)(-12.0f * scale), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
                SendMessageW(g_hFileList, WM_SETFONT, (WPARAM)g_hFontNormal, TRUE);
                SendMessageW(g_hStatusLabel, WM_SETFONT, (WPARAM)g_hFontNormal, TRUE);

                g_curPath = "";
                RefreshAddressHeader();
                return 0;
            }

            case WM_ERASEBKGND:
                return 1;

            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);
                RECT r;
                GetClientRect(hwnd, &r);
                if (!g_hBgBrush) g_hBgBrush = CreateSolidBrush(RGB(241, 245, 249));
                FillRect(hdc, &r, g_hBgBrush);

                if (g_navSepX > 0) {
                    int navY = (int)std::round(16.0f * scale);
                    int btnH = (int)std::round(32.0f * scale);
                    int sepInset = (int)std::round(6.0f * scale);
                    Gdiplus::Graphics gSep(hdc);
                    Gdiplus::Pen sepPen(Gdiplus::Color(255, 203, 213, 225), 1.0f);
                    gSep.DrawLine(&sepPen, (float)g_navSepX, (float)(navY + sepInset), (float)g_navSepX, (float)(navY + btnH - sepInset));
                }

                if (g_listBoxRc.right > g_listBoxRc.left && g_listBoxRc.bottom > g_listBoxRc.top) {
                    static HBRUSH hListBorderBrush = CreateSolidBrush(RGB(203, 213, 225));
                    FrameRect(hdc, &g_listBoxRc, hListBorderBrush);
                }

                if (g_showProgress && g_progressRc.right > g_progressRc.left && g_progressRc.bottom > g_progressRc.top) {
                    Gdiplus::Graphics gProg(hdc);
                    gProg.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                    float px = (float)g_progressRc.left;
                    float py = (float)g_progressRc.top;
                    float pw = (float)(g_progressRc.right - g_progressRc.left);
                    float ph = (float)(g_progressRc.bottom - g_progressRc.top);
                    Gdiplus::GraphicsPath trackPath;
                    AddRoundRectPath(trackPath, Gdiplus::RectF(px, py, pw, ph), ph / 2.0f);
                    Gdiplus::SolidBrush trackBrush(Gdiplus::Color(255, 226, 232, 240));
                    gProg.FillPath(&trackBrush, &trackPath);
                    if (g_progressPct > 0) {
                        float fw = pw * (float)g_progressPct / 100.0f;
                        if (fw < ph) fw = ph;
                        if (fw > pw) fw = pw;
                        Gdiplus::GraphicsPath fillPath;
                        AddRoundRectPath(fillPath, Gdiplus::RectF(px, py, fw, ph), ph / 2.0f);
                        Gdiplus::SolidBrush fillBrush(Gdiplus::Color(255, 37, 99, 235));
                        gProg.FillPath(&fillBrush, &fillPath);
                    }
                }

                EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_CTLCOLORSTATIC: {
                HDC hdcStatic = (HDC)wp;
                SetTextColor(hdcStatic, RGB(100, 116, 139));
                SetBkMode(hdcStatic, TRANSPARENT);
                if (!g_hBgBrush) g_hBgBrush = CreateSolidBrush(RGB(241, 245, 249));
                return (LRESULT)g_hBgBrush;
            }

            case WM_CTLCOLOREDIT: {
                HDC hdcEdit = (HDC)wp;
                SetTextColor(hdcEdit, RGB(30, 41, 59));
                SetBkColor(hdcEdit, RGB(255, 255, 255));
                static HBRUSH hWhiteBrush = CreateSolidBrush(RGB(255, 255, 255));
                return (LRESULT)hWhiteBrush;
            }

            case WM_SETCURSOR: {
                HWND hCursorWnd = (HWND)wp;
                if (hCursorWnd == g_hBtnRoot || hCursorWnd == g_hBtnUp || hCursorWnd == g_hBtnRefresh ||
                    hCursorWnd == g_hBtnDownload || hCursorWnd == g_hBtnUploadFile ||
                    hCursorWnd == g_hBtnUploadDir || hCursorWnd == g_hBtnCancel) {
                    if (g_hHoveredBtn != hCursorWnd) {
                        if (g_hHoveredBtn) InvalidateRect(g_hHoveredBtn, NULL, FALSE);
                        g_hHoveredBtn = hCursorWnd;
                        InvalidateRect(g_hHoveredBtn, NULL, FALSE);
                    }
                    TRACKMOUSEEVENT tme = { sizeof(TRACKMOUSEEVENT), TME_LEAVE, hwnd, 0 };
                    TrackMouseEvent(&tme);
                    SetCursor(LoadCursorW(NULL, IDC_HAND));
                    return TRUE;
                } else if (g_hHoveredBtn) {
                    HWND old = g_hHoveredBtn;
                    g_hHoveredBtn = NULL;
                    InvalidateRect(old, NULL, FALSE);
                }
                break;
            }

            case WM_MOUSELEAVE: {
                if (g_hHoveredBtn) {
                    HWND old = g_hHoveredBtn;
                    g_hHoveredBtn = NULL;
                    InvalidateRect(old, NULL, FALSE);
                }
                return 0;
            }

            case WM_DRAWITEM: {
                LPDRAWITEMSTRUCT pDIS = (LPDRAWITEMSTRUCT)lp;
                if (!pDIS) break;

                bool isHover = (pDIS->hwndItem == g_hHoveredBtn);
                bool isPressed = (pDIS->itemState & ODS_SELECTED) != 0;
                Gdiplus::Graphics g(pDIS->hDC);
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

                Gdiplus::RectF outer((float)pDIS->rcItem.left, (float)pDIS->rcItem.top, (float)(pDIS->rcItem.right - pDIS->rcItem.left), (float)(pDIS->rcItem.bottom - pDIS->rcItem.top));
                Gdiplus::SolidBrush clearBrush(Gdiplus::Color(255, 241, 245, 249));
                g.FillRectangle(&clearBrush, outer);

                Gdiplus::RectF btnRect(outer.X + 0.5f, outer.Y + 0.5f, outer.Width - 1.5f, outer.Height - 1.5f);
                Gdiplus::GraphicsPath path;
                AddRoundRectPath(path, btnRect, 7.0f * scale);

                wchar_t text[64] = {0};
                GetWindowTextW(pDIS->hwndItem, text, 63);

                Gdiplus::FontFamily ff(L"Segoe UI");
                Gdiplus::Font font(&ff, 12.0f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);

                if (pDIS->CtlID == IDC_FILE_DOWNLOAD) {
                    Gdiplus::Color fill = isPressed ? Gdiplus::Color(255, 29, 78, 216) : (isHover ? Gdiplus::Color(255, 37, 99, 235) : Gdiplus::Color(255, 59, 130, 246));
                    Gdiplus::SolidBrush fillBrush(fill);
                    g.FillPath(&fillBrush, &path);
                    Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 255, 255, 255));
                    UiIcons::DrawButtonContent(g, UiIcons::ICON_DOWNLOAD_WHITE, text, font, btnRect, textBrush, 15.0f * scale, 6.0f * scale);
                } else if (pDIS->CtlID == IDC_FILE_UPLOAD_FILE) {
                    Gdiplus::Color fill = isPressed ? Gdiplus::Color(255, 4, 120, 87) : (isHover ? Gdiplus::Color(255, 5, 150, 105) : Gdiplus::Color(255, 16, 185, 129));
                    Gdiplus::SolidBrush fillBrush(fill);
                    g.FillPath(&fillBrush, &path);
                    Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 255, 255, 255));
                    UiIcons::DrawButtonContent(g, UiIcons::ICON_UPLOAD_WHITE, text, font, btnRect, textBrush, 15.0f * scale, 6.0f * scale);
                } else if (pDIS->CtlID == IDC_FILE_UPLOAD_DIR) {
                    Gdiplus::Color fill = isPressed ? Gdiplus::Color(255, 67, 56, 202) : (isHover ? Gdiplus::Color(255, 79, 70, 229) : Gdiplus::Color(255, 99, 102, 241));
                    Gdiplus::SolidBrush fillBrush(fill);
                    g.FillPath(&fillBrush, &path);
                    Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 255, 255, 255));
                    UiIcons::DrawButtonContent(g, UiIcons::ICON_UPLOAD_DIR_WHITE, text, font, btnRect, textBrush, 15.0f * scale, 6.0f * scale);
                } else if (pDIS->CtlID == IDC_FILE_CANCEL) {
                    Gdiplus::Color fill = isPressed ? Gdiplus::Color(255, 185, 28, 28) : (isHover ? Gdiplus::Color(255, 220, 38, 38) : Gdiplus::Color(255, 239, 68, 68));
                    Gdiplus::SolidBrush fillBrush(fill);
                    g.FillPath(&fillBrush, &path);
                    Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 255, 255, 255));
                    UiIcons::DrawButtonContent(g, UiIcons::ICON_CLOSE_WHITE, text, font, btnRect, textBrush, 14.0f * scale, 6.0f * scale);
                } else {
                    Gdiplus::Color fill = isPressed ? Gdiplus::Color(255, 226, 232, 240) : (isHover ? Gdiplus::Color(255, 248, 250, 252) : Gdiplus::Color(255, 255, 255, 255));
                    Gdiplus::SolidBrush fillBrush(fill);
                    g.FillPath(&fillBrush, &path);

                    Gdiplus::Pen borderPen(isHover ? Gdiplus::Color(255, 148, 163, 184) : Gdiplus::Color(255, 203, 213, 225), 1.0f);
                    g.DrawPath(&borderPen, &path);

                    Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 51, 65, 85));
                    UiIcons::IconId navIcon = UiIcons::ICON_REFRESH_BLUE;
                    if (pDIS->CtlID == IDC_FILE_ROOT) navIcon = UiIcons::ICON_DISK;
                    else if (pDIS->CtlID == IDC_FILE_UP) navIcon = UiIcons::ICON_ARROW_UP;
                    UiIcons::DrawButtonContent(g, navIcon, text, font, btnRect, textBrush, 15.0f * scale, 6.0f * scale);
                }
                return TRUE;
            }

            case WM_GETMINMAXINFO: {
                MINMAXINFO* pMMI = (MINMAXINFO*)lp;
                float s = GetDpiScale(hwnd);
                pMMI->ptMinTrackSize.x = (LONG)std::round(892.0f * s);
                pMMI->ptMinTrackSize.y = (LONG)std::round(560.0f * s);
                return 0;
            }

            case WM_SIZE: {
                int w = LOWORD(lp);
                int h = HIWORD(lp);
                int pad = (int)std::round(16.0f * scale);
                int gap = (int)std::round(8.0f * scale);
                int btnH = (int)std::round(32.0f * scale);

                int navY = pad;
                int btnRootW = (int)std::round(86.0f * scale);
                int btnUpW = (int)std::round(98.0f * scale);
                int btnRefW = (int)std::round(104.0f * scale);
                int sepGap = (int)std::round(16.0f * scale);
                int btnDlW = (int)std::round(100.0f * scale);
                int btnUpFileW = (int)std::round(126.0f * scale);
                int btnUpDirW = (int)std::round(152.0f * scale);
                int btnCancelW = (int)std::round(96.0f * scale);

                int curX = pad;
                MoveWindow(g_hBtnRoot, curX, navY, btnRootW, btnH, TRUE);
                curX += btnRootW + gap;
                MoveWindow(g_hBtnUp, curX, navY, btnUpW, btnH, TRUE);
                curX += btnUpW + gap;
                MoveWindow(g_hBtnRefresh, curX, navY, btnRefW, btnH, TRUE);
                curX += btnRefW;

                g_navSepX = curX + sepGap / 2;
                curX += sepGap;

                MoveWindow(g_hBtnDownload, curX, navY, btnDlW, btnH, TRUE);
                curX += btnDlW + gap;
                MoveWindow(g_hBtnUploadFile, curX, navY, btnUpFileW, btnH, TRUE);
                curX += btnUpFileW + gap;
                MoveWindow(g_hBtnUploadDir, curX, navY, btnUpDirW, btnH, TRUE);
                MoveWindow(g_hBtnCancel, w - pad - btnCancelW, navY, btnCancelW, btnH, TRUE);

                int statusH = (int)std::round(24.0f * scale);
                int statusY = h - pad - statusH;
                MoveWindow(g_hStatusLabel, pad, statusY, w - pad * 2, statusH, TRUE);

                int listBottom = statusY - gap;
                if (g_showProgress) {
                    int progressH = (int)std::round(6.0f * scale);
                    int progressGap = (int)std::round(6.0f * scale);
                    int progressY = statusY - progressGap - progressH;
                    g_progressRc = { pad, progressY, w - pad, progressY + progressH };
                    listBottom = progressY - gap;
                } else {
                    g_progressRc = {};
                }

                int listY = navY + btnH + (int)std::round(10.0f * scale);
                int listH = listBottom - listY;
                if (listH < 60) listH = 60;
                int listW = w - pad * 2;
                if (listW < 100) listW = 100;
                g_listBoxRc = { pad - 1, listY - 1, pad + listW + 1, listY + listH + 1 };
                MoveWindow(g_hFileList, pad, listY, listW, listH, TRUE);

                int colTypeW = (int)std::round(124.0f * scale);
                int colSizeW = (int)std::round(130.0f * scale);
                int scrollW = GetSystemMetrics(SM_CXVSCROLL) + 4;
                int colNameW = listW - colTypeW - colSizeW - scrollW;
                if (colNameW < (int)(200.0f * scale)) colNameW = (int)(200.0f * scale);

                ListView_SetColumnWidth(g_hFileList, 0, colNameW);
                ListView_SetColumnWidth(g_hFileList, 1, colTypeW);
                ListView_SetColumnWidth(g_hFileList, 2, colSizeW);
                RefreshAddressHeader();

                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }

            case WM_FILE_DRIVE_LIST: {
                if (!g_hFileList) return 0;
                EnterCriticalSection(&g_fileCs);
                std::string content = g_pendingDriveContent;
                LeaveCriticalSection(&g_fileCs);

                SendMessageW(g_hFileList, LVM_DELETEALLITEMS, 0, 0);
                std::stringstream ss(content);
                std::string line;
                int idx = 0;
                while (std::getline(ss, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (!line.empty()) {
                        InsertFileRow(idx++, Utils::Utf8ToWide(line), L"[Ổ ĐĨA]", L"--");
                    }
                }
                RefreshAddressHeader();
                SetWindowTextW(hwnd, L"LanRemote - Trình duyệt tệp (Danh sách ổ đĩa)");
                SetStatusText(hwnd, L"✓ Đã tải danh sách ổ đĩa máy từ xa  •  Nhấp đúp để mở ổ đĩa", true);
                return 0;
            }

            case WM_FILE_DIR_LIST: {
                if (!g_hFileList) return 0;
                EnterCriticalSection(&g_fileCs);
                std::string content = g_pendingDirContent;
                LeaveCriticalSection(&g_fileCs);

                if (content.rfind("ERROR:", 0) == 0) {
                    g_curPath = g_prevPath;
                    RefreshAddressHeader();
                    SetWindowTextW(hwnd, (L"LanRemote - Trình duyệt tệp (" + (g_curPath.empty() ? std::wstring(L"Danh sách ổ đĩa") : Utils::Utf8ToWide(g_curPath)) + L")").c_str());
                    MessageBoxW(hwnd, Utils::Utf8ToWide(content).c_str(), L"Lỗi truy cập thư mục", MB_OK | MB_ICONWARNING);
                    return 0;
                }

                SendMessageW(g_hFileList, LVM_DELETEALLITEMS, 0, 0);
                int idx = 0;

                InsertFileRow(idx++, L"..", L"[QUAY LẠI]", L"--");

                std::stringstream ss(content);
                std::string line;
                int fileCount = 0, dirCount = 0;

                while (std::getline(ss, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();

                    if (line.rfind("[DIR] ", 0) == 0) {
                        std::string folderName = line.substr(6);
                        InsertFileRow(idx++, Utils::Utf8ToWide(folderName), L"[THƯ MỤC]", L"--");
                        dirCount++;
                    }

                    else if (line.rfind("[FILE] ", 0) == 0) {
                        std::string rest = line.substr(7);
                        size_t barPos = rest.rfind(" | ");
                        if (barPos != std::string::npos) {
                            std::string fileName = rest.substr(0, barPos);
                            std::string sizeStr = rest.substr(barPos + 3);
                            uint64_t byteVal = 0;
                            try {
                                byteVal = std::stoull(sizeStr);
                            } catch (...) {}
                            std::wstring formattedSize = (byteVal > 0) ? FormatBytes(byteVal) : Utils::Utf8ToWide(sizeStr);
                            InsertFileRow(idx++, Utils::Utf8ToWide(fileName), L"[TẬP TIN]", formattedSize);
                            fileCount++;
                        }
                    }
                }

                RefreshAddressHeader();
                SetWindowTextW(hwnd, (L"LanRemote - Trình duyệt tệp (" + Utils::Utf8ToWide(g_curPath) + L")").c_str());

                std::wstring statusStr = L"✓ Thư mục: " + std::to_wstring(dirCount) + L"  •  Tệp tin: " + std::to_wstring(fileCount) + L"  •  Sẵn sàng truyền tải";
                SetStatusText(hwnd, statusStr, true);
                return 0;
            }

            case WM_FILE_BATCH_START_MSG: {
                EnterCriticalSection(&g_fileCs);
                std::string rootName = g_batchRootName;
                uint32_t totalFiles = g_batchTotalFiles;
                uint64_t totalBytes = g_batchTotalBytes;
                LeaveCriticalSection(&g_fileCs);

                SetProgressState(hwnd, true, 0);

                std::wstring statusStr = L"● Bắt đầu truyền batch: " + Utils::Utf8ToWide(rootName) +
                                         L" (" + std::to_wstring(totalFiles) + L" tệp, " + FormatBytes(totalBytes) + L")";
                SetStatusText(hwnd, statusStr);
                return 0;
            }

            case WM_FILE_START_DL: {
                EnterCriticalSection(&g_fileCs);
                std::string dlName = g_downloadingFile;
                uint64_t total = g_totalFileSize;
                LeaveCriticalSection(&g_fileCs);

                SetProgressState(hwnd, true, 0);

                std::wstring statusStr = L"● Đang truyền: " + Utils::Utf8ToWide(dlName) + L" (0 / " + FormatBytes(total) + L" - 0%)";
                SetStatusText(hwnd, statusStr);
                return 0;
            }

            case WM_FILE_CHUNK_DL: {
                EnterCriticalSection(&g_fileCs);
                std::string dlName = g_downloadingFile;
                uint64_t dl = g_downloadedBytes;
                uint64_t total = g_totalFileSize;
                uint64_t startMs = g_transferStartTimeMs;
                LeaveCriticalSection(&g_fileCs);

                int percent = total > 0 ? (int)((dl * 100) / total) : 0;
                if (percent > 100) percent = 100;
                SetProgressState(hwnd, true, percent);

                uint64_t elapsed = GetTickCount64() - startMs;
                double speed = (elapsed > 0) ? ((double)dl / (double)elapsed * 1000.0) : 0.0;

                std::wstring statusStr = L"● Đang truyền: " + Utils::Utf8ToWide(dlName) + L" (" + FormatBytes(dl) +
                                         L" / " + FormatBytes(total) + L" - " + std::to_wstring(percent) + L"%) • " +
                                         FormatSpeed(speed) + L" • Đang tính CRC32...";
                SetStatusText(hwnd, statusStr);
                return 0;
            }

            case WM_FILE_END_DL: {
                bool crcOk = (wp != 0);
                bool isUpload = (lp != 0);
                if (isUpload && g_uploadHadError.load()) return 0;

                EnterCriticalSection(&g_fileCs);
                std::string dlName = g_downloadingFile;
                uint64_t total = g_totalFileSize;
                std::string savedPath = g_lastSavedPath;
                std::string uploadDest = g_lastUploadDest;
                LeaveCriticalSection(&g_fileCs);

                SetProgressState(hwnd, false, 0);

                std::wstring nameW = Utils::Utf8ToWide(dlName);
                std::wstring statusStr;
                if (crcOk && !isUpload) {
                    std::wstring savedW = Utils::Utf8ToWide(savedPath);
                    statusStr = L"✓ Đã tải xong và lưu thành công: " + savedW;
                    SetStatusText(hwnd, statusStr);
                    std::wstring popupMsg = L"Đã tải xong và lưu thành công!\n\nTệp: " + nameW + L" (" + FormatBytes(total) + L")\nVị trí lưu: " + savedW;
                    MessageBoxW(hwnd, popupMsg.c_str(), L"Tải về thành công", MB_OK | MB_ICONINFORMATION);
                } else if (crcOk && isUpload) {
                    std::wstring destW = Utils::Utf8ToWide(uploadDest);
                    statusStr = L"✓ Đã tải lên và lưu thành công: " + nameW + L" → " + destW;
                    SetStatusText(hwnd, statusStr);
                    std::wstring popupMsg = L"Đã tải lên và lưu thành công!\n\nMục: " + nameW + L" (" + FormatBytes(total) + L")\nThư mục đích: " + destW;
                    MessageBoxW(hwnd, popupMsg.c_str(), L"Tải lên thành công", MB_OK | MB_ICONINFORMATION);
                } else {
                    statusStr = L"✖ Lỗi toàn vẹn dữ liệu: " + nameW + L" có mã CRC32 không khớp! Tệp tạm thời đã bị xóa an toàn.";
                    SetStatusText(hwnd, statusStr);
                    MessageBoxW(hwnd, statusStr.c_str(), L"Lỗi truyền tải", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            case WM_FILE_BATCH_END_MSG: {
                EnterCriticalSection(&g_fileCs);
                std::string rootName = g_batchRootName;
                std::string baseDir = g_downloadBaseDir.empty() ? GetDefaultDownloadsDir() : g_downloadBaseDir;
                LeaveCriticalSection(&g_fileCs);

                SetProgressState(hwnd, false, 0);
                std::wstring rootW = Utils::Utf8ToWide(rootName);
                std::wstring savedW = Utils::Utf8ToWide(baseDir);
                if (!rootW.empty()) {
                    savedW = (std::filesystem::path(savedW) / std::filesystem::path(rootW)).wstring();
                }
                std::wstring statusStr = L"✓ Đã tải xong thư mục '" + rootW + L"' và lưu thành công tại: " + savedW;
                SetStatusText(hwnd, statusStr);
                std::wstring popupMsg = L"Đã tải xong và lưu thành công!\n\nThư mục: " + rootW + L"\nVị trí lưu: " + savedW;
                MessageBoxW(hwnd, popupMsg.c_str(), L"Tải về thành công", MB_OK | MB_ICONINFORMATION);
                return 0;
            }

            case WM_FILE_CANCEL_MSG: {
                SetProgressState(hwnd, false, 0);
                std::wstring statusStr = L"✖ Thao tác truyền tải đã được hủy an toàn. Tệp tạm thời (.part) đã bị dọn dẹp sạch sẽ.";
                SetStatusText(hwnd, statusStr, false, 10000);
                return 0;
            }

            case WM_FILE_ERROR_MSG: {
                EnterCriticalSection(&g_fileCs);
                std::string errMsg = g_lastErrorMessage;
                LeaveCriticalSection(&g_fileCs);

                SetProgressState(hwnd, false, 0);
                std::wstring statusStr = L"✖ Lỗi truyền tải: " + Utils::Utf8ToWide(errMsg);
                SetStatusText(hwnd, statusStr);
                MessageBoxW(hwnd, statusStr.c_str(), L"Lỗi truyền tải", MB_OK | MB_ICONERROR);
                return 0;
            }

            case WM_FILE_DISCONNECTED_MSG: {
                SetProgressState(hwnd, false, 0);
                std::wstring statusStr = L"⚠ Truyền tệp bị gián đoạn do mất kết nối, tệp tạm (.part) đã được dọn dẹp. Vui lòng thực hiện lại.";
                SetStatusText(hwnd, statusStr, false, 0);
                return 0;
            }

            case WM_TIMER: {
                if (wp == TIMER_STATUS_RESET_ID) {
                    KillTimer(hwnd, TIMER_STATUS_RESET_ID);
                    if (g_hStatusLabel) SetWindowTextW(g_hStatusLabel, g_idleStatusText.c_str());
                    return 0;
                }
                break;
            }

            case WM_COMMAND: {
                int id = LOWORD(wp);
                int code = HIWORD(wp);

                if (code == BN_CLICKED) {
                    if (id == IDC_FILE_ROOT) {
                        NavigateRoot(hwnd);
                        return 0;
                    }
                    if (id == IDC_FILE_UP) {
                        NavigateUp(hwnd);
                        return 0;
                    }
                    if (id == IDC_FILE_REFRESH) {
                        RefreshCurrent(hwnd);
                        return 0;
                    }
                    if (id == IDC_FILE_DOWNLOAD) {
                        TriggerDownloadSelected(hwnd);
                        return 0;
                    }
                    if (id == IDC_FILE_UPLOAD_FILE) {
                        if (g_transferActive.load()) {
                            MessageBoxW(hwnd, L"Đang có một tiến trình truyền tải khác đang chạy. Vui lòng đợi hoặc bấm 'Hủy tải'.", L"Thông báo", MB_OK | MB_ICONINFORMATION);
                            return 0;
                        }
                        std::wstring localFile = PickFile(hwnd);
                        if (!localFile.empty()) {
                            if (g_uploadThread.joinable()) g_uploadThread.join();
                            std::string targetDir = g_curPath;
                            g_uploadThread = std::thread([localFile, targetDir]() {
                                UploadSingleFile(localFile, targetDir);
                            });
                        }
                        return 0;
                    }
                    if (id == IDC_FILE_UPLOAD_DIR) {
                        if (g_transferActive.load()) {
                            MessageBoxW(hwnd, L"Đang có một tiến trình truyền tải khác đang chạy. Vui lòng đợi hoặc bấm 'Hủy tải'.", L"Thông báo", MB_OK | MB_ICONINFORMATION);
                            return 0;
                        }
                        std::wstring localFolder = PickFolder(hwnd);
                        if (!localFolder.empty()) {
                            if (g_uploadThread.joinable()) g_uploadThread.join();
                            std::string targetDir = g_curPath;
                            g_uploadThread = std::thread([localFolder, targetDir]() {
                                UploadFolder(localFolder, targetDir);
                            });
                        }
                        return 0;
                    }
                    if (id == IDC_FILE_CANCEL) {
                        FileExplorerWindow::CancelCurrentTransfer();
                        return 0;
                    }
                }
                break;
            }

            case WM_NOTIFY: {
                LPNMHDR nmh = (LPNMHDR)lp;
                if (nmh->idFrom == IDC_FILE_LIST) {
                    if (nmh->code == NM_DBLCLK && g_client) {
                        TriggerActionOnSelected(hwnd);
                        return 0;
                    }
                    if (nmh->code == NM_CUSTOMDRAW) {
                        LPNMLVCUSTOMDRAW pLVCD = (LPNMLVCUSTOMDRAW)lp;
                        if (pLVCD->nmcd.dwDrawStage == CDDS_PREPAINT) {
                            return CDRF_NOTIFYITEMDRAW;
                        }
                        if (pLVCD->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                            int itemIdx = (int)pLVCD->nmcd.dwItemSpec;
                            bool isSel = (ListView_GetItemState(g_hFileList, itemIdx, LVIS_SELECTED) & LVIS_SELECTED) != 0;
                            RECT rcItem = {};
                            ListView_GetItemRect(g_hFileList, itemIdx, &rcItem, LVIR_BOUNDS);
                            Gdiplus::Graphics g(pLVCD->nmcd.hdc);
                            Gdiplus::Color bg = isSel ? Gdiplus::Color(255, 239, 246, 255)
                                                      : ((itemIdx % 2 == 1) ? Gdiplus::Color(255, 248, 250, 252) : Gdiplus::Color(255, 255, 255, 255));
                            Gdiplus::SolidBrush bgBrush(bg);
                            g.FillRectangle(&bgBrush, (INT)rcItem.left, (INT)rcItem.top, (INT)(rcItem.right - rcItem.left), (INT)(rcItem.bottom - rcItem.top));
                            return CDRF_NOTIFYSUBITEMDRAW;
                        }
                        if (pLVCD->nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
                            int itemIdx = (int)pLVCD->nmcd.dwItemSpec;
                            int subItem = pLVCD->iSubItem;
                            bool isSel = (ListView_GetItemState(g_hFileList, itemIdx, LVIS_SELECTED) & LVIS_SELECTED) != 0;

                            RECT subRect = {};
                            ListView_GetSubItemRect(g_hFileList, itemIdx, subItem, LVIR_BOUNDS, &subRect);

                            wchar_t cellBuf[260] = {0};
                            ListView_GetItemText(g_hFileList, itemIdx, subItem, cellBuf, 259);

                            Gdiplus::Graphics g(pLVCD->nmcd.hdc);
                            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                            g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

                            Gdiplus::FontFamily ff(L"Segoe UI");
                            Gdiplus::Font font(&ff, 12.5f * scale, (subItem == 0 && isSel) ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                            Gdiplus::SolidBrush textBrush(isSel ? Gdiplus::Color(255, 29, 78, 216)
                                                                : (subItem == 0 ? Gdiplus::Color(255, 15, 23, 42) : Gdiplus::Color(255, 71, 85, 105)));

                            Gdiplus::StringFormat sf;
                            sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                            sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
                            sf.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);

                            if (subItem == 0) {
                                wchar_t typeBuf[64] = {0};
                                ListView_GetItemText(g_hFileList, itemIdx, 1, typeBuf, 63);
                                UiIcons::IconId rowIcon = UiIcons::ICON_FILE_DOC;
                                if (wcscmp(typeBuf, L"[Ổ ĐĨA]") == 0) rowIcon = UiIcons::ICON_DISK;
                                else if (wcscmp(typeBuf, L"[QUAY LẠI]") == 0) rowIcon = UiIcons::ICON_ARROW_UP;
                                else if (wcscmp(typeBuf, L"[THƯ MỤC]") == 0) rowIcon = UiIcons::ICON_FOLDER;

                                float rowH = (float)(subRect.bottom - subRect.top);
                                float iconSz = 16.0f * scale;
                                float iconY = (float)subRect.top + (rowH - iconSz) / 2.0f;
                                UiIcons::Draw(g, rowIcon, (float)subRect.left + 10.0f * scale, iconY, iconSz, iconSz);

                                sf.SetAlignment(Gdiplus::StringAlignmentNear);
                                Gdiplus::RectF textRect((float)subRect.left + 34.0f * scale, (float)subRect.top,
                                                        (float)(subRect.right - subRect.left) - 40.0f * scale, rowH);
                                g.DrawString(cellBuf, -1, &font, textRect, &sf, &textBrush);
                            } else {
                                sf.SetAlignment(subItem == 2 ? Gdiplus::StringAlignmentFar : Gdiplus::StringAlignmentNear);
                                Gdiplus::RectF textRect((float)subRect.left + 10.0f * scale, (float)subRect.top,
                                                        (float)(subRect.right - subRect.left) - 20.0f * scale, (float)(subRect.bottom - subRect.top));
                                g.DrawString(cellBuf, -1, &font, textRect, &sf, &textBrush);
                            }
                            return CDRF_SKIPDEFAULT;
                        }
                    }
                }
                break;
            }

            case WM_KEYDOWN: {
                if (wp == VK_F5) {
                    RefreshCurrent(hwnd);
                    return 0;
                }
                if (wp == VK_BACK) {
                    NavigateUp(hwnd);
                    return 0;
                }
                if (wp == VK_RETURN) {
                    TriggerActionOnSelected(hwnd);
                    return 0;
                }
                break;
            }

            case WM_CLOSE:
                KillTimer(hwnd, TIMER_STATUS_RESET_ID);
                g_transferCancelled = true;
                DestroyWindow(hwnd);
                g_hFileWnd = NULL;
                g_hFileList = NULL;
                g_hBtnRoot = NULL;
                g_hBtnUp = NULL;
                g_hBtnRefresh = NULL;
                g_hBtnDownload = NULL;
                g_hBtnUploadFile = NULL;
                g_hBtnUploadDir = NULL;
                g_hBtnCancel = NULL;
                g_hHeader = NULL;
                g_oldHeaderProc = NULL;
                g_showProgress = false;
                g_progressPct = 0;
                g_progressRc = {};
                g_hStatusLabel = NULL;
                if (g_uploadThread.joinable()) {
                    g_uploadThread.join();
                }
                if (g_csInit) {
                    EnterCriticalSection(&g_fileCs);
                    g_fileMgr.AbortAndCleanup();
                    g_pendingSavePath.clear();
                    LeaveCriticalSection(&g_fileCs);
                }
                g_transferActive = false;
                g_downloadInBatch = false;
                if (g_hImageList) {
                    ImageList_Destroy(g_hImageList);
                    g_hImageList = NULL;
                }
                if (g_hFontNormal) {
                    DeleteObject(g_hFontNormal);
                    g_hFontNormal = NULL;
                }
                if (g_hFontBtn) {
                    DeleteObject(g_hFontBtn);
                    g_hFontBtn = NULL;
                }
                return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

namespace FileExplorerWindow {

    void Show(HWND hParent, TcpClient* client) {
        if (!g_csInit) {
            InitializeCriticalSection(&g_fileCs);
            g_csInit = true;
        }
        g_client = client;
        if (!g_hFileWnd) {

            WNDCLASSEXW wc = {};
            wc.cbSize = sizeof(WNDCLASSEXW);
            wc.lpfnWndProc = FileWndProc;
            wc.hInstance = GetModuleHandleW(NULL);
            wc.lpszClassName = L"FileExpClass";
            if (!g_hBgBrush) g_hBgBrush = CreateSolidBrush(RGB(241, 245, 249));
            wc.hbrBackground = g_hBgBrush;
            wc.hCursor = LoadCursor(NULL, IDC_ARROW);
            wc.hIcon = LoadAppIcon(wc.hInstance, false);
            wc.hIconSm = LoadAppIcon(wc.hInstance, true);
            RegisterClassExW(&wc);

            float scale = 1.0f;
            HDC screenDc = GetDC(NULL);
            if (screenDc) {
                scale = (float)GetDeviceCaps(screenDc, LOGPIXELSY) / 96.0f;
                ReleaseDC(NULL, screenDc);
            }
            int winW = (int)std::round(916.0f * scale);
            int winH = (int)std::round(640.0f * scale);

            int scrW = GetSystemMetrics(SM_CXSCREEN);
            int scrH = GetSystemMetrics(SM_CYSCREEN);
            int winX = (scrW - winW) / 2 + (int)(30 * scale);
            int winY = (scrH - winH) / 2 + (int)(30 * scale);
            if (winX < 40) winX = 40;
            if (winY < 40) winY = 40;

            CreateWindowExW(WS_EX_TOPMOST, L"FileExpClass", L"LanRemote - Trình duyệt tệp (Danh sách ổ đĩa)",
                WS_OVERLAPPEDWINDOW | WS_VISIBLE, winX, winY, winW, winH, hParent, NULL, GetModuleHandle(NULL), NULL);

            if (g_client && g_hFileWnd) {
                g_client->SendPacket(Protocol::MSG_DRIVE_LIST_REQUEST, nullptr, 0);
            }
        } else {
            SetForegroundWindow(g_hFileWnd);
        }
    }

    void OnDriveListResponse(const std::string& content) {
        g_dirSyncSeq.fetch_add(1);
        if (!g_csInit || !g_hFileWnd) return;
        EnterCriticalSection(&g_fileCs);
        g_pendingDriveContent = content;
        LeaveCriticalSection(&g_fileCs);
        PostMessageW(g_hFileWnd, WM_FILE_DRIVE_LIST, 0, 0);
    }

    void OnDirResponse(const std::string& content) {
        g_dirSyncSeq.fetch_add(1);
        if (!g_csInit || !g_hFileWnd) return;
        EnterCriticalSection(&g_fileCs);
        g_pendingDirContent = content;
        LeaveCriticalSection(&g_fileCs);
        PostMessageW(g_hFileWnd, WM_FILE_DIR_LIST, 0, 0);
    }

    void OnFileInfo(const Protocol::FileInfoPayload& info) {
        if (!g_csInit) return;
        EnterCriticalSection(&g_fileCs);
        std::string safeFileName = PathSanitizer::SanitizeFileName(info.fileName);
        std::string safePath;
        if (!g_downloadInBatch.load() && !g_pendingSavePath.empty()) {
            safePath = g_pendingSavePath;
            g_pendingSavePath.clear();
        } else {
            std::string baseDir = g_downloadBaseDir.empty() ? GetDefaultDownloadsDir() : g_downloadBaseDir;
            if (!PathSanitizer::ResolveSafePath(baseDir, safeFileName, safePath)) {
                LeaveCriticalSection(&g_fileCs);
                ReportTransferError("Đường dẫn lưu tệp không hợp lệ: " + safeFileName);
                return;
            }
        }

        g_downloadingFile = safeFileName;
        g_totalFileSize = info.fileSize;
        g_downloadedBytes = 0;
        g_transferStartTimeMs = GetTickCount64();
        g_lastSavedPath = safePath;

        bool opened = g_fileMgr.OpenForWrite(safePath, info.fileSize, 0);
        LeaveCriticalSection(&g_fileCs);

        if (!opened) {
            ReportTransferError("Không thể tạo/ghi tệp: " + safePath + " (kiểm tra quyền ghi hoặc tệp đang mở)");
            return;
        }
        g_transferActive = true;
        if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_START_DL, 0, 0);
    }

    void OnFileHeader(const Protocol::FileHeaderPayload& header) {
        if (!g_csInit) return;
        EnterCriticalSection(&g_fileCs);
        std::string relPath = header.relativePath;

        std::string safePath;
        if (!header.isDirectory && !g_downloadInBatch.load() && !g_pendingSavePath.empty()) {
            safePath = g_pendingSavePath;
            g_pendingSavePath.clear();
        } else {
            std::string baseDir = g_downloadBaseDir.empty() ? GetDefaultDownloadsDir() : g_downloadBaseDir;
            if (!PathSanitizer::ResolveSafePath(baseDir, relPath, safePath)) {
                LeaveCriticalSection(&g_fileCs);
                ReportTransferError("Đường dẫn lưu không hợp lệ: " + relPath);
                return;
            }
        }

        if (header.isDirectory) {
            bool dirFailed = false;
            try {
                std::error_code ec;
                std::filesystem::create_directories(std::filesystem::u8path(safePath), ec);
                dirFailed = static_cast<bool>(ec);
            } catch (...) {
                dirFailed = true;
            }
            LeaveCriticalSection(&g_fileCs);
            if (dirFailed) {
                ReportTransferError("Không thể tạo thư mục: " + safePath + " (kiểm tra quyền ghi)");
            }
            return;
        }

        g_downloadingFile = relPath;
        g_totalFileSize = header.fileSize;
        g_downloadedBytes = 0;
        g_transferStartTimeMs = GetTickCount64();
        g_lastSavedPath = safePath;

        bool opened = g_fileMgr.OpenForWrite(safePath, header.fileSize, header.expectedCrc32);
        LeaveCriticalSection(&g_fileCs);

        if (!opened) {
            ReportTransferError("Không thể tạo/ghi tệp: " + safePath + " (kiểm tra quyền ghi hoặc tệp đang mở)");
            return;
        }
        g_transferActive = true;
        if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_START_DL, 0, 0);
    }

    void OnFileBatchStart(const Protocol::FileBatchStartPayload& batch) {
        if (!g_csInit) return;
        EnterCriticalSection(&g_fileCs);
        g_batchRootName = batch.rootName;
        g_batchTotalFiles = batch.totalFiles;
        g_batchTotalBytes = batch.totalBytes;
        g_batchTransferredBytes = 0;
        if (g_downloadBaseDir.empty()) {
            g_downloadBaseDir = GetDefaultDownloadsDir();
        }
        g_downloadInBatch = true;
        g_transferActive = true;
        g_transferCancelled = false;
        LeaveCriticalSection(&g_fileCs);

        if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_BATCH_START_MSG, 0, 0);
    }

    void OnFileBatchEnd() {
        if (!g_csInit) return;
        g_transferActive = false;
        g_downloadInBatch = false;
        if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_BATCH_END_MSG, 0, 0);
    }

    void OnFileChunk(const char* data, int size) {
        if (!g_csInit || !data || size <= 0) return;

        const char* actualData = data;
        int actualLen = size;

        if (size > (int)sizeof(Protocol::FileChunkHeader)) {
            const Protocol::FileChunkHeader* chk = (const Protocol::FileChunkHeader*)data;
            if (chk->dataLength + sizeof(Protocol::FileChunkHeader) == (uint32_t)size) {
                actualData = data + sizeof(Protocol::FileChunkHeader);
                actualLen = (int)chk->dataLength;
            }
        }

        EnterCriticalSection(&g_fileCs);
        bool wrote = g_fileMgr.IsOpen() && g_fileMgr.WriteChunk(actualData, actualLen);
        if (wrote) {
            g_downloadedBytes += actualLen;
            g_batchTransferredBytes += actualLen;
        }
        LeaveCriticalSection(&g_fileCs);

        if (wrote && g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_CHUNK_DL, 0, 0);
    }

    void OnFileEnd() {
        if (!g_csInit) return;
        EnterCriticalSection(&g_fileCs);
        if (!g_fileMgr.IsOpen()) {
            LeaveCriticalSection(&g_fileCs);
            return;
        }
        bool crcValid = true;
        bool ok = g_fileMgr.FinalizeFile(&crcValid);
        std::string savedPath = g_lastSavedPath;
        LeaveCriticalSection(&g_fileCs);

        if (!crcValid) {
            g_transferActive = false;
            g_downloadInBatch = false;
            if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_END_DL, 0, 0);
        } else if (!ok) {
            ReportTransferError("Không thể lưu hoàn tất tệp (lỗi đổi tên/ghi đè tệp đích): " + savedPath);
        } else if (!g_downloadInBatch.load()) {
            g_transferActive = false;
            if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_END_DL, 1, 0);
        }
    }

    void OnFileEndPayload(const Protocol::FileEndPayload& endP) {
        if (!g_csInit) return;
        EnterCriticalSection(&g_fileCs);
        if (endP.status == Protocol::FILE_STATUS_CANCEL) {
            g_fileMgr.AbortAndCleanup();
            g_pendingSavePath.clear();
            LeaveCriticalSection(&g_fileCs);
            g_transferActive = false;
            g_downloadInBatch = false;
            if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_CANCEL_MSG, 0, 0);
            return;
        }
        if (!g_fileMgr.IsOpen()) {
            LeaveCriticalSection(&g_fileCs);
            return;
        }

        bool crcValid = false;
        bool ok = g_fileMgr.FinalizeFile(&crcValid);
        std::string savedPath = g_lastSavedPath;
        LeaveCriticalSection(&g_fileCs);

        if (!crcValid) {
            g_transferActive = false;
            g_downloadInBatch = false;
            if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_END_DL, 0, 0);
        } else if (!ok) {
            ReportTransferError("Không thể lưu hoàn tất tệp (lỗi đổi tên/ghi đè tệp đích): " + savedPath);
        } else if (!g_downloadInBatch.load()) {
            g_transferActive = false;
            if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_END_DL, 1, 0);
        }
    }

    void OnFileCancel() {
        if (!g_csInit) return;
        g_transferCancelled = true;
        g_transferActive = false;
        g_downloadInBatch = false;
        EnterCriticalSection(&g_fileCs);
        g_pendingSavePath.clear();
        g_fileMgr.AbortAndCleanup();
        LeaveCriticalSection(&g_fileCs);

        if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_CANCEL_MSG, 0, 0);
    }

    void OnFileError(const std::string& errMsg) {
        ReportTransferError(errMsg);
    }

    void CancelCurrentTransfer() {
        g_transferCancelled = true;
        g_transferActive = false;
        g_downloadInBatch = false;
        if (g_client) {
            g_client->SendPacket(Protocol::MSG_FILE_CANCEL, nullptr, 0);
        }
        EnterCriticalSection(&g_fileCs);
        g_pendingSavePath.clear();
        g_fileMgr.AbortAndCleanup();
        LeaveCriticalSection(&g_fileCs);

        if (g_hFileWnd) PostMessageW(g_hFileWnd, WM_FILE_CANCEL_MSG, 0, 0);
    }

    void OnConnectionLost() {
        bool wasActive = g_transferActive.load();
        bool fileOpen = false;
        if (g_csInit) {
            EnterCriticalSection(&g_fileCs);
            fileOpen = g_fileMgr.IsOpen();
            if (!wasActive && !fileOpen) {
                LeaveCriticalSection(&g_fileCs);
                return;
            }
            g_transferCancelled = true;
            g_transferActive = false;
            g_downloadInBatch = false;
            g_uploadHadError = true;
            g_pendingSavePath.clear();
            g_fileMgr.AbortAndCleanup();
            LeaveCriticalSection(&g_fileCs);
        } else {
            if (!wasActive) return;
            g_transferCancelled = true;
            g_transferActive = false;
            g_downloadInBatch = false;
            g_uploadHadError = true;
        }

        if (g_hFileWnd && IsWindow(g_hFileWnd)) {
            PostMessageW(g_hFileWnd, WM_FILE_DISCONNECTED_MSG, 0, 0);
        }
    }
}
