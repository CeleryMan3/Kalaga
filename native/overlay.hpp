// A small click-through window, aligned with the game's client area. All drawing is
// on the frame thread; the network callbacks only leave data for the next frame.
#pragma once
#include <windows.h>
#include <string_view>

namespace vmp {

class Overlay {
public:
    bool foreground() const {
        HWND w = GetForegroundWindow();
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        return pid == GetCurrentProcessId();
    }

    bool begin(HMODULE module) {
        if (!foreground()) { hide(); return false; }
        HWND game = GetForegroundWindow();
        RECT r{};
        POINT at{};
        if (!GetClientRect(game, &r) || r.right <= 0 || r.bottom <= 0 || !ClientToScreen(game, &at)) { hide(); return false; }
        if (!IsWindow(window_)) {
            window_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, game, nullptr, module, nullptr);
            if (!window_) return false;
        }
        if (!dc_) {
            dc_ = CreateCompatibleDC(nullptr);
            if (!dc_) return false;
        }
        if (!bitmap_ || r.right != width_ || r.bottom != height_) {
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = r.right;
            info.bmiHeader.biHeight = -r.bottom;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            void* pixels = nullptr;
            HBITMAP next = CreateDIBSection(dc_, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
            if (!next) { hide(); return false; }
            SelectObject(dc_, next);
            if (bitmap_) DeleteObject(bitmap_);
            bitmap_ = next;
            width_ = r.right; height_ = r.bottom;
            SetBkMode(dc_, TRANSPARENT);
            SelectObject(dc_, GetStockObject(DEFAULT_GUI_FONT));
        }
        at_ = at;
        drawn_ = false;
        return true;
    }

    void text(float x, float y, std::wstring_view line, bool center = false) {
        start_drawing();
        int px = static_cast<int>(x * static_cast<float>(width_));
        int py = static_cast<int>(y * static_cast<float>(height_));
        const int n = static_cast<int>(line.size());
        SetTextAlign(dc_, center ? TA_CENTER : TA_LEFT);
        SetTextColor(dc_, RGB(22, 22, 22));
        TextOutW(dc_, px + 1, py + 1, line.data(), n);
        SetTextColor(dc_, RGB(255, 255, 255));
        TextOutW(dc_, px, py, line.data(), n);
    }

    void line(float x, float y, float to_x, float to_y, COLORREF colour) {
        start_drawing();
        SelectObject(dc_, GetStockObject(DC_PEN));
        SetDCPenColor(dc_, colour);
        const float w = static_cast<float>(width_), h = static_cast<float>(height_);
        MoveToEx(dc_, static_cast<int>(x * w), static_cast<int>(y * h), nullptr);
        LineTo(dc_, static_cast<int>(to_x * w), static_cast<int>(to_y * h));
    }

    void end() {
        if (!drawn_) { hide(); return; }
        SIZE size{width_, height_};
        POINT source{};
        if (!UpdateLayeredWindow(window_, nullptr, &at_, &size, dc_, &source, RGB(0, 0, 0), nullptr, ULW_COLORKEY)) {
            hide();
            return;
        }
        if (!IsWindowVisible(window_))
            SetWindowPos(window_, HWND_TOP, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    }

    void hide() { if (window_ && IsWindowVisible(window_)) ShowWindow(window_, SW_HIDE); }

private:
    void start_drawing() {
        if (!drawn_) PatBlt(dc_, 0, 0, width_, height_, BLACKNESS);
        drawn_ = true;
    }

    HWND window_ = nullptr;
    HDC dc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    POINT at_{};
    int width_ = 0, height_ = 0;
    bool drawn_ = false;
};

} // namespace vmp
