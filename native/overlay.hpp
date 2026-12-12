// A small click-through window, aligned with the game's client area. The frame thread only
// draws into a bitmap in memory; the window itself is made, shown, updated and hidden by a
// thread of its own that answers the window's messages. (Showing a window from the game's
// script thread froze the game: that thread never answers messages.) If the window's thread
// is busy or stuck, a frame's drawing is skipped: the game never waits for it.
#pragma once
#include <windows.h>
#include <atomic>
#include <mutex>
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
        if (!thread_) {
            module_ = module;
            wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!wake_) return false;
            thread_ = CreateThread(nullptr, 0, &Overlay::run, this, 0, nullptr);
            if (!thread_) return false;
        }
        if (!mu_.try_lock()) return false; // the window's thread is showing the last picture: this frame draws nothing
        locked_ = true;
        if (!dc_) {
            dc_ = CreateCompatibleDC(nullptr);
            if (!dc_) { unlock(); return false; }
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
            if (!next) { unlock(); hide(); return false; }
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
        if (!locked_) return;
        const bool drawn = drawn_;
        show_at_ = at_; show_size_ = SIZE{width_, height_};
        unlock();
        if (!drawn) { hide(); return; }
        drawn_at_.store(GetTickCount64());
        want_.store(1);
        SetEvent(wake_);
    }

    // A frame that stopped half-way (it faulted): what it drew is not shown, the bitmap is free again.
    void cancel() { unlock(); }

    void hide() { if (thread_ && shown_.load()) { want_.store(2); SetEvent(wake_); } }

private:
    void start_drawing() {
        if (!drawn_) PatBlt(dc_, 0, 0, width_, height_, BLACKNESS);
        drawn_ = true;
    }
    void unlock() { if (locked_) { locked_ = false; mu_.unlock(); } }

    // The window's own thread: it makes the window, answers its messages, and shows or hides it when asked.
    static DWORD WINAPI run(void* self) { static_cast<Overlay*>(self)->loop(); return 0; }
    void loop() {
        window_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
            L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, module_, nullptr);
        if (!window_) return;
        for (;;) {
            MsgWaitForMultipleObjects(1, &wake_, FALSE, 250, QS_ALLINPUT);
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            const int want = want_.exchange(0);
            if (want == 1) {
                bool ok;
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    POINT source{};
                    ok = dc_ && UpdateLayeredWindow(window_, nullptr, &show_at_, &show_size_, dc_, &source, RGB(0, 0, 0), nullptr, ULW_COLORKEY);
                }
                if (ok && !shown_.load()) {
                    SetWindowPos(window_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
                    shown_.store(true);
                }
            } else if (want == 2 && shown_.load()) {
                ShowWindow(window_, SW_HIDE);
                shown_.store(false);
            }
            // Frames stopped (a pause, a loading screen, the game lost the focus and waits), or
            // another program is in front: the last picture is not left on top of everything.
            if (shown_.load() && (GetTickCount64() - drawn_at_.load() > 500 || !foreground())) {
                ShowWindow(window_, SW_HIDE);
                shown_.store(false);
            }
        }
    }

    std::mutex mu_; // the bitmap: the frame thread while it draws, the window's thread while it shows it
    HANDLE thread_ = nullptr, wake_ = nullptr;
    HMODULE module_ = nullptr;
    std::atomic<int> want_{0}; // 1: show what was drawn, 2: hide
    std::atomic<bool> shown_{false};
    std::atomic<uint64_t> drawn_at_{0}; // when the frame thread last finished a picture (GetTickCount64)
    POINT show_at_{};
    SIZE show_size_{};
    bool locked_ = false;

    HWND window_ = nullptr;
    HDC dc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    POINT at_{};
    int width_ = 0, height_ = 0;
    bool drawn_ = false;
};

} // namespace vmp
