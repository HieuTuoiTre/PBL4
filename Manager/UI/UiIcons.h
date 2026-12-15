#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>

namespace UiIcons {
    enum IconId {
        ICON_APP_NETWORK = 0,
        ICON_DESKTOP,
        ICON_IP_NETWORK,
        ICON_PIN_KEY,
        ICON_LOCALHOST,
        ICON_EXIT_DOOR,
        ICON_REFRESH_BLUE,
        ICON_REFRESH_WHITE,
        ICON_CONNECT_WHITE,
        ICON_CONTROL,
        ICON_VIEW_ONLY,
        ICON_FULLSCREEN,
        ICON_EXIT_FULLSCREEN,
        ICON_SHIELD_KEY,
        ICON_WINDOWS_KEY,
        ICON_CHAT,
        ICON_FOLDER,
        ICON_FILE_DOC,
        ICON_TASK_MGR,
        ICON_VOLUME_ON,
        ICON_VOLUME_LOW,
        ICON_VOLUME_MUTE,
        ICON_CPU,
        ICON_RAM,
        ICON_DISK,
        ICON_SEARCH,
        ICON_ARROW_UP,
        ICON_CLOSE_WHITE,
        ICON_DOWNLOAD_WHITE,
        ICON_UPLOAD_WHITE,
        ICON_UPLOAD_DIR_WHITE,
        ICON_SEND_WHITE,
        ICON_CHECK_OK,
        ICON_ALERT_ERROR,
        ICON_COUNT
    };

    Gdiplus::Bitmap* GetBitmap(IconId id);

    void Draw(Gdiplus::Graphics& g, IconId id, float x, float y, float w, float h);

    void DrawButtonContent(
        Gdiplus::Graphics& g,
        IconId icon,
        const wchar_t* text,
        const Gdiplus::Font& font,
        const Gdiplus::RectF& rect,
        const Gdiplus::Brush& textBrush,
        float iconSize,
        float gap
    );

    LRESULT HandleEditPlaceholder(
        HWND hWnd,
        UINT uMsg,
        WPARAM wParam,
        LPARAM lParam,
        WNDPROC oldProc,
        HFONT font,
        const wchar_t* placeholder
    );
}
