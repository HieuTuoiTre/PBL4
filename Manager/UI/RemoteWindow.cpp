#include "RemoteWindow.h"
#include "UiIcons.h"
#include "InputHandler.h"
#include "TaskManagerWindow.h"
#include "FileExplorerWindow.h"
#include "ChatWindow.h"
#include "../Core/RfbClientSession.h"
#include "../Media/AudioPlayer.h"
#include "../../Shared/AppIcon.h"
#include "../../Shared/ClipboardManager.h"
#include "../../Shared/Utils.h"
#include <gdiplus.h>
#include <turbojpeg.h>
#include <string>
#include <vector>
#include <cmath>
#include <algorithm>
#include <cstring>
#include <atomic>
#include <memory>

namespace {
    HWND g_hwnd = NULL;
    HWND g_hVideoWnd = NULL;
    TcpClient* g_client = nullptr;

    std::vector<uint32_t> g_framePixels;
    std::vector<uint32_t> g_decodedRect;
    std::vector<uint32_t> g_paintPixels;
    int g_frameWidth = 0;
    int g_frameHeight = 0;
    BITMAPINFO g_bmi = {};

    tjhandle g_tjDecompressor = nullptr;
    CRITICAL_SECTION g_cs;
    static bool g_csInitialized = false;

    void EnsureCriticalSection() {
        if (!g_csInitialized) {
            InitializeCriticalSection(&g_cs);
            g_csInitialized = true;
        }
    }

    constexpr UINT WM_USER_NEW_FRAME          = WM_USER + 101;
    constexpr UINT WM_USER_CONNECTION_LOST    = WM_USER + 102;
    constexpr UINT WM_USER_RECONNECT_PROGRESS = WM_USER + 103;
    constexpr UINT WM_USER_RECONNECT_SUCCESS  = WM_USER + 104;
    constexpr UINT WM_USER_RECONNECT_FAILED   = WM_USER + 105;
    constexpr UINT WM_USER_SESSION_TERMINATED = WM_USER + 106;

    static std::atomic<bool> g_paintPending(false);
    std::atomic<bool> g_isReconnecting(false);
    int g_reconnectAttempt = 0;
    int g_reconnectMaxAttempts = 10;
    RECT g_cancelBtnRect = {};
    bool g_cancelBtnHover = false;
    std::function<void()> g_onStartReconnect;
    std::function<void()> g_onCancelSession;

    std::atomic<int> g_streamFrameCount(0);
    std::atomic<int> g_renderFrameCount(0);
    std::atomic<int> g_streamFps(0);
    std::atomic<int> g_renderFps(30);
    std::atomic<uint64_t> g_lastFrameTimeMs(0);

    int GetFrameWidth() { return g_frameWidth; }
    int GetFrameHeight() { return g_frameHeight; }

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

    int GetToolbarHeight(HWND hwnd) {
        return (int)std::round(46.0f * GetDpiScale(hwnd));
    }

    constexpr UINT_PTR TIMER_FPS_ID = 1;
    constexpr UINT_PTR TIMER_BTN_FLASH_ID = 2;
    constexpr UINT_PTR TIMER_AUDIO_FLASH_ID = 1;
    constexpr UINT_PTR TIMER_AUDIO_REPEAT_ID = 2;

    enum ToolbarButtonId {
        BTN_NONE = 0,
        BTN_MODE,
        BTN_FULLSCREEN,
        BTN_WIN_KEY,
        BTN_CHAT,
        BTN_FILE_EXP,
        BTN_TASK_MGR,
        BTN_MUTE
    };

    enum AudioPopupItem {
        AUDIO_NONE = 0,
        AUDIO_VOL_UP,
        AUDIO_VOL_DOWN,
        AUDIO_MUTE
    };

    struct ToolbarButton {
        ToolbarButtonId id;
        Gdiplus::RectF rect;
        std::wstring text;
        std::wstring hint;
        bool isSpecial;
    };

    ToolbarButtonId g_pressedBtn = BTN_NONE;
    ToolbarButtonId g_flashBtn = BTN_NONE;

    HWND g_hAudioPopup = NULL;
    AudioPopupItem g_audioPressedItem = AUDIO_NONE;
    AudioPopupItem g_audioFlashItem = AUDIO_NONE;
    uint64_t g_audioPopupHiddenMs = 0;
    uint64_t g_audioHoldStartMs = 0;
    bool g_audioSuppressToggle = false;

    bool g_isFullscreen = false;
    WINDOWPLACEMENT g_prevPlacement = { sizeof(WINDOWPLACEMENT) };
    LONG_PTR g_prevStyle = 0;

    void ToggleFullscreenInternal(HWND hwnd);
    void HideAudioPopup();
    void DestroyAudioPopup();
    void RefreshAudioPopup();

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

    void DrawSoftGlow(Gdiplus::Graphics& g, const Gdiplus::RectF& rect, float radius, Gdiplus::Color rgb, float scale) {
        const float expands[3] = { 1.4f, 2.8f, 4.2f };
        const BYTE alphas[3] = { 62, 30, 13 };
        Gdiplus::GraphicsPath glowPath;
        for (int i = 0; i < 3; ++i) {
            float e = expands[i] * scale;
            Gdiplus::RectF gr(rect.X - e, rect.Y - e, rect.Width + e * 2.0f, rect.Height + e * 2.0f);
            AddRoundRectPath(glowPath, gr, radius + e * 0.6f);
            Gdiplus::Pen glowPen(Gdiplus::Color(alphas[i], rgb.GetR(), rgb.GetG(), rgb.GetB()), 1.4f * scale);
            g.DrawPath(&glowPen, &glowPath);
        }
    }

    bool IsAudioPopupOpen() {
        return g_hAudioPopup && IsWindow(g_hAudioPopup) && IsWindowVisible(g_hAudioPopup);
    }

    void InvalidateToolbar() {
        if (!g_hwnd || !IsWindow(g_hwnd)) return;
        RECT r;
        GetClientRect(g_hwnd, &r);
        RECT tbRect = { 0, 0, r.right, GetToolbarHeight(g_hwnd) };
        InvalidateRect(g_hwnd, &tbRect, FALSE);
        UpdateWindow(g_hwnd);
    }

    std::vector<ToolbarButton> BuildToolbarButtons(HWND hwnd, int clientWidth, int tbHeight) {
        std::vector<ToolbarButton> buttons;
        float scale = GetDpiScale(hwnd);
        float gap = 6.0f * scale;
        float btnHeight = 30.0f * scale;
        float btnY = (float)(tbHeight - btnHeight) / 2.0f;
        float curX = 12.0f * scale;

        bool isCtrl = InputHandler::IsControlling();
        std::wstring modeText = isCtrl ? L"Đang điều khiển" : L"Chỉ xem";
        std::wstring modeHint = L"Ctrl+Alt";
        float btnModeW = (float)std::round((isCtrl ? 148.0f : 102.0f) * scale);
        buttons.push_back({ BTN_MODE, Gdiplus::RectF(curX, btnY, btnModeW, btnHeight), modeText, modeHint, true });
        curX += btnModeW + gap;

        std::wstring fsText = g_isFullscreen ? L"Thu nhỏ" : L"Toàn màn hình";
        float btnFsW = (float)std::round((g_isFullscreen ? 102.0f : 136.0f) * scale);
        buttons.push_back({ BTN_FULLSCREEN, Gdiplus::RectF(curX, btnY, btnFsW, btnHeight), fsText, L"F11 / Esc", g_isFullscreen });
        curX += btnFsW + gap;

        float btnWinW = (float)std::round(102.0f * scale);
        buttons.push_back({ BTN_WIN_KEY, Gdiplus::RectF(curX, btnY, btnWinW, btnHeight), L"Phím Win", L"", false });
        curX += btnWinW + gap;

        int unread = ChatWindow::GetUnreadCount();
        std::wstring chatText = (unread > 0) ? (L"Trò chuyện (" + std::to_wstring(unread) + L")") : L"Trò chuyện";
        std::wstring chatHint = L"Ctrl+T";
        float btnChatW = (float)std::round((unread > 0 ? 132.0f : 110.0f) * scale);
        bool isChatActive = (unread > 0 || ChatWindow::IsOpen());
        buttons.push_back({ BTN_CHAT, Gdiplus::RectF(curX, btnY, btnChatW, btnHeight), chatText, chatHint, isChatActive });
        curX += btnChatW + gap;

        float btnFileW = (float)std::round(94.0f * scale);
        buttons.push_back({ BTN_FILE_EXP, Gdiplus::RectF(curX, btnY, btnFileW, btnHeight), L"Tệp tin", L"Ctrl+E", false });
        curX += btnFileW + gap;

        float btnTaskW = (float)std::round(106.0f * scale);
        buttons.push_back({ BTN_TASK_MGR, Gdiplus::RectF(curX, btnY, btnTaskW, btnHeight), L"Tiến trình", L"Ctrl+Tab", false });
        curX += btnTaskW + gap;

        bool isMuted = AudioPlayer::IsMuted();
        std::wstring muteText = isMuted ? L"Tắt tiếng" : L"Âm thanh";
        float btnMuteW = (float)std::round(108.0f * scale);
        buttons.push_back({ BTN_MUTE, Gdiplus::RectF(curX, btnY, btnMuteW, btnHeight), muteText, L"Ctrl+M", isMuted });
        curX += btnMuteW + gap;

        return buttons;
    }

    ToolbarButtonId HitTestToolbar(HWND hwnd, int x, int y, int clientWidth, int tbHeight) {
        if (y < 0 || y >= tbHeight) return BTN_NONE;
        float scale = GetDpiScale(hwnd);
        float maxRight = (float)clientWidth - 162.0f * scale;
        auto buttons = BuildToolbarButtons(hwnd, clientWidth, tbHeight);
        Gdiplus::PointF pt((float)x, (float)y);
        for (const auto& btn : buttons) {
            if (btn.rect.GetRight() > maxRight) continue;
            if (btn.id != BTN_NONE && btn.rect.Contains(pt)) {
                return btn.id;
            }
        }
        return BTN_NONE;
    }

    void RenderToolbar(HWND hwnd, HDC hdc, const RECT& r, int tbHeight) {
        float scale = GetDpiScale(hwnd);
        int width = r.right;
        if (width <= 0 || tbHeight <= 0) return;

        Gdiplus::Bitmap memBmp(width, tbHeight, PixelFormat32bppPARGB);
        Gdiplus::Graphics g(&memBmp);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        Gdiplus::SolidBrush bgBrush(Gdiplus::Color(255, 24, 25, 30));
        g.FillRectangle(&bgBrush, 0, 0, width, tbHeight);

        Gdiplus::Pen borderPen(Gdiplus::Color(255, 45, 47, 56), 1.0f);
        g.DrawLine(&borderPen, 0.0f, (float)(tbHeight - 1), (float)width, (float)(tbHeight - 1));

        auto buttons = BuildToolbarButtons(hwnd, width, tbHeight);

        Gdiplus::FontFamily fontFamily(L"Segoe UI");
        Gdiplus::Font fontBtn(&fontFamily, 12.0f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font fontVol(&fontFamily, 12.0f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);

        Gdiplus::StringFormat sfCenter;
        sfCenter.SetAlignment(Gdiplus::StringAlignmentCenter);
        sfCenter.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        sfCenter.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsNoClip);

        Gdiplus::GraphicsPath path;
        float radius = 6.0f * scale;
        float badgeW = 140.0f * scale;
        float badgeH = 30.0f * scale;
        float badgeX = (float)width - badgeW - (12.0f * scale);
        float badgeY = (float)(tbHeight - badgeH) / 2.0f;

        for (const auto& btn : buttons) {
            if (btn.rect.GetRight() > badgeX - (10.0f * scale)) continue;

            AddRoundRectPath(path, btn.rect, radius);

            if (btn.id == BTN_NONE) {
                Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 200, 205, 215));
                g.DrawString(btn.text.c_str(), -1, &fontVol, btn.rect, &sfCenter, &textBrush);
                continue;
            }

            bool isGlowing = (g_pressedBtn == btn.id || g_flashBtn == btn.id);

            Gdiplus::Color fillColor;
            Gdiplus::Color borderColor;
            Gdiplus::Color textColor;
            Gdiplus::Color glowColor(255, 147, 197, 253);

            if (btn.id == BTN_MODE) {
                bool isCtrl = InputHandler::IsControlling();
                if (isCtrl) {
                    fillColor = isGlowing ? Gdiplus::Color(255, 26, 86, 48) : Gdiplus::Color(255, 16, 58, 31);
                    borderColor = isGlowing ? Gdiplus::Color(255, 110, 231, 183) : Gdiplus::Color(255, 34, 197, 94);
                    textColor = isGlowing ? Gdiplus::Color(255, 220, 252, 231) : Gdiplus::Color(255, 134, 239, 172);
                    glowColor = Gdiplus::Color(255, 74, 222, 128);
                } else {
                    fillColor = isGlowing ? Gdiplus::Color(255, 58, 62, 76) : Gdiplus::Color(255, 38, 40, 48);
                    borderColor = isGlowing ? Gdiplus::Color(255, 147, 197, 253) : Gdiplus::Color(255, 75, 80, 95);
                    textColor = isGlowing ? Gdiplus::Color(255, 248, 250, 252) : Gdiplus::Color(255, 160, 165, 180);
                }
            } else if (btn.id == BTN_MUTE && AudioPlayer::IsMuted()) {
                fillColor = isGlowing ? Gdiplus::Color(255, 98, 34, 34) : Gdiplus::Color(255, 68, 24, 24);
                borderColor = isGlowing ? Gdiplus::Color(255, 252, 165, 165) : Gdiplus::Color(255, 239, 68, 68);
                textColor = isGlowing ? Gdiplus::Color(255, 254, 226, 226) : Gdiplus::Color(255, 252, 165, 165);
                glowColor = Gdiplus::Color(255, 248, 113, 113);
            } else if (btn.id == BTN_MUTE && IsAudioPopupOpen()) {
                fillColor = isGlowing ? Gdiplus::Color(255, 54, 64, 92) : Gdiplus::Color(255, 38, 46, 68);
                borderColor = isGlowing ? Gdiplus::Color(255, 147, 197, 253) : Gdiplus::Color(255, 96, 165, 250);
                textColor = Gdiplus::Color(255, 255, 255, 255);
            } else if (btn.id == BTN_CHAT && btn.isSpecial) {
                fillColor = isGlowing ? Gdiplus::Color(255, 59, 130, 246) : Gdiplus::Color(255, 29, 78, 216);
                borderColor = isGlowing ? Gdiplus::Color(255, 191, 219, 254) : Gdiplus::Color(255, 96, 165, 250);
                textColor = Gdiplus::Color(255, 255, 255, 255);
            } else {
                fillColor = isGlowing ? Gdiplus::Color(255, 58, 62, 76) : Gdiplus::Color(255, 38, 40, 48);
                borderColor = isGlowing ? Gdiplus::Color(255, 147, 197, 253) : Gdiplus::Color(255, 58, 61, 74);
                textColor = isGlowing ? Gdiplus::Color(255, 255, 255, 255) : Gdiplus::Color(255, 220, 224, 232);
            }

            if (isGlowing) {
                DrawSoftGlow(g, btn.rect, radius, glowColor, scale);
            }

            Gdiplus::SolidBrush fillBrush(fillColor);
            g.FillPath(&fillBrush, &path);
            Gdiplus::Pen pen(borderColor, isGlowing ? 1.2f : 1.0f);
            g.DrawPath(&pen, &path);

            Gdiplus::SolidBrush textBrush(textColor);

            UiIcons::IconId iconId = UiIcons::ICON_COUNT;
            if (btn.id == BTN_MODE) {
                iconId = InputHandler::IsControlling() ? UiIcons::ICON_CONTROL : UiIcons::ICON_VIEW_ONLY;
            } else if (btn.id == BTN_FULLSCREEN) {
                iconId = g_isFullscreen ? UiIcons::ICON_EXIT_FULLSCREEN : UiIcons::ICON_FULLSCREEN;
            } else if (btn.id == BTN_WIN_KEY) {
                iconId = UiIcons::ICON_WINDOWS_KEY;
            } else if (btn.id == BTN_CHAT) {
                iconId = UiIcons::ICON_CHAT;
            } else if (btn.id == BTN_FILE_EXP) {
                iconId = UiIcons::ICON_FOLDER;
            } else if (btn.id == BTN_TASK_MGR) {
                iconId = UiIcons::ICON_TASK_MGR;
            } else if (btn.id == BTN_MUTE) {
                iconId = AudioPlayer::IsMuted() ? UiIcons::ICON_VOLUME_MUTE : UiIcons::ICON_VOLUME_ON;
            }

            if (iconId != UiIcons::ICON_COUNT) {
                UiIcons::DrawButtonContent(g, iconId, btn.text.c_str(), fontBtn, btn.rect, textBrush, 16.0f * scale, 6.0f * scale);
            } else {
                g.DrawString(btn.text.c_str(), -1, &fontBtn, btn.rect, &sfCenter, &textBrush);
            }
        }

        Gdiplus::RectF badgeRect(badgeX, badgeY, badgeW, badgeH);

        AddRoundRectPath(path, badgeRect, radius);
        Gdiplus::SolidBrush badgeBg(Gdiplus::Color(255, 18, 19, 23));
        g.FillPath(&badgeBg, &path);
        Gdiplus::Pen badgeBorder(Gdiplus::Color(255, 42, 44, 54), 1.0f);
        g.DrawPath(&badgeBorder, &path);

        Gdiplus::Color dotColor;
        std::wstring fpsStr;

        int streamFps = g_streamFps.load();
        uint64_t nowMs = GetTickCount64();
        uint64_t lastFrameMs = g_lastFrameTimeMs.load(std::memory_order_relaxed);
        uint64_t msSinceLastFrame = (lastFrameMs > 0 && nowMs >= lastFrameMs) ? (nowMs - lastFrameMs) : 0;

        // Nhận diện trạng thái màn hình tĩnh thông minh:
        // Nếu trong 400ms qua không có frame mới (hoặc streamFps == 0), coi là màn hình tĩnh (Eco Mode).
        // Tránh hiện tượng nhấp nháy đèn cam hoặc báo ảo "2-3 FPS" khi người dùng vừa dừng tay.
        bool isStaticScreen = (streamFps == 0) || (streamFps <= 5 && msSinceLastFrame >= 350) || (msSinceLastFrame >= 500);

        if (isStaticScreen) {
            dotColor = Gdiplus::Color(255, 56, 189, 248); // Cyan: Màn hình tĩnh / đồng bộ tuyệt đối (Eco)
            fpsStr = L"30 FPS (Tĩnh)";
        } else {
            if (streamFps >= 20) {
                dotColor = Gdiplus::Color(255, 34, 197, 94); // Xanh lá: Mượt mà 30 FPS
            } else if (streamFps >= 10) {
                dotColor = Gdiplus::Color(255, 245, 158, 11); // Vàng cam: Mạng trung bình
            } else {
                dotColor = Gdiplus::Color(255, 239, 68, 68); // Đỏ: Nghẽn mạng khi đang chuyển động
            }
            fpsStr = std::to_wstring(streamFps) + L" FPS";
        }

        Gdiplus::SolidBrush dotBrush(dotColor);
        float dotSize = 7.0f * scale;
        float dotX = badgeX + 10.0f * scale;
        float dotY = badgeY + (badgeH - dotSize) / 2.0f;
        g.FillEllipse(&dotBrush, dotX, dotY, dotSize, dotSize);

        Gdiplus::RectF fpsTextRect(dotX + dotSize + 6.0f * scale, badgeY, badgeW - dotSize - 16.0f * scale, badgeH);
        Gdiplus::StringFormat sfLeft;
        sfLeft.SetAlignment(Gdiplus::StringAlignmentNear);
        sfLeft.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        Gdiplus::SolidBrush fpsTextBrush(Gdiplus::Color(255, 215, 220, 230));
        g.DrawString(fpsStr.c_str(), -1, &fontBtn, fpsTextRect, &sfLeft, &fpsTextBrush);

        Gdiplus::Graphics targetG(hdc);
        targetG.DrawImage(&memBmp, 0, 0, width, tbHeight);
    }

    void GetAudioPopupItemRects(float scale, Gdiplus::RectF& rcUp, Gdiplus::RectF& rcDown, Gdiplus::RectF& rcMute) {
        float pad = 12.0f * scale;
        float itemW = 190.0f * scale;
        float itemH = 34.0f * scale;
        rcUp = Gdiplus::RectF(pad, 50.0f * scale, itemW, itemH);
        rcDown = Gdiplus::RectF(pad, 90.0f * scale, itemW, itemH);
        rcMute = Gdiplus::RectF(pad, 138.0f * scale, itemW, itemH);
    }

    AudioPopupItem HitTestAudioPopup(HWND hwnd, int x, int y) {
        float scale = GetDpiScale(hwnd);
        Gdiplus::RectF rcUp, rcDown, rcMute;
        GetAudioPopupItemRects(scale, rcUp, rcDown, rcMute);
        Gdiplus::PointF pt((float)x, (float)y);
        if (rcUp.Contains(pt)) return AUDIO_VOL_UP;
        if (rcDown.Contains(pt)) return AUDIO_VOL_DOWN;
        if (rcMute.Contains(pt)) return AUDIO_MUTE;
        return AUDIO_NONE;
    }

    bool IsCursorOverAudioButton() {
        if (!g_hwnd || !IsWindow(g_hwnd)) return false;
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(g_hwnd, &pt);
        RECT r;
        GetClientRect(g_hwnd, &r);
        int tbH = GetToolbarHeight(g_hwnd);
        return HitTestToolbar(g_hwnd, pt.x, pt.y, r.right, tbH) == BTN_MUTE;
    }

    bool StepAudioVolume(int delta) {
        int cur = (int)std::round(AudioPlayer::GetVolume() * 100.0f);
        int next = std::clamp(cur + delta, 0, 100);
        if (next == cur) return false;
        AudioPlayer::SetVolume((float)next / 100.0f);
        return true;
    }

    UINT GetAudioRepeatIntervalMs(uint64_t elapsedMs) {
        if (elapsedMs < 700) return 130;
        if (elapsedMs < 1200) return 75;
        if (elapsedMs < 1800) return 42;
        if (elapsedMs < 2400) return 24;
        return 15;
    }

    void HideAudioPopup() {
        if (g_hAudioPopup && IsWindow(g_hAudioPopup)) {
            KillTimer(g_hAudioPopup, TIMER_AUDIO_FLASH_ID);
            KillTimer(g_hAudioPopup, TIMER_AUDIO_REPEAT_ID);
            bool wasVisible = IsWindowVisible(g_hAudioPopup) != FALSE;
            g_audioPressedItem = AUDIO_NONE;
            g_audioFlashItem = AUDIO_NONE;
            g_audioHoldStartMs = 0;
            ShowWindow(g_hAudioPopup, SW_HIDE);
            if (wasVisible) {
                if (IsCursorOverAudioButton()) {
                    g_audioPopupHiddenMs = GetTickCount64();
                } else {
                    g_audioPopupHiddenMs = 0;
                }
                InvalidateToolbar();
            }
        }
    }

    void DestroyAudioPopup() {
        if (g_hAudioPopup && IsWindow(g_hAudioPopup)) {
            KillTimer(g_hAudioPopup, TIMER_AUDIO_FLASH_ID);
            KillTimer(g_hAudioPopup, TIMER_AUDIO_REPEAT_ID);
            DestroyWindow(g_hAudioPopup);
        }
        g_hAudioPopup = NULL;
        g_audioPressedItem = AUDIO_NONE;
        g_audioFlashItem = AUDIO_NONE;
        g_audioHoldStartMs = 0;
    }

    void RefreshAudioPopup() {
        if (IsAudioPopupOpen()) {
            InvalidateRect(g_hAudioPopup, NULL, FALSE);
            UpdateWindow(g_hAudioPopup);
        }
    }

    void RenderAudioPopup(HWND hwnd, HDC hdc) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0) return;

        float scale = GetDpiScale(hwnd);
        Gdiplus::Bitmap memBmp(w, h, PixelFormat32bppPARGB);
        Gdiplus::Graphics g(&memBmp);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        float outerR = 10.0f * scale;
        Gdiplus::RectF bgRect(0.5f, 0.5f, (float)w - 1.5f, (float)h - 1.5f);
        Gdiplus::GraphicsPath bgPath;
        AddRoundRectPath(bgPath, bgRect, outerR);
        Gdiplus::SolidBrush bgBrush(Gdiplus::Color(255, 26, 28, 35));
        g.FillPath(&bgBrush, &bgPath);
        Gdiplus::Pen bgBorder(Gdiplus::Color(255, 62, 66, 80), 1.0f);
        g.DrawPath(&bgBorder, &bgPath);

        bool isMuted = AudioPlayer::IsMuted();
        int volPercent = (int)std::round(AudioPlayer::GetVolume() * 100.0f);
        if (volPercent < 0) volPercent = 0;
        if (volPercent > 100) volPercent = 100;

        float pad = 12.0f * scale;
        float innerW = 190.0f * scale;

        Gdiplus::FontFamily ff(L"Segoe UI");
        Gdiplus::Font fontLbl(&ff, 11.5f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font fontVal(&ff, 12.0f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font fontItem(&ff, 12.5f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font fontSign(&ff, 14.0f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);

        Gdiplus::StringFormat sfLeft;
        sfLeft.SetAlignment(Gdiplus::StringAlignmentNear);
        sfLeft.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        sfLeft.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

        Gdiplus::StringFormat sfRight;
        sfRight.SetAlignment(Gdiplus::StringAlignmentFar);
        sfRight.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        sfRight.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

        Gdiplus::SolidBrush lblBrush(Gdiplus::Color(255, 148, 163, 184));
        Gdiplus::SolidBrush valBrush(isMuted ? Gdiplus::Color(255, 252, 165, 165) : Gdiplus::Color(255, 226, 232, 240));
        Gdiplus::RectF hdrRect(pad, 10.0f * scale, innerW, 18.0f * scale);
        g.DrawString(L"Âm lượng", -1, &fontLbl, hdrRect, &sfLeft, &lblBrush);
        std::wstring valStr = isMuted ? L"Đã tắt" : (std::to_wstring(volPercent) + L"%");
        g.DrawString(valStr.c_str(), -1, &fontVal, hdrRect, &sfRight, &valBrush);

        float barY = 33.0f * scale;
        float barH = 6.0f * scale;
        Gdiplus::RectF trackRect(pad, barY, innerW, barH);
        Gdiplus::GraphicsPath trackPath;
        AddRoundRectPath(trackPath, trackRect, barH / 2.0f);
        Gdiplus::SolidBrush trackBrush(Gdiplus::Color(255, 42, 45, 56));
        g.FillPath(&trackBrush, &trackPath);

        float fillW = isMuted ? 0.0f : (innerW * (float)volPercent / 100.0f);
        if (fillW > 0.0f) {
            if (fillW < barH) fillW = barH;
            if (fillW > innerW) fillW = innerW;
            Gdiplus::RectF fillRect(pad, barY, fillW, barH);
            Gdiplus::GraphicsPath fillPath;
            AddRoundRectPath(fillPath, fillRect, barH / 2.0f);
            Gdiplus::SolidBrush barBrush(Gdiplus::Color(255, 59, 130, 246));
            g.FillPath(&barBrush, &fillPath);
        }

        Gdiplus::RectF rcUp, rcDown, rcMute;
        GetAudioPopupItemRects(scale, rcUp, rcDown, rcMute);

        auto drawRow = [&](AudioPopupItem item, const Gdiplus::RectF& rect, UiIcons::IconId icon, const wchar_t* label, const wchar_t* sign, bool isDanger, bool isSuccess) {
            bool isGlowing = (g_audioPressedItem == item || g_audioFlashItem == item);
            float r = 6.0f * scale;
            Gdiplus::Color fill(255, 38, 40, 48);
            Gdiplus::Color border(255, 58, 61, 74);
            Gdiplus::Color text(255, 226, 232, 240);
            Gdiplus::Color signCol(255, 148, 163, 184);
            Gdiplus::Color glow(255, 147, 197, 253);

            if (isDanger) {
                fill = isGlowing ? Gdiplus::Color(255, 98, 34, 34) : Gdiplus::Color(255, 62, 26, 28);
                border = isGlowing ? Gdiplus::Color(255, 252, 165, 165) : Gdiplus::Color(255, 127, 45, 48);
                text = isGlowing ? Gdiplus::Color(255, 254, 226, 226) : Gdiplus::Color(255, 252, 165, 165);
                glow = Gdiplus::Color(255, 248, 113, 113);
            } else if (isSuccess) {
                fill = isGlowing ? Gdiplus::Color(255, 26, 86, 48) : Gdiplus::Color(255, 16, 58, 31);
                border = isGlowing ? Gdiplus::Color(255, 110, 231, 183) : Gdiplus::Color(255, 34, 197, 94);
                text = isGlowing ? Gdiplus::Color(255, 220, 252, 231) : Gdiplus::Color(255, 134, 239, 172);
                glow = Gdiplus::Color(255, 74, 222, 128);
            } else if (isGlowing) {
                fill = Gdiplus::Color(255, 58, 62, 76);
                border = Gdiplus::Color(255, 147, 197, 253);
                text = Gdiplus::Color(255, 255, 255, 255);
                signCol = Gdiplus::Color(255, 226, 232, 240);
            }

            if (isGlowing) {
                DrawSoftGlow(g, rect, r, glow, scale);
            }

            Gdiplus::GraphicsPath rp;
            AddRoundRectPath(rp, rect, r);
            Gdiplus::SolidBrush fb(fill);
            g.FillPath(&fb, &rp);
            Gdiplus::Pen bp(border, isGlowing ? 1.2f : 1.0f);
            g.DrawPath(&bp, &rp);

            float iconSz = 16.0f * scale;
            UiIcons::Draw(g, icon, rect.X + 10.0f * scale, rect.Y + (rect.Height - iconSz) / 2.0f, iconSz, iconSz);

            Gdiplus::SolidBrush tb(text);
            Gdiplus::RectF tr(rect.X + 34.0f * scale, rect.Y, rect.Width - 60.0f * scale, rect.Height);
            g.DrawString(label, -1, &fontItem, tr, &sfLeft, &tb);

            if (sign && sign[0] != L'\0') {
                Gdiplus::SolidBrush sb(signCol);
                Gdiplus::RectF sr(rect.X, rect.Y, rect.Width - 11.0f * scale, rect.Height);
                g.DrawString(sign, -1, &fontSign, sr, &sfRight, &sb);
            }
        };

        drawRow(AUDIO_VOL_UP, rcUp, UiIcons::ICON_VOLUME_ON, L"Tăng âm lượng", L"+", false, false);
        drawRow(AUDIO_VOL_DOWN, rcDown, UiIcons::ICON_VOLUME_LOW, L"Giảm âm lượng", L"−", false, false);

        Gdiplus::Pen sepPen(Gdiplus::Color(255, 48, 52, 64), 1.0f);
        g.DrawLine(&sepPen, pad, 131.0f * scale, pad + innerW, 131.0f * scale);

        if (isMuted) {
            drawRow(AUDIO_MUTE, rcMute, UiIcons::ICON_VOLUME_ON, L"Bật tiếng", L"", false, true);
        } else {
            drawRow(AUDIO_MUTE, rcMute, UiIcons::ICON_VOLUME_MUTE, L"Tắt tiếng", L"", true, false);
        }

        Gdiplus::Graphics targetG(hdc);
        targetG.DrawImage(&memBmp, 0, 0, w, h);
    }

    LRESULT CALLBACK AudioPopupWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_ERASEBKGND:
                return 1;

            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);
                RenderAudioPopup(hwnd, hdc);
                EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_SETCURSOR:
                SetCursor(LoadCursor(NULL, IDC_ARROW));
                return TRUE;

            case WM_TIMER: {
                if (wp == TIMER_AUDIO_FLASH_ID) {
                    KillTimer(hwnd, TIMER_AUDIO_FLASH_ID);
                    g_audioFlashItem = AUDIO_NONE;
                    InvalidateRect(hwnd, NULL, FALSE);
                    UpdateWindow(hwnd);
                    return 0;
                }
                if (wp == TIMER_AUDIO_REPEAT_ID) {
                    if (g_audioPressedItem != AUDIO_VOL_UP && g_audioPressedItem != AUDIO_VOL_DOWN) {
                        KillTimer(hwnd, TIMER_AUDIO_REPEAT_ID);
                        g_audioHoldStartMs = 0;
                        return 0;
                    }
                    POINT pt = {};
                    GetCursorPos(&pt);
                    ScreenToClient(hwnd, &pt);
                    if (HitTestAudioPopup(hwnd, pt.x, pt.y) == g_audioPressedItem) {
                        int delta = (g_audioPressedItem == AUDIO_VOL_UP) ? 1 : -1;
                        if (!StepAudioVolume(delta)) {
                            KillTimer(hwnd, TIMER_AUDIO_REPEAT_ID);
                            return 0;
                        }
                        InvalidateRect(hwnd, NULL, FALSE);
                        UpdateWindow(hwnd);
                    }
                    uint64_t elapsed = (g_audioHoldStartMs > 0) ? (GetTickCount64() - g_audioHoldStartMs) : 0;
                    SetTimer(hwnd, TIMER_AUDIO_REPEAT_ID, GetAudioRepeatIntervalMs(elapsed), NULL);
                    return 0;
                }
                break;
            }

            case WM_LBUTTONDOWN: {
                int x = (short)LOWORD(lp);
                int y = (short)HIWORD(lp);
                AudioPopupItem hit = HitTestAudioPopup(hwnd, x, y);
                if (hit != AUDIO_NONE) {
                    KillTimer(hwnd, TIMER_AUDIO_FLASH_ID);
                    KillTimer(hwnd, TIMER_AUDIO_REPEAT_ID);
                    g_audioFlashItem = AUDIO_NONE;
                    g_audioHoldStartMs = 0;
                    g_audioPressedItem = hit;
                    SetCapture(hwnd);
                    if (hit == AUDIO_VOL_UP || hit == AUDIO_VOL_DOWN) {
                        int delta = (hit == AUDIO_VOL_UP) ? 1 : -1;
                        if (StepAudioVolume(delta)) {
                            g_audioHoldStartMs = GetTickCount64();
                            SetTimer(hwnd, TIMER_AUDIO_REPEAT_ID, 360, NULL);
                        }
                    }
                    InvalidateRect(hwnd, NULL, FALSE);
                    UpdateWindow(hwnd);
                }
                return 0;
            }

            case WM_CAPTURECHANGED: {
                KillTimer(hwnd, TIMER_AUDIO_REPEAT_ID);
                g_audioHoldStartMs = 0;
                if (g_audioPressedItem != AUDIO_NONE) {
                    g_audioPressedItem = AUDIO_NONE;
                    InvalidateRect(hwnd, NULL, FALSE);
                    UpdateWindow(hwnd);
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                int x = (short)LOWORD(lp);
                int y = (short)HIWORD(lp);
                KillTimer(hwnd, TIMER_AUDIO_REPEAT_ID);
                g_audioHoldStartMs = 0;
                AudioPopupItem released = g_audioPressedItem;
                g_audioPressedItem = AUDIO_NONE;
                if (GetCapture() == hwnd) ReleaseCapture();
                if (released != AUDIO_NONE) {
                    AudioPopupItem hit = HitTestAudioPopup(hwnd, x, y);
                    if (hit == released) {
                        g_audioFlashItem = hit;
                        SetTimer(hwnd, TIMER_AUDIO_FLASH_ID, 140, NULL);
                        if (hit == AUDIO_MUTE) {
                            AudioPlayer::ToggleMute();
                            InvalidateToolbar();
                        }
                    }
                    InvalidateRect(hwnd, NULL, FALSE);
                    UpdateWindow(hwnd);
                }
                return 0;
            }

            case WM_KEYDOWN: {
                if (wp == VK_ESCAPE) {
                    HideAudioPopup();
                    if (g_hwnd && IsWindow(g_hwnd)) SetFocus(g_hwnd);
                    return 0;
                }
                break;
            }

            case WM_ACTIVATE: {
                if (LOWORD(wp) == WA_INACTIVE) {
                    HideAudioPopup();
                }
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void ShowAudioPopup(HWND owner) {
        if (!owner || !IsWindow(owner)) return;
        float scale = GetDpiScale(owner);
        int tbH = GetToolbarHeight(owner);
        RECT cr;
        GetClientRect(owner, &cr);
        auto buttons = BuildToolbarButtons(owner, cr.right, tbH);
        Gdiplus::RectF anchor;
        bool found = false;
        for (const auto& b : buttons) {
            if (b.id == BTN_MUTE) {
                anchor = b.rect;
                found = true;
                break;
            }
        }
        if (!found) return;

        int popW = (int)std::round(214.0f * scale);
        int popH = (int)std::round(184.0f * scale);

        POINT pt = { (LONG)std::round(anchor.X), (LONG)std::round(anchor.GetBottom() + 6.0f * scale) };
        ClientToScreen(owner, &pt);
        int popX = pt.x;
        int popY = pt.y;

        HMONITOR hMon = MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoW(hMon, &mi)) {
            int margin = (int)std::round(8.0f * scale);
            if (popX + popW > mi.rcWork.right - margin) popX = mi.rcWork.right - margin - popW;
            if (popX < mi.rcWork.left + margin) popX = mi.rcWork.left + margin;
            if (popY + popH > mi.rcWork.bottom - margin) popY = mi.rcWork.bottom - margin - popH;
        }

        if (!g_hAudioPopup || !IsWindow(g_hAudioPopup)) {
            WNDCLASSW wc = {};
            wc.lpfnWndProc = AudioPopupWndProc;
            wc.hInstance = (HINSTANCE)GetWindowLongPtrW(owner, GWLP_HINSTANCE);
            wc.hCursor = LoadCursor(NULL, IDC_ARROW);
            wc.lpszClassName = L"MgrAudioPopupWnd";
            RegisterClassW(&wc);

            g_hAudioPopup = CreateWindowExW(
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                L"MgrAudioPopupWnd", L"",
                WS_POPUP | WS_CLIPSIBLINGS,
                popX, popY, popW, popH,
                owner, NULL, wc.hInstance, NULL
            );
        }

        if (g_hAudioPopup) {
            int r = (int)std::round(10.0f * scale);
            HRGN rgn = CreateRoundRectRgn(0, 0, popW + 1, popH + 1, r * 2, r * 2);
            SetWindowRgn(g_hAudioPopup, rgn, TRUE);
            SetWindowPos(g_hAudioPopup, HWND_TOPMOST, popX, popY, popW, popH, SWP_SHOWWINDOW);
            InvalidateRect(g_hAudioPopup, NULL, FALSE);
            UpdateWindow(g_hAudioPopup);
            InvalidateToolbar();
        }
    }

    void ToggleFullscreenInternal(HWND hwnd) {
        if (!hwnd) hwnd = g_hwnd;
        if (!hwnd) return;

        if (!g_isFullscreen) {
            GetWindowPlacement(hwnd, &g_prevPlacement);
            g_prevStyle = GetWindowLongPtrW(hwnd, GWL_STYLE);

            MONITORINFO mi = { sizeof(mi) };
            HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
            if (GetMonitorInfoW(hMon, &mi)) {
                SetWindowLongPtrW(hwnd, GWL_STYLE, g_prevStyle & ~WS_OVERLAPPEDWINDOW);
                SetWindowPos(hwnd, HWND_TOP,
                    mi.rcMonitor.left, mi.rcMonitor.top,
                    mi.rcMonitor.right - mi.rcMonitor.left,
                    mi.rcMonitor.bottom - mi.rcMonitor.top,
                    SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
                g_isFullscreen = true;
            }
        } else {
            SetWindowLongPtrW(hwnd, GWL_STYLE, g_prevStyle);
            SetWindowPlacement(hwnd, &g_prevPlacement);
            SetWindowPos(hwnd, NULL, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            g_isFullscreen = false;
        }

        int tbHeight = GetToolbarHeight(hwnd);
        RECT r;
        GetClientRect(hwnd, &r);
        if (g_hVideoWnd) {
            int vH = r.bottom - tbHeight;
            if (vH < 0) vH = 0;
            MoveWindow(g_hVideoWnd, 0, tbHeight, r.right, vH, TRUE);
            InvalidateRect(g_hVideoWnd, NULL, FALSE);
        }
        InvalidateRect(hwnd, NULL, TRUE);
        UpdateWindow(hwnd);
    }

    static void DispatchVideoMouse(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, uint8_t action, uint8_t btn) {
        if (!InputHandler::IsControlling()) return;

        int frameW = GetFrameWidth();
        int frameH = GetFrameHeight();
        if (frameW <= 0 || frameH <= 0) return;

        int16_t wheel = (msg == WM_MOUSEWHEEL) ? (int16_t)GET_WHEEL_DELTA_WPARAM(wp) : 0;

        if (g_hVideoWnd) {
            RECT r;
            GetClientRect(g_hVideoWnd, &r);
            if (r.right <= 0 || r.bottom <= 0) return;

            float scaleX = (float)r.right / (float)frameW;
            float scaleY = (float)r.bottom / (float)frameH;
            float scale = (std::min)(scaleX, scaleY);
            float vw = (float)frameW * scale;
            float vh = (float)frameH * scale;
            float vx = (float)(r.right - (int)vw) / 2.0f;
            float vy = (float)(r.bottom - (int)vh) / 2.0f;

            if (vw <= 0.0f || vh <= 0.0f) return;

            POINT pt;
            if (msg == WM_MOUSEWHEEL) {
                pt.x = (short)LOWORD(lp);
                pt.y = (short)HIWORD(lp);
                ScreenToClient(g_hVideoWnd, &pt);
            } else if (hwnd == g_hVideoWnd) {
                pt.x = (short)LOWORD(lp);
                pt.y = (short)HIWORD(lp);
            } else {
                pt.x = (short)LOWORD(lp);
                pt.y = (short)HIWORD(lp);
                ClientToScreen(hwnd, &pt);
                ScreenToClient(g_hVideoWnd, &pt);
            }

            // Kẹp tọa độ chuột trong phạm vi viewport hiển thị thực tế (Letterbox viewport)
            float cx = (float)pt.x;
            if (cx < vx) cx = vx;
            if (cx > vx + vw) cx = vx + vw;

            float cy = (float)pt.y;
            if (cy < vy) cy = vy;
            if (cy > vy + vh) cy = vy + vh;

            // Ánh xạ chính xác tuyệt đối sang tọa độ pixel của màn hình Client
            int16_t imgX = (int16_t)((cx - vx) * (float)frameW / vw);
            int16_t imgY = (int16_t)((cy - vy) * (float)frameH / vh);

            if (imgX < 0) imgX = 0;
            if (imgX >= frameW) imgX = (int16_t)(frameW - 1);
            if (imgY < 0) imgY = 0;
            if (imgY >= frameH) imgY = (int16_t)(frameH - 1);

            InputHandler::SendMouseDirect(action, btn, imgX, imgY, wheel);
        } else {
            InputHandler::SendMouse(action, btn, lp, hwnd, frameW, frameH, (hwnd == g_hVideoWnd) ? 0 : GetToolbarHeight(hwnd), wheel);
        }
    }

    LRESULT CALLBACK VideoWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_USER_NEW_FRAME: {
                g_paintPending.store(false, std::memory_order_release);
                UpdateWindow(hwnd);
                return 0;
            }

            case WM_SIZE: {
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }

            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);

                int paintW = 0;
                int paintH = 0;
                BITMAPINFO paintBmi = {};
                bool hasFrame = false;

                EnterCriticalSection(&g_cs);
                if (!g_framePixels.empty() && g_frameWidth > 0 && g_frameHeight > 0) {
                    paintW = g_frameWidth;
                    paintH = g_frameHeight;
                    paintBmi = g_bmi;
                    g_paintPixels.resize(g_framePixels.size());
                    std::memcpy(g_paintPixels.data(), g_framePixels.data(), g_framePixels.size() * sizeof(uint32_t));
                    hasFrame = true;
                }
                LeaveCriticalSection(&g_cs);

                if (hasFrame) {
                    RECT r;
                    GetClientRect(hwnd, &r);
                    float scaleX = (float)r.right / (float)paintW;
                    float scaleY = (float)r.bottom / (float)paintH;
                    float scale = (std::min)(scaleX, scaleY);
                    int drawW = (int)(paintW * scale);
                    int drawH = (int)(paintH * scale);
                    int offX = (r.right - drawW) / 2;
                    int offY = (r.bottom - drawH) / 2;

                    // Tô đen viền letterbox xung quanh khung hình nếu có khoảng trống (dùng static brush chống churn GDI handle)
                    static HBRUSH s_bgBrush = CreateSolidBrush(RGB(18, 19, 23));
                    if (offX > 0) {
                        RECT rLeft = { 0, 0, offX, r.bottom };
                        RECT rRight = { offX + drawW, 0, r.right, r.bottom };
                        FillRect(hdc, &rLeft, s_bgBrush);
                        FillRect(hdc, &rRight, s_bgBrush);
                    }
                    if (offY > 0) {
                        RECT rTop = { 0, 0, r.right, offY };
                        RECT rBottom = { 0, offY + drawH, r.right, r.bottom };
                        FillRect(hdc, &rTop, s_bgBrush);
                        FillRect(hdc, &rBottom, s_bgBrush);
                    }

                    SetStretchBltMode(hdc, COLORONCOLOR);
                    StretchDIBits(
                        hdc,
                        offX, offY, drawW, drawH,
                        0, 0, paintW, paintH,
                        g_paintPixels.data(), &paintBmi, DIB_RGB_COLORS, SRCCOPY
                    );
                    g_renderFrameCount++;
                } else {
                    RECT r;
                    GetClientRect(hwnd, &r);
                    static HBRUSH s_bgBrush = CreateSolidBrush(RGB(18, 19, 23));
                    FillRect(hdc, &r, s_bgBrush);
                }

                if (g_isReconnecting.load(std::memory_order_acquire)) {
                    RECT vr;
                    GetClientRect(hwnd, &vr);
                    if (vr.right > 0 && vr.bottom > 0) {
                        float scale = GetDpiScale(hwnd);
                        Gdiplus::Graphics g(hdc);
                        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

                        Gdiplus::SolidBrush backdrop(Gdiplus::Color(185, 14, 17, 23));
                        g.FillRectangle(&backdrop, 0, 0, vr.right, vr.bottom);

                        float cardW = (std::min)(440.0f * scale, (float)vr.right - 32.0f);
                        float cardH = 195.0f * scale;
                        float cardX = ((float)vr.right - cardW) / 2.0f;
                        float cardY = ((float)vr.bottom - cardH) / 2.0f;

                        Gdiplus::RectF cardRect(cardX, cardY, cardW, cardH);
                        Gdiplus::GraphicsPath cardPath;
                        AddRoundRectPath(cardPath, cardRect, 12.0f * scale);
                        Gdiplus::SolidBrush cardBrush(Gdiplus::Color(245, 24, 27, 34));
                        g.FillPath(&cardBrush, &cardPath);
                        Gdiplus::Pen cardPen(Gdiplus::Color(255, 65, 74, 92), 1.5f);
                        g.DrawPath(&cardPen, &cardPath);

                        Gdiplus::FontFamily fontFamily(L"Segoe UI");
                        Gdiplus::Font titleFont(&fontFamily, 18.0f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                        Gdiplus::Font subFont(&fontFamily, 13.5f * scale, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                        Gdiplus::Font btnFont(&fontFamily, 13.0f * scale, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);

                        Gdiplus::StringFormat sfCenter;
                        sfCenter.SetAlignment(Gdiplus::StringAlignmentCenter);
                        sfCenter.SetLineAlignment(Gdiplus::StringAlignmentCenter);

                        Gdiplus::RectF titleRect(cardX + 16.0f * scale, cardY + 22.0f * scale, cardW - 32.0f * scale, 32.0f * scale);
                        Gdiplus::SolidBrush titleBrush(Gdiplus::Color(255, 251, 191, 36));
                        g.DrawString(L"Mất kết nối tới máy Client", -1, &titleFont, titleRect, &sfCenter, &titleBrush);

                        std::wstring progText = L"Đang thử kết nối lại (lần " +
                            std::to_wstring(g_reconnectAttempt) + L"/" +
                            std::to_wstring(g_reconnectMaxAttempts) + L")...";
                        Gdiplus::RectF subRect(cardX + 16.0f * scale, cardY + 64.0f * scale, cardW - 32.0f * scale, 30.0f * scale);
                        Gdiplus::SolidBrush subBrush(Gdiplus::Color(255, 226, 232, 240));
                        g.DrawString(progText.c_str(), -1, &subFont, subRect, &sfCenter, &subBrush);

                        float btnW = 160.0f * scale;
                        float btnH = 38.0f * scale;
                        float btnX = cardX + (cardW - btnW) / 2.0f;
                        float btnY = cardY + cardH - btnH - 24.0f * scale;
                        Gdiplus::RectF btnRect(btnX, btnY, btnW, btnH);

                        g_cancelBtnRect.left   = (LONG)std::floor(btnX);
                        g_cancelBtnRect.top    = (LONG)std::floor(btnY);
                        g_cancelBtnRect.right  = (LONG)std::ceil(btnX + btnW);
                        g_cancelBtnRect.bottom = (LONG)std::ceil(btnY + btnH);

                        Gdiplus::GraphicsPath btnPath;
                        AddRoundRectPath(btnPath, btnRect, 8.0f * scale);
                        Gdiplus::Color btnFill = g_cancelBtnHover
                            ? Gdiplus::Color(255, 220, 38, 38)
                            : Gdiplus::Color(255, 185, 28, 28);
                        Gdiplus::SolidBrush btnBrush(btnFill);
                        g.FillPath(&btnBrush, &btnPath);
                        Gdiplus::Pen btnPen(Gdiplus::Color(255, 248, 113, 113), 1.0f);
                        g.DrawPath(&btnPen, &btnPath);

                        Gdiplus::SolidBrush btnTextBrush(Gdiplus::Color(255, 255, 255, 255));
                        g.DrawString(L"Hủy / Quay lại", -1, &btnFont, btnRect, &sfCenter, &btnTextBrush);
                    }
                } else {
                    g_cancelBtnRect = {};
                }

                EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_ERASEBKGND:
                return 1;

            case WM_SETCURSOR: {
                if (g_isReconnecting.load(std::memory_order_acquire) && !IsRectEmpty(&g_cancelBtnRect)) {
                    POINT pt;
                    GetCursorPos(&pt);
                    ScreenToClient(hwnd, &pt);
                    if (PtInRect(&g_cancelBtnRect, pt)) {
                        SetCursor(LoadCursor(NULL, IDC_HAND));
                        return TRUE;
                    }
                }
                SetCursor(LoadCursor(NULL, IDC_ARROW));
                return TRUE;
            }

            case WM_MOUSEMOVE: {
                if (g_isReconnecting.load(std::memory_order_acquire)) {
                    POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
                    bool hover = !IsRectEmpty(&g_cancelBtnRect) && PtInRect(&g_cancelBtnRect, pt);
                    if (hover != g_cancelBtnHover) {
                        g_cancelBtnHover = hover;
                        InvalidateRect(hwnd, &g_cancelBtnRect, FALSE);
                    }
                    return 0;
                }
                DispatchVideoMouse(hwnd, msg, wp, lp, Protocol::MOUSE_ACTION_MOVE, Protocol::BUTTON_NONE);
                return 0;
            }

            case WM_LBUTTONDOWN: {
                SetFocus(hwnd);
                if (g_isReconnecting.load(std::memory_order_acquire)) {
                    return 0;
                }
                DispatchVideoMouse(hwnd, msg, wp, lp, Protocol::MOUSE_ACTION_PRESS, Protocol::BUTTON_LEFT);
                return 0;
            }

            case WM_LBUTTONUP: {
                if (g_isReconnecting.load(std::memory_order_acquire)) {
                    POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
                    if (!IsRectEmpty(&g_cancelBtnRect) && PtInRect(&g_cancelBtnRect, pt)) {
                        if (g_onCancelSession) g_onCancelSession();
                        if (g_hwnd) PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
                    }
                    return 0;
                }
                DispatchVideoMouse(hwnd, msg, wp, lp, Protocol::MOUSE_ACTION_RELEASE, Protocol::BUTTON_LEFT);
                return 0;
            }

            case WM_RBUTTONDOWN: {
                if (g_isReconnecting.load(std::memory_order_acquire)) return 0;
                DispatchVideoMouse(hwnd, msg, wp, lp, Protocol::MOUSE_ACTION_PRESS, Protocol::BUTTON_RIGHT);
                return 0;
            }

            case WM_RBUTTONUP: {
                if (g_isReconnecting.load(std::memory_order_acquire)) return 0;
                DispatchVideoMouse(hwnd, msg, wp, lp, Protocol::MOUSE_ACTION_RELEASE, Protocol::BUTTON_RIGHT);
                return 0;
            }

            case WM_MOUSEWHEEL: {
                if (g_isReconnecting.load(std::memory_order_acquire)) return 0;
                DispatchVideoMouse(hwnd, msg, wp, lp, Protocol::MOUSE_ACTION_WHEEL, Protocol::BUTTON_NONE);
                return 0;
            }

            case WM_ACTIVATE:
            case WM_SETFOCUS: {
                if (InputHandler::IsControlling()) {
                    InputHandler::ReleaseModifiers();
                }
                return 0;
            }

            case WM_KILLFOCUS: {
                if (InputHandler::IsControlling()) {
                    InputHandler::ReleaseModifiers();
                }
                return 0;
            }

            case WM_KEYDOWN:
            case WM_KEYUP:
            case WM_SYSKEYDOWN:
            case WM_SYSKEYUP: {
                if (g_hwnd) {
                    return SendMessageW(g_hwnd, msg, wp, lp);
                }
                break;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        int tbHeight = GetToolbarHeight(hwnd);

        switch (msg) {
            case WM_TIMER: {
                if (wp == TIMER_FPS_ID) {
                    g_streamFps.store(g_streamFrameCount.exchange(0));
                    g_renderFps.store(g_renderFrameCount.exchange(0));
                    RECT r;
                    GetClientRect(hwnd, &r);
                    RECT tbRect = { 0, 0, r.right, tbHeight };
                    InvalidateRect(hwnd, &tbRect, FALSE);
                    return 0;
                }
                if (wp == TIMER_BTN_FLASH_ID) {
                    KillTimer(hwnd, TIMER_BTN_FLASH_ID);
                    g_flashBtn = BTN_NONE;
                    InvalidateToolbar();
                    return 0;
                }
                break;
            }

            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);
                RECT r;
                GetClientRect(hwnd, &r);
                RenderToolbar(hwnd, hdc, r, tbHeight);
                EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_MOVE: {
                HideAudioPopup();
                return 0;
            }

            case WM_SIZE: {
                HideAudioPopup();
                int w = LOWORD(lp);
                int h = HIWORD(lp);
                int vH = h - tbHeight;
                if (vH < 0) vH = 0;
                if (g_hVideoWnd) {
                    MoveWindow(g_hVideoWnd, 0, tbHeight, w, vH, TRUE);
                    InvalidateRect(g_hVideoWnd, NULL, FALSE);
                }
                RECT tbRect = { 0, 0, w, tbHeight };
                InvalidateRect(hwnd, &tbRect, FALSE);
                return 0;
            }

            case WM_ERASEBKGND: return 1;

            case WM_DPICHANGED: {
                HideAudioPopup();
                RECT* const prcNewWindow = (RECT*)lp;
                SetWindowPos(hwnd, NULL,
                    prcNewWindow->left, prcNewWindow->top,
                    prcNewWindow->right - prcNewWindow->left,
                    prcNewWindow->bottom - prcNewWindow->top,
                    SWP_NOZORDER | SWP_NOACTIVATE);
                int tbH = GetToolbarHeight(hwnd);
                RECT r;
                GetClientRect(hwnd, &r);
                int vH = (r.bottom - r.top) - tbH;
                if (vH < 0) vH = 0;
                if (g_hVideoWnd) {
                    MoveWindow(g_hVideoWnd, 0, tbH, r.right, vH, TRUE);
                    InvalidateRect(g_hVideoWnd, NULL, FALSE);
                }
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }

            case WM_SETCURSOR: {
                POINT pt;
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                if (pt.y >= 0 && pt.y < tbHeight) {
                    SetCursor(LoadCursor(NULL, IDC_ARROW));
                    return TRUE;
                }
                break;
            }

            case WM_MOUSEMOVE: {
                int mouseY = (short)HIWORD(lp);
                if (mouseY < tbHeight || g_pressedBtn != BTN_NONE || g_isReconnecting.load(std::memory_order_acquire)) {
                    return 0;
                }
                DispatchVideoMouse(hwnd, msg, wp, lp, Protocol::MOUSE_ACTION_MOVE, Protocol::BUTTON_NONE);
                return 0;
            }

            case WM_CAPTURECHANGED: {
                if (g_pressedBtn != BTN_NONE) {
                    g_pressedBtn = BTN_NONE;
                    InvalidateToolbar();
                }
                return 0;
            }

            case WM_LBUTTONDOWN: {
                int mouseX = (short)LOWORD(lp);
                int mouseY = (short)HIWORD(lp);

                if (mouseY < tbHeight) {
                    SetFocus(hwnd);
                    RECT r;
                    GetClientRect(hwnd, &r);
                    ToolbarButtonId hit = HitTestToolbar(hwnd, mouseX, mouseY, r.right, tbHeight);
                    if (hit == BTN_MUTE) {
                        uint64_t nowMs = GetTickCount64();
                        if (IsAudioPopupOpen() || (g_audioPopupHiddenMs > 0 && nowMs - g_audioPopupHiddenMs < 260)) {
                            g_audioSuppressToggle = true;
                            HideAudioPopup();
                        } else {
                            g_audioSuppressToggle = false;
                        }
                        g_audioPopupHiddenMs = 0;
                    } else {
                        HideAudioPopup();
                        g_audioSuppressToggle = false;
                    }
                    if (hit != BTN_NONE) {
                        g_pressedBtn = hit;
                        SetCapture(hwnd);
                        InvalidateToolbar();
                    }
                    return 0;
                }

                HideAudioPopup();
                if (g_isReconnecting.load(std::memory_order_acquire)) {
                    return 0;
                }
                DispatchVideoMouse(hwnd, msg, wp, lp, Protocol::MOUSE_ACTION_PRESS, Protocol::BUTTON_LEFT);
                return 0;
            }

            case WM_LBUTTONUP: {
                int mouseX = (short)LOWORD(lp);
                int mouseY = (short)HIWORD(lp);

                if (g_pressedBtn != BTN_NONE) {
                    ToolbarButtonId released = g_pressedBtn;
                    g_pressedBtn = BTN_NONE;
                    if (GetCapture() == hwnd) ReleaseCapture();
                    RECT r;
                    GetClientRect(hwnd, &r);
                    ToolbarButtonId hit = HitTestToolbar(hwnd, mouseX, mouseY, r.right, tbHeight);
                    if (hit == released) {
                        g_flashBtn = hit;
                        SetTimer(hwnd, TIMER_BTN_FLASH_ID, 140, NULL);
                        switch (hit) {
                            case BTN_MODE:
                                InputHandler::ToggleControlling();
                                break;
                            case BTN_FULLSCREEN:
                                ToggleFullscreenInternal(hwnd);
                                break;
                            case BTN_WIN_KEY:
                                if (!g_isReconnecting.load(std::memory_order_acquire) && g_client) {
                                    Protocol::SpecialActionPayload act = { Protocol::ACTION_WIN_KEY };
                                    g_client->SendPacket(Protocol::MSG_SPECIAL_ACTION, (const char*)&act, sizeof(act));
                                }
                                break;
                            case BTN_MUTE:
                                if (!g_audioSuppressToggle) {
                                    ShowAudioPopup(hwnd);
                                }
                                g_audioSuppressToggle = false;
                                break;
                            case BTN_TASK_MGR:
                                TaskManagerWindow::Show(hwnd, g_client);
                                break;
                            case BTN_FILE_EXP:
                                FileExplorerWindow::Show(hwnd, g_client);
                                break;
                            case BTN_CHAT:
                                ChatWindow::Toggle(hwnd, g_client);
                                break;
                            default:
                                break;
                        }
                    } else {
                        g_audioSuppressToggle = false;
                    }
                    InvalidateToolbar();
                    return 0;
                }

                if (g_isReconnecting.load(std::memory_order_acquire)) {
                    return 0;
                }
                DispatchVideoMouse(hwnd, msg, wp, lp, Protocol::MOUSE_ACTION_RELEASE, Protocol::BUTTON_LEFT);
                return 0;
            }

            case WM_ACTIVATE:
            case WM_SETFOCUS: {
                if (InputHandler::IsControlling()) {
                    InputHandler::ReleaseModifiers();
                }
                return 0;
            }

            case WM_KILLFOCUS: {
                if (InputHandler::IsControlling()) {
                    InputHandler::ReleaseModifiers();
                }
                return 0;
            }

            case WM_KEYDOWN:
            case WM_SYSKEYDOWN: {
                if (wp == VK_ESCAPE && g_isFullscreen) {
                    if (InputHandler::IsControlling()) InputHandler::ReleaseModifiers();
                    ToggleFullscreenInternal(hwnd);
                    return 0;
                }

                if (wp == VK_F11) {
                    if (InputHandler::IsControlling()) InputHandler::ReleaseModifiers();
                    ToggleFullscreenInternal(hwnd);
                    return 0;
                }

                if (g_isReconnecting.load(std::memory_order_acquire)) {
                    return 0;
                }

                if (wp == VK_F5) {
                    if (InputHandler::IsControlling()) InputHandler::ReleaseModifiers();
                    RfbClient::RequestUpdate(false);
                    return 0;
                }

                uint64_t nowKeyMs = GetTickCount64();

                if ((GetKeyState(VK_CONTROL) < 0) && (GetKeyState(VK_MENU) < 0)) {
                    static uint64_t s_lastCtrlToggleMs = 0;
                    if ((lp & (1 << 30)) == 0 && (nowKeyMs - s_lastCtrlToggleMs > 200)) {
                        s_lastCtrlToggleMs = nowKeyMs;
                        InputHandler::ToggleControlling();
                        RECT r; GetClientRect(hwnd, &r);
                        RECT toolbarRect = {0, 0, r.right, tbHeight};
                        InvalidateRect(hwnd, &toolbarRect, FALSE);
                        UpdateWindow(hwnd);
                    }
                    return 0;
                }

                if (wp == VK_TAB && (GetKeyState(VK_CONTROL) < 0)) {
                    if (InputHandler::IsControlling()) InputHandler::ReleaseModifiers();
                    TaskManagerWindow::Show(hwnd, g_client);
                    return 0;
                }

                if (wp == 'E' && (GetKeyState(VK_CONTROL) < 0)) {
                    if (InputHandler::IsControlling()) InputHandler::ReleaseModifiers();
                    FileExplorerWindow::Show(hwnd, g_client);
                    return 0;
                }

                if (wp == 'T' && (GetKeyState(VK_CONTROL) < 0)) {
                    if (InputHandler::IsControlling()) InputHandler::ReleaseModifiers();
                    ChatWindow::Toggle(hwnd, g_client);
                    RECT r; GetClientRect(hwnd, &r);
                    RECT toolbarRect = {0, 0, r.right, tbHeight};
                    InvalidateRect(hwnd, &toolbarRect, FALSE);
                    UpdateWindow(hwnd);
                    return 0;
                }

                if (wp == 'M' && (GetKeyState(VK_CONTROL) < 0)) {
                    static uint64_t s_lastMuteToggleMs = 0;
                    if ((lp & (1 << 30)) == 0 && (nowKeyMs - s_lastMuteToggleMs > 200)) {
                        s_lastMuteToggleMs = nowKeyMs;
                        if (InputHandler::IsControlling()) {
                            InputHandler::ReleaseModifiers();
                        }
                        AudioPlayer::ToggleMute();
                        InvalidateToolbar();
                        RefreshAudioPopup();
                    }
                    return 0;
                }

                if (wp == VK_UP && (GetKeyState(VK_CONTROL) < 0)) {
                    if (InputHandler::IsControlling()) InputHandler::ReleaseModifiers();
                    StepAudioVolume(10);
                    InvalidateToolbar();
                    RefreshAudioPopup();
                    return 0;
                }

                if (wp == VK_DOWN && (GetKeyState(VK_CONTROL) < 0)) {
                    if (InputHandler::IsControlling()) InputHandler::ReleaseModifiers();
                    StepAudioVolume(-10);
                    InvalidateToolbar();
                    RefreshAudioPopup();
                    return 0;
                }

                // Khóa phím Windows: Không gửi lệnh nhấn Win sang Client để chống kẹt phím
                if (wp == VK_LWIN || wp == VK_RWIN) {
                    return 0;
                }

                if (InputHandler::IsControlling()) {
                    InputHandler::SendKey(wp, 1);
                    return 0;
                }
                break;
            }

            case WM_KEYUP:
            case WM_SYSKEYUP: {
                if (g_isReconnecting.load(std::memory_order_acquire)) {
                    return 0;
                }
                if (wp == VK_LWIN || wp == VK_RWIN) {
                    if (InputHandler::IsControlling()) {
                        InputHandler::SendKey(wp, 0);
                    }
                    return 0;
                }

                if (InputHandler::IsControlling()) {
                    InputHandler::SendKey(wp, 0);
                    return 0;
                }
                break;
            }

            case WM_RBUTTONDOWN:
                if (g_isReconnecting.load(std::memory_order_acquire)) return 0;
                DispatchVideoMouse(hwnd, msg, wp, lp, Protocol::MOUSE_ACTION_PRESS, Protocol::BUTTON_RIGHT); return 0;

            case WM_RBUTTONUP:
                if (g_isReconnecting.load(std::memory_order_acquire)) return 0;
                DispatchVideoMouse(hwnd, msg, wp, lp, Protocol::MOUSE_ACTION_RELEASE, Protocol::BUTTON_RIGHT); return 0;

            case WM_MOUSEWHEEL:
                if (g_isReconnecting.load(std::memory_order_acquire)) return 0;
                DispatchVideoMouse(hwnd, msg, wp, lp, Protocol::MOUSE_ACTION_WHEEL, Protocol::BUTTON_NONE); return 0;

            case WM_CLIPBOARDUPDATE: {
                if (!g_isReconnecting.load(std::memory_order_acquire) && g_client && g_client->GetConnectSocket() != INVALID_SOCKET) {
                    std::string utf8Text;
                    if (ClipboardManager::ReadText(hwnd, utf8Text)) {
                        if (ClipboardManager::ShouldSync(utf8Text)) {
                            g_client->SendPacket(Protocol::MSG_CLIPBOARD_TEXT, utf8Text.data(), (int)utf8Text.size());
                        }
                    }
                }
                return 0;
            }

            case WM_USER_CONNECTION_LOST: {
                g_isReconnecting.store(true, std::memory_order_release);
                g_reconnectAttempt = 1;
                g_reconnectMaxAttempts = 10;
                g_cancelBtnHover = false;
                InputHandler::ReleaseModifiers();
                FileExplorerWindow::OnConnectionLost();
                if (g_hVideoWnd && IsWindow(g_hVideoWnd)) {
                    InvalidateRect(g_hVideoWnd, NULL, FALSE);
                }
                InvalidateToolbar();
                if (g_onStartReconnect) {
                    g_onStartReconnect();
                }
                return 0;
            }

            case WM_USER_RECONNECT_PROGRESS: {
                g_reconnectAttempt = (int)wp;
                g_reconnectMaxAttempts = (int)lp;
                if (g_hVideoWnd && IsWindow(g_hVideoWnd)) {
                    InvalidateRect(g_hVideoWnd, NULL, FALSE);
                }
                return 0;
            }

            case WM_USER_RECONNECT_SUCCESS: {
                g_isReconnecting.store(false, std::memory_order_release);
                g_cancelBtnHover = false;
                g_cancelBtnRect = {};
                g_lastFrameTimeMs.store(GetTickCount64(), std::memory_order_relaxed);
                InputHandler::ReleaseModifiers();
                if (g_hVideoWnd && IsWindow(g_hVideoWnd)) {
                    InvalidateRect(g_hVideoWnd, NULL, FALSE);
                }
                InvalidateToolbar();
                return 0;
            }

            case WM_USER_RECONNECT_FAILED: {
                std::unique_ptr<std::string> errPtr(reinterpret_cast<std::string*>(lp));
                g_isReconnecting.store(false, std::memory_order_release);
                g_cancelBtnHover = false;
                g_cancelBtnRect = {};
                if (IsWindow(hwnd)) {
                    std::wstring msgW = errPtr
                        ? Utils::Utf8ToWide(*errPtr)
                        : L"Không thể kết nối lại tới máy Client.";
                    MessageBoxW(hwnd, msgW.c_str(), L"Mất kết nối", MB_OK | MB_ICONWARNING);
                    DestroyWindow(hwnd);
                }
                return 0;
            }

            case WM_USER_SESSION_TERMINATED: {
                std::unique_ptr<std::string> msgPtr(reinterpret_cast<std::string*>(lp));
                g_isReconnecting.store(false, std::memory_order_release);
                g_cancelBtnHover = false;
                g_cancelBtnRect = {};
                InputHandler::ReleaseModifiers();
                FileExplorerWindow::OnConnectionLost();
                if (g_hVideoWnd && IsWindow(g_hVideoWnd)) {
                    InvalidateRect(g_hVideoWnd, NULL, FALSE);
                }
                InvalidateToolbar();
                if (IsWindow(hwnd)) {
                    std::wstring msgW = msgPtr
                        ? Utils::Utf8ToWide(*msgPtr)
                        : L"Phiên điều khiển đã kết thúc.";
                    MessageBoxW(hwnd, msgW.c_str(), L"Phiên điều khiển đã kết thúc", MB_OK | MB_ICONINFORMATION);
                    DestroyWindow(hwnd);
                }
                return 0;
            }

            case WM_CLOSE: {
                if (g_onCancelSession) {
                    g_onCancelSession();
                }
                DestroyWindow(hwnd);
                return 0;
            }

            case WM_DESTROY: {
                if (g_onCancelSession) {
                    g_onCancelSession();
                }
                g_isReconnecting.store(false, std::memory_order_release);
                DestroyAudioPopup();
                ClipboardManager::Cleanup(hwnd);
                KillTimer(hwnd, TIMER_FPS_ID);
                KillTimer(hwnd, TIMER_BTN_FLASH_ID);
                PostQuitMessage(0);
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

namespace RemoteWindow {
    HWND GetHwnd() {
        return g_hwnd;
    }

    HWND Create(HINSTANCE hInst, TcpClient* client, int initWidth, int initHeight) {
        g_client = client;
        EnsureCriticalSection();
        if (!g_tjDecompressor) {
            g_tjDecompressor = tjInitDecompress();
        }

        if (initWidth > 0 && initHeight > 0) {
            EnterCriticalSection(&g_cs);
            g_frameWidth = initWidth;
            g_frameHeight = initHeight;
            g_framePixels.assign(g_frameWidth * g_frameHeight, 0xFF000000);

            std::memset(&g_bmi, 0, sizeof(g_bmi));
            g_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            g_bmi.bmiHeader.biWidth = g_frameWidth;
            g_bmi.bmiHeader.biHeight = -g_frameHeight;
            g_bmi.bmiHeader.biPlanes = 1;
            g_bmi.bmiHeader.biBitCount = 32;
            g_bmi.bmiHeader.biCompression = BI_RGB;
            LeaveCriticalSection(&g_cs);
        }

        static HBRUSH s_darkBrush = CreateSolidBrush(RGB(18, 19, 23));

        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(WNDCLASSEXW);
        wc.lpfnWndProc = WndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        wc.hbrBackground = s_darkBrush;
        wc.lpszClassName = L"MgrWindow";
        wc.hIcon = LoadAppIcon(hInst, false);
        wc.hIconSm = LoadAppIcon(hInst, true);
        RegisterClassExW(&wc);

        WNDCLASSW vc = {};
        vc.lpfnWndProc = VideoWndProc;
        vc.hInstance = hInst;
        vc.hCursor = LoadCursor(NULL, IDC_ARROW);
        vc.hbrBackground = s_darkBrush;
        vc.lpszClassName = L"MgrVideoWnd";
        RegisterClassW(&vc);

        g_hwnd = CreateWindowExW(0, L"MgrWindow", L"LanRemote",
            WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_MAXIMIZE | WS_CLIPCHILDREN,
            CW_USEDEFAULT, CW_USEDEFAULT, 1920, 1080, 0, 0, hInst, 0);

        if (g_hwnd) {
            ClipboardManager::Initialize(g_hwnd);

            int tbHeight = GetToolbarHeight(g_hwnd);
            RECT r = {};
            GetClientRect(g_hwnd, &r);
            int vH = r.bottom - tbHeight;
            if (vH < 0) vH = 0;

            g_hVideoWnd = CreateWindowExW(
                0, L"MgrVideoWnd", L"",
                WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                0, tbHeight, r.right, vH,
                g_hwnd, NULL, hInst, NULL
            );

            ShowWindow(g_hwnd, SW_SHOWMAXIMIZED);
            UpdateWindow(g_hwnd);
            ShowWindow(g_hVideoWnd, SW_SHOW);
            UpdateWindow(g_hVideoWnd);

            SetTimer(g_hwnd, 1, 1000, NULL);
            g_lastFrameTimeMs.store(GetTickCount64(), std::memory_order_relaxed);
        }
        return g_hwnd;
    }

    void UpdateFrame(const Protocol::VideoDeltaHeader& delta, const char* jpegData, int jpegSize) {
        if (jpegSize <= 0 || !jpegData) return;
        EnsureCriticalSection();
        if (!g_tjDecompressor) {
            g_tjDecompressor = tjInitDecompress();
        }
        if (!g_tjDecompressor) return;

        // 1. Kiểm tra an toàn biên: tọa độ và kích thước không âm, không vượt giới hạn thực tế
        if (delta.x < 0 || delta.y < 0 || delta.width <= 0 || delta.height <= 0) return;
        int reqW = delta.x + delta.width;
        int reqH = delta.y + delta.height;
        if (reqW > 16384 || reqH > 16384) return;

        g_decodedRect.resize((size_t)delta.width * (size_t)delta.height);
        int decompRes = tjDecompress2(
            g_tjDecompressor,
            (const unsigned char*)jpegData,
            (unsigned long)jpegSize,
            (unsigned char*)g_decodedRect.data(),
            delta.width,
            delta.width * 4,
            delta.height,
            TJPF_BGRX,
            TJFLAG_FASTDCT
        );
        if (decompRes != 0) return;

        EnterCriticalSection(&g_cs);

        // 2. Chỉ cấp phát mở rộng buffer khi kích thước yêu cầu vượt quá kích thước hiện tại
        // Tuyệt đối không thu nhỏ canvas khi nhận partial delta ở (0, 0) để tránh hủy hoại bộ đệm màn hình
        bool needRealloc = (g_frameWidth < reqW || g_frameHeight < reqH);

        if (needRealloc) {
            int newW = (std::max)(g_frameWidth, reqW);
            int newH = (std::max)(g_frameHeight, reqH);
            std::vector<uint32_t> newPixels((size_t)newW * (size_t)newH, 0);
            if (g_frameWidth > 0 && g_frameHeight > 0) {
                int copyW = (std::min)(g_frameWidth, newW);
                int copyH = (std::min)(g_frameHeight, newH);
                for (int y = 0; y < copyH; ++y) {
                    std::memcpy(&newPixels[(size_t)y * newW], &g_framePixels[(size_t)y * g_frameWidth], (size_t)copyW * sizeof(uint32_t));
                }
            }
            g_framePixels = std::move(newPixels);
            g_frameWidth = newW;
            g_frameHeight = newH;

            std::memset(&g_bmi, 0, sizeof(g_bmi));
            g_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            g_bmi.bmiHeader.biWidth = g_frameWidth;
            g_bmi.bmiHeader.biHeight = -g_frameHeight;
            g_bmi.bmiHeader.biPlanes = 1;
            g_bmi.bmiHeader.biBitCount = 32;
            g_bmi.bmiHeader.biCompression = BI_RGB;
        }

        for (int y = 0; y < delta.height; ++y) {
            std::memcpy(&g_framePixels[(size_t)(delta.y + y) * g_frameWidth + delta.x],
                        &g_decodedRect[(size_t)y * delta.width],
                        (size_t)delta.width * sizeof(uint32_t));
        }

        g_lastFrameTimeMs.store(GetTickCount64(), std::memory_order_relaxed);

        LeaveCriticalSection(&g_cs);

        // Luôn giải phóng critical section trước khi phát tín hiệu cho GUI thread để chống Deadlock 100%
        if (g_hVideoWnd) {
            bool expected = false;
            if (g_paintPending.compare_exchange_strong(expected, true)) {
                InvalidateRect(g_hVideoWnd, NULL, FALSE);
                PostMessageW(g_hVideoWnd, WM_USER_NEW_FRAME, 0, 0);
            }
        }
    }

    void PresentFrame() {
        EnsureCriticalSection();
        EnterCriticalSection(&g_cs);
        g_streamFrameCount++;
        g_lastFrameTimeMs.store(GetTickCount64(), std::memory_order_relaxed);
        LeaveCriticalSection(&g_cs);

        if (g_hVideoWnd) {
            bool expected = false;
            if (g_paintPending.compare_exchange_strong(expected, true)) {
                InvalidateRect(g_hVideoWnd, NULL, FALSE);
                PostMessageW(g_hVideoWnd, WM_USER_NEW_FRAME, 0, 0);
            }
        }
    }

    void UpdateRawFrame(int x, int y, int w, int h, const uint32_t* rawPixels, bool repaint) {
        if (!rawPixels || w <= 0 || h <= 0 || x < 0 || y < 0) return;
        int reqW = x + w;
        int reqH = y + h;
        if (reqW > 16384 || reqH > 16384) return;

        EnsureCriticalSection();
        EnterCriticalSection(&g_cs);

        bool needRealloc = (g_frameWidth < reqW || g_frameHeight < reqH);
        if (needRealloc) {
            int newW = (std::max)(g_frameWidth, reqW);
            int newH = (std::max)(g_frameHeight, reqH);
            std::vector<uint32_t> newPixels(newW * newH, 0);
            if (g_frameWidth > 0 && g_frameHeight > 0) {
                int copyW = (std::min)(g_frameWidth, newW);
                int copyH = (std::min)(g_frameHeight, newH);
                for (int r = 0; r < copyH; ++r) {
                    std::memcpy(&newPixels[r * newW], &g_framePixels[r * g_frameWidth], copyW * sizeof(uint32_t));
                }
            }
            g_framePixels = std::move(newPixels);
            g_frameWidth = newW;
            g_frameHeight = newH;

            std::memset(&g_bmi, 0, sizeof(g_bmi));
            g_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            g_bmi.bmiHeader.biWidth = g_frameWidth;
            g_bmi.bmiHeader.biHeight = -g_frameHeight;
            g_bmi.bmiHeader.biPlanes = 1;
            g_bmi.bmiHeader.biBitCount = 32;
            g_bmi.bmiHeader.biCompression = BI_RGB;
        }

        for (int r = 0; r < h; ++r) {
            std::memcpy(&g_framePixels[(y + r) * g_frameWidth + x],
                        &rawPixels[r * w],
                        w * sizeof(uint32_t));
        }
        g_lastFrameTimeMs.store(GetTickCount64(), std::memory_order_relaxed);
        LeaveCriticalSection(&g_cs);

        if (repaint) {
            PresentFrame();
        }
    }

    void Cleanup() {
        g_paintPending.store(false, std::memory_order_relaxed);
        g_isReconnecting.store(false, std::memory_order_release);
        g_reconnectAttempt = 0;
        g_reconnectMaxAttempts = 10;
        g_cancelBtnRect = {};
        g_cancelBtnHover = false;
        g_onStartReconnect = nullptr;
        g_onCancelSession = nullptr;
        DestroyAudioPopup();
        if (g_hwnd) {
            ClipboardManager::Cleanup(g_hwnd);
            KillTimer(g_hwnd, TIMER_FPS_ID);
            KillTimer(g_hwnd, TIMER_BTN_FLASH_ID);
            g_hwnd = NULL;
        }
        g_hVideoWnd = NULL;
        ChatWindow::Cleanup();
        EnsureCriticalSection();
        EnterCriticalSection(&g_cs);
        g_framePixels.clear();
        g_decodedRect.clear();
        g_paintPixels.clear();
        g_frameWidth = 0;
        g_frameHeight = 0;
        if (g_tjDecompressor) {
            tjDestroy(g_tjDecompressor);
            g_tjDecompressor = nullptr;
        }
        LeaveCriticalSection(&g_cs);
    }

    void SetReconnectCallbacks(std::function<void()> onStartReconnect, std::function<void()> onCancelSession) {
        g_onStartReconnect = std::move(onStartReconnect);
        g_onCancelSession = std::move(onCancelSession);
    }

    void NotifyConnectionLost() {
        HWND target = g_hwnd;
        if (target && IsWindow(target)) {
            PostMessageW(target, WM_USER_CONNECTION_LOST, 0, 0);
        }
    }

    void NotifyReconnectProgress(int attempt, int maxAttempts) {
        HWND target = g_hwnd;
        if (target && IsWindow(target)) {
            PostMessageW(target, WM_USER_RECONNECT_PROGRESS, (WPARAM)attempt, (LPARAM)maxAttempts);
        }
    }

    void NotifyReconnectSuccess(int /*newWidth*/, int /*newHeight*/) {
        HWND target = g_hwnd;
        if (target && IsWindow(target)) {
            PostMessageW(target, WM_USER_RECONNECT_SUCCESS, 0, 0);
        }
    }

    void NotifyReconnectFailed(const std::string& errorMessage) {
        HWND target = g_hwnd;
        std::string* errCopy = new std::string(errorMessage);
        if (!target || !IsWindow(target) || !PostMessageW(target, WM_USER_RECONNECT_FAILED, 0, reinterpret_cast<LPARAM>(errCopy))) {
            delete errCopy;
        }
    }

    void NotifySessionTerminated(const std::string& message) {
        HWND target = g_hwnd;
        std::string* msgCopy = new std::string(message);
        if (!target || !IsWindow(target) || !PostMessageW(target, WM_USER_SESSION_TERMINATED, 0, reinterpret_cast<LPARAM>(msgCopy))) {
            delete msgCopy;
        }
    }
}
