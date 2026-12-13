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
            used_ = {}; // (a new bitmap is black)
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
        SIZE is{};
        GetTextExtentPoint32W(dc_, line.data(), n, &is);
        const int left = center ? px - is.cx / 2 : px;
        touch(left - 2, py - 1, left + is.cx + 3, py + is.cy + 2);
    }

    void line(float x, float y, float to_x, float to_y, COLORREF colour) {
        start_drawing();
        SelectObject(dc_, GetStockObject(DC_PEN));
        SetDCPenColor(dc_, colour);
        const float w = static_cast<float>(width_), h = static_cast<float>(height_);
        const int x0 = static_cast<int>(x * w), y0 = static_cast<int>(y * h), x1 = static_cast<int>(to_x * w), y1 = static_cast<int>(to_y * h);
        MoveToEx(dc_, x0, y0, nullptr);
        LineTo(dc_, x1, y1);
        touch(std::min(x0, x1) - 1, std::min(y0, y1) - 1, std::max(x0, x1) + 2, std::max(y0, y1) + 2);
    }

    void end() {
        if (!locked_) return;
        const bool drawn = drawn_;
        // Only the part that was drawn on is shown: the whole screen at every frame cost more
        // than everything else this plugin does.
        RECT part = used_;
        part.left = std::clamp<LONG>(part.left, 0, width_ - 1); part.top = std::clamp<LONG>(part.top, 0, height_ - 1);
        part.right = std::clamp<LONG>(part.right, part.left + 1, width_); part.bottom = std::clamp<LONG>(part.bottom, part.top + 1, height_);
        if (drawn) { from_ = POINT{part.left, part.top}; show_at_ = POINT{at_.x + part.left, at_.y + part.top}; show_size_ = SIZE{part.right - part.left, part.bottom - part.top}; }
        unlock();
        if (!drawn) { hide(); return; }
        drawn_at_.store(GetTickCount64());
        want_.store(1);
        SetEvent(wake_);
    }

    // A frame that stopped half-way (it faulted): what it drew is not shown, the bitmap is free again.
    void cancel() { unlock(); }
    uint32_t show_us() const { return show_us_.load(); } // what showing the last picture took, on its own thread

    void hide() { if (thread_ && shown_.load()) { want_.store(2); SetEvent(wake_); } }

private:
    void start_drawing() {
        if (!drawn_) { // what the last picture left is wiped
            if (used_.right > used_.left) PatBlt(dc_, used_.left, used_.top, used_.right - used_.left, used_.bottom - used_.top, BLACKNESS);
            used_ = {};
        }
        drawn_ = true;
    }
    void touch(int l, int t, int r, int b) {
        if (used_.right <= used_.left) { used_ = RECT{l, t, r, b}; return; }
        used_.left = std::min<LONG>(used_.left, l); used_.top = std::min<LONG>(used_.top, t);
        used_.right = std::max<LONG>(used_.right, r); used_.bottom = std::max<LONG>(used_.bottom, b);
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
                    POINT source = from_;
                    LARGE_INTEGER f, t0, t1;
                    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
                    ok = dc_ && UpdateLayeredWindow(window_, nullptr, &show_at_, &show_size_, dc_, &source, RGB(0, 0, 0), nullptr, ULW_COLORKEY);
                    QueryPerformanceCounter(&t1);
                    show_us_.store(static_cast<uint32_t>((t1.QuadPart - t0.QuadPart) * 1'000'000 / f.QuadPart));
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
    std::atomic<uint32_t> show_us_{0};
    POINT show_at_{}, from_{};
    SIZE show_size_{};
    bool locked_ = false;

    HWND window_ = nullptr;
    HDC dc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    POINT at_{};
    int width_ = 0, height_ = 0;
    bool drawn_ = false;
    RECT used_{}; // the part of the bitmap the last picture is on
};

} // namespace vmp
