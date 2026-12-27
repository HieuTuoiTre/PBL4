#pragma once
#include <vector>
#include <windows.h>
#include "../../Shared/Protocol.h"

namespace ScreenCapture {
    // 1. Khởi tạo các Device Context (HDC) hoặc DirectX 11 DXGI
    bool Initialize();

    // 2. Chụp toàn bộ hoặc vùng thay đổi của màn hình; khi encodeJpeg = true sẽ nén thành JPEG vào outBuffer,
    // khi encodeJpeg = false (chế độ Raw Encoding) chỉ cập nhật bộ đệm pixel và bỏ qua bước nén JPEG.
    bool CaptureFrame(std::vector<char>& outBuffer, int& outX, int& outY, int& outWidth, int& outHeight, bool encodeJpeg = true);

    // 3. Giải phóng tài nguyên đồ họa phiên hiện tại (giữ lại D3D11 Device để tái sử dụng)
    void Cleanup();

    // 3b. Giải phóng hoàn toàn D3D11 Device khi tắt ứng dụng (tránh tạo/hủy device lặp lại mỗi phiên)
    void Shutdown();

    // 4. Yêu cầu gửi toàn bộ màn hình (Full-Frame) ở khung kế tiếp (khi Manager mới kết nối)
    void ForceFullFrame();

    // 5. Lấy con trỏ đệm pixel 32-bit BGRX thô (dùng cho VNC Raw Encoding khi Client không hỗ trợ Tight)
    const uint32_t* GetCurrentFramePixels(int& outWidth, int& outHeight);

    // 6. Kiểm tra xem ScreenCapture có đang dùng DXGI Desktop Duplication hay GDI fallback
    bool IsUsingDxgi();
}
