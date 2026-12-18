#pragma once

#include <windows.h>

constexpr WORD IDI_APP_ICON = 101;

inline HICON LoadAppIcon(HINSTANCE hInst, bool smallIcon) {
    HINSTANCE module = hInst ? hInst : GetModuleHandleW(NULL);
    int cx = GetSystemMetrics(smallIcon ? SM_CXSMICON : SM_CXICON);
    int cy = GetSystemMetrics(smallIcon ? SM_CYSMICON : SM_CYICON);
    HICON icon = static_cast<HICON>(LoadImageW(
        module,
        MAKEINTRESOURCEW(IDI_APP_ICON),
        IMAGE_ICON,
        cx,
        cy,
        LR_DEFAULTCOLOR | LR_SHARED
    ));
    if (!icon) {
        icon = LoadIconW(NULL, IDI_APPLICATION);
    }
    return icon;
}
