#include "ChatWindow.h"
#include "UiIcons.h"
#include "../../Shared/AppIcon.h"
#include "../../Shared/Utils.h"
#include <gdiplus.h>
#include <commctrl.h>
#include <vector>
#include <string>
#include <atomic>
#include <cmath>

#define WM_CHAT_NEW_MESSAGE (WM_APP + 201)
#define IDC_CHAT_HISTORY    2001
#define IDC_CHAT_INPUT      2002
#define IDC_CHAT_SEND       2003

namespace {
    HWND g_hChatWnd = NULL;
    HWND g_hParentWnd = NULL;
    HWND g_hHistoryEdit = NULL;
    HWND g_hInputEdit = NULL;
    HWND g_hBtnSend = NULL;
    WNDPROC g_oldEditProc = NULL;
    HWND g_hHoveredBtn = NULL;
    bool g_inputHasFocus = false;
    HFONT g_hFontNormal = NULL;
    HFONT g_hFontBold = NULL;
    HBRUSH g_hBgBrush = NULL;
    HBRUSH g_hWhiteBrush = NULL;

    TcpClient* g_client = nullptr;
    CRITICAL_SECTION g_cs;
    bool g_csInit = false;
    std::atomic<int> g_unreadCount{0};
    std::vector<std::wstring> g_pendingMessages;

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

    std::wstring GetCurrentTimeString() {
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t buf[16];
        swprintf_s(buf, L"[%02d:%02d]", st.wHour, st.wMinute);
        return buf;
    }

    void AppendMessageToHistory(const std::wstring& line) {
        if (!g_hHistoryEdit || !IsWindow(g_hHistoryEdit)) return;
        int len = GetWindowTextLengthW(g_hHistoryEdit);
        SendMessageW(g_hHistoryEdit, EM_SETSEL, len, len);
        SendMessageW(g_hHistoryEdit, EM_REPLACESEL, FALSE, (LPARAM)(line + L"\r\n").c_str());
        SendMessageW(g_hHistoryEdit, EM_SCROLLCARET, 0, 0);
    }

    LRESULT CALLBACK InputEditSubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
        if ((uMsg == WM_KEYDOWN || uMsg == WM_CHAR) && wParam == VK_RETURN) {
            if (uMsg == WM_KEYDOWN) {
                SendMessageW(GetParent(hWnd), WM_COMMAND, MAKEWPARAM(IDC_CHAT_SEND, BN_CLICKED), (LPARAM)hWnd);
            }
            return 0;
        } else if (uMsg == WM_SETFOCUS) {
            g_inputHasFocus = true;
            InvalidateRect(GetParent(hWnd), NULL, FALSE);
        } else if (uMsg == WM_KILLFOCUS) {
            g_inputHasFocus = false;
            InvalidateRect(GetParent(hWnd), NULL, FALSE);
        }
        return UiIcons::HandleEditPlaceholder(hWnd, uMsg, wParam, lParam, g_oldEditProc, g_hFontNormal, L"Gửi tin nhắn ở đây");
    }

    void SendCurrentMessage() {
        if (!g_hInputEdit || !g_client) return;

        wchar_t buf[1024] = {0};
        GetWindowTextW(g_hInputEdit, buf, 1024);
        std::wstring wmsg = buf;

        while (!wmsg.empty() && (wmsg.back() == L' ' || wmsg.back() == L'\r' || wmsg.back() == L'\n' || wmsg.back() == L'\t')) {
            wmsg.pop_back();
        }
        size_t first = wmsg.find_first_not_of(L" \t\r\n");
        if (first == std::wstring::npos) return;
        wmsg = wmsg.substr(first);

        std::string utf8Msg = Utils::WideToUtf8(wmsg);
        if (utf8Msg.empty()) return;

        Protocol::ChatMessagePayload payload = {0};
        strncpy_s(payload.sender, "Quản lý", sizeof(payload.sender) - 1);
        strncpy_s(payload.message, utf8Msg.c_str(), sizeof(payload.message) - 1);
        payload.timestamp = GetTickCount64();

        if (g_client->SendPacket(Protocol::MSG_CHAT_MESSAGE, (const char*)&payload, sizeof(payload))) {
            std::wstring timeStr = GetCurrentTimeString();
            AppendMessageToHistory(timeStr + L" Bạn: " + wmsg);
            SetWindowTextW(g_hInputEdit, L"");
            SetFocus(g_hInputEdit);
        }
    }

    LRESULT CALLBACK ChatWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        float scale = GetDpiScale(hwnd);
        int headerH = (int)std::round(56.0f * scale);
        int inputH = (int)std::round(36.0f * scale);
        int pad = (int)std::round(14.0f * scale);
        int gap = (int)std::round(10.0f * scale);
        int btnW = (int)std::round(88.0f * scale);

        switch (msg) {
            case WM_CREATE: {
                g_hBgBrush = CreateSolidBrush(RGB(241, 245, 249));
                g_hWhiteBrush = CreateSolidBrush(RGB(255, 255, 255));

                g_hHistoryEdit = CreateWindowExW(0, L"EDIT", L"",
                    WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_CHAT_HISTORY, GetModuleHandle(NULL), NULL);

                g_hInputEdit = CreateWindowExW(0, L"EDIT", L"",
                    WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_CHAT_INPUT, GetModuleHandle(NULL), NULL);
                SendMessageW(g_hInputEdit, EM_SETCUEBANNER, TRUE, (LPARAM)L"Gửi tin nhắn ở đây");
                g_oldEditProc = (WNDPROC)SetWindowLongPtrW(g_hInputEdit, GWLP_WNDPROC, (LONG_PTR)InputEditSubclassProc);

                g_hBtnSend = CreateWindowExW(0, L"BUTTON", L"Gửi",
                    WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                    0, 0, 0, 0, hwnd, (HMENU)IDC_CHAT_SEND, GetModuleHandle(NULL), NULL);

                g_hFontNormal = CreateFontW((int)(-13.5f * scale), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
                g_hFontBold = CreateFontW((int)(-13.0f * scale), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
                SendMessageW(g_hHistoryEdit, WM_SETFONT, (WPARAM)g_hFontNormal, TRUE);
                SendMessageW(g_hInputEdit, WM_SETFONT, (WPARAM)g_hFontNormal, TRUE);

                EnterCriticalSection(&g_cs);
                for (const auto& line : g_pendingMessages) {
                    AppendMessageToHistory(line);
                }
                g_pendingMessages.clear();
                LeaveCriticalSection(&g_cs);

                SetFocus(g_hInputEdit);
                return 0;
            }

            case WM_GETMINMAXINFO: {
                MINMAXINFO* pMMI = (MINMAXINFO*)lp;
                pMMI->ptMinTrackSize.x = (LONG)std::round(340.0f * scale);
                pMMI->ptMinTrackSize.y = (LONG)std::round(380.0f * scale);
                return 0;
            }

            case WM_SIZE: {
                int w = LOWORD(lp);
                int h = HIWORD(lp);
                int innerPad = (int)std::round(8.0f * scale);

                int historyBoxY = headerH + pad;
                int historyBoxH = h - historyBoxY - inputH - pad * 2;
                if (historyBoxH < 60) historyBoxH = 60;

                MoveWindow(g_hHistoryEdit,
                    pad + innerPad,
                    historyBoxY + innerPad,
                    w - pad * 2 - innerPad * 2,
                    historyBoxH - innerPad * 2,
                    TRUE);

                int inputY = h - inputH - pad;
                int inputBoxW = w - pad * 2 - gap - btnW;
                if (inputBoxW < 100) inputBoxW = 100;

                int editH = (int)std::round(20.0f * scale);
                int editY = inputY + (inputH - editH) / 2;
                MoveWindow(g_hInputEdit,
                    pad + (int)std::round(10.0f * scale),
                    editY,
                    inputBoxW - (int)std::round(20.0f * scale),
                    editH,
                    TRUE);
                MoveWindow(g_hBtnSend, pad + inputBoxW + gap, inputY, btnW, inputH, TRUE);

                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }

            case WM_ERASEBKGND:
                return 1;

            case WM_CTLCOLOREDIT:
            case WM_CTLCOLORSTATIC: {
                HDC hdcCtl = (HDC)wp;
                HWND hCtl = (HWND)lp;
                if (hCtl == g_hHistoryEdit || hCtl == g_hInputEdit) {
                    SetTextColor(hdcCtl, RGB(15, 23, 42));
                    SetBkColor(hdcCtl, RGB(255, 255, 255));
                    return (LRESULT)g_hWhiteBrush;
                }
                break;
            }

            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);
                RECT rc;
                GetClientRect(hwnd, &rc);
                int w = rc.right;
                int h = rc.bottom;

                HDC memDC = CreateCompatibleDC(hdc);
                HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
                HGDIOBJ oldBmp = SelectObject(memDC, memBmp);

                {
                    Gdiplus::Graphics g(memDC);
                    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

                    Gdiplus::SolidBrush bodyBg(Gdiplus::Color(255, 241, 245, 249));
                    g.FillRectangle(&bodyBg, 0, 0, w, h);

                    Gdiplus::SolidBrush headerBg(Gdiplus::Color(255, 30, 41, 59));
                    g.FillRectangle(&headerBg, 0, 0, w, headerH);
                    Gdiplus::Pen headerLine(Gdiplus::Color(255, 51, 65, 85), 1.0f);
                    g.DrawLine(&headerLine, 0.0f, (float)headerH - 1.0f, (float)w, (float)headerH - 1.0f);

                    float iconSz = 26.0f * scale;
                    float iconX = 14.0f * scale;
                    float iconY = ((float)headerH - iconSz) / 2.0f;
                    UiIcons::Draw(g, UiIcons::ICON_CHAT, iconX, iconY, iconSz, iconSz);

                    Gdiplus::FontFamily ff(L"Segoe UI");
                    Gdiplus::Font fontTitle(&ff, 13.0f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                    Gdiplus::Font fontSub(&ff, 10.5f * scale, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

                    Gdiplus::SolidBrush titleBrush(Gdiplus::Color(255, 255, 255, 255));
                    Gdiplus::SolidBrush subBrush(Gdiplus::Color(255, 148, 163, 184));

                    float textX = iconX + iconSz + 10.0f * scale;
                    g.DrawString(L"Trò chuyện nội bộ (In-Session Chat)", -1, &fontTitle, Gdiplus::PointF(textX, 10.0f * scale), &titleBrush);
                    g.DrawString(L"Kết nối trực tiếp hai chiều với máy khách qua LAN", -1, &fontSub, Gdiplus::PointF(textX, 30.0f * scale), &subBrush);

                    Gdiplus::SolidBrush whiteBrush(Gdiplus::Color(255, 255, 255, 255));
                    Gdiplus::Pen cardBorder(Gdiplus::Color(255, 203, 213, 225), 1.0f);

                    int historyBoxY = headerH + pad;
                    int historyBoxH = h - historyBoxY - inputH - pad * 2;
                    if (historyBoxH < 60) historyBoxH = 60;
                    Gdiplus::RectF histRect((float)pad, (float)historyBoxY, (float)(w - pad * 2), (float)historyBoxH);
                    Gdiplus::GraphicsPath histPath;
                    AddRoundRectPath(histPath, histRect, 8.0f * scale);
                    g.FillPath(&whiteBrush, &histPath);
                    g.DrawPath(&cardBorder, &histPath);

                    int inputY = h - inputH - pad;
                    int inputBoxW = w - pad * 2 - gap - btnW;
                    if (inputBoxW < 100) inputBoxW = 100;
                    Gdiplus::RectF inputRect((float)pad, (float)inputY, (float)inputBoxW, (float)inputH);
                    Gdiplus::GraphicsPath inputPath;
                    AddRoundRectPath(inputPath, inputRect, 7.0f * scale);
                    Gdiplus::Pen inputBorder(g_inputHasFocus ? Gdiplus::Color(255, 37, 99, 235) : Gdiplus::Color(255, 203, 213, 225),
                                             g_inputHasFocus ? 1.6f : 1.0f);
                    g.FillPath(&whiteBrush, &inputPath);
                    g.DrawPath(&inputBorder, &inputPath);
                }

                BitBlt(hdc, 0, 0, w, h, memDC, 0, 0, SRCCOPY);
                SelectObject(memDC, oldBmp);
                DeleteObject(memBmp);
                DeleteDC(memDC);

                EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_LBUTTONDOWN: {
                int x = LOWORD(lp);
                int y = HIWORD(lp);
                RECT rc;
                GetClientRect(hwnd, &rc);
                int inputY = rc.bottom - inputH - pad;
                int inputBoxW = rc.right - pad * 2 - gap - btnW;
                if (x >= pad && x <= pad + inputBoxW && y >= inputY && y <= inputY + inputH) {
                    SetFocus(g_hInputEdit);
                }
                break;
            }

            case WM_SETCURSOR: {
                HWND hHit = (HWND)wp;
                if (hHit == g_hBtnSend) {
                    if (g_hHoveredBtn != g_hBtnSend) {
                        g_hHoveredBtn = g_hBtnSend;
                        InvalidateRect(g_hBtnSend, NULL, FALSE);
                    }
                    TRACKMOUSEEVENT tme = { sizeof(TRACKMOUSEEVENT), TME_LEAVE, hwnd, 0 };
                    TrackMouseEvent(&tme);
                    SetCursor(LoadCursorW(NULL, IDC_HAND));
                    return TRUE;
                } else if (g_hHoveredBtn == g_hBtnSend) {
                    g_hHoveredBtn = NULL;
                    InvalidateRect(g_hBtnSend, NULL, FALSE);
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
                if (!pDIS || pDIS->CtlID != IDC_CHAT_SEND) break;

                bool isHover = (pDIS->hwndItem == g_hHoveredBtn);
                bool isPressed = (pDIS->itemState & ODS_SELECTED) != 0;
                Gdiplus::Graphics g(pDIS->hDC);
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

                Gdiplus::RectF outer((float)pDIS->rcItem.left, (float)pDIS->rcItem.top,
                                     (float)(pDIS->rcItem.right - pDIS->rcItem.left),
                                     (float)(pDIS->rcItem.bottom - pDIS->rcItem.top));
                Gdiplus::SolidBrush bgClear(Gdiplus::Color(255, 241, 245, 249));
                g.FillRectangle(&bgClear, outer);

                Gdiplus::RectF r(outer.X + 0.5f, outer.Y + 0.5f, outer.Width - 1.5f, outer.Height - 1.5f);
                Gdiplus::GraphicsPath path;
                AddRoundRectPath(path, r, 7.0f * scale);

                Gdiplus::Color fill = isPressed ? Gdiplus::Color(255, 30, 58, 138) :
                                      (isHover  ? Gdiplus::Color(255, 29, 78, 216) :
                                                  Gdiplus::Color(255, 37, 99, 235));
                Gdiplus::SolidBrush fillBrush(fill);
                g.FillPath(&fillBrush, &path);

                Gdiplus::FontFamily ff(L"Segoe UI");
                Gdiplus::Font font(&ff, 12.5f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 255, 255, 255));
                UiIcons::DrawButtonContent(g, UiIcons::ICON_SEND_WHITE, L"Gửi", font, r, textBrush, 15.0f * scale, 6.0f * scale);
                return TRUE;
            }

            case WM_COMMAND: {
                int id = LOWORD(wp);
                int code = HIWORD(wp);
                if (id == IDC_CHAT_SEND && code == BN_CLICKED) {
                    SendCurrentMessage();
                    return 0;
                }
                break;
            }

            case WM_CHAT_NEW_MESSAGE: {
                EnterCriticalSection(&g_cs);
                for (const auto& line : g_pendingMessages) {
                    AppendMessageToHistory(line);
                }
                g_pendingMessages.clear();
                LeaveCriticalSection(&g_cs);
                return 0;
            }

            case WM_SETFOCUS:
                if (g_hInputEdit) SetFocus(g_hInputEdit);
                return 0;

            case WM_CLOSE:
                ShowWindow(hwnd, SW_HIDE);
                return 0;

            case WM_DESTROY:
                g_hChatWnd = NULL;
                g_hHistoryEdit = NULL;
                g_hInputEdit = NULL;
                g_hBtnSend = NULL;
                g_hHoveredBtn = NULL;
                if (g_hFontNormal) { DeleteObject(g_hFontNormal); g_hFontNormal = NULL; }
                if (g_hFontBold) { DeleteObject(g_hFontBold); g_hFontBold = NULL; }
                if (g_hBgBrush) { DeleteObject(g_hBgBrush); g_hBgBrush = NULL; }
                if (g_hWhiteBrush) { DeleteObject(g_hWhiteBrush); g_hWhiteBrush = NULL; }
                return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

namespace ChatWindow {

    void Show(HWND hParent, TcpClient* client) {
        if (!g_csInit) {
            InitializeCriticalSection(&g_cs);
            g_csInit = true;
        }

        g_hParentWnd = hParent;
        g_client = client;
        g_unreadCount = 0;

        if (g_hParentWnd) InvalidateRect(g_hParentWnd, NULL, FALSE);

        if (!g_hChatWnd || !IsWindow(g_hChatWnd)) {
            WNDCLASSEXW wc = {};
            wc.cbSize = sizeof(WNDCLASSEXW);
            wc.lpfnWndProc = ChatWndProc;
            wc.hInstance = GetModuleHandleW(NULL);
            wc.lpszClassName = L"ManagerChatClassW";
            wc.hCursor = LoadCursor(NULL, IDC_ARROW);
            wc.hIcon = LoadAppIcon(wc.hInstance, false);
            wc.hIconSm = LoadAppIcon(wc.hInstance, true);
            RegisterClassExW(&wc);

            float scale = 1.0f;
            HDC hdc = GetDC(NULL);
            if (hdc) {
                scale = (float)GetDeviceCaps(hdc, LOGPIXELSY) / 96.0f;
                ReleaseDC(NULL, hdc);
            }

            int w = (int)std::round(400.0f * scale);
            int h = (int)std::round(490.0f * scale);

            int posX = 100, posY = 100;
            if (hParent && IsWindow(hParent)) {
                RECT pr;
                GetWindowRect(hParent, &pr);
                posX = pr.right - w - (int)(24 * scale);
                posY = pr.bottom - h - (int)(48 * scale);
            }
            if (posX < 20) posX = 20;
            if (posY < 20) posY = 20;

            g_hChatWnd = CreateWindowExW(WS_EX_TOPMOST, L"ManagerChatClassW", L"Trò chuyện nội bộ",
                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_VISIBLE,
                posX, posY, w, h, hParent, NULL, GetModuleHandle(NULL), NULL);
        } else {
            ShowWindow(g_hChatWnd, SW_SHOW);
            SetForegroundWindow(g_hChatWnd);
            if (g_hInputEdit) SetFocus(g_hInputEdit);
        }
    }

    void Hide() {
        if (g_hChatWnd && IsWindow(g_hChatWnd)) {
            ShowWindow(g_hChatWnd, SW_HIDE);
        }
    }

    void Toggle(HWND hParent, TcpClient* client) {
        if (IsOpen()) {
            Hide();
        } else {
            Show(hParent, client);
        }
    }

    bool IsOpen() {
        return (g_hChatWnd && IsWindow(g_hChatWnd) && IsWindowVisible(g_hChatWnd));
    }

    int GetUnreadCount() {
        return g_unreadCount;
    }

    void OnMessageReceived(const Protocol::ChatMessagePayload& msg) {
        if (!g_csInit) {
            InitializeCriticalSection(&g_cs);
            g_csInit = true;
        }

        std::wstring timeStr = GetCurrentTimeString();
        std::string senderStr = (strlen(msg.sender) > 0) ? msg.sender : "Máy khách";
        std::wstring senderW = Utils::Utf8ToWide(senderStr);
        std::wstring contentW = Utils::Utf8ToWide(msg.message);

        std::wstring formattedLine = timeStr + L" " + senderW + L": " + contentW;

        EnterCriticalSection(&g_cs);
        g_pendingMessages.push_back(formattedLine);
        LeaveCriticalSection(&g_cs);

        if (g_hChatWnd && IsWindow(g_hChatWnd)) {
            PostMessageW(g_hChatWnd, WM_CHAT_NEW_MESSAGE, 0, 0);
        }

        if (!IsOpen() || GetForegroundWindow() != g_hChatWnd) {
            g_unreadCount++;
            MessageBeep(MB_ICONASTERISK);
            if (g_hParentWnd) InvalidateRect(g_hParentWnd, NULL, FALSE);
        }
    }

    void Cleanup() {
        if (g_hChatWnd && IsWindow(g_hChatWnd)) {
            DestroyWindow(g_hChatWnd);
            g_hChatWnd = NULL;
        }
        g_pendingMessages.clear();
        g_unreadCount = 0;
    }
}
