#include "ConnectWindow.h"
#include "UiIcons.h"
#include "../Core/DiscoveryScanner.h"
#include "../Core/RfbClientSession.h"
#include "../../Shared/AppIcon.h"
#include "../../Shared/Utils.h"

#include <commctrl.h>
#include <objidl.h>
#include <gdiplus.h>

#include <thread>
#include <vector>
#include <string>
#include <algorithm>
#include <cwchar>
#include <cmath>

#define WM_CONNECT_RESULT (WM_APP + 201)
#define WM_CLIENT_UPDATE  (WM_APP + 202)
#define TIMER_SCAN_ID     1001

extern void SetManagerSessionToken(const std::string& token);
extern std::string GetManagerSessionToken();

namespace {

    struct ClientDisplayItem {
        std::string ip;
        std::wstring computerName;
        std::wstring userName;
        bool isBusy = false;
        bool isOnline = true;
        DWORD lastSeenTick = 0;
    };

    HWND g_hConnectWnd = NULL;
    HWND g_hListClients = NULL;
    HWND g_hEditIp = NULL;
    HWND g_hEditPin = NULL;
    HWND g_hBtnConnect = NULL;
    HWND g_hBtnLocalhost = NULL;
    HWND g_hBtnScan = NULL;
    HWND g_hBtnExit = NULL;
    HWND g_hChkCompat = NULL;

    HWND g_hHeader = NULL;
    WNDPROC g_oldHeaderProc = NULL;
    HWND g_hHoveredBtn = NULL;
    bool g_editHasFocus = false;
    bool g_pinHasFocus = false;
    bool g_hasAutoFilledIp = false;
    bool g_userManuallyEditedIp = false;
    HIMAGELIST g_hImageList = NULL;

    HFONT g_hFontTitle = NULL;
    HFONT g_hFontSub = NULL;
    HFONT g_hFontNormal = NULL;
    HFONT g_hFontHeader = NULL;
    HFONT g_hFontCardTitle = NULL;
    HFONT g_hFontEdit = NULL;

    HBRUSH g_hBgBrush = NULL;
    HBRUSH g_hWhiteBrush = NULL;

    WNDPROC g_oldEditProc = NULL;
    WNDPROC g_oldPinEditProc = NULL;
    ConnectWindow::ConnectCallback g_callback = nullptr;

    bool g_isOpen = false;
    bool g_success = false;
    bool g_isConnecting = false;
    std::string g_targetIP = "";
    std::string g_connectedIP = "";
    std::wstring g_statusText = L"● Đang tự động quét mạng LAN...";
    int g_statusColorType = 0;
    float g_dpiScale = 1.0f;

    std::vector<ClientDisplayItem> g_discoveredList;

    enum ControlId {
        IDC_LIST_CLIENTS  = 100,
        IDC_EDIT_IP       = 101,
        IDC_BTN_CONNECT   = 102,
        IDC_BTN_LOCALHOST = 103,
        IDC_BTN_SCAN      = 104,
        IDC_BTN_EXIT      = 105,
        IDC_CHK_COMPAT    = 106,
        IDC_EDIT_PIN      = 107
    };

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

    inline int SC(float v) {
        return (int)std::round(v * g_dpiScale);
    }

    inline float SCF(float v) {
        return v * g_dpiScale;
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

    int GetIpPriority(const std::string& ip) {
        if (ip.rfind("192.168.", 0) == 0 && ip.rfind("192.168.56.", 0) != 0) return 3;
        if (ip.rfind("10.", 0) == 0) return 3;
        if (ip.rfind("172.", 0) == 0) return 3;
        if (ip.rfind("192.168.56.", 0) == 0) return 2;
        if (ip == "127.0.0.1") return 1;
        return 0;
    }

    void SetStatus(const std::wstring& text, int colorType) {
        g_statusText = text;
        g_statusColorType = colorType;
        if (g_hConnectWnd) {
            RECT cr = {};
            GetClientRect(g_hConnectWnd, &cr);
            RECT rc = { SC(410.0f), SC(54.0f), cr.right - SC(20.0f), SC(84.0f) };
            InvalidateRect(g_hConnectWnd, &rc, TRUE);
        }
    }

    LRESULT CALLBACK HeaderSubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
        if (uMsg == WM_NCPAINT) {
            return 0;
        }
        if (uMsg == WM_ERASEBKGND) {
            HDC hdc = (HDC)wParam;
            RECT rc;
            GetClientRect(hWnd, &rc);
            FillRect(hdc, &rc, g_hWhiteBrush);
            return 1;
        }

        if (uMsg == WM_PAINT) {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hWnd, &ps);

            RECT rc;
            GetClientRect(hWnd, &rc);
            int w = rc.right - rc.left;
            int h = rc.bottom - rc.top;

            HDC memDC = CreateCompatibleDC(hdc);
            HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
            HGDIOBJ oldBmp = SelectObject(memDC, memBmp);

            {
                Gdiplus::Graphics g(memDC);
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

                Gdiplus::SolidBrush headerBg(Gdiplus::Color(255, 248, 250, 252));
                g.FillRectangle(&headerBg, 0, 0, w, h);

                Gdiplus::Pen borderPen(Gdiplus::Color(255, 226, 232, 240), 1.0f);
                g.DrawLine(&borderPen, 0.0f, 0.0f, (float)w, 0.0f);
                g.DrawLine(&borderPen, 0.0f, (float)h - 1.0f, (float)w, (float)h - 1.0f);

                Gdiplus::Pen sepPen(Gdiplus::Color(255, 226, 232, 240), 1.0f);

                Gdiplus::FontFamily ff(L"Segoe UI");
                Gdiplus::Font fontHeader(&ff, SCF(12.5f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 51, 65, 85));

                Gdiplus::StringFormat sf;
                sf.SetAlignment(Gdiplus::StringAlignmentNear);
                sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsNoClip);

                int count = Header_GetItemCount(hWnd);
                for (int i = 0; i < count; i++) {
                    RECT itemRc;
                    Header_GetItemRect(hWnd, i, &itemRc);

                    wchar_t text[128] = {0};
                    HDITEMW hdi = {};
                    hdi.mask = HDI_TEXT;
                    hdi.pszText = text;
                    hdi.cchTextMax = 127;
                    Header_GetItem(hWnd, i, &hdi);

                    Gdiplus::RectF textRc((float)itemRc.left + SCF(10.0f), (float)itemRc.top,
                                         (float)(itemRc.right - itemRc.left) - SCF(14.0f), (float)(itemRc.bottom - itemRc.top));
                    g.DrawString(text, -1, &fontHeader, textRc, &sf, &textBrush);

                    if (i < count - 1) {
                        g.DrawLine(&sepPen, (float)itemRc.right - 1.0f, (float)itemRc.top + SCF(5.0f),
                                            (float)itemRc.right - 1.0f, (float)itemRc.bottom - SCF(5.0f));
                    }
                }
            }

            BitBlt(hdc, 0, 0, w, h, memDC, 0, 0, SRCCOPY);

            SelectObject(memDC, oldBmp);
            DeleteObject(memBmp);
            DeleteDC(memDC);

            EndPaint(hWnd, &ps);
            return 0;
        }

        return CallWindowProcW(g_oldHeaderProc, hWnd, uMsg, wParam, lParam);
    }

    LRESULT CALLBACK EditSubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
        if (uMsg == WM_CHAR || uMsg == WM_KEYDOWN) {
            if (wParam != VK_RETURN && wParam != VK_ESCAPE && wParam != VK_TAB) {
                g_userManuallyEditedIp = true;
            }
        }
        if (uMsg == WM_KEYDOWN) {
            if (wParam == VK_RETURN) {
                SendMessageW(GetParent(hWnd), WM_COMMAND, MAKEWPARAM(IDC_BTN_CONNECT, BN_CLICKED), 0);
                return 0;
            } else if (wParam == VK_ESCAPE) {
                SendMessageW(GetParent(hWnd), WM_CLOSE, 0, 0);
                return 0;
            }
        } else if (uMsg == WM_SETFOCUS) {
            g_editHasFocus = true;
            RECT rc = { SC(38.0f), SC(402.0f), SC(248.0f), SC(446.0f) };
            InvalidateRect(GetParent(hWnd), &rc, FALSE);
        } else if (uMsg == WM_KILLFOCUS) {
            g_editHasFocus = false;
            RECT rc = { SC(38.0f), SC(402.0f), SC(248.0f), SC(446.0f) };
            InvalidateRect(GetParent(hWnd), &rc, FALSE);
        }
        return UiIcons::HandleEditPlaceholder(hWnd, uMsg, wParam, lParam, g_oldEditProc, g_hFontEdit, L"Địa chỉ IP...");
    }

    LRESULT CALLBACK PinEditSubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
        if (uMsg == WM_KEYDOWN) {
            if (wParam == VK_RETURN) {
                SendMessageW(GetParent(hWnd), WM_COMMAND, MAKEWPARAM(IDC_BTN_CONNECT, BN_CLICKED), 0);
                return 0;
            } else if (wParam == VK_ESCAPE) {
                SendMessageW(GetParent(hWnd), WM_CLOSE, 0, 0);
                return 0;
            }
        } else if (uMsg == WM_SETFOCUS) {
            g_pinHasFocus = true;
            RECT rc = { SC(254.0f), SC(402.0f), SC(390.0f), SC(446.0f) };
            InvalidateRect(GetParent(hWnd), &rc, FALSE);
        } else if (uMsg == WM_KILLFOCUS) {
            g_pinHasFocus = false;
            RECT rc = { SC(254.0f), SC(402.0f), SC(390.0f), SC(446.0f) };
            InvalidateRect(GetParent(hWnd), &rc, FALSE);
        }
        return UiIcons::HandleEditPlaceholder(hWnd, uMsg, wParam, lParam, g_oldPinEditProc, g_hFontEdit, L"Mã PIN");
    }

    void RefreshListViewUI() {
        if (!g_hListClients) return;

        std::wstring selectedComputer = L"";
        int curSel = ListView_GetNextItem(g_hListClients, -1, LVNI_SELECTED);
        if (curSel >= 0 && curSel < (int)g_discoveredList.size()) {
            selectedComputer = g_discoveredList[curSel].computerName;
        }

        SendMessageW(g_hListClients, WM_SETREDRAW, FALSE, 0);
        ListView_DeleteAllItems(g_hListClients);

        int newSelIdx = -1;
        for (int i = 0; i < (int)g_discoveredList.size(); i++) {
            const auto& client = g_discoveredList[i];

            LVITEMW lvi = {};
            lvi.mask = LVIF_TEXT;
            lvi.iItem = i;
            lvi.iSubItem = 0;
            lvi.pszText = (LPWSTR)client.computerName.c_str();
            ListView_InsertItem(g_hListClients, &lvi);

            std::wstring ipW = Utils::Utf8ToWide(client.ip);
            ListView_SetItemText(g_hListClients, i, 1, (LPWSTR)ipW.c_str());

            ListView_SetItemText(g_hListClients, i, 2, (LPWSTR)client.userName.c_str());

            std::wstring statusStr = L"Ngoại tuyến";
            if (client.isOnline) {
                statusStr = client.isBusy ? L"Đang bận" : L"Đang hoạt động";
            }
            ListView_SetItemText(g_hListClients, i, 3, (LPWSTR)statusStr.c_str());

            if (!selectedComputer.empty() && _wcsicmp(client.computerName.c_str(), selectedComputer.c_str()) == 0) {
                newSelIdx = i;
            }
        }

        if (newSelIdx != -1) {
            ListView_SetItemState(g_hListClients, newSelIdx, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        } else if (!g_discoveredList.empty() && curSel == -1) {
            ListView_SetItemState(g_hListClients, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        }

        SendMessageW(g_hListClients, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(g_hListClients, NULL, TRUE);

        if (!g_isConnecting) {
            if (g_discoveredList.empty()) {
                SetStatus(L"● Đang tự động quét mạng LAN...", 0);
            } else {
                std::wstring msg = L"✓ Đã phát hiện " + std::to_wstring(g_discoveredList.size()) + L" máy trong mạng LAN";
                SetStatus(msg, 0);
            }
        }
    }

    void StartConnectionProcess(HWND hwnd) {
        if (g_isConnecting) return;

        wchar_t buf[256] = {0};
        GetWindowTextW(g_hEditIp, buf, 255);

        std::wstring ws = buf;
        size_t start = ws.find_first_not_of(L" \t\r\n");
        size_t end = ws.find_last_not_of(L" \t\r\n");
        if (start == std::wstring::npos) {
            SetStatus(L"! Vui lòng chọn 1 máy hoặc nhập địa chỉ IP", 2);
            SetFocus(g_hEditIp);
            return;
        }
        std::wstring trimmed = ws.substr(start, end - start + 1);
        std::string ipStr = Utils::WideToUtf8(trimmed);

        bool isCompat = (g_hChkCompat && SendMessageW(g_hChkCompat, BM_GETCHECK, 0, 0) == BST_CHECKED);
        RfbClient::SetCompatibilityMode(isCompat);

        wchar_t pinBuf[64] = {0};
        GetWindowTextW(g_hEditPin, pinBuf, 63);
        std::wstring pinWs = pinBuf;
        size_t pstart = pinWs.find_first_not_of(L" \t\r\n");
        size_t pend = pinWs.find_last_not_of(L" \t\r\n");
        if (!isCompat && pstart == std::wstring::npos) {
            SetStatus(L"! Vui lòng nhập Mã PIN từ máy Client", 2);
            SetFocus(g_hEditPin);
            return;
        }
        std::string pinStr = (pstart == std::wstring::npos)
            ? ""
            : Utils::WideToUtf8(pinWs.substr(pstart, pend - pstart + 1));
        SetManagerSessionToken(pinStr);

        g_targetIP = ipStr;
        g_isConnecting = true;

        EnableWindow(g_hBtnConnect, FALSE);
        EnableWindow(g_hBtnLocalhost, FALSE);
        EnableWindow(g_hBtnScan, FALSE);
        EnableWindow(g_hEditIp, FALSE);
        EnableWindow(g_hEditPin, FALSE);
        EnableWindow(g_hListClients, FALSE);
        if (g_hChkCompat) EnableWindow(g_hChkCompat, FALSE);

        SetStatus(L"● Đang kết nối tới " + trimmed + L"...", 1);

        std::thread([hwnd, ipStr]() {
            std::string err;
            bool ok = false;
            if (g_callback) {
                ok = g_callback(ipStr, err);
            }
            std::string* pErr = new std::string(err);
            PostMessageW(hwnd, WM_CONNECT_RESULT, ok ? 1 : 0, (LPARAM)pErr);
        }).detach();
    }

    void HandleSelectedRow(int index, bool triggerConnect) {
        if (index < 0 || index >= (int)g_discoveredList.size()) return;

        std::wstring ipW = Utils::Utf8ToWide(g_discoveredList[index].ip);
        SetWindowTextW(g_hEditIp, ipW.c_str());
        SendMessageW(g_hEditIp, EM_SETSEL, 0, -1);
        g_userManuallyEditedIp = false;

        if (triggerConnect) {
            StartConnectionProcess(g_hConnectWnd);
        }
    }

    void DrawStatusBadgePill(Gdiplus::Graphics& g, const Gdiplus::RectF& cellRect, int statusType, const std::wstring& text) {
        float pillH = SCF(26.0f);
        float pillY = cellRect.Y + (cellRect.Height - pillH) / 2.0f;
        float pillX = cellRect.X + SCF(10.0f);

        Gdiplus::Color bgColor, borderColor, dotColor, textColor;
        float pillW = SCF(130.0f);

        if (statusType == 0) {
            bgColor = Gdiplus::Color(255, 220, 252, 231);
            borderColor = Gdiplus::Color(255, 187, 247, 208);
            dotColor = Gdiplus::Color(255, 34, 197, 94);
            textColor = Gdiplus::Color(255, 21, 128, 61);
            pillW = SCF(130.0f);
        } else if (statusType == 1) {
            bgColor = Gdiplus::Color(255, 254, 243, 199);
            borderColor = Gdiplus::Color(255, 253, 230, 138);
            dotColor = Gdiplus::Color(255, 245, 158, 11);
            textColor = Gdiplus::Color(255, 180, 83, 9);
            pillW = SCF(100.0f);
        } else {
            bgColor = Gdiplus::Color(255, 241, 245, 249);
            borderColor = Gdiplus::Color(255, 226, 232, 240);
            dotColor = Gdiplus::Color(255, 100, 116, 139);
            textColor = Gdiplus::Color(255, 71, 85, 105);
            pillW = SCF(110.0f);
        }

        Gdiplus::RectF pillRect(pillX, pillY, pillW, pillH);
        Gdiplus::GraphicsPath pillPath;
        AddRoundRectPath(pillPath, pillRect, pillH / 2.0f);

        Gdiplus::SolidBrush bgBrush(bgColor);
        Gdiplus::Pen borderPen(borderColor, 1.0f);
        g.FillPath(&bgBrush, &pillPath);
        g.DrawPath(&borderPen, &pillPath);

        float dotSize = SCF(7.0f);
        float dotX = pillX + SCF(11.0f);
        float dotY = pillY + (pillH - dotSize) / 2.0f;
        Gdiplus::SolidBrush dotBrush(dotColor);
        g.FillEllipse(&dotBrush, dotX, dotY, dotSize, dotSize);

        Gdiplus::FontFamily ff(L"Segoe UI");
        Gdiplus::Font font(&ff, SCF(12.0f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::SolidBrush textBrush(textColor);
        Gdiplus::StringFormat sf;
        sf.SetAlignment(Gdiplus::StringAlignmentNear);
        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

        Gdiplus::RectF textRect(dotX + dotSize + SCF(6.0f), pillY, pillW - dotSize - SCF(18.0f), pillH);
        g.DrawString(text.c_str(), -1, &font, textRect, &sf, &textBrush);
    }

    void DrawModernButton(LPDRAWITEMSTRUCT dis) {
        Gdiplus::Graphics g(dis->hDC);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        RECT r = dis->rcItem;
        Gdiplus::RectF outer((float)r.left, (float)r.top, (float)(r.right - r.left), (float)(r.bottom - r.top));
        Gdiplus::Color parentBg = (dis->CtlID == IDC_BTN_SCAN)
            ? Gdiplus::Color(255, 241, 245, 249)
            : Gdiplus::Color(255, 255, 255, 255);
        Gdiplus::SolidBrush clearBrush(parentBg);
        g.FillRectangle(&clearBrush, outer);

        Gdiplus::RectF rf(outer.X + 0.5f, outer.Y + 0.5f, outer.Width - 1.5f, outer.Height - 1.5f);

        bool isSelected = (dis->itemState & ODS_SELECTED) != 0;
        bool isDisabled = (dis->itemState & ODS_DISABLED) != 0;
        bool isHovered = (dis->hwndItem == g_hHoveredBtn) && !isDisabled;

        Gdiplus::GraphicsPath path;
        float radius = SCF(7.0f);
        AddRoundRectPath(path, rf, radius);

        Gdiplus::Color bgColor, borderColor, textColor;

        if (dis->CtlID == IDC_BTN_CONNECT) {
            if (isDisabled) {
                bgColor = Gdiplus::Color(255, 147, 197, 253);
                borderColor = Gdiplus::Color(255, 191, 219, 254);
                textColor = Gdiplus::Color(255, 255, 255, 255);
            } else if (isSelected) {
                bgColor = Gdiplus::Color(255, 30, 58, 138);
                borderColor = Gdiplus::Color(255, 30, 58, 138);
                textColor = Gdiplus::Color(255, 255, 255, 255);
            } else if (isHovered) {
                bgColor = Gdiplus::Color(255, 29, 78, 216);
                borderColor = Gdiplus::Color(255, 29, 78, 216);
                textColor = Gdiplus::Color(255, 255, 255, 255);
            } else {
                bgColor = Gdiplus::Color(255, 37, 99, 235);
                borderColor = Gdiplus::Color(255, 37, 99, 235);
                textColor = Gdiplus::Color(255, 255, 255, 255);
            }
        } else if (dis->CtlID == IDC_BTN_SCAN) {
            if (isDisabled) {
                bgColor = Gdiplus::Color(255, 148, 163, 184);
                borderColor = Gdiplus::Color(255, 148, 163, 184);
                textColor = Gdiplus::Color(255, 255, 255, 255);
            } else if (isSelected) {
                bgColor = Gdiplus::Color(255, 23, 37, 84);
                borderColor = Gdiplus::Color(255, 23, 37, 84);
                textColor = Gdiplus::Color(255, 255, 255, 255);
            } else if (isHovered) {
                bgColor = Gdiplus::Color(255, 29, 78, 216);
                borderColor = Gdiplus::Color(255, 29, 78, 216);
                textColor = Gdiplus::Color(255, 255, 255, 255);
            } else {
                bgColor = Gdiplus::Color(255, 30, 58, 138);
                borderColor = Gdiplus::Color(255, 30, 58, 138);
                textColor = Gdiplus::Color(255, 255, 255, 255);
            }
        } else if (dis->CtlID == IDC_BTN_LOCALHOST) {
            if (isSelected) {
                bgColor = Gdiplus::Color(255, 203, 213, 225);
                borderColor = Gdiplus::Color(255, 148, 163, 184);
                textColor = Gdiplus::Color(255, 15, 23, 42);
            } else if (isHovered) {
                bgColor = Gdiplus::Color(255, 226, 232, 240);
                borderColor = Gdiplus::Color(255, 148, 163, 184);
                textColor = Gdiplus::Color(255, 15, 23, 42);
            } else {
                bgColor = Gdiplus::Color(255, 248, 250, 252);
                borderColor = Gdiplus::Color(255, 203, 213, 225);
                textColor = Gdiplus::Color(255, 51, 65, 85);
            }
        } else {
            if (isSelected) {
                bgColor = Gdiplus::Color(255, 226, 232, 240);
                borderColor = Gdiplus::Color(255, 148, 163, 184);
                textColor = Gdiplus::Color(255, 15, 23, 42);
            } else if (isHovered) {
                bgColor = Gdiplus::Color(255, 241, 245, 249);
                borderColor = Gdiplus::Color(255, 148, 163, 184);
                textColor = Gdiplus::Color(255, 15, 23, 42);
            } else {
                bgColor = Gdiplus::Color(255, 255, 255, 255);
                borderColor = Gdiplus::Color(255, 203, 213, 225);
                textColor = Gdiplus::Color(255, 51, 65, 85);
            }
        }

        Gdiplus::SolidBrush bgBrush(bgColor);
        Gdiplus::Pen borderPen(borderColor, 1.0f);
        g.FillPath(&bgBrush, &path);
        g.DrawPath(&borderPen, &path);

        wchar_t text[128] = {0};
        GetWindowTextW(dis->hwndItem, text, 127);

        Gdiplus::FontFamily ff(L"Segoe UI");
        Gdiplus::Font font(&ff, SCF((dis->CtlID == IDC_BTN_CONNECT) ? 13.0f : 12.5f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::SolidBrush textBrush(textColor);

        UiIcons::IconId iconId = UiIcons::ICON_COUNT;
        if (dis->CtlID == IDC_BTN_SCAN) iconId = UiIcons::ICON_REFRESH_WHITE;
        else if (dis->CtlID == IDC_BTN_CONNECT) iconId = UiIcons::ICON_CONNECT_WHITE;
        else if (dis->CtlID == IDC_BTN_LOCALHOST) iconId = UiIcons::ICON_LOCALHOST;
        else if (dis->CtlID == IDC_BTN_EXIT) iconId = UiIcons::ICON_EXIT_DOOR;

        if (iconId != UiIcons::ICON_COUNT) {
            UiIcons::DrawButtonContent(g, iconId, text, font, rf, textBrush, SCF(16.0f), SCF(6.0f));
        } else {
            Gdiplus::StringFormat sf;
            sf.SetAlignment(Gdiplus::StringAlignmentCenter);
            sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
            sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
            g.DrawString(text, -1, &font, rf, &sf, &textBrush);
        }
    }

    LRESULT CALLBACK ConnectWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_CREATE: {
                g_hConnectWnd = hwnd;
                g_dpiScale = GetDpiScale(hwnd);

                g_hFontTitle = CreateFontW(-SC(20.0f), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

                g_hFontSub = CreateFontW(-SC(11.0f), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

                g_hFontNormal = CreateFontW(-SC(12.5f), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

                g_hFontHeader = CreateFontW(-SC(12.5f), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

                g_hFontCardTitle = CreateFontW(-SC(13.5f), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

                g_hFontEdit = CreateFontW(-SC(13.5f), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

                g_hBgBrush = CreateSolidBrush(RGB(241, 245, 249));
                g_hWhiteBrush = CreateSolidBrush(RGB(255, 255, 255));

                g_hBtnScan = CreateWindowExW(0, L"BUTTON", L"Quét mạng",
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                    SC(628.0f), SC(18.0f), SC(128.0f), SC(36.0f), hwnd, (HMENU)IDC_BTN_SCAN, GetModuleHandle(NULL), NULL);

                g_hListClients = CreateWindowExW(0, L"SysListView32", L"",
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                    SC(40.0f), SC(132.0f), SC(700.0f), SC(190.0f), hwnd, (HMENU)IDC_LIST_CLIENTS, GetModuleHandle(NULL), NULL);

                ListView_SetExtendedListViewStyle(g_hListClients, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
                ListView_SetBkColor(g_hListClients, RGB(255, 255, 255));
                ListView_SetTextBkColor(g_hListClients, RGB(255, 255, 255));

                g_hImageList = ImageList_Create(1, SC(36.0f), ILC_COLOR32, 1, 1);
                ListView_SetImageList(g_hListClients, g_hImageList, LVSIL_SMALL);

                g_hHeader = ListView_GetHeader(g_hListClients);
                if (g_hHeader) {
                    SetWindowLongPtrW(g_hHeader, GWL_STYLE, (GetWindowLongPtrW(g_hHeader, GWL_STYLE) & ~HDS_BUTTONS) | HDS_FLAT);
                    g_oldHeaderProc = (WNDPROC)SetWindowLongPtrW(g_hHeader, GWLP_WNDPROC, (LONG_PTR)HeaderSubclassProc);
                }

                LVCOLUMNW lvc = {};
                lvc.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;

                lvc.iSubItem = 0; lvc.cx = SC(236.0f); lvc.pszText = (LPWSTR)L"Tên máy tính";
                ListView_InsertColumn(g_hListClients, 0, &lvc);

                lvc.iSubItem = 1; lvc.cx = SC(140.0f); lvc.pszText = (LPWSTR)L"Địa chỉ IP";
                ListView_InsertColumn(g_hListClients, 1, &lvc);

                lvc.iSubItem = 2; lvc.cx = SC(150.0f); lvc.pszText = (LPWSTR)L"Tài khoản User";
                ListView_InsertColumn(g_hListClients, 2, &lvc);

                lvc.iSubItem = 3; lvc.cx = SC(170.0f); lvc.pszText = (LPWSTR)L"Trạng thái";
                ListView_InsertColumn(g_hListClients, 3, &lvc);

                g_hChkCompat = CreateWindowExW(0, L"BUTTON", L"Tương thích VNC",
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                    SC(622.0f), SC(366.0f), SC(118.0f), SC(22.0f), hwnd, (HMENU)IDC_CHK_COMPAT, GetModuleHandle(NULL), NULL);
                SendMessageW(g_hChkCompat, WM_SETFONT, (WPARAM)g_hFontNormal, TRUE);

                g_hEditIp = CreateWindowExW(0, L"EDIT", L"",
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                    SC(74.0f), SC(414.0f), SC(164.0f), SC(20.0f), hwnd, (HMENU)IDC_EDIT_IP, GetModuleHandle(NULL), NULL);
                SendMessageW(g_hEditIp, WM_SETFONT, (WPARAM)g_hFontEdit, TRUE);
                SendMessageW(g_hEditIp, EM_SETCUEBANNER, TRUE, (LPARAM)L"Địa chỉ IP...");
                g_oldEditProc = (WNDPROC)SetWindowLongPtrW(g_hEditIp, GWLP_WNDPROC, (LONG_PTR)EditSubclassProc);

                g_hEditPin = CreateWindowExW(0, L"EDIT", L"",
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                    SC(290.0f), SC(414.0f), SC(90.0f), SC(20.0f), hwnd, (HMENU)IDC_EDIT_PIN, GetModuleHandle(NULL), NULL);
                SendMessageW(g_hEditPin, WM_SETFONT, (WPARAM)g_hFontEdit, TRUE);
                SendMessageW(g_hEditPin, EM_SETLIMITTEXT, 16, 0);
                SendMessageW(g_hEditPin, EM_SETCUEBANNER, TRUE, (LPARAM)L"Mã PIN");
                g_oldPinEditProc = (WNDPROC)SetWindowLongPtrW(g_hEditPin, GWLP_WNDPROC, (LONG_PTR)PinEditSubclassProc);

                g_hBtnLocalhost = CreateWindowExW(0, L"BUTTON", L"Localhost",
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                    SC(398.0f), SC(404.0f), SC(102.0f), SC(40.0f), hwnd, (HMENU)IDC_BTN_LOCALHOST, GetModuleHandle(NULL), NULL);

                g_hBtnConnect = CreateWindowExW(0, L"BUTTON", L"Kết nối",
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                    SC(520.0f), SC(404.0f), SC(122.0f), SC(40.0f), hwnd, (HMENU)IDC_BTN_CONNECT, GetModuleHandle(NULL), NULL);

                g_hBtnExit = CreateWindowExW(0, L"BUTTON", L"Thoát",
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                    SC(652.0f), SC(404.0f), SC(88.0f), SC(40.0f), hwnd, (HMENU)IDC_BTN_EXIT, GetModuleHandle(NULL), NULL);

                SetTimer(hwnd, TIMER_SCAN_ID, 3500, NULL);

                DiscoveryScanner::Start([hwnd](const DiscoveredClient& client, bool isOnline) {
                    DiscoveredClient* pCopy = new DiscoveredClient(client);
                    PostMessageW(hwnd, WM_CLIENT_UPDATE, isOnline ? 1 : 0, (LPARAM)pCopy);
                });

                return 0;
            }

            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);

                RECT rc;
                GetClientRect(hwnd, &rc);
                int clientW = rc.right;
                int clientH = rc.bottom;

                HDC memDC = CreateCompatibleDC(hdc);
                HBITMAP memBmp = CreateCompatibleBitmap(hdc, clientW, clientH);
                HGDIOBJ oldBmp = SelectObject(memDC, memBmp);

                {
                    Gdiplus::Graphics g(memDC);
                    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

                    Gdiplus::SolidBrush bgBrush(Gdiplus::Color(255, 241, 245, 249));
                    g.FillRectangle(&bgBrush, 0, 0, clientW, clientH);

                    UiIcons::Draw(g, UiIcons::ICON_APP_NETWORK, SCF(24.0f), SCF(18.0f), SCF(44.0f), SCF(44.0f));

                    Gdiplus::FontFamily ff(L"Segoe UI");
                    Gdiplus::StringFormat sfLeft;
                    sfLeft.SetAlignment(Gdiplus::StringAlignmentNear);
                    sfLeft.SetLineAlignment(Gdiplus::StringAlignmentNear);
                    sfLeft.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

                    Gdiplus::Font fontPre(&ff, SCF(10.5f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                    Gdiplus::SolidBrush preBrush(Gdiplus::Color(255, 71, 85, 105));
                    g.DrawString(L"LAN REMOTE DESKTOP", -1, &fontPre, Gdiplus::PointF(SCF(80.0f), SCF(17.0f)), &sfLeft, &preBrush);

                    Gdiplus::Font fontMain(&ff, SCF(19.0f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                    Gdiplus::SolidBrush mainBrush(Gdiplus::Color(255, 15, 23, 42));
                    g.DrawString(L"QUẢN LÝ KẾT NỐI", -1, &fontMain, Gdiplus::PointF(SCF(80.0f), SCF(31.0f)), &sfLeft, &mainBrush);

                    Gdiplus::Font fontDesc(&ff, SCF(11.5f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                    Gdiplus::SolidBrush descBrush(Gdiplus::Color(255, 100, 116, 139));
                    g.DrawString(L"Tự động phát hiện các máy Client trong mạng LAN  •  Kết nối điều khiển", -1, &fontDesc, Gdiplus::PointF(SCF(80.0f), SCF(56.0f)), &sfLeft, &descBrush);

                    Gdiplus::StringFormat sfRight;
                    sfRight.SetAlignment(Gdiplus::StringAlignmentFar);
                    sfRight.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                    sfRight.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

                    Gdiplus::Color statColor = Gdiplus::Color(255, 71, 85, 105);
                    if (g_statusColorType == 1) statColor = Gdiplus::Color(255, 37, 99, 235);
                    else if (g_statusColorType == 2) statColor = Gdiplus::Color(255, 220, 38, 38);

                    Gdiplus::SolidBrush statBrush(statColor);
                    Gdiplus::Font fontStat(&ff, SCF(11.5f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                    Gdiplus::RectF statRect(SCF(416.0f), SCF(58.0f), (float)clientW - SCF(440.0f), SCF(20.0f));
                    std::wstring statDisplay = g_statusText;
                    bool hasStatIcon = false;
                    UiIcons::IconId statIcon = UiIcons::ICON_CHECK_OK;
                    if (statDisplay.rfind(L"✓ ", 0) == 0) {
                        statDisplay = statDisplay.substr(2);
                        hasStatIcon = true;
                        statIcon = UiIcons::ICON_CHECK_OK;
                    } else if (statDisplay.rfind(L"! ", 0) == 0) {
                        statDisplay = statDisplay.substr(2);
                        hasStatIcon = true;
                        statIcon = UiIcons::ICON_ALERT_ERROR;
                    } else if (statDisplay.rfind(L"● ", 0) == 0) {
                        statDisplay = statDisplay.substr(2);
                        hasStatIcon = true;
                        statIcon = UiIcons::ICON_REFRESH_BLUE;
                    }
                    if (hasStatIcon) {
                        Gdiplus::StringFormat sfStat(Gdiplus::StringFormat::GenericTypographic());
                        sfStat.SetAlignment(Gdiplus::StringAlignmentNear);
                        sfStat.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                        sfStat.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
                        Gdiplus::RectF bounds;
                        g.MeasureString(statDisplay.c_str(), -1, &fontStat, Gdiplus::PointF(0.0f, 0.0f), &sfStat, &bounds);
                        float iconSz = SCF(14.0f);
                        float iconGap = SCF(5.0f);
                        float textX = statRect.GetRight() - bounds.Width;
                        float iconX = textX - iconGap - iconSz;
                        float iconY = statRect.Y + (statRect.Height - iconSz) / 2.0f;
                        if (iconX >= statRect.X) {
                            UiIcons::Draw(g, statIcon, iconX, iconY, iconSz, iconSz);
                            Gdiplus::RectF textRect(textX, statRect.Y, bounds.Width + SCF(2.0f), statRect.Height);
                            g.DrawString(statDisplay.c_str(), -1, &fontStat, textRect, &sfStat, &statBrush);
                        } else {
                            g.DrawString(statDisplay.c_str(), -1, &fontStat, statRect, &sfRight, &statBrush);
                        }
                    } else {
                        g.DrawString(statDisplay.c_str(), -1, &fontStat, statRect, &sfRight, &statBrush);
                    }

                    Gdiplus::SolidBrush whiteBrush(Gdiplus::Color(255, 255, 255, 255));
                    Gdiplus::Pen cardBorder(Gdiplus::Color(255, 226, 232, 240), 1.0f);

                    Gdiplus::RectF card1Rect(SCF(24.0f), SCF(88.0f), (float)clientW - SCF(48.0f), SCF(248.0f));
                    Gdiplus::GraphicsPath card1Path;
                    AddRoundRectPath(card1Path, card1Rect, SCF(10.0f));
                    g.FillPath(&whiteBrush, &card1Path);
                    g.DrawPath(&cardBorder, &card1Path);

                    Gdiplus::Font fontCard1(&ff, SCF(13.5f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                    Gdiplus::SolidBrush cardTitleBrush(Gdiplus::Color(255, 15, 23, 42));
                    g.DrawString(L"Danh sách máy Client đang bật trong mạng LAN", -1, &fontCard1, Gdiplus::PointF(SCF(40.0f), SCF(102.0f)), &sfLeft, &cardTitleBrush);

                    Gdiplus::RectF card2Rect(SCF(24.0f), SCF(352.0f), (float)clientW - SCF(48.0f), SCF(116.0f));
                    Gdiplus::GraphicsPath card2Path;
                    AddRoundRectPath(card2Path, card2Rect, SCF(10.0f));
                    g.FillPath(&whiteBrush, &card2Path);
                    g.DrawPath(&cardBorder, &card2Path);

                    Gdiplus::Font fontCard2(&ff, SCF(13.0f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                    g.DrawString(L"Hoặc nhập IP & Mã PIN Client thủ công:", -1, &fontCard2, Gdiplus::PointF(SCF(40.0f), SCF(368.0f)), &sfLeft, &cardTitleBrush);

                    Gdiplus::RectF ipBoxRect(SCF(40.0f), SCF(404.0f), SCF(206.0f), SCF(40.0f));
                    Gdiplus::GraphicsPath ipBoxPath;
                    AddRoundRectPath(ipBoxPath, ipBoxRect, SCF(7.0f));
                    Gdiplus::Pen ipBorderPen(g_editHasFocus ? Gdiplus::Color(255, 37, 99, 235) : Gdiplus::Color(255, 203, 213, 225),
                                            g_editHasFocus ? 1.6f : 1.0f);
                    g.FillPath(&whiteBrush, &ipBoxPath);
                    g.DrawPath(&ipBorderPen, &ipBoxPath);
                    UiIcons::Draw(g, UiIcons::ICON_IP_NETWORK, SCF(50.0f), SCF(415.0f), SCF(18.0f), SCF(18.0f));

                    Gdiplus::RectF pinBoxRect(SCF(256.0f), SCF(404.0f), SCF(132.0f), SCF(40.0f));
                    Gdiplus::GraphicsPath pinBoxPath;
                    AddRoundRectPath(pinBoxPath, pinBoxRect, SCF(7.0f));
                    Gdiplus::Pen pinBorderPen(g_pinHasFocus ? Gdiplus::Color(255, 37, 99, 235) : Gdiplus::Color(255, 203, 213, 225),
                                             g_pinHasFocus ? 1.6f : 1.0f);
                    g.FillPath(&whiteBrush, &pinBoxPath);
                    g.DrawPath(&pinBorderPen, &pinBoxPath);
                    UiIcons::Draw(g, UiIcons::ICON_PIN_KEY, SCF(266.0f), SCF(415.0f), SCF(18.0f), SCF(18.0f));

                    Gdiplus::Pen vSepPen(Gdiplus::Color(255, 226, 232, 240), 1.0f);
                    g.DrawLine(&vSepPen, SCF(510.0f), SCF(410.0f), SCF(510.0f), SCF(438.0f));
                }

                BitBlt(hdc, 0, 0, clientW, clientH, memDC, 0, 0, SRCCOPY);

                SelectObject(memDC, oldBmp);
                DeleteObject(memBmp);
                DeleteDC(memDC);

                EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_ERASEBKGND:
                return 1;

            case WM_CTLCOLOREDIT: {
                HDC hdcEdit = (HDC)wp;
                SetTextColor(hdcEdit, RGB(15, 23, 42));
                SetBkColor(hdcEdit, RGB(255, 255, 255));
                return (LRESULT)g_hWhiteBrush;
            }

            case WM_CTLCOLORSTATIC: {
                HDC hdcStatic = (HDC)wp;
                HWND hStatic = (HWND)lp;
                if (hStatic == g_hChkCompat) {
                    SetBkColor(hdcStatic, RGB(255, 255, 255));
                    SetTextColor(hdcStatic, RGB(51, 65, 85));
                    return (LRESULT)g_hWhiteBrush;
                }
                break;
            }

            case WM_DRAWITEM: {
                LPDRAWITEMSTRUCT dis = (LPDRAWITEMSTRUCT)lp;
                if (dis->CtlID == IDC_BTN_CONNECT || dis->CtlID == IDC_BTN_SCAN ||
                    dis->CtlID == IDC_BTN_LOCALHOST || dis->CtlID == IDC_BTN_EXIT) {
                    DrawModernButton(dis);
                    return TRUE;
                }
                break;
            }

            case WM_SETCURSOR: {
                HWND hCursorWnd = (HWND)wp;
                if (hCursorWnd == g_hBtnScan || hCursorWnd == g_hBtnLocalhost ||
                    hCursorWnd == g_hBtnConnect || hCursorWnd == g_hBtnExit) {
                    if (g_hHoveredBtn != hCursorWnd) {
                        if (g_hHoveredBtn) InvalidateRect(g_hHoveredBtn, NULL, FALSE);
                        g_hHoveredBtn = hCursorWnd;
                        InvalidateRect(g_hHoveredBtn, NULL, FALSE);
                    }
                    TRACKMOUSEEVENT tme = { sizeof(TRACKMOUSEEVENT), TME_LEAVE, hwnd, 0 };
                    TrackMouseEvent(&tme);
                    SetCursor(LoadCursorW(NULL, IDC_HAND));
                    return TRUE;
                } else {
                    if (g_hHoveredBtn) {
                        HWND old = g_hHoveredBtn;
                        g_hHoveredBtn = NULL;
                        InvalidateRect(old, NULL, FALSE);
                    }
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

            case WM_LBUTTONDOWN: {
                int x = LOWORD(lp);
                int y = HIWORD(lp);
                if (x >= SC(40.0f) && x <= SC(246.0f) && y >= SC(404.0f) && y <= SC(444.0f)) {
                    SetFocus(g_hEditIp);
                    SendMessageW(g_hEditIp, EM_SETSEL, 0, -1);
                } else if (x >= SC(256.0f) && x <= SC(388.0f) && y >= SC(404.0f) && y <= SC(444.0f)) {
                    SetFocus(g_hEditPin);
                    SendMessageW(g_hEditPin, EM_SETSEL, 0, -1);
                }
                break;
            }

            case WM_COMMAND: {
                int id = LOWORD(wp);
                if (id == IDC_EDIT_IP && HIWORD(wp) == EN_CHANGE) {
                    if (GetFocus() == g_hEditIp) {
                        g_userManuallyEditedIp = true;
                    }
                } else if (id == IDC_BTN_CONNECT) {
                    StartConnectionProcess(hwnd);
                } else if (id == IDC_BTN_SCAN) {
                    SetStatus(L"● Đang quét tìm kiếm Client trong LAN...", 1);
                    DiscoveryScanner::TriggerScan();
                } else if (id == IDC_BTN_LOCALHOST) {
                    SetWindowTextW(g_hEditIp, L"127.0.0.1");
                    SendMessageW(g_hEditIp, EM_SETSEL, 0, -1);
                    SetFocus(g_hEditIp);
                    g_userManuallyEditedIp = true;
                } else if (id == IDC_BTN_EXIT) {
                    SendMessageW(hwnd, WM_CLOSE, 0, 0);
                }
                return 0;
            }

            case WM_NOTIFY: {
                LPNMHDR pnm = (LPNMHDR)lp;
                if (pnm->idFrom == IDC_LIST_CLIENTS) {
                    if (pnm->code == NM_CUSTOMDRAW) {
                        LPNMLVCUSTOMDRAW pLvcd = (LPNMLVCUSTOMDRAW)lp;

                        if (pLvcd->nmcd.dwDrawStage == CDDS_PREPAINT) {
                            return CDRF_NOTIFYITEMDRAW;
                        }

                        if (pLvcd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                            int itemIdx = (int)pLvcd->nmcd.dwItemSpec;
                            bool isSelected = (ListView_GetItemState(g_hListClients, itemIdx, LVIS_SELECTED) & LVIS_SELECTED) != 0;
                            HDC hdc = pLvcd->nmcd.hdc;

                            RECT rcItem;
                            ListView_GetItemRect(g_hListClients, itemIdx, &rcItem, LVIR_BOUNDS);

                            Gdiplus::Graphics g(hdc);
                            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

                            if (isSelected) {
                                Gdiplus::RectF rf((float)rcItem.left + 2.0f, (float)rcItem.top + 2.0f,
                                                 (float)(rcItem.right - rcItem.left) - 4.0f, (float)(rcItem.bottom - rcItem.top) - 4.0f);
                                Gdiplus::GraphicsPath selPath;
                                AddRoundRectPath(selPath, rf, SCF(6.0f));

                                Gdiplus::SolidBrush selBg(Gdiplus::Color(255, 239, 246, 255));
                                Gdiplus::Pen selBorder(Gdiplus::Color(255, 191, 219, 254), 1.0f);
                                g.FillPath(&selBg, &selPath);
                                g.DrawPath(&selBorder, &selPath);
                            } else {
                                Gdiplus::SolidBrush whiteBg(Gdiplus::Color(255, 255, 255, 255));
                                g.FillRectangle(&whiteBg, (INT)rcItem.left, (INT)rcItem.top, (INT)(rcItem.right - rcItem.left), (INT)(rcItem.bottom - rcItem.top));

                                Gdiplus::Pen divPen(Gdiplus::Color(255, 241, 245, 249), 1.0f);
                                g.DrawLine(&divPen, (float)rcItem.left, (float)rcItem.bottom - 1.0f, (float)rcItem.right, (float)rcItem.bottom - 1.0f);
                            }

                            return CDRF_NOTIFYSUBITEMDRAW;
                        }

                        if (pLvcd->nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
                            int itemIdx = (int)pLvcd->nmcd.dwItemSpec;
                            int subItem = pLvcd->iSubItem;
                            HDC hdc = pLvcd->nmcd.hdc;
                            bool isSelected = (ListView_GetItemState(g_hListClients, itemIdx, LVIS_SELECTED) & LVIS_SELECTED) != 0;

                            RECT subRect;
                            ListView_GetSubItemRect(g_hListClients, itemIdx, subItem, LVIR_BOUNDS, &subRect);

                            Gdiplus::Graphics g(hdc);
                            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                            g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

                            Gdiplus::FontFamily ff(L"Segoe UI");
                            Gdiplus::StringFormat sf;
                            sf.SetAlignment(Gdiplus::StringAlignmentNear);
                            sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                            sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
                            sf.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);

                            if (subItem == 0) {
                                float rowH = (float)(subRect.bottom - subRect.top);
                                float iconSize = SCF(18.0f);
                                float iconY = (float)subRect.top + (rowH - iconSize) / 2.0f;
                                UiIcons::Draw(g, UiIcons::ICON_DESKTOP, (float)subRect.left + SCF(10.0f), iconY, iconSize, iconSize);

                                wchar_t nameBuf[128] = {0};
                                ListView_GetItemText(g_hListClients, itemIdx, 0, nameBuf, 127);

                                Gdiplus::Font fontName(&ff, SCF(13.0f), isSelected ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                                Gdiplus::SolidBrush nameBrush(isSelected ? Gdiplus::Color(255, 30, 58, 138) : Gdiplus::Color(255, 15, 23, 42));
                                Gdiplus::RectF textRect((float)subRect.left + SCF(36.0f), (float)subRect.top, (float)(subRect.right - subRect.left) - SCF(40.0f), rowH);
                                g.DrawString(nameBuf, -1, &fontName, textRect, &sf, &nameBrush);

                                return CDRF_SKIPDEFAULT;
                            } else if (subItem == 1) {
                                wchar_t ipBuf[64] = {0};
                                ListView_GetItemText(g_hListClients, itemIdx, 1, ipBuf, 63);

                                Gdiplus::Font fontIP(&ff, SCF(13.0f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                                Gdiplus::SolidBrush ipBrush(Gdiplus::Color(255, 51, 65, 85));
                                Gdiplus::RectF textRect((float)subRect.left + SCF(10.0f), (float)subRect.top, (float)(subRect.right - subRect.left) - SCF(14.0f), (float)(subRect.bottom - subRect.top));
                                g.DrawString(ipBuf, -1, &fontIP, textRect, &sf, &ipBrush);

                                return CDRF_SKIPDEFAULT;
                            } else if (subItem == 2) {
                                wchar_t userBuf[64] = {0};
                                ListView_GetItemText(g_hListClients, itemIdx, 2, userBuf, 63);

                                Gdiplus::Font fontUser(&ff, SCF(13.0f), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                                Gdiplus::SolidBrush userBrush(Gdiplus::Color(255, 51, 65, 85));
                                Gdiplus::RectF textRect((float)subRect.left + SCF(10.0f), (float)subRect.top, (float)(subRect.right - subRect.left) - SCF(14.0f), (float)(subRect.bottom - subRect.top));
                                g.DrawString(userBuf, -1, &fontUser, textRect, &sf, &userBrush);

                                return CDRF_SKIPDEFAULT;
                            } else if (subItem == 3) {
                                wchar_t statusBuf[64] = {0};
                                ListView_GetItemText(g_hListClients, itemIdx, 3, statusBuf, 63);

                                int stType = 2;
                                if (wcsstr(statusBuf, L"hoạt động") != nullptr || wcsstr(statusBuf, L"Sẵn sàng") != nullptr) {
                                    stType = 0;
                                } else if (wcsstr(statusBuf, L"bận") != nullptr || wcsstr(statusBuf, L"Bận") != nullptr) {
                                    stType = 1;
                                }

                                Gdiplus::RectF cellRect((float)subRect.left, (float)subRect.top, (float)(subRect.right - subRect.left), (float)(subRect.bottom - subRect.top));
                                DrawStatusBadgePill(g, cellRect, stType, statusBuf);

                                return CDRF_SKIPDEFAULT;
                            }
                            return CDRF_DODEFAULT;
                        }
                    } else if (pnm->code == NM_DBLCLK) {
                        int curSel = ListView_GetNextItem(g_hListClients, -1, LVNI_SELECTED);
                        if (curSel != -1) {
                            HandleSelectedRow(curSel, true);
                        }
                    } else if (pnm->code == NM_CLICK) {
                        int curSel = ListView_GetNextItem(g_hListClients, -1, LVNI_SELECTED);
                        if (curSel != -1) {
                            HandleSelectedRow(curSel, false);
                        }
                    }
                }
                break;
            }

            case WM_TIMER: {
                if (wp == TIMER_SCAN_ID) {
                    DWORD now = GetTickCount();
                    bool listChanged = false;

                    for (auto it = g_discoveredList.begin(); it != g_discoveredList.end(); ) {
                        if (it->isOnline && (now - it->lastSeenTick > 8000)) {
                            it->isOnline = false;
                            it->isBusy = false;
                            listChanged = true;
                            ++it;
                        } else if (!it->isOnline && (now - it->lastSeenTick > 60000)) {
                            it = g_discoveredList.erase(it);
                            listChanged = true;
                        } else {
                            ++it;
                        }
                    }

                    if (listChanged) {
                        RefreshListViewUI();
                    }

                    if (!g_isConnecting) {
                        DiscoveryScanner::TriggerScan();
                    }
                }
                return 0;
            }

            case WM_CLIENT_UPDATE: {
                bool isOnline = (wp == 1);
                DiscoveredClient* pClient = (DiscoveredClient*)lp;
                if (!pClient) return 0;

                auto it = std::find_if(g_discoveredList.begin(), g_discoveredList.end(),
                    [&](const ClientDisplayItem& c) {
                        return _wcsicmp(c.computerName.c_str(), pClient->computerName.c_str()) == 0;
                    });

                if (isOnline) {
                    if (it != g_discoveredList.end()) {
                        it->userName = pClient->userName;
                        it->isBusy = pClient->isBusy;
                        it->isOnline = true;
                        it->lastSeenTick = GetTickCount();

                        if (GetIpPriority(pClient->ip) >= GetIpPriority(it->ip)) {
                            it->ip = pClient->ip;
                        }
                    } else {
                        ClientDisplayItem item;
                        item.ip = pClient->ip;
                        item.computerName = pClient->computerName;
                        item.userName = pClient->userName;
                        item.isBusy = pClient->isBusy;
                        item.isOnline = true;
                        item.lastSeenTick = GetTickCount();
                        g_discoveredList.push_back(item);
                    }
                } else {
                    if (it != g_discoveredList.end()) {
                        it->isOnline = false;
                        it->isBusy = false;
                        it->lastSeenTick = GetTickCount();
                    }
                }

                RefreshListViewUI();

                if (!g_hasAutoFilledIp && !g_userManuallyEditedIp) {
                    std::string autoIp = "";

                    for (const auto& c : g_discoveredList) {
                        if (c.isOnline && c.ip != "127.0.0.1") {
                            autoIp = c.ip;
                            break;
                        }
                    }
                    if (autoIp.empty() && !g_discoveredList.empty() && g_discoveredList[0].isOnline) {
                        autoIp = g_discoveredList[0].ip;
                    }
                    if (!autoIp.empty()) {
                        std::wstring ipW = Utils::Utf8ToWide(autoIp);
                        SetWindowTextW(g_hEditIp, ipW.c_str());
                        SendMessageW(g_hEditIp, EM_SETSEL, 0, -1);
                        g_hasAutoFilledIp = true;
                    }
                }

                delete pClient;
                return 0;
            }

            case WM_CONNECT_RESULT: {
                g_isConnecting = false;
                bool ok = (wp == 1);
                std::string* pErr = (std::string*)lp;

                if (ok) {
                    g_connectedIP = g_targetIP;
                    g_success = true;
                    g_isOpen = false;
                    DestroyWindow(hwnd);
                } else {
                    EnableWindow(g_hBtnConnect, TRUE);
                    EnableWindow(g_hBtnLocalhost, TRUE);
                    EnableWindow(g_hBtnScan, TRUE);
                    EnableWindow(g_hEditIp, TRUE);
                    EnableWindow(g_hEditPin, TRUE);
                    EnableWindow(g_hListClients, TRUE);
                    if (g_hChkCompat) EnableWindow(g_hChkCompat, TRUE);

                    std::wstring errW = L"Không thể kết nối tới Client!";
                    if (pErr && !pErr->empty()) {
                        errW = Utils::Utf8ToWide(*pErr);
                    }
                    SetStatus(L"! Kết nối thất bại", 2);
                    MessageBoxW(hwnd, errW.c_str(), L"Lỗi kết nối", MB_OK | MB_ICONERROR);
                    SetFocus(g_hEditIp);
                }

                if (pErr) delete pErr;
                return 0;
            }

            case WM_CLOSE: {
                g_isOpen = false;
                g_success = false;
                DestroyWindow(hwnd);
                return 0;
            }

            case WM_DESTROY: {
                KillTimer(hwnd, TIMER_SCAN_ID);
                DiscoveryScanner::Stop();

                if (g_hFontTitle) { DeleteObject(g_hFontTitle); g_hFontTitle = NULL; }
                if (g_hFontSub) { DeleteObject(g_hFontSub); g_hFontSub = NULL; }
                if (g_hFontNormal) { DeleteObject(g_hFontNormal); g_hFontNormal = NULL; }
                if (g_hFontHeader) { DeleteObject(g_hFontHeader); g_hFontHeader = NULL; }
                if (g_hFontCardTitle) { DeleteObject(g_hFontCardTitle); g_hFontCardTitle = NULL; }
                if (g_hFontEdit) { DeleteObject(g_hFontEdit); g_hFontEdit = NULL; }

                if (g_hBgBrush) { DeleteObject(g_hBgBrush); g_hBgBrush = NULL; }
                if (g_hWhiteBrush) { DeleteObject(g_hWhiteBrush); g_hWhiteBrush = NULL; }
                if (g_hImageList) { ImageList_Destroy(g_hImageList); g_hImageList = NULL; }

                if (g_hHeader && g_oldHeaderProc) {
                    SetWindowLongPtrW(g_hHeader, GWLP_WNDPROC, (LONG_PTR)g_oldHeaderProc);
                    g_oldHeaderProc = NULL;
                }
                g_hHeader = NULL;

                g_hConnectWnd = NULL;
                g_hListClients = NULL;
                PostMessageW(NULL, WM_NULL, 0, 0);
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

namespace ConnectWindow {
    bool Show(HINSTANCE hInstance, std::string& outSelectedIP, ConnectCallback onConnect) {
        g_callback = onConnect;
        g_success = false;
        g_isOpen = true;
        g_isConnecting = false;
        g_statusText = L"● Đang tự động quét mạng LAN...";
        g_statusColorType = 0;
        g_discoveredList.clear();
        g_hasAutoFilledIp = false;
        g_userManuallyEditedIp = false;
        g_dpiScale = GetDpiScale(NULL);

        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(WNDCLASSEXW);
        wc.lpfnWndProc = ConnectWndProc;
        wc.hInstance = hInstance;
        wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
        wc.hbrBackground = NULL;
        wc.lpszClassName = L"LanRemoteConnectWnd";
        wc.hIcon = LoadAppIcon(hInstance, false);
        wc.hIconSm = LoadAppIcon(hInstance, true);

        RegisterClassExW(&wc);

        int targetClientW = SC(780.0f);
        int targetClientH = SC(492.0f);

        RECT wr = { 0, 0, targetClientW, targetClientH };
        AdjustWindowRectEx(&wr, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0);

        int winWidth = wr.right - wr.left;
        int winHeight = wr.bottom - wr.top;
        int screenW = GetSystemMetrics(SM_CXSCREEN);
        int screenH = GetSystemMetrics(SM_CYSCREEN);
        int posX = (screenW - winWidth) / 2;
        int posY = (screenH - winHeight) / 2;

        HWND hwnd = CreateWindowExW(
            0,
            L"LanRemoteConnectWnd",
            L"LanRemote - Dashboard Quản lý Kết nối LAN",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE,
            posX, posY, winWidth, winHeight,
            NULL, NULL, hInstance, NULL
        );

        if (!hwnd) {
            return false;
        }

        UpdateWindow(hwnd);

        MSG msg;
        while (g_isOpen && GetMessageW(&msg, NULL, 0, 0)) {
            if (!IsDialogMessageW(hwnd, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }

        if (g_success) {
            outSelectedIP = g_connectedIP;
            return true;
        }
        return false;
    }
}
