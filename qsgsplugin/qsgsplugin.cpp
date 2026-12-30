#include <windows.h>
#include <gdiplus.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <atomic>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <cstdlib>
#include <cstddef>

struct lua_State;

namespace {

HINSTANCE g_hInst = nullptr;
std::atomic<unsigned int> g_slotMask(0);
std::atomic<HWND> g_lastEmotionHwnd(nullptr);

// ==================== 公共常量 ====================
const wchar_t *const kToastClass   = L"QSgsHelloToastClass";
const wchar_t *const kEmotionClass = L"QSgsEmotionPlayerClass";
const wchar_t *const kBgMsgClass   = L"QSgsBgVideoMsgClass";

// Toast 参数
const int    kMinToastW     = 160;
const int    kMaxTextW      = 320;
const int    kMinToastH     = 44;
const int    kPadLeft       = 24;
const int    kPadRight      = 16;
const int    kPadVert       = 10;
const int    kToastMarginR  = 20;
const int    kToastMarginT  = 42;    // 避开 QMainWindow 顶部菜单栏
const int    kSlideDist     = 24;
const BYTE   kToastMaxAlpha = 205;   // 约 80% 不透明度
const DWORD  kFadeInMs      = 400;
const DWORD  kHoldMs        = 5000;
const DWORD  kFadeOutMs     = 400;
const size_t kMaxToastBytes = 4096;

// Emotion 参数（与 PixmapAnimation / Photo::setEmotion 一致）
const DWORD  kFrameIntervalMs = 50;   // 20 FPS
const DWORD  kWeaponDelayMs   = 600;
const DWORD  kSingleImageMs   = 2000;
const int    kEmotionMarginL  = 0;    // 贴合主菜单左下角
const int    kEmotionMarginB  = 0;
const size_t kMaxEmotionBytes = 1024;
const size_t kMaxBgBytes      = 2048;

inline int maxInt(int a, int b) {
    return (a > b) ? a : b;
}

// ==================== 公共 RAII 与工具函数 ====================
template <typename HandleT>
class ScopedGdi {
public:
    explicit ScopedGdi(HandleT h = nullptr) : handle_(h) {}
    ~ScopedGdi() {
        if (handle_ != nullptr) {
            DeleteObject(handle_);
        }
    }
    ScopedGdi(const ScopedGdi &) = delete;
    ScopedGdi &operator=(const ScopedGdi &) = delete;

    HandleT get() const { return handle_; }

private:
    HandleT handle_;
};

std::string getTempFilePath(const char *filename) {
    char buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableA("TEMP", buf, MAX_PATH - 48);
    if (n == 0 || n >= MAX_PATH - 48) {
        n = GetEnvironmentVariableA("TMP", buf, MAX_PATH - 48);
    }
    std::string dir = (n > 0 && n < MAX_PATH - 48) ? std::string(buf, n) : ".";
    while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/')) {
        dir.pop_back();
    }
    return dir + "\\" + filename;
}

std::wstring utf8ToWide(const std::string &utf8) {
    size_t offset = 0;
    if (utf8.size() >= 3 &&
        static_cast<unsigned char>(utf8[0]) == 0xEF &&
        static_cast<unsigned char>(utf8[1]) == 0xBB &&
        static_cast<unsigned char>(utf8[2]) == 0xBF) {
        offset = 3;
    }
    if (offset >= utf8.size()) return L"";

    const char *src = utf8.data() + offset;
    int srcLen = static_cast<int>(utf8.size() - offset);
    int wlen = MultiByteToWideChar(CP_UTF8, 0, src, srcLen, nullptr, 0);
    if (wlen <= 0) return L"";

    std::wstring res(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, src, srcLen, &res[0], wlen);
    return res;
}

std::wstring readAndConsumeTempUtf8(const char *filename, size_t maxBytes) {
    const std::string path = getTempFilePath(filename);
    std::string raw;
    {
        std::ifstream ifs(path.c_str(), std::ios::binary);
        if (ifs) {
            raw.resize(maxBytes);
            ifs.read(&raw[0], static_cast<std::streamsize>(maxBytes));
            raw.resize(static_cast<size_t>(ifs.gcount()));
        }
    }
    DeleteFileA(path.c_str());
    return utf8ToWide(raw);
}

std::wstring getExeDir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring full(buf, n);
    size_t pos = full.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : full.substr(0, pos);
}

bool fileExists(const std::wstring &path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

struct FindCtx {
    DWORD pid;
    HWND hwnd;
};

BOOL CALLBACK enumMainWndProc(HWND hwnd, LPARAM lParam) {
    auto *ctx = reinterpret_cast<FindCtx *>(lParam);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;
    if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;

    RECT rc = {};
    if (!GetClientRect(hwnd, &rc)) return TRUE;
    if ((rc.right - rc.left) < 400 || (rc.bottom - rc.top) < 300) return TRUE;

    ctx->hwnd = hwnd;
    return FALSE;
}

HWND findMainWindow() {
    FindCtx ctx = { GetCurrentProcessId(), nullptr };
    EnumWindows(enumMainWndProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.hwnd;
}

std::atomic<bool> g_mainWndReady(false);

HWND waitForMainWindow(DWORD timeoutMs) {
    DWORD start = GetTickCount();
    while ((GetTickCount() - start) < timeoutMs) {
        HWND hwnd = findMainWindow();
        if (hwnd != nullptr) {
            if (g_mainWndReady.load(std::memory_order_acquire)) {
                return hwnd; // 局内后续调用零延迟
            }
            // 1) 发送 WM_NULL 探针：确保 Qt 主线程已进入 qApp->exec() 并处理完初始消息
            DWORD_PTR res = 0;
            if (SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 1000, &res) == 0) {
                Sleep(50);
                continue;
            }
            // 2) 等待主窗口尺寸稳定且无待绘制脏区（避开最大化与背景首帧重绘）
            RECT r1 = {}, r2 = {};
            GetClientRect(hwnd, &r1);
            Sleep(150);
            if (!IsWindow(hwnd) || !IsWindowVisible(hwnd)) {
                continue;
            }
            GetClientRect(hwnd, &r2);
            if (r1.right == r2.right && r1.bottom == r2.bottom &&
                !GetUpdateRect(hwnd, nullptr, FALSE)) {
                g_mainWndReady.store(true, std::memory_order_release);
                return hwnd;
            }
        }
        Sleep(50);
    }
    return nullptr;
}

void syncZOrderAndShow(HWND hwnd, HWND mainWnd, bool movePos, int x, int y) {
    bool alreadyVisible = (IsWindowVisible(hwnd) != FALSE);
    HWND prev = GetWindow(mainWnd, GW_HWNDPREV);
    HWND insertAfter = (prev == nullptr) ? HWND_TOP : (prev == hwnd ? nullptr : prev);

    // 已显示、无需移动、且 Z 序已紧贴主窗口上方时直接跳过，避免每 16ms 干扰 DWM
    if (alreadyVisible && !movePos && insertAfter == nullptr) {
        return;
    }

    UINT flags = SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING;
    if (!alreadyVisible) flags |= SWP_SHOWWINDOW;
    if (!movePos) flags |= SWP_NOMOVE;
    if (insertAfter == nullptr) flags |= SWP_NOZORDER;
    SetWindowPos(hwnd, insertAfter, x, y, 0, 0, flags);
}

// ==================== 模块 1：右上角绿色半透明 Toast ====================
class SlotGuard {
public:
    SlotGuard() : slot_(0), acquired_(false) {
        for (int i = 0; i < 8; ++i) {
            unsigned int bit = 1u << i;
            unsigned int expected = g_slotMask.load(std::memory_order_relaxed);
            while ((expected & bit) == 0) {
                if (g_slotMask.compare_exchange_weak(
                        expected, expected | bit, std::memory_order_acq_rel)) {
                    slot_ = i;
                    acquired_ = true;
                    return;
                }
            }
        }
    }

    ~SlotGuard() {
        if (acquired_) {
            g_slotMask.fetch_and(~(1u << slot_), std::memory_order_release);
        }
    }

    SlotGuard(const SlotGuard &) = delete;
    SlotGuard &operator=(const SlotGuard &) = delete;

    int index() const { return slot_; }

private:
    int slot_;
    bool acquired_;
};

class ToastWindow {
public:
    ToastWindow(HWND mainWnd, std::wstring text)
        : mainWnd_(mainWnd),
          text_(std::move(text)),
          font_(CreateFontW(
              -15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI")),
          toastW_(kMinToastW),
          toastH_(kMinToastH),
          textH_(0),
          startTick_(0) {
        measureBox();
    }

    void run() {
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &ToastWindow::wndProc;
        wc.hInstance = g_hInst;
        wc.lpszClassName = kToastClass;
        RegisterClassExW(&wc);

        startTick_ = GetTickCount();

        HWND hwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kToastClass, L"",
            WS_POPUP,
            0, 0, toastW_, toastH_,
            nullptr, nullptr, g_hInst, this);
        if (hwnd == nullptr) return;

        HRGN rgn = CreateRoundRectRgn(0, 0, toastW_ + 1, toastH_ + 1, 12, 12);
        if (rgn != nullptr) {
            SetWindowRgn(hwnd, rgn, FALSE);
        }

        SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);
        updateFrame(hwnd);
        SetTimer(hwnd, 1, 16, nullptr);

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

private:
    void measureBox() {
        HDC hdc = GetDC(nullptr);
        HGDIOBJ oldFont = SelectObject(hdc, font_.get());

        RECT rc = {};
        DrawTextW(hdc, text_.c_str(), -1, &rc, DT_CALCRECT | DT_NOPREFIX);
        if ((rc.right - rc.left) > kMaxTextW) {
            rc.left = 0;
            rc.top = 0;
            rc.right = kMaxTextW;
            rc.bottom = 0;
            DrawTextW(hdc, text_.c_str(), -1, &rc,
                      DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        }

        int textW = rc.right - rc.left;
        textH_ = rc.bottom - rc.top;
        toastW_ = maxInt(kMinToastW, textW + kPadLeft + kPadRight);
        toastH_ = maxInt(kMinToastH, textH_ + kPadVert * 2);

        SelectObject(hdc, oldFont);
        ReleaseDC(nullptr, hdc);
    }

    void updateFrame(HWND hwnd) {
        if (!IsWindow(mainWnd_)) {
            KillTimer(hwnd, 1);
            DestroyWindow(hwnd);
            return;
        }

        DWORD elapsed = GetTickCount() - startTick_;
        if (elapsed >= kFadeInMs + kHoldMs + kFadeOutMs) {
            KillTimer(hwnd, 1);
            DestroyWindow(hwnd);
            return;
        }

        if (!IsWindowVisible(mainWnd_) || IsIconic(mainWnd_)) {
            ShowWindow(hwnd, SW_HIDE);
            return;
        }

        int offsetY = 0;
        BYTE alpha = kToastMaxAlpha;

        if (elapsed < kFadeInMs) {
            double t = static_cast<double>(elapsed) / kFadeInMs;
            double inv = 1.0 - t;
            double ease = 1.0 - inv * inv * inv;
            offsetY = static_cast<int>((1.0 - ease) * kSlideDist);
            alpha = static_cast<BYTE>(ease * kToastMaxAlpha);
        } else if (elapsed < kFadeInMs + kHoldMs) {
            offsetY = 0;
            alpha = kToastMaxAlpha;
        } else {
            double t = static_cast<double>(elapsed - kFadeInMs - kHoldMs) / kFadeOutMs;
            double ease = t * t * t;
            offsetY = -static_cast<int>(ease * kSlideDist);
            alpha = static_cast<BYTE>((1.0 - ease) * kToastMaxAlpha);
        }

        RECT crc = {};
        GetClientRect(mainWnd_, &crc);
        POINT pt = {
            crc.right - toastW_ - kToastMarginR,
            crc.top + kToastMarginT + slot_.index() * (toastH_ + 10) + offsetY
        };
        ClientToScreen(mainWnd_, &pt);

        SetLayeredWindowAttributes(hwnd, 0, alpha, LWA_ALPHA);
        syncZOrderAndShow(hwnd, mainWnd_, true, pt.x, pt.y);
    }

    void onPaint(HWND hwnd) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);

        ScopedGdi<HBRUSH> bgBrush(CreateSolidBrush(RGB(22, 92, 46)));
        ScopedGdi<HPEN>   borderPen(CreatePen(PS_SOLID, 2, RGB(88, 224, 120)));
        ScopedGdi<HBRUSH> barBrush(CreateSolidBrush(RGB(110, 245, 140)));

        HGDIOBJ oldBrush = SelectObject(hdc, bgBrush.get());
        HGDIOBJ oldPen   = SelectObject(hdc, borderPen.get());
        HGDIOBJ oldFont  = SelectObject(hdc, font_.get());

        RoundRect(hdc, 1, 1, toastW_ - 1, toastH_ - 1, 12, 12);

        RECT barRc = { 10, 10, 14, toastH_ - 10 };
        FillRect(hdc, &barRc, barBrush.get());

        int topPad = (toastH_ - textH_) / 2;
        RECT textRc = { kPadLeft, topPad, toastW_ - kPadRight + 2, topPad + textH_ };
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(236, 255, 240));
        DrawTextW(hdc, text_.c_str(), -1, &textRc,
                  DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);

        SelectObject(hdc, oldFont);
        SelectObject(hdc, oldPen);
        SelectObject(hdc, oldBrush);
        EndPaint(hwnd, &ps);
    }

    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            onPaint(hwnd);
            return 0;
        case WM_TIMER:
            if (wParam == 1) updateFrame(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        ToastWindow *self = nullptr;
        if (msg == WM_CREATE) {
            auto *cs = reinterpret_cast<CREATESTRUCTW *>(lParam);
            self = reinterpret_cast<ToastWindow *>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<ToastWindow *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->handleMessage(hwnd, msg, wParam, lParam)
                    : DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    HWND mainWnd_;
    std::wstring text_;
    ScopedGdi<HFONT> font_;
    SlotGuard slot_;
    int toastW_;
    int toastH_;
    int textH_;
    DWORD startTick_;
};

DWORD WINAPI toastThreadProc(LPVOID param) {
    std::unique_ptr<std::wstring> text(static_cast<std::wstring *>(param));
    HWND mainWnd = waitForMainWindow(30000);
    if (mainWnd == nullptr) return 0;

    Sleep(200);
    ToastWindow toast(mainWnd, std::move(*text));
    toast.run();
    return 0;
}

// ==================== 模块 2：左下角 PNG 帧动画（Emotion） ====================
struct Frame {
    HBITMAP hbmp;
    int w;
    int h;

    Frame() : hbmp(nullptr), w(0), h(0) {}
    Frame(HBITMAP b, int width, int height) : hbmp(b), w(width), h(height) {}
    Frame(Frame &&other) : hbmp(other.hbmp), w(other.w), h(other.h) {
        other.hbmp = nullptr;
        other.w = 0;
        other.h = 0;
    }
    Frame &operator=(Frame &&other) {
        if (this != &other) {
            if (hbmp != nullptr) DeleteObject(hbmp);
            hbmp = other.hbmp;
            w = other.w;
            h = other.h;
            other.hbmp = nullptr;
            other.w = 0;
            other.h = 0;
        }
        return *this;
    }
    ~Frame() {
        if (hbmp != nullptr) DeleteObject(hbmp);
    }

    Frame(const Frame &) = delete;
    Frame &operator=(const Frame &) = delete;
};

struct PlayRequest {
    std::wstring emotion;
    bool loop;
};

class GdiplusGuard {
public:
    GdiplusGuard() : token_(0), ok_(false) {
        Gdiplus::GdiplusStartupInput input;
        ok_ = (Gdiplus::GdiplusStartup(&token_, &input, nullptr) == Gdiplus::Ok);
    }
    ~GdiplusGuard() {
        if (ok_) {
            Gdiplus::GdiplusShutdown(token_);
        }
    }
    bool ok() const { return ok_; }

private:
    ULONG_PTR token_;
    bool ok_;
};

Frame loadPngFrame(const std::wstring &filePath, float scale) {
    std::unique_ptr<Gdiplus::Bitmap> src(new Gdiplus::Bitmap(filePath.c_str()));
    if (!src || src->GetLastStatus() != Gdiplus::Ok) return Frame();

    int srcW = static_cast<int>(src->GetWidth());
    int srcH = static_cast<int>(src->GetHeight());
    if (srcW <= 0 || srcH <= 0) return Frame();

    int outW = (scale != 1.0f) ? maxInt(1, static_cast<int>(srcW * scale + 0.5f)) : srcW;
    int outH = (scale != 1.0f) ? maxInt(1, static_cast<int>(srcH * scale + 0.5f)) : srcH;

    std::unique_ptr<Gdiplus::Bitmap> scaled;
    Gdiplus::Bitmap *target = src.get();
    if (scale != 1.0f) {
        scaled.reset(new Gdiplus::Bitmap(outW, outH, PixelFormat32bppPARGB));
        if (!scaled || scaled->GetLastStatus() != Gdiplus::Ok) return Frame();
        Gdiplus::Graphics g(scaled.get());
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.DrawImage(src.get(), 0, 0, outW, outH);
        target = scaled.get();
    }

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = outW;
    bmi.bmiHeader.biHeight = -outH; // top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *dibBits = nullptr;
    HDC screenDC = GetDC(nullptr);
    HBITMAP hbmp = CreateDIBSection(screenDC, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    ReleaseDC(nullptr, screenDC);
    if (hbmp == nullptr || dibBits == nullptr) {
        if (hbmp != nullptr) DeleteObject(hbmp);
        return Frame();
    }

    Gdiplus::BitmapData bd;
    Gdiplus::Rect lockRect(0, 0, outW, outH);
    if (target->LockBits(&lockRect, Gdiplus::ImageLockModeRead, PixelFormat32bppPARGB, &bd) != Gdiplus::Ok) {
        DeleteObject(hbmp);
        return Frame();
    }

    const size_t rowBytes = static_cast<size_t>(outW) * 4;
    unsigned char *dstPtr = static_cast<unsigned char *>(dibBits);
    const unsigned char *srcPtr = static_cast<const unsigned char *>(bd.Scan0);
    for (int y = 0; y < outH; ++y) {
        std::memcpy(dstPtr + static_cast<size_t>(y) * rowBytes,
                    srcPtr + y * bd.Stride,
                    rowBytes);
    }
    target->UnlockBits(&bd);

    return Frame(hbmp, outW, outH);
}

class EmotionPlayer {
public:
    EmotionPlayer(HWND mainWnd, std::vector<Frame> frames, bool isSingleImage, bool loop)
        : mainWnd_(mainWnd),
          frames_(std::move(frames)),
          isSingleImage_(isSingleImage),
          loop_(loop),
          startTick_(0),
          lastFrameIdx_(static_cast<size_t>(-1)),
          lastAlpha_(0),
          lastX_(0),
          lastY_(0),
          hasDrawn_(false),
          memDC_(nullptr) {}

    ~EmotionPlayer() {
        if (memDC_ != nullptr) {
            DeleteDC(memDC_);
        }
    }

    void run() {
        if (frames_.empty()) return;

        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &EmotionPlayer::wndProc;
        wc.hInstance = g_hInst;
        wc.lpszClassName = kEmotionClass;
        RegisterClassExW(&wc);

        HDC screenDC = GetDC(nullptr);
        memDC_ = CreateCompatibleDC(screenDC);
        ReleaseDC(nullptr, screenDC);
        if (memDC_ == nullptr) return;

        startTick_ = GetTickCount();

        HWND hwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kEmotionClass, L"",
            WS_POPUP,
            0, 0, frames_[0].w, frames_[0].h,
            nullptr, nullptr, g_hInst, this);
        if (hwnd == nullptr) return;

        g_lastEmotionHwnd.store(hwnd, std::memory_order_release);

        updateFrame(hwnd);
        SetTimer(hwnd, 1, 16, nullptr);

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        HWND expected = hwnd;
        g_lastEmotionHwnd.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    }

private:
    void updateFrame(HWND hwnd) {
        if (!IsWindow(mainWnd_)) {
            KillTimer(hwnd, 1);
            DestroyWindow(hwnd);
            return;
        }

        DWORD elapsed = GetTickCount() - startTick_;
        size_t frameIdx = 0;
        BYTE alpha = 255;

        if (isSingleImage_) {
            if (!loop_ && elapsed >= kSingleImageMs) {
                KillTimer(hwnd, 1);
                DestroyWindow(hwnd);
                return;
            }
            if (loop_) {
                alpha = (elapsed < 500) ? static_cast<BYTE>(elapsed * 255 / 500) : 255;
            } else if (elapsed < 500) {
                alpha = static_cast<BYTE>(elapsed * 255 / 500);
            } else if (elapsed <= 1500) {
                alpha = 255;
            } else {
                alpha = static_cast<BYTE>((kSingleImageMs - elapsed) * 255 / 500);
            }
        } else {
            size_t totalFrames = frames_.size();
            size_t rawIdx = static_cast<size_t>(elapsed / kFrameIntervalMs);
            if (rawIdx >= totalFrames) {
                if (!loop_) {
                    KillTimer(hwnd, 1);
                    DestroyWindow(hwnd);
                    return;
                }
                frameIdx = rawIdx % totalFrames;
            } else {
                frameIdx = rawIdx;
            }
        }

        if (!IsWindowVisible(mainWnd_) || IsIconic(mainWnd_)) {
            ShowWindow(hwnd, SW_HIDE);
            return;
        }

        const Frame &fr = frames_[frameIdx];
        RECT crc = {};
        GetClientRect(mainWnd_, &crc);
        POINT dst = {
            crc.left + kEmotionMarginL,
            crc.bottom - fr.h - kEmotionMarginB
        };
        ClientToScreen(mainWnd_, &dst);

        if (!hasDrawn_ || frameIdx != lastFrameIdx_ || alpha != lastAlpha_ ||
            dst.x != lastX_ || dst.y != lastY_) {
            HGDIOBJ oldBmp = SelectObject(memDC_, fr.hbmp);
            HDC screenDC = GetDC(nullptr);
            POINT ptSrc = { 0, 0 };
            SIZE sz = { fr.w, fr.h };
            BLENDFUNCTION bf = {};
            bf.BlendOp = AC_SRC_OVER;
            bf.SourceConstantAlpha = alpha;
            bf.AlphaFormat = AC_SRC_ALPHA;

            UpdateLayeredWindow(hwnd, screenDC, &dst, &sz, memDC_, &ptSrc, 0, &bf, ULW_ALPHA);

            ReleaseDC(nullptr, screenDC);
            SelectObject(memDC_, oldBmp);

            lastFrameIdx_ = frameIdx;
            lastAlpha_ = alpha;
            lastX_ = dst.x;
            lastY_ = dst.y;
            hasDrawn_ = true;
        }

        syncZOrderAndShow(hwnd, mainWnd_, false, 0, 0);
    }

    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_TIMER:
            if (wParam == 1) updateFrame(hwnd);
            return 0;
        case WM_CLOSE:
            KillTimer(hwnd, 1);
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        EmotionPlayer *self = nullptr;
        if (msg == WM_CREATE) {
            auto *cs = reinterpret_cast<CREATESTRUCTW *>(lParam);
            self = reinterpret_cast<EmotionPlayer *>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<EmotionPlayer *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->handleMessage(hwnd, msg, wParam, lParam)
                    : DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    HWND mainWnd_;
    std::vector<Frame> frames_;
    bool isSingleImage_;
    bool loop_;
    DWORD startTick_;
    size_t lastFrameIdx_;
    BYTE lastAlpha_;
    LONG lastX_;
    LONG lastY_;
    bool hasDrawn_;
    HDC memDC_;
};

PlayRequest parseEmotionRequest(std::wstring line) {
    PlayRequest req;
    req.loop = false;
    size_t sep = line.find(L'|');
    if (sep != std::wstring::npos) {
        std::wstring flag = line.substr(sep + 1);
        req.loop = (flag == L"1" || flag == L"true" || flag == L"loop");
        line = line.substr(0, sep);
    }
    while (!line.empty() && (line.back() == L'\r' || line.back() == L'\n' || line.back() == L' ')) {
        line.pop_back();
    }
    req.emotion = line.empty() ? std::wstring(L"seshia") : line;
    return req;
}

DWORD WINAPI emotionThreadProc(LPVOID param) {
    std::unique_ptr<PlayRequest> req(static_cast<PlayRequest *>(param));

    if (req->emotion == L".") {
        HWND active = g_lastEmotionHwnd.load(std::memory_order_acquire);
        if (active != nullptr && IsWindow(active)) {
            PostMessageW(active, WM_CLOSE, 0, 0);
        }
        return 0;
    }

    std::wstring rel = req->emotion;
    for (size_t i = 0; i < rel.size(); ++i) {
        if (rel[i] == L'/') rel[i] = L'\\';
    }

    float scale = 1.0f;
    if (req->emotion == L"no-success") scale = 0.5f;
    else if (req->emotion == L"success") scale = 0.8f;

    const std::wstring baseDir = getExeDir() + L"\\image\\system\\emotion\\";
    std::vector<Frame> frames;
    bool isSingleImage = false;

    {
        GdiplusGuard gdip;
        if (!gdip.ok()) return 0;

        const std::wstring singlePath = baseDir + rel + L".png";
        const std::wstring folderPrefix = baseDir + rel + L"\\";
        const std::wstring firstFrame = folderPrefix + L"0.png";

        if (fileExists(firstFrame)) {
            for (int i = 0; ; ++i) {
                std::wstring framePath = folderPrefix + std::to_wstring(i) + L".png";
                if (!fileExists(framePath)) break;
                Frame f = loadPngFrame(framePath, scale);
                if (f.hbmp == nullptr) break;
                frames.push_back(std::move(f));
            }
        } else if (fileExists(singlePath)) {
            Frame f = loadPngFrame(singlePath, scale);
            if (f.hbmp != nullptr) {
                frames.push_back(std::move(f));
                isSingleImage = true;
            }
        }
    }

    if (frames.empty()) return 0;

    HWND mainWnd = waitForMainWindow(30000);
    if (mainWnd == nullptr) return 0;

    // Sleep(50); // 如需给 DWM 额外留缓冲，可取消注释
    if (req->emotion.find(L"weapon") != std::wstring::npos) {
        Sleep(kWeaponDelayMs);
    }

    EmotionPlayer player(mainWnd, std::move(frames), isSingleImage, req->loop);
    player.run();
    return 0;
}

// ==================== 模块 3：独立音效播放（动态调用 fmodex.dll） ====================
const size_t kMaxAudioBytes = 1024;
const unsigned int kFmodDefault = 0x00000000u;
const unsigned int kFmodUnicode = 0x01000000u;
const int kFmodChannelFree = -1;

typedef int (__stdcall *PFN_FMOD_System_Create)(void **system);
typedef int (__stdcall *PFN_FMOD_System_Init)(void *system, int maxchannels, unsigned int flags, void *extradriverdata);
typedef int (__stdcall *PFN_FMOD_System_CreateSound)(void *system, const char *name_or_data, unsigned int mode, void *exinfo, void **sound);
typedef int (__stdcall *PFN_FMOD_System_PlaySound)(void *system, int channelid, void *sound, int paused, void **channel);
typedef int (__stdcall *PFN_FMOD_Channel_SetVolume)(void *channel, float volume);
typedef int (__stdcall *PFN_FMOD_Channel_IsPlaying)(void *channel, int *isplaying);
typedef int (__stdcall *PFN_FMOD_Channel_Stop)(void *channel);
typedef int (__stdcall *PFN_FMOD_System_Update)(void *system);
typedef int (__stdcall *PFN_FMOD_Sound_Release)(void *sound);
typedef int (__stdcall *PFN_FMOD_System_Release)(void *system);

struct FmodApi {
    PFN_FMOD_System_Create      System_Create;
    PFN_FMOD_System_Init        System_Init;
    PFN_FMOD_System_CreateSound System_CreateSound;
    PFN_FMOD_System_PlaySound   System_PlaySound;
    PFN_FMOD_Channel_SetVolume  Channel_SetVolume;
    PFN_FMOD_Channel_IsPlaying  Channel_IsPlaying;
    PFN_FMOD_Channel_Stop       Channel_Stop;
    PFN_FMOD_System_Update      System_Update;
    PFN_FMOD_Sound_Release      Sound_Release;
    PFN_FMOD_System_Release     System_Release;

    bool load() {
        HMODULE hMod = GetModuleHandleA("fmodex.dll");
        if (hMod == nullptr) {
            std::wstring dllPath = getExeDir() + L"\\fmodex.dll";
            hMod = LoadLibraryW(dllPath.c_str());
        }
        if (hMod == nullptr) return false;

        System_Create      = reinterpret_cast<PFN_FMOD_System_Create>(GetProcAddress(hMod, "FMOD_System_Create"));
        System_Init        = reinterpret_cast<PFN_FMOD_System_Init>(GetProcAddress(hMod, "FMOD_System_Init"));
        System_CreateSound = reinterpret_cast<PFN_FMOD_System_CreateSound>(GetProcAddress(hMod, "FMOD_System_CreateSound"));
        System_PlaySound   = reinterpret_cast<PFN_FMOD_System_PlaySound>(GetProcAddress(hMod, "FMOD_System_PlaySound"));
        Channel_SetVolume  = reinterpret_cast<PFN_FMOD_Channel_SetVolume>(GetProcAddress(hMod, "FMOD_Channel_SetVolume"));
        Channel_IsPlaying  = reinterpret_cast<PFN_FMOD_Channel_IsPlaying>(GetProcAddress(hMod, "FMOD_Channel_IsPlaying"));
        Channel_Stop       = reinterpret_cast<PFN_FMOD_Channel_Stop>(GetProcAddress(hMod, "FMOD_Channel_Stop"));
        System_Update      = reinterpret_cast<PFN_FMOD_System_Update>(GetProcAddress(hMod, "FMOD_System_Update"));
        Sound_Release      = reinterpret_cast<PFN_FMOD_Sound_Release>(GetProcAddress(hMod, "FMOD_Sound_Release"));
        System_Release     = reinterpret_cast<PFN_FMOD_System_Release>(GetProcAddress(hMod, "FMOD_System_Release"));

        return System_Create && System_Init && System_CreateSound && System_PlaySound &&
               Channel_SetVolume && Channel_IsPlaying && Channel_Stop &&
               System_Update && Sound_Release && System_Release;
    }
};

struct AudioRequest {
    std::wstring path;
    float volume;
};

AudioRequest parseAudioRequest(std::wstring line) {
    AudioRequest req;
    req.volume = 1.0f;

    size_t sep = line.find(L'|');
    if (sep != std::wstring::npos) {
        std::wstring volStr = line.substr(sep + 1);
        wchar_t *endPtr = nullptr;
        double v = std::wcstod(volStr.c_str(), &endPtr);
        if (endPtr != volStr.c_str()) {
            if (v < 0.0) v = 0.0;
            if (v > 1.0) v = 1.0;
            req.volume = static_cast<float>(v);
        }
        line = line.substr(0, sep);
    }

    while (!line.empty() && (line.back() == L'\r' || line.back() == L'\n' || line.back() == L' ')) {
        line.pop_back();
    }
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == L'/') line[i] = L'\\';
    }
    req.path = line;
    return req;
}

std::wstring resolveAudioPath(const std::wstring &relOrAbs) {
    if (relOrAbs.empty()) return L"";
    bool isAbs = (relOrAbs.size() >= 2 && relOrAbs[1] == L':') ||
                 (relOrAbs.size() >= 2 && relOrAbs[0] == L'\\' && relOrAbs[1] == L'\\');
    if (isAbs) return relOrAbs;
    return getExeDir() + L"\\" + relOrAbs;
}

DWORD WINAPI audioThreadProc(LPVOID param) {
    std::unique_ptr<AudioRequest> req(static_cast<AudioRequest *>(param));
    std::wstring fullPath = resolveAudioPath(req->path);
    if (fullPath.empty() || !fileExists(fullPath)) return 0;

    // 与 Toast / Emotion 保持同步：等待主菜单窗口出现后再发声
    HWND mainWnd = waitForMainWindow(30000);
    if (mainWnd == nullptr) return 0;
    Sleep(200);

    FmodApi fmod = {};
    if (!fmod.load()) return 0;

    void *sys = nullptr;
    if (fmod.System_Create(&sys) != 0 || sys == nullptr) return 0;

    if (fmod.System_Init(sys, 32, 0, nullptr) == 0) {
        void *sound = nullptr;
        if (fmod.System_CreateSound(
                sys,
                reinterpret_cast<const char *>(fullPath.c_str()),
                kFmodDefault | kFmodUnicode,
                nullptr,
                &sound) == 0 && sound != nullptr) {
            void *channel = nullptr;
            if (fmod.System_PlaySound(sys, kFmodChannelFree, sound, 0, &channel) == 0 && channel != nullptr) {
                fmod.Channel_SetVolume(channel, req->volume);
                fmod.System_Update(sys);

                int playing = 1;
                while (playing) {
                    if (!IsWindow(mainWnd)) {
                        fmod.Channel_Stop(channel);
                        break;
                    }
                    Sleep(50);
                    fmod.System_Update(sys);
                    if (fmod.Channel_IsPlaying(channel, &playing) != 0) break;
                }
            }
            fmod.Sound_Release(sound);
        }
    }

    fmod.System_Release(sys);
    return 0;
}

// ==================== 模块 4：无缝接管 BGM（IAT Hook + 单机/联机切歌） ====================
const size_t kMaxBgmBytes = 1024;
const unsigned int kFmodLoopNormal = 0x00000002u;

typedef int (__stdcall *PFN_FMOD_System_CreateStream)(void *system, const char *name_or_data, unsigned int mode, void *exinfo, void **sound);
typedef int (__stdcall *PFN_FMOD_Sound_SetLoopCount)(void *sound, int loopcount);

CRITICAL_SECTION g_bgmCs;
bool g_bgmCsInit = false;
bool g_bgmHookInstalled = false;

void *g_gameSystem = nullptr;
void *g_gameBgmSound = nullptr;
void *g_gameBgmChannel = nullptr;
bool  g_gameBgmActive = false;

void *g_pluginBgmSound = nullptr;
void *g_pluginBgmChannel = nullptr;
float g_bgmVolume = 1.0f;

PFN_FMOD_System_Init         orig_FMOD_System_Init         = nullptr;
PFN_FMOD_System_Release      orig_FMOD_System_Release      = nullptr;
PFN_FMOD_System_CreateStream orig_FMOD_System_CreateStream = nullptr;
PFN_FMOD_System_PlaySound    orig_FMOD_System_PlaySound    = nullptr;
PFN_FMOD_Channel_Stop        orig_FMOD_Channel_Stop        = nullptr;
PFN_FMOD_Channel_SetVolume   orig_FMOD_Channel_SetVolume   = nullptr;
PFN_FMOD_Sound_SetLoopCount  fn_FMOD_Sound_SetLoopCount    = nullptr;
PFN_FMOD_Sound_Release       fn_FMOD_Sound_Release         = nullptr;
PFN_FMOD_System_Update       fn_FMOD_System_Update         = nullptr;

struct BgmLock {
    BgmLock()  { if (g_bgmCsInit) EnterCriticalSection(&g_bgmCs); }
    ~BgmLock() { if (g_bgmCsInit) LeaveCriticalSection(&g_bgmCs); }
    BgmLock(const BgmLock &) = delete;
    BgmLock &operator=(const BgmLock &) = delete;
};

struct BgmRequest {
    std::wstring target;
    bool hasVolume;
    float volume;
};

void stopPluginBgmLocked() {
    if (g_pluginBgmChannel != nullptr && orig_FMOD_Channel_Stop != nullptr) {
        orig_FMOD_Channel_Stop(g_pluginBgmChannel);
        g_pluginBgmChannel = nullptr;
    }
    if (g_pluginBgmSound != nullptr && fn_FMOD_Sound_Release != nullptr) {
        fn_FMOD_Sound_Release(g_pluginBgmSound);
        g_pluginBgmSound = nullptr;
    }
}

void ensureFmodExtraProcs() {
    if (fn_FMOD_Sound_SetLoopCount && fn_FMOD_Sound_Release && fn_FMOD_System_Update) return;
    HMODULE hMod = GetModuleHandleA("fmodex.dll");
    if (hMod == nullptr) return;
    if (!fn_FMOD_Sound_SetLoopCount)
        fn_FMOD_Sound_SetLoopCount = reinterpret_cast<PFN_FMOD_Sound_SetLoopCount>(GetProcAddress(hMod, "FMOD_Sound_SetLoopCount"));
    if (!fn_FMOD_Sound_Release)
        fn_FMOD_Sound_Release = reinterpret_cast<PFN_FMOD_Sound_Release>(GetProcAddress(hMod, "FMOD_Sound_Release"));
    if (!fn_FMOD_System_Update)
        fn_FMOD_System_Update = reinterpret_cast<PFN_FMOD_System_Update>(GetProcAddress(hMod, "FMOD_System_Update"));
}

std::wstring resolveBgmPath(std::wstring name) {
    while (!name.empty() && (name.back() == L'\r' || name.back() == L'\n' || name.back() == L' ')) {
        name.pop_back();
    }
    if (name.empty() || name == L"." || name == L"stop") return L"";

    for (size_t i = 0; i < name.size(); ++i) {
        if (name[i] == L'/') name[i] = L'\\';
    }

    bool isAbs = (name.size() >= 2 && name[1] == L':') ||
                 (name.size() >= 2 && name[0] == L'\\' && name[1] == L'\\');
    if (isAbs) return name;

    bool hasSlashOrExt = (name.find(L'\\') != std::wstring::npos) ||
                         (name.find(L'.') != std::wstring::npos);
    if (hasSlashOrExt) {
        return getExeDir() + L"\\" + name;
    }
    return getExeDir() + L"\\audio\\system\\" + name + L".ogg";
}

BgmRequest parseBgmPayload(std::wstring line, bool stripBroadcastSuffix) {
    BgmRequest req;
    req.hasVolume = false;
    req.volume = 1.0f;

    if (stripBroadcastSuffix) {
        // defaultSkin.audio.json 会在末尾拼上 ".ogg"，先去掉这一层
        if (line.size() > 4 && line.compare(line.size() - 4, 4, L".ogg") == 0) {
            line.erase(line.size() - 4);
        }
    }

    size_t barPos = line.find(L'|');
    if (barPos != std::wstring::npos) {
        std::wstring volStr = line.substr(barPos + 1);
        wchar_t *endPtr = nullptr;
        double v = std::wcstod(volStr.c_str(), &endPtr);
        if (endPtr != volStr.c_str()) {
            if (v < 0.0) v = 0.0;
            if (v > 1.0) v = 1.0;
            req.hasVolume = true;
            req.volume = static_cast<float>(v);
        }
        line = line.substr(0, barPos);
    }

    size_t hashPos = line.find(L'#');
    if (hashPos != std::wstring::npos) {
        line = line.substr(0, hashPos);
    }

    while (!line.empty() && (line.back() == L'\r' || line.back() == L'\n' || line.back() == L' ')) {
        line.pop_back();
    }
    req.target = line;
    return req;
}

void switchBgmOnGameSystem(const BgmRequest &req) {
    ensureFmodExtraProcs();
    BgmLock lock;

    if (g_gameSystem == nullptr || !orig_FMOD_System_CreateStream ||
        !orig_FMOD_System_PlaySound || !orig_FMOD_Channel_Stop) {
        return;
    }

    // 停掉游戏原版正在播放的 BGM（保留 g_gameBgmChannel 指针，以便退房和音量条继续联动）
    if (g_gameBgmActive && g_gameBgmChannel != nullptr) {
        orig_FMOD_Channel_Stop(g_gameBgmChannel);
        g_gameBgmActive = false;
    }
    stopPluginBgmLocked();

    if (req.target.empty() || req.target == L"." || req.target == L"stop") {
        if (fn_FMOD_System_Update) fn_FMOD_System_Update(g_gameSystem);
        return;
    }

    std::wstring fullPath = resolveBgmPath(req.target);
    if (fullPath.empty() || !fileExists(fullPath)) {
        if (fn_FMOD_System_Update) fn_FMOD_System_Update(g_gameSystem);
        return;
    }

    void *newSound = nullptr;
    if (orig_FMOD_System_CreateStream(
            g_gameSystem,
            reinterpret_cast<const char *>(fullPath.c_str()),
            kFmodLoopNormal | kFmodUnicode,
            nullptr,
            &newSound) == 0 && newSound != nullptr) {
        if (fn_FMOD_Sound_SetLoopCount) {
            fn_FMOD_Sound_SetLoopCount(newSound, -1);
        }
        void *newChannel = nullptr;
        if (orig_FMOD_System_PlaySound(g_gameSystem, kFmodChannelFree, newSound, 0, &newChannel) == 0 && newChannel != nullptr) {
            g_pluginBgmSound = newSound;
            g_pluginBgmChannel = newChannel;
            float vol = req.hasVolume ? req.volume : g_bgmVolume;
            if (orig_FMOD_Channel_SetVolume) {
                orig_FMOD_Channel_SetVolume(newChannel, vol);
            }
        } else if (fn_FMOD_Sound_Release) {
            fn_FMOD_Sound_Release(newSound);
        }
    }

    if (fn_FMOD_System_Update) {
        fn_FMOD_System_Update(g_gameSystem);
    }
}

// ---------- IAT Hook 回调 ----------
int __stdcall hook_FMOD_System_Init(void *system, int maxchannels, unsigned int flags, void *extradriverdata) {
    int res = orig_FMOD_System_Init(system, maxchannels, flags, extradriverdata);
    if (res == 0) {
        BgmLock lock;
        g_gameSystem = system;
    }
    return res;
}

int __stdcall hook_FMOD_System_Release(void *system) {
    {
        BgmLock lock;
        if (system == g_gameSystem) {
            stopPluginBgmLocked();
            g_gameSystem = nullptr;
            g_gameBgmSound = nullptr;
            g_gameBgmChannel = nullptr;
            g_gameBgmActive = false;
        }
    }
    return orig_FMOD_System_Release(system);
}

int __stdcall hook_FMOD_System_CreateStream(void *system, const char *name_or_data, unsigned int mode, void *exinfo, void **sound) {
    {
        BgmLock lock;
        // 游戏本体重新启动 BGM（如从主菜单进入房间）时，先停掉插件 BGM 避免重音
        stopPluginBgmLocked();
    }
    int res = orig_FMOD_System_CreateStream(system, name_or_data, mode, exinfo, sound);
    if (res == 0 && sound != nullptr) {
        BgmLock lock;
        g_gameSystem = system;
        g_gameBgmSound = *sound;
    }
    return res;
}

int __stdcall hook_FMOD_System_PlaySound(void *system, int channelid, void *sound, int paused, void **channel) {
    int res = orig_FMOD_System_PlaySound(system, channelid, sound, paused, channel);
    if (res == 0 && channel != nullptr) {
        BgmLock lock;
        if (sound != nullptr && sound == g_gameBgmSound) {
            g_gameBgmChannel = *channel;
            g_gameBgmActive = true;
        }
    }
    return res;
}

int __stdcall hook_FMOD_Channel_Stop(void *channel) {
    {
        BgmLock lock;
        if (channel != nullptr && channel == g_gameBgmChannel) {
            stopPluginBgmLocked();
            g_gameBgmActive = false;
        }
    }
    return orig_FMOD_Channel_Stop(channel);
}

int __stdcall hook_FMOD_Channel_SetVolume(void *channel, float volume) {
    {
        BgmLock lock;
        if (channel != nullptr && channel == g_gameBgmChannel) {
            g_bgmVolume = volume;
            if (g_pluginBgmChannel != nullptr) {
                orig_FMOD_Channel_SetVolume(g_pluginBgmChannel, volume);
            }
        }
    }
    return orig_FMOD_Channel_SetVolume(channel, volume);
}

// ==================== 模块 5：联机广播接收（Hook Qt5Core.dll QIODevice::readLine） ====================
typedef long long (__fastcall *PFN_QIODevice_readLine)(void *thisPtr, void *unusedEdx, char *data, long long maxSize);
PFN_QIODevice_readLine orig_QIODevice_readLine = nullptr;

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

std::string hexToUtf8(const char *hex, size_t len) {
    std::string out;
    out.reserve(len / 2);
    for (size_t i = 0; i + 1 < len; i += 2) {
        int hi = hexVal(hex[i]);
        int lo = hexVal(hex[i + 1]);
        if (hi < 0 || lo < 0) break;
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return out;
}

void dispatchBgPayloadAsync(const std::wstring &payload);

long long __fastcall hook_QIODevice_readLine(void *thisPtr, void *unusedEdx, char *data, long long maxSize) {
    long long len = orig_QIODevice_readLine(thisPtr, unusedEdx, data, maxSize);
    if (len > 12 && data != nullptr && data[0] == '[') {
        std::string line(data, static_cast<size_t>(len));
        // 仅拦截服务端发往客户端的自定义通知包：
        // 1044 = S_SRC_ROOM(0x10) | S_TYPE_NOTIFICATION(0x4) | S_DEST_CLIENT(0x400), 0 = S_COMMAND_UNKNOWN
        if (line.find(",1044,0,\"") != std::string::npos) {
            // 1) 联机 ToastLog
            size_t toastPos = line.find("\"__TOAST__:");
            if (toastPos != std::string::npos) {
                size_t hexStart = toastPos + 11;
                size_t hexEnd = line.find_first_of("\"#", hexStart);
                if (hexEnd == std::string::npos) hexEnd = line.size();
                std::wstring msg = utf8ToWide(hexToUtf8(line.data() + hexStart, hexEnd - hexStart));
                if (!msg.empty()) {
                    std::unique_ptr<std::wstring> text(new std::wstring(std::move(msg)));
                    HANDLE hThread = CreateThread(nullptr, 0, toastThreadProc, text.get(), 0, nullptr);
                    if (hThread != nullptr) {
                        text.release();
                        CloseHandle(hThread);
                    }
                }
            }

            // 2) 联机 ChangeBGM
            size_t bgmPos = line.find("\"__BGM__:");
            if (bgmPos != std::string::npos) {
                size_t start = bgmPos + 9;
                size_t end = line.find('"', start);
                if (end == std::string::npos) end = line.size();
                std::wstring payload = utf8ToWide(line.substr(start, end - start));
                BgmRequest req = parseBgmPayload(std::move(payload), false);
                switchBgmOnGameSystem(req);
            }

            // 3) 联机 ChangeBG（支持 hex 编码的 UTF-8 路径或明文路径）
            size_t bgPos = line.find("\"__BG__:");
            if (bgPos != std::string::npos) {
                size_t start = bgPos + 8;
                size_t end = line.find_first_of("\"#", start);
                if (end == std::string::npos) end = line.size();
                std::string raw = line.substr(start, end - start);
                std::wstring payload;
                if (raw.size() > 4 && raw.compare(0, 4, "HEX:") == 0) {
                    payload = utf8ToWide(hexToUtf8(raw.data() + 4, raw.size() - 4));
                } else {
                    payload = utf8ToWide(raw);
                }
                if (!payload.empty()) {
                    dispatchBgPayloadAsync(payload);
                }
            }
        }
    }
    return len;
}

// ==================== 模块 6：MP4 动态背景（主菜单 StartScene + 局内牌桌 m_tableBg） ====================
// 通过动态加载 Windows Media Foundation (mfplat.dll / mfreadwrite.dll / ole32.dll) 解码 MP4，
// 零额外链接库依赖，在后台线程解码 RGB32 帧并通过隐藏消息窗口切回 Qt GUI 主线程刷新背景。

const UINT   kMsgBgFrame     = WM_APP + 0x41;
const UINT   kMsgBgRestore   = WM_APP + 0x42;
const WPARAM kBgTargetMenu   = 1;
const WPARAM kBgTargetTable  = 2;
const GUID   kBgGuidNull     = { 0, 0, 0, { 0, 0, 0, 0, 0, 0, 0, 0 } };

// Qt5 不透明值类型栈缓冲（x86 MSVC ABI：QRectF=32B, QImage=16B, QPixmap=16B, QBrush=4B, QTransform=88B）
struct QtRectF {
    double x;
    double y;
    double w;
    double h;
};
struct QtImageBuf     { double raw[8];  };
struct QtPixmapBuf    { double raw[8];  };
struct QtBrushBuf     { double raw[8];  };
struct QtTransformBuf { double raw[16]; };

// Qt5 导出函数指针（x86 __thiscall 等价于 __fastcall(thisPtr, unusedEdx, ...)）
typedef bool      (__fastcall *PFN_QObject_inherits)(const void *thisPtr, void *unusedEdx, const char *classname);
typedef void *    (__fastcall *PFN_QImage_ctor)(void *thisPtr, void *unusedEdx, const unsigned char *data, int width, int height, int format, void *cleanupFn, void *cleanupInfo);
typedef void      (__fastcall *PFN_QImage_dtor)(void *thisPtr, void *unusedEdx);
typedef void *    (__cdecl    *PFN_QPixmap_fromImage)(void *retOut, const void *qimage, int flags);
typedef void *    (__fastcall *PFN_QPixmap_copyCtor)(void *thisPtr, void *unusedEdx, const void *other);
typedef void *    (__fastcall *PFN_QPixmap_assign)(void *thisPtr, void *unusedEdx, const void *other);
typedef void      (__fastcall *PFN_QPixmap_dtor)(void *thisPtr, void *unusedEdx);
typedef int       (__fastcall *PFN_QPixmap_width)(const void *thisPtr, void *unusedEdx);
typedef int       (__fastcall *PFN_QPixmap_height)(const void *thisPtr, void *unusedEdx);
typedef void *    (__fastcall *PFN_QBrush_ctorPixmap)(void *thisPtr, void *unusedEdx, const void *pixmap);
typedef void *    (__fastcall *PFN_QBrush_copyCtor)(void *thisPtr, void *unusedEdx, const void *other);
typedef void *    (__fastcall *PFN_QBrush_assign)(void *thisPtr, void *unusedEdx, const void *other);
typedef void      (__fastcall *PFN_QBrush_dtor)(void *thisPtr, void *unusedEdx);
typedef void      (__fastcall *PFN_QBrush_setTransform)(void *thisPtr, void *unusedEdx, const void *transform);
typedef void *    (__fastcall *PFN_QTransform_ctor)(void *thisPtr, void *unusedEdx);
typedef void *    (__fastcall *PFN_QTransform_translate)(void *thisPtr, void *unusedEdx, double dx, double dy);
typedef void *    (__fastcall *PFN_QTransform_scale)(void *thisPtr, void *unusedEdx, double sx, double sy);
typedef QtRectF * (__fastcall *PFN_QGraphicsScene_sceneRect)(const void *thisPtr, void *unusedEdx, QtRectF *retOut);
typedef void      (__fastcall *PFN_QGraphicsScene_setBackgroundBrush)(void *thisPtr, void *unusedEdx, const void *brush);
typedef void      (__fastcall *PFN_QGraphicsScene_dtor)(void *thisPtr, void *unusedEdx);
typedef void      (__fastcall *PFN_QGraphicsView_setScene)(void *thisPtr, void *unusedEdx, void *scene);
typedef void      (__fastcall *PFN_QGraphicsItem_setZValue)(void *thisPtr, void *unusedEdx, double z);
typedef void      (__fastcall *PFN_QGraphicsItem_setTransform)(void *thisPtr, void *unusedEdx, const void *matrix, bool combine);
typedef void      (__fastcall *PFN_QGraphicsItem_resetTransform)(void *thisPtr, void *unusedEdx);
typedef void      (__fastcall *PFN_QGraphicsPixmapItem_setPixmap)(void *thisPtr, void *unusedEdx, const void *pixmap);
typedef void      (__fastcall *PFN_QGraphicsPixmapItem_setTransformationMode)(void *thisPtr, void *unusedEdx, int mode);
typedef void      (__fastcall *PFN_QGraphicsPixmapItem_dtor)(void *thisPtr, void *unusedEdx);

PFN_QObject_inherits                      fn_QObject_inherits = nullptr;
PFN_QImage_ctor                           fn_QImage_ctor = nullptr;
PFN_QImage_dtor                           fn_QImage_dtor = nullptr;
PFN_QPixmap_fromImage                     fn_QPixmap_fromImage = nullptr;
PFN_QPixmap_copyCtor                      fn_QPixmap_copyCtor = nullptr;
PFN_QPixmap_assign                        fn_QPixmap_assign = nullptr;
PFN_QPixmap_dtor                          fn_QPixmap_dtor = nullptr;
PFN_QPixmap_width                         fn_QPixmap_width = nullptr;
PFN_QPixmap_height                        fn_QPixmap_height = nullptr;
PFN_QBrush_ctorPixmap                     fn_QBrush_ctorPixmap = nullptr;
PFN_QBrush_copyCtor                       fn_QBrush_copyCtor = nullptr;
PFN_QBrush_assign                         fn_QBrush_assign = nullptr;
PFN_QBrush_dtor                           fn_QBrush_dtor = nullptr;
PFN_QBrush_setTransform                   fn_QBrush_setTransform = nullptr;
PFN_QTransform_ctor                       fn_QTransform_ctor = nullptr;
PFN_QTransform_translate                  fn_QTransform_translate = nullptr;
PFN_QTransform_scale                      fn_QTransform_scale = nullptr;
PFN_QGraphicsScene_sceneRect              fn_QGraphicsScene_sceneRect = nullptr;
PFN_QGraphicsItem_setTransform            fn_QGraphicsItem_setTransform = nullptr;
PFN_QGraphicsItem_resetTransform          fn_QGraphicsItem_resetTransform = nullptr;
PFN_QGraphicsPixmapItem_setTransformationMode fn_QGraphicsPixmapItem_setTransformationMode = nullptr;

PFN_QGraphicsView_setScene                orig_QGraphicsView_setScene = nullptr;
PFN_QGraphicsScene_setBackgroundBrush     orig_QGraphicsScene_setBackgroundBrush = nullptr;
PFN_QGraphicsScene_dtor                   orig_QGraphicsScene_dtor = nullptr;
PFN_QGraphicsItem_setZValue               orig_QGraphicsItem_setZValue = nullptr;
PFN_QGraphicsPixmapItem_setPixmap         orig_QGraphicsPixmapItem_setPixmap = nullptr;
PFN_QGraphicsPixmapItem_dtor              orig_QGraphicsPixmapItem_dtor = nullptr;

bool g_qtBgChecked = false;
bool g_qtBgReady   = false;

bool initQtBgFunctions() {
    if (g_qtBgChecked) return g_qtBgReady;
    g_qtBgChecked = true;

    HMODULE hCore    = GetModuleHandleW(L"Qt5Core.dll");
    HMODULE hGui     = GetModuleHandleW(L"Qt5Gui.dll");
    HMODULE hWidgets = GetModuleHandleW(L"Qt5Widgets.dll");
    if (hCore == nullptr || hGui == nullptr || hWidgets == nullptr) {
        return false;
    }

    fn_QObject_inherits = reinterpret_cast<PFN_QObject_inherits>(
        GetProcAddress(hCore, "?inherits@QObject@@QBE_NPBD@Z"));
    fn_QImage_ctor = reinterpret_cast<PFN_QImage_ctor>(
        GetProcAddress(hGui, "??0QImage@@QAE@PBEHHW4Format@0@P6AXPAX@Z2@Z"));
    fn_QImage_dtor = reinterpret_cast<PFN_QImage_dtor>(
        GetProcAddress(hGui, "??1QImage@@UAE@XZ"));
    fn_QPixmap_fromImage = reinterpret_cast<PFN_QPixmap_fromImage>(
        GetProcAddress(hGui, "?fromImage@QPixmap@@SA?AV1@ABVQImage@@V?$QFlags@W4ImageConversionFlag@Qt@@@@@Z"));
    fn_QPixmap_copyCtor = reinterpret_cast<PFN_QPixmap_copyCtor>(
        GetProcAddress(hGui, "??0QPixmap@@QAE@ABV0@@Z"));
    fn_QPixmap_assign = reinterpret_cast<PFN_QPixmap_assign>(
        GetProcAddress(hGui, "??4QPixmap@@QAEAAV0@ABV0@@Z"));
    fn_QPixmap_dtor = reinterpret_cast<PFN_QPixmap_dtor>(
        GetProcAddress(hGui, "??1QPixmap@@UAE@XZ"));
    fn_QPixmap_width = reinterpret_cast<PFN_QPixmap_width>(
        GetProcAddress(hGui, "?width@QPixmap@@QBEHXZ"));
    fn_QPixmap_height = reinterpret_cast<PFN_QPixmap_height>(
        GetProcAddress(hGui, "?height@QPixmap@@QBEHXZ"));
    fn_QBrush_ctorPixmap = reinterpret_cast<PFN_QBrush_ctorPixmap>(
        GetProcAddress(hGui, "??0QBrush@@QAE@ABVQPixmap@@@Z"));
    fn_QBrush_copyCtor = reinterpret_cast<PFN_QBrush_copyCtor>(
        GetProcAddress(hGui, "??0QBrush@@QAE@ABV0@@Z"));
    fn_QBrush_assign = reinterpret_cast<PFN_QBrush_assign>(
        GetProcAddress(hGui, "??4QBrush@@QAEAAV0@ABV0@@Z"));
    fn_QBrush_dtor = reinterpret_cast<PFN_QBrush_dtor>(
        GetProcAddress(hGui, "??1QBrush@@QAE@XZ"));
    fn_QBrush_setTransform = reinterpret_cast<PFN_QBrush_setTransform>(
        GetProcAddress(hGui, "?setTransform@QBrush@@QAEXABVQTransform@@@Z"));
    fn_QTransform_ctor = reinterpret_cast<PFN_QTransform_ctor>(
        GetProcAddress(hGui, "??0QTransform@@QAE@XZ"));
    fn_QTransform_translate = reinterpret_cast<PFN_QTransform_translate>(
        GetProcAddress(hGui, "?translate@QTransform@@QAEAAV1@NN@Z"));
    fn_QTransform_scale = reinterpret_cast<PFN_QTransform_scale>(
        GetProcAddress(hGui, "?scale@QTransform@@QAEAAV1@NN@Z"));
    fn_QGraphicsScene_sceneRect = reinterpret_cast<PFN_QGraphicsScene_sceneRect>(
        GetProcAddress(hWidgets, "?sceneRect@QGraphicsScene@@QBE?AVQRectF@@XZ"));
    fn_QGraphicsItem_setTransform = reinterpret_cast<PFN_QGraphicsItem_setTransform>(
        GetProcAddress(hWidgets, "?setTransform@QGraphicsItem@@QAEXABVQTransform@@_N@Z"));
    fn_QGraphicsItem_resetTransform = reinterpret_cast<PFN_QGraphicsItem_resetTransform>(
        GetProcAddress(hWidgets, "?resetTransform@QGraphicsItem@@QAEXXZ"));
    fn_QGraphicsPixmapItem_setTransformationMode = reinterpret_cast<PFN_QGraphicsPixmapItem_setTransformationMode>(
        GetProcAddress(hWidgets, "?setTransformationMode@QGraphicsPixmapItem@@QAEXW4TransformationMode@Qt@@@Z"));

    g_qtBgReady = (
        fn_QObject_inherits != nullptr &&
        fn_QImage_ctor != nullptr &&
        fn_QImage_dtor != nullptr &&
        fn_QPixmap_fromImage != nullptr &&
        fn_QPixmap_copyCtor != nullptr &&
        fn_QPixmap_assign != nullptr &&
        fn_QPixmap_dtor != nullptr &&
        fn_QPixmap_width != nullptr &&
        fn_QPixmap_height != nullptr &&
        fn_QBrush_ctorPixmap != nullptr &&
        fn_QBrush_copyCtor != nullptr &&
        fn_QBrush_assign != nullptr &&
        fn_QBrush_dtor != nullptr &&
        fn_QBrush_setTransform != nullptr &&
        fn_QTransform_ctor != nullptr &&
        fn_QTransform_translate != nullptr &&
        fn_QTransform_scale != nullptr &&
        fn_QGraphicsScene_sceneRect != nullptr &&
        fn_QGraphicsItem_setTransform != nullptr &&
        fn_QGraphicsItem_resetTransform != nullptr &&
        fn_QGraphicsPixmapItem_setTransformationMode != nullptr &&
        orig_QGraphicsScene_setBackgroundBrush != nullptr &&
        orig_QGraphicsPixmapItem_setPixmap != nullptr
    );
    return g_qtBgReady;
}

// 动态加载 Media Foundation / COM（无需链接 mfplat.lib / mfreadwrite.lib / mfuuid.lib / ole32.lib）
typedef HRESULT (WINAPI *PFN_CoInitializeEx)(LPVOID, DWORD);
typedef void    (WINAPI *PFN_CoUninitialize)(void);
typedef HRESULT (STDAPICALLTYPE *PFN_MFStartup)(ULONG, DWORD);
typedef HRESULT (STDAPICALLTYPE *PFN_MFShutdown)(void);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateAttributes)(IMFAttributes **, UINT32);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateMediaType)(IMFMediaType **);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateSourceReaderFromURL)(LPCWSTR, IMFAttributes *, IMFSourceReader **);

struct MfApi {
    HMODULE hOle32;
    HMODULE hMfPlat;
    HMODULE hMfReadWrite;
    PFN_CoInitializeEx              coInitializeEx;
    PFN_CoUninitialize              coUninitialize;
    PFN_MFStartup                   mfStartup;
    PFN_MFShutdown                  mfShutdown;
    PFN_MFCreateAttributes          mfCreateAttributes;
    PFN_MFCreateMediaType           mfCreateMediaType;
    PFN_MFCreateSourceReaderFromURL mfCreateSourceReaderFromURL;
    bool loaded;
    bool ok;

    MfApi()
        : hOle32(nullptr), hMfPlat(nullptr), hMfReadWrite(nullptr),
          coInitializeEx(nullptr), coUninitialize(nullptr),
          mfStartup(nullptr), mfShutdown(nullptr),
          mfCreateAttributes(nullptr), mfCreateMediaType(nullptr),
          mfCreateSourceReaderFromURL(nullptr), loaded(false), ok(false) {}
};

MfApi g_mfApi;
CRITICAL_SECTION g_bgCtrlCs;
bool g_bgCtrlCsInit = false;
CRITICAL_SECTION g_mfApiCs;
bool g_mfApiCsInit = false;
std::atomic<bool> g_bgShuttingDown(false);

bool ensureMfApiLoaded() {
    if (!g_mfApiCsInit) return false;
    EnterCriticalSection(&g_mfApiCs);
    if (g_mfApi.loaded) {
        bool ok = g_mfApi.ok;
        LeaveCriticalSection(&g_mfApiCs);
        return ok;
    }

    g_mfApi.hOle32       = LoadLibraryW(L"ole32.dll");
    g_mfApi.hMfPlat      = LoadLibraryW(L"mfplat.dll");
    g_mfApi.hMfReadWrite = LoadLibraryW(L"mfreadwrite.dll");
    if (g_mfApi.hOle32 != nullptr && g_mfApi.hMfPlat != nullptr && g_mfApi.hMfReadWrite != nullptr) {
        g_mfApi.coInitializeEx = reinterpret_cast<PFN_CoInitializeEx>(
            GetProcAddress(g_mfApi.hOle32, "CoInitializeEx"));
        g_mfApi.coUninitialize = reinterpret_cast<PFN_CoUninitialize>(
            GetProcAddress(g_mfApi.hOle32, "CoUninitialize"));
        g_mfApi.mfStartup = reinterpret_cast<PFN_MFStartup>(
            GetProcAddress(g_mfApi.hMfPlat, "MFStartup"));
        g_mfApi.mfShutdown = reinterpret_cast<PFN_MFShutdown>(
            GetProcAddress(g_mfApi.hMfPlat, "MFShutdown"));
        g_mfApi.mfCreateAttributes = reinterpret_cast<PFN_MFCreateAttributes>(
            GetProcAddress(g_mfApi.hMfPlat, "MFCreateAttributes"));
        g_mfApi.mfCreateMediaType = reinterpret_cast<PFN_MFCreateMediaType>(
            GetProcAddress(g_mfApi.hMfPlat, "MFCreateMediaType"));
        g_mfApi.mfCreateSourceReaderFromURL = reinterpret_cast<PFN_MFCreateSourceReaderFromURL>(
            GetProcAddress(g_mfApi.hMfReadWrite, "MFCreateSourceReaderFromURL"));

        g_mfApi.ok = (
            g_mfApi.coInitializeEx != nullptr &&
            g_mfApi.coUninitialize != nullptr &&
            g_mfApi.mfStartup != nullptr &&
            g_mfApi.mfShutdown != nullptr &&
            g_mfApi.mfCreateAttributes != nullptr &&
            g_mfApi.mfCreateMediaType != nullptr &&
            g_mfApi.mfCreateSourceReaderFromURL != nullptr
        );
    }

    g_mfApi.loaded = true;
    bool ok = g_mfApi.ok;
    LeaveCriticalSection(&g_mfApiCs);
    return ok;
}

const DWORD kMenuMinPublishMs  = 40; // 主菜单动态背景上限 25 FPS
const DWORD kTableMinPublishMs = 50; // 局内牌桌动态背景上限 20 FPS（与游戏本体动画帧率一致）

enum BgPlayMode {
    kBgModeLoop        = 0, // MP4 循环播放（默认）
    kBgModeOnce        = 1, // MP4 单次播放，播完停留在最后一帧
    kBgModeOnceRestore = 2  // MP4 单次播放，播完自动恢复原静态背景
};

struct BgVideoSlot {
    WPARAM target;
    CRITICAL_SECTION frameCs;
    bool frameCsInit;
    std::vector<unsigned char> pixels;
    int width;
    int height;
    unsigned int frameSeq;
    unsigned int mediaGen;
    bool hasNewFrame;
    std::atomic<bool> active;
    std::atomic<bool> postPending;
    std::atomic<unsigned int> requestGen;
    HANDLE hThread;
    HANDLE hStopEvent;
    HANDLE hWakeEvent;
    std::wstring videoPath;
    int playMode;
    bool isImage;

    BgVideoSlot()
        : target(0), frameCsInit(false), width(0), height(0),
          frameSeq(0), mediaGen(1), hasNewFrame(false), active(false), postPending(false),
          requestGen(0), hThread(nullptr), hStopEvent(nullptr), hWakeEvent(nullptr),
          playMode(kBgModeLoop), isImage(false) {}
};

BgVideoSlot g_menuBgSlot;
BgVideoSlot g_tableBgSlot;

// Qt GUI 线程独占状态（仅在 Qt 主线程读写，避免跨线程操作 Qt 对象）
void *g_menuScene      = nullptr;
void *g_roomScene      = nullptr;
void *g_tableBgItem    = nullptr;
bool  g_inPluginBgUpdate = false;

QtBrushBuf  g_savedMenuBrush;
bool        g_hasSavedMenuBrush = false;

QtPixmapBuf g_savedTablePixmap;
bool        g_hasSavedTablePixmap = false;
int         g_tableTargetW = 0;
int         g_tableTargetH = 0;
int         g_tableLastTfSrcW = 0;
int         g_tableLastTfSrcH = 0;
int         g_tableLastTfDstW = 0;
int         g_tableLastTfDstH = 0;
bool        g_tableLastTfIdentity = false;

// 跨线程只读状态（供解码线程判断是否暂停以及后台 1:1 预缩放的目标尺寸）
std::atomic<void *> g_menuSceneAtomic(nullptr);
std::atomic<void *> g_tableBgAtomic(nullptr);
std::atomic<HWND>   g_bgMsgHwnd(nullptr);
std::atomic<int>    g_menuTargetWAtomic(0);
std::atomic<int>    g_menuTargetHAtomic(0);
std::atomic<int>    g_tableTargetWAtomic(0);
std::atomic<int>    g_tableTargetHAtomic(0);

void initBgSlots() {
    InitializeCriticalSection(&g_bgCtrlCs);
    g_bgCtrlCsInit = true;
    InitializeCriticalSection(&g_mfApiCs);
    g_mfApiCsInit = true;

    g_menuBgSlot.target = kBgTargetMenu;
    InitializeCriticalSection(&g_menuBgSlot.frameCs);
    g_menuBgSlot.frameCsInit = true;
    g_menuBgSlot.hStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_menuBgSlot.hWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    g_tableBgSlot.target = kBgTargetTable;
    InitializeCriticalSection(&g_tableBgSlot.frameCs);
    g_tableBgSlot.frameCsInit = true;
    g_tableBgSlot.hStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_tableBgSlot.hWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

void clearSavedMenuBrush() {
    if (g_hasSavedMenuBrush && g_qtBgReady && fn_QBrush_dtor != nullptr) {
        fn_QBrush_dtor(&g_savedMenuBrush, nullptr);
    }
    g_hasSavedMenuBrush = false;
}

void saveMenuStaticBrush(const void *brush) {
    if (!g_qtBgReady || brush == nullptr) return;
    if (!g_hasSavedMenuBrush) {
        fn_QBrush_copyCtor(&g_savedMenuBrush, nullptr, brush);
        g_hasSavedMenuBrush = true;
    } else {
        fn_QBrush_assign(&g_savedMenuBrush, nullptr, brush);
    }
}

void clearSavedTablePixmap() {
    if (g_hasSavedTablePixmap && g_qtBgReady && fn_QPixmap_dtor != nullptr) {
        fn_QPixmap_dtor(&g_savedTablePixmap, nullptr);
    }
    g_hasSavedTablePixmap = false;
}

void saveTableStaticPixmap(const void *pixmap) {
    if (!g_qtBgReady || pixmap == nullptr) return;
    if (!g_hasSavedTablePixmap) {
        fn_QPixmap_copyCtor(&g_savedTablePixmap, nullptr, pixmap);
        g_hasSavedTablePixmap = true;
    } else {
        fn_QPixmap_assign(&g_savedTablePixmap, nullptr, pixmap);
    }
}

bool applyMenuVideoFrame(bool forceApply) {
    if (!g_qtBgReady || g_menuScene == nullptr || !g_menuBgSlot.active.load(std::memory_order_acquire)) {
        return false;
    }

    QtRectF sr = { 0.0, 0.0, 0.0, 0.0 };
    fn_QGraphicsScene_sceneRect(g_menuScene, nullptr, &sr);
    if (sr.w < 2.0 || sr.h < 2.0) {
        return false;
    }

    int targetW = static_cast<int>(sr.w + 0.5);
    int targetH = static_cast<int>(sr.h + 0.5);
    if (targetW >= 64 && targetH >= 64) {
        g_menuTargetWAtomic.store(targetW, std::memory_order_release);
        g_menuTargetHAtomic.store(targetH, std::memory_order_release);
    }

    static std::vector<unsigned char> guiMenuPixels;
    static int guiMenuW = 0;
    static int guiMenuH = 0;
    static unsigned int guiMenuMediaGen = 0;

    bool gotNew = false;
    unsigned int curMediaGen = 0;

    EnterCriticalSection(&g_menuBgSlot.frameCs);
    curMediaGen = g_menuBgSlot.mediaGen;
    if (g_menuBgSlot.hasNewFrame &&
        g_menuBgSlot.width > 0 && g_menuBgSlot.height > 0 &&
        g_menuBgSlot.pixels.size() >= static_cast<size_t>(g_menuBgSlot.width) * static_cast<size_t>(g_menuBgSlot.height) * 4) {
        guiMenuPixels.swap(g_menuBgSlot.pixels); // O(1) 指针交换，消除主线程持锁整帧 memcpy
        guiMenuW = g_menuBgSlot.width;
        guiMenuH = g_menuBgSlot.height;
        guiMenuMediaGen = curMediaGen;
        g_menuBgSlot.hasNewFrame = false;
        gotNew = true;
    }
    LeaveCriticalSection(&g_menuBgSlot.frameCs);

    const bool hasValidGuiFrame = (
        guiMenuMediaGen == curMediaGen &&
        guiMenuW > 0 && guiMenuH > 0 &&
        guiMenuPixels.size() >= static_cast<size_t>(guiMenuW) * static_cast<size_t>(guiMenuH) * 4
    );

    if (!gotNew) {
        if (!forceApply) return hasValidGuiFrame;
        if (!hasValidGuiFrame) return false;
    }

    QtImageBuf img;
    fn_QImage_ctor(&img, nullptr, guiMenuPixels.data(), guiMenuW, guiMenuH, 4 /* QImage::Format_RGB32 */, nullptr, nullptr);

    QtPixmapBuf pix;
    fn_QPixmap_fromImage(&pix, &img, 0 /* Qt::AutoColor */);
    fn_QImage_dtor(&img, nullptr);

    QtBrushBuf brush;
    fn_QBrush_ctorPixmap(&brush, nullptr, &pix);
    fn_QPixmap_dtor(&pix, nullptr);

    QtTransformBuf tf;
    fn_QTransform_ctor(&tf, nullptr);
    if (guiMenuW == targetW && guiMenuH == targetH) {
        // 后台线程已 1:1 预缩放：仅平移，不做缩放计算
        fn_QTransform_translate(&tf, nullptr, sr.x, sr.y);
    } else {
        fn_QTransform_translate(&tf, nullptr, sr.x - 1.0, sr.y - 1.0);
        fn_QTransform_scale(
            &tf, nullptr,
            (sr.w + 2.0) / static_cast<double>(guiMenuW),
            (sr.h + 2.0) / static_cast<double>(guiMenuH));
    }
    fn_QBrush_setTransform(&brush, nullptr, &tf);

    g_inPluginBgUpdate = true;
    orig_QGraphicsScene_setBackgroundBrush(g_menuScene, nullptr, &brush);
    g_inPluginBgUpdate = false;

    fn_QBrush_dtor(&brush, nullptr);
    return true;
}

bool applyTableVideoFrame(bool forceApply) {
    if (!g_qtBgReady || g_tableBgItem == nullptr || !g_tableBgSlot.active.load(std::memory_order_acquire)) {
        return false;
    }
    if (g_tableTargetW <= 1 || g_tableTargetH <= 1) {
        return false;
    }

    static std::vector<unsigned char> guiTablePixels;
    static int guiTableW = 0;
    static int guiTableH = 0;
    static unsigned int guiTableMediaGen = 0;

    bool gotNew = false;
    bool isStaticImg = false;
    unsigned int curMediaGen = 0;

    EnterCriticalSection(&g_tableBgSlot.frameCs);
    curMediaGen = g_tableBgSlot.mediaGen;
    isStaticImg = g_tableBgSlot.isImage;
    if (g_tableBgSlot.hasNewFrame &&
        g_tableBgSlot.width > 0 && g_tableBgSlot.height > 0 &&
        g_tableBgSlot.pixels.size() >= static_cast<size_t>(g_tableBgSlot.width) * static_cast<size_t>(g_tableBgSlot.height) * 4) {
        guiTablePixels.swap(g_tableBgSlot.pixels); // O(1) 指针交换，消除主线程持锁整帧 memcpy
        guiTableW = g_tableBgSlot.width;
        guiTableH = g_tableBgSlot.height;
        guiTableMediaGen = curMediaGen;
        g_tableBgSlot.hasNewFrame = false;
        gotNew = true;
    }
    LeaveCriticalSection(&g_tableBgSlot.frameCs);

    const bool hasValidGuiFrame = (
        guiTableMediaGen == curMediaGen &&
        guiTableW > 0 && guiTableH > 0 &&
        guiTablePixels.size() >= static_cast<size_t>(guiTableW) * static_cast<size_t>(guiTableH) * 4
    );

    if (!gotNew) {
        if (!forceApply) return hasValidGuiFrame;
        if (!hasValidGuiFrame) return false;
    }

    QtImageBuf img;
    fn_QImage_ctor(&img, nullptr, guiTablePixels.data(), guiTableW, guiTableH, 4 /* QImage::Format_RGB32 */, nullptr, nullptr);

    QtPixmapBuf pix;
    fn_QPixmap_fromImage(&pix, &img, 0 /* Qt::AutoColor */);
    fn_QImage_dtor(&img, nullptr);

    g_inPluginBgUpdate = true;
    orig_QGraphicsPixmapItem_setPixmap(g_tableBgItem, nullptr, &pix);
    g_inPluginBgUpdate = false;
    fn_QPixmap_dtor(&pix, nullptr);

    const bool exact1To1 = (guiTableW == g_tableTargetW && guiTableH == g_tableTargetH);
    if (exact1To1) {
        // 后台线程已 1:1 预缩放：重置为单位变换 + FastTransformation，Qt 走最快的无缩放直拷路径
        if (forceApply || !g_tableLastTfIdentity) {
            fn_QGraphicsItem_resetTransform(g_tableBgItem, nullptr);
            fn_QGraphicsPixmapItem_setTransformationMode(g_tableBgItem, nullptr, 0 /* Qt::FastTransformation */);
            g_tableLastTfIdentity = true;
            g_tableLastTfSrcW = guiTableW;
            g_tableLastTfSrcH = guiTableH;
            g_tableLastTfDstW = g_tableTargetW;
            g_tableLastTfDstH = g_tableTargetH;
        }
    } else if (forceApply || g_tableLastTfIdentity ||
        g_tableLastTfSrcW != guiTableW || g_tableLastTfSrcH != guiTableH ||
        g_tableLastTfDstW != g_tableTargetW || g_tableLastTfDstH != g_tableTargetH) {
        QtTransformBuf tf;
        fn_QTransform_ctor(&tf, nullptr);
        fn_QTransform_scale(
            &tf, nullptr,
            (static_cast<double>(g_tableTargetW) + 1.0) / static_cast<double>(guiTableW),
            (static_cast<double>(g_tableTargetH) + 1.0) / static_cast<double>(guiTableH));
        fn_QGraphicsItem_setTransform(g_tableBgItem, nullptr, &tf, false);
        // 静态 JPG/PNG 用平滑滤波；动态视频仅在窗口刚拉伸的过渡帧用 FastTransformation 避免卡顿
        fn_QGraphicsPixmapItem_setTransformationMode(g_tableBgItem, nullptr, isStaticImg ? 1 : 0);
        g_tableLastTfIdentity = false;
        g_tableLastTfSrcW = guiTableW;
        g_tableLastTfSrcH = guiTableH;
        g_tableLastTfDstW = g_tableTargetW;
        g_tableLastTfDstH = g_tableTargetH;
    }

    return true;
}

void restoreMenuStaticBg() {
    if (!g_qtBgReady || g_menuScene == nullptr || !g_hasSavedMenuBrush) return;
    g_inPluginBgUpdate = true;
    orig_QGraphicsScene_setBackgroundBrush(g_menuScene, nullptr, &g_savedMenuBrush);
    g_inPluginBgUpdate = false;
}

void restoreTableStaticBg() {
    if (!g_qtBgReady || g_tableBgItem == nullptr || !g_hasSavedTablePixmap) return;
    fn_QGraphicsItem_resetTransform(g_tableBgItem, nullptr);
    g_tableLastTfSrcW = 0;
    g_tableLastTfIdentity = false;
    g_inPluginBgUpdate = true;
    orig_QGraphicsPixmapItem_setPixmap(g_tableBgItem, nullptr, &g_savedTablePixmap);
    g_inPluginBgUpdate = false;
}

LRESULT CALLBACK bgMsgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == kMsgBgFrame) {
        if (wParam == kBgTargetMenu) {
            g_menuBgSlot.postPending.store(false, std::memory_order_release);
            applyMenuVideoFrame(false);
        } else if (wParam == kBgTargetTable) {
            g_tableBgSlot.postPending.store(false, std::memory_order_release);
            applyTableVideoFrame(false);
        }
        return 0;
    }
    if (msg == kMsgBgRestore) {
        if (wParam == kBgTargetMenu) {
            restoreMenuStaticBg();
        } else if (wParam == kBgTargetTable) {
            restoreTableStaticBg();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ensureBgMsgWindow() {
    if (g_bgMsgHwnd.load(std::memory_order_acquire) != nullptr) return;
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = bgMsgWndProc;
    wc.hInstance     = g_hInst;
    wc.lpszClassName = kBgMsgClass;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, kBgMsgClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_hInst, nullptr);
    if (hwnd != nullptr) {
        g_bgMsgHwnd.store(hwnd, std::memory_order_release);
    }
}

// ---------- Qt5Widgets IAT Hook 回调（均运行在 Qt GUI 主线程） ----------
void __fastcall hook_QGraphicsView_setScene(void *thisPtr, void *unusedEdx, void *scene) {
    orig_QGraphicsView_setScene(thisPtr, unusedEdx, scene);
    if (!initQtBgFunctions()) return;
    ensureBgMsgWindow();

    if (scene != nullptr && fn_QObject_inherits(scene, nullptr, "StartScene")) {
        g_roomScene = nullptr;
        g_tableBgItem = nullptr;
        g_tableBgAtomic.store(nullptr, std::memory_order_release);
        g_tableTargetW = 0;
        g_tableTargetH = 0;
        g_tableTargetWAtomic.store(0, std::memory_order_release);
        g_tableTargetHAtomic.store(0, std::memory_order_release);
        g_tableLastTfSrcW = 0;
        g_tableLastTfIdentity = false;
        clearSavedTablePixmap();

        g_menuScene = scene;
        g_menuSceneAtomic.store(scene, std::memory_order_release);
        if (g_menuBgSlot.hWakeEvent != nullptr) {
            SetEvent(g_menuBgSlot.hWakeEvent);
        }
    } else if (scene != nullptr && fn_QObject_inherits(scene, nullptr, "RoomScene")) {
        g_menuScene = nullptr;
        g_menuSceneAtomic.store(nullptr, std::memory_order_release);
        clearSavedMenuBrush();

        g_roomScene = scene;
        if (g_tableBgSlot.hWakeEvent != nullptr) {
            SetEvent(g_tableBgSlot.hWakeEvent);
        }
    } else if (scene == nullptr) {
        g_menuScene = nullptr;
        g_roomScene = nullptr;
        g_tableBgItem = nullptr;
        g_menuSceneAtomic.store(nullptr, std::memory_order_release);
        g_tableBgAtomic.store(nullptr, std::memory_order_release);
        g_tableTargetW = 0;
        g_tableTargetH = 0;
        g_tableTargetWAtomic.store(0, std::memory_order_release);
        g_tableTargetHAtomic.store(0, std::memory_order_release);
        g_tableLastTfSrcW = 0;
        g_tableLastTfIdentity = false;
        clearSavedMenuBrush();
        clearSavedTablePixmap();
    }
}

void __fastcall hook_QGraphicsScene_setBackgroundBrush(void *thisPtr, void *unusedEdx, const void *brush) {
    if (thisPtr != nullptr && !g_inPluginBgUpdate && initQtBgFunctions()) {
        if (fn_QObject_inherits(thisPtr, nullptr, "StartScene")) {
            ensureBgMsgWindow();
            g_menuScene = thisPtr;
            g_menuSceneAtomic.store(thisPtr, std::memory_order_release);
            QtRectF sr = { 0.0, 0.0, 0.0, 0.0 };
            fn_QGraphicsScene_sceneRect(thisPtr, nullptr, &sr);
            if (sr.w >= 64.0 && sr.h >= 64.0) {
                g_menuTargetWAtomic.store(static_cast<int>(sr.w + 0.5), std::memory_order_release);
                g_menuTargetHAtomic.store(static_cast<int>(sr.h + 0.5), std::memory_order_release);
            }
            saveMenuStaticBrush(brush);
            if (g_menuBgSlot.hWakeEvent != nullptr) {
                SetEvent(g_menuBgSlot.hWakeEvent);
            }
            if (g_menuBgSlot.active.load(std::memory_order_acquire) && applyMenuVideoFrame(true)) {
                return;
            }
        }
    }
    orig_QGraphicsScene_setBackgroundBrush(thisPtr, unusedEdx, brush);
}

void __fastcall hook_QGraphicsScene_dtor(void *thisPtr, void *unusedEdx) {
    if (thisPtr != nullptr) {
        if (thisPtr == g_menuScene) {
            g_menuScene = nullptr;
            g_menuSceneAtomic.store(nullptr, std::memory_order_release);
            clearSavedMenuBrush();
        }
        if (thisPtr == g_roomScene) {
            g_roomScene = nullptr;
            g_tableBgItem = nullptr;
            g_tableBgAtomic.store(nullptr, std::memory_order_release);
            g_tableTargetW = 0;
            g_tableTargetH = 0;
            g_tableTargetWAtomic.store(0, std::memory_order_release);
            g_tableTargetHAtomic.store(0, std::memory_order_release);
            g_tableLastTfSrcW = 0;
            g_tableLastTfIdentity = false;
            clearSavedTablePixmap();
        }
    }
    orig_QGraphicsScene_dtor(thisPtr, unusedEdx);
}

void __fastcall hook_QGraphicsItem_setZValue(void *thisPtr, void *unusedEdx, double z) {
    orig_QGraphicsItem_setZValue(thisPtr, unusedEdx, z);
    // RoomScene::RoomScene() 固定执行 m_tableBg->setZValue(-100000)
    if (thisPtr != nullptr && z <= -99999.5 && z >= -100000.5) {
        if (initQtBgFunctions()) {
            ensureBgMsgWindow();
        }
        clearSavedTablePixmap();
        g_tableBgItem = thisPtr;
        g_tableBgAtomic.store(thisPtr, std::memory_order_release);
        g_tableTargetW = 0;
        g_tableTargetH = 0;
        g_tableTargetWAtomic.store(0, std::memory_order_release);
        g_tableTargetHAtomic.store(0, std::memory_order_release);
        g_tableLastTfSrcW = 0;
        g_tableLastTfIdentity = false;
        if (g_tableBgSlot.hWakeEvent != nullptr) {
            SetEvent(g_tableBgSlot.hWakeEvent);
        }
    }
}

void __fastcall hook_QGraphicsPixmapItem_setPixmap(void *thisPtr, void *unusedEdx, const void *pixmap) {
    if (thisPtr != nullptr && thisPtr == g_tableBgItem && !g_inPluginBgUpdate && initQtBgFunctions()) {
        ensureBgMsgWindow();
        int pw = fn_QPixmap_width(pixmap, nullptr);
        int ph = fn_QPixmap_height(pixmap, nullptr);
        if (pw > 1 && ph > 1) {
            g_tableTargetW = pw;
            g_tableTargetH = ph;
            g_tableTargetWAtomic.store(pw, std::memory_order_release);
            g_tableTargetHAtomic.store(ph, std::memory_order_release);
            saveTableStaticPixmap(pixmap);
            if (g_tableBgSlot.hWakeEvent != nullptr) {
                SetEvent(g_tableBgSlot.hWakeEvent);
            }
            if (g_tableBgSlot.active.load(std::memory_order_acquire) && applyTableVideoFrame(true)) {
                return;
            }
        }
        fn_QGraphicsItem_resetTransform(thisPtr, nullptr);
        g_tableLastTfSrcW = 0;
        g_tableLastTfIdentity = false;
    }
    orig_QGraphicsPixmapItem_setPixmap(thisPtr, unusedEdx, pixmap);
}

void __fastcall hook_QGraphicsPixmapItem_dtor(void *thisPtr, void *unusedEdx) {
    if (thisPtr != nullptr && thisPtr == g_tableBgItem) {
        g_tableBgItem = nullptr;
        g_tableBgAtomic.store(nullptr, std::memory_order_release);
        g_tableTargetW = 0;
        g_tableTargetH = 0;
        g_tableTargetWAtomic.store(0, std::memory_order_release);
        g_tableTargetHAtomic.store(0, std::memory_order_release);
        g_tableLastTfSrcW = 0;
        g_tableLastTfIdentity = false;
        clearSavedTablePixmap();
    }
    orig_QGraphicsPixmapItem_dtor(thisPtr, unusedEdx);
}

// ---------- Media Foundation 后台解码线程 ----------
struct MfVideoFormatInfo {
    int   codedW;
    int   codedH;
    int   cropX;
    int   cropY;
    int   visW;
    int   visH;
    LONG  defaultStride;
    DWORD frameIntervalMs;

    MfVideoFormatInfo()
        : codedW(0), codedH(0), cropX(0), cropY(0), visW(0), visH(0),
          defaultStride(0), frameIntervalMs(33) {}
};

bool tryReadApertureFromType(IMFMediaType *mt, int codedW, int codedH, int &outX, int &outY, int &outW, int &outH) {
    if (mt == nullptr || codedW <= 0 || codedH <= 0) return false;

    const GUID *keys[2] = { &MF_MT_MINIMUM_DISPLAY_APERTURE, &MF_MT_GEOMETRIC_APERTURE };
    for (int i = 0; i < 2; ++i) {
        MFVideoArea area = {};
        UINT32 blobSize = 0;
        if (SUCCEEDED(mt->GetBlob(*keys[i], reinterpret_cast<UINT8 *>(&area), sizeof(area), &blobSize)) &&
            blobSize == sizeof(area)) {
            int ox = static_cast<int>(area.OffsetX.value);
            int oy = static_cast<int>(area.OffsetY.value);
            int cx = static_cast<int>(area.Area.cx);
            int cy = static_cast<int>(area.Area.cy);
            if (ox >= 0 && oy >= 0 && cx > 0 && cy > 0 &&
                (ox + cx) <= codedW && (oy + cy) <= codedH) {
                outX = ox;
                outY = oy;
                outW = cx;
                outH = cy;
                return true;
            }
        }
    }
    return false;
}

bool readMfVideoFormat(
    IMFSourceReader *reader,
    int nativeHintW,
    int nativeHintH,
    MfVideoFormatInfo &out) {
    IMFMediaType *curType = nullptr;
    HRESULT hr = reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curType);
    if (FAILED(hr) || curType == nullptr) return false;

    UINT32 w = 0;
    UINT32 h = 0;
    hr = MFGetAttributeSize(curType, MF_MT_FRAME_SIZE, &w, &h);
    if (FAILED(hr) || w == 0 || h == 0) {
        curType->Release();
        return false;
    }

    out.codedW = static_cast<int>(w);
    out.codedH = static_cast<int>(h);
    out.cropX  = 0;
    out.cropY  = 0;
    out.visW   = out.codedW;
    out.visH   = out.codedH;

    // 1) 优先从当前解码输出类型读取可见区域（剔除 H.264 16px 宏块对齐导致的底部绿色填充条，如 1088 -> 1080）
    tryReadApertureFromType(curType, out.codedW, out.codedH, out.cropX, out.cropY, out.visW, out.visH);
    bool cropped = (out.visW < out.codedW || out.visH < out.codedH || out.cropX > 0 || out.cropY > 0);

    // 2) 若当前类型无裁剪信息或与编码尺寸相同，回退查询原始流类型的 Aperture 或原始声明宽高
    if (!cropped) {
        IMFMediaType *nativeType = nullptr;
        if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nativeType)) &&
            nativeType != nullptr) {
            tryReadApertureFromType(nativeType, out.codedW, out.codedH, out.cropX, out.cropY, out.visW, out.visH);
            cropped = (out.visW < out.codedW || out.visH < out.codedH || out.cropX > 0 || out.cropY > 0);
            if (!cropped) {
                UINT32 nw = 0;
                UINT32 nh = 0;
                if (SUCCEEDED(MFGetAttributeSize(nativeType, MF_MT_FRAME_SIZE, &nw, &nh)) &&
                    nw > 0 && nh > 0 &&
                    static_cast<int>(nw) <= out.codedW && static_cast<int>(nh) <= out.codedH) {
                    out.visW = static_cast<int>(nw);
                    out.visH = static_cast<int>(nh);
                    cropped = (out.visW < out.codedW || out.visH < out.codedH);
                }
            }
            nativeType->Release();
        }
    }

    // 3) 兜底使用刚打开视频时缓存的容器原始尺寸
    if (!cropped && nativeHintW > 0 && nativeHintH > 0 &&
        nativeHintW <= out.codedW && nativeHintH <= out.codedH) {
        out.visW = nativeHintW;
        out.visH = nativeHintH;
    }

    UINT32 strideVal = 0;
    if (SUCCEEDED(curType->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideVal))) {
        out.defaultStride = static_cast<LONG>(static_cast<INT32>(strideVal));
    } else {
        out.defaultStride = static_cast<LONG>(w * 4);
    }

    UINT32 fpsNum = 0;
    UINT32 fpsDen = 0;
    if (SUCCEEDED(MFGetAttributeRatio(curType, MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) && fpsNum > 0 && fpsDen > 0) {
        double ms = (1000.0 * static_cast<double>(fpsDen)) / static_cast<double>(fpsNum);
        if (ms < 16.0) ms = 16.0;
        if (ms > 200.0) ms = 200.0;
        out.frameIntervalMs = static_cast<DWORD>(ms + 0.5);
    } else {
        out.frameIntervalMs = 33;
    }

    curType->Release();
    return true;
}

std::atomic<HWND> g_bgCachedMainWnd(nullptr);

bool isBgSlotTargetVisible(WPARAM target) {
    if (target == kBgTargetMenu) {
        if (g_menuSceneAtomic.load(std::memory_order_acquire) == nullptr) return false;
    } else {
        if (g_tableBgAtomic.load(std::memory_order_acquire) == nullptr) return false;
    }
    HWND mainWnd = g_bgCachedMainWnd.load(std::memory_order_acquire);
    if (mainWnd == nullptr || !IsWindow(mainWnd)) {
        mainWnd = findMainWindow();
        if (mainWnd != nullptr) {
            g_bgCachedMainWnd.store(mainWnd, std::memory_order_release);
        }
    }
    if (mainWnd != nullptr && IsIconic(mainWnd)) {
        return false;
    }
    return true;
}

class BgFastScaler {
public:
    BgFastScaler() : cachedSrcW_(0), cachedDstW_(0) {}

    void scale(
        const unsigned char *src, int srcW, int srcH,
        unsigned char *dst, int dstW, int dstH) {
        if (srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) return;

        if (cachedSrcW_ != srcW || cachedDstW_ != dstW) {
            cachedSrcW_ = srcW;
            cachedDstW_ = dstW;
            x0_.resize(static_cast<size_t>(dstW));
            x1_.resize(static_cast<size_t>(dstW));
            fx_.resize(static_cast<size_t>(dstW));
            const double scaleX = static_cast<double>(srcW) / static_cast<double>(dstW);
            for (int x = 0; x < dstW; ++x) {
                double sx = (static_cast<double>(x) + 0.5) * scaleX - 0.5;
                if (sx < 0.0) sx = 0.0;
                int ix0 = static_cast<int>(sx);
                int ix1 = ix0 + 1;
                if (ix0 >= srcW - 1) {
                    ix0 = srcW - 1;
                    ix1 = srcW - 1;
                    fx_[static_cast<size_t>(x)] = 0;
                } else {
                    unsigned int w1 = static_cast<unsigned int>((sx - static_cast<double>(ix0)) * 256.0 + 0.5);
                    if (w1 > 256u) w1 = 256u;
                    fx_[static_cast<size_t>(x)] = w1;
                }
                x0_[static_cast<size_t>(x)] = ix0;
                x1_[static_cast<size_t>(x)] = ix1;
            }
        }

        const unsigned int *src32 = reinterpret_cast<const unsigned int *>(src);
        unsigned int *dst32 = reinterpret_cast<unsigned int *>(dst);
        const double scaleY = static_cast<double>(srcH) / static_cast<double>(dstH);

        for (int y = 0; y < dstH; ++y) {
            double sy = (static_cast<double>(y) + 0.5) * scaleY - 0.5;
            if (sy < 0.0) sy = 0.0;
            int iy0 = static_cast<int>(sy);
            int iy1 = iy0 + 1;
            unsigned int wy1 = 0;
            if (iy0 >= srcH - 1) {
                iy0 = srcH - 1;
                iy1 = srcH - 1;
            } else {
                wy1 = static_cast<unsigned int>((sy - static_cast<double>(iy0)) * 256.0 + 0.5);
                if (wy1 > 256u) wy1 = 256u;
            }
            const unsigned int wy0 = 256u - wy1;

            const unsigned int *row0 = src32 + static_cast<size_t>(iy0) * static_cast<size_t>(srcW);
            const unsigned int *row1 = src32 + static_cast<size_t>(iy1) * static_cast<size_t>(srcW);
            unsigned int *outRow = dst32 + static_cast<size_t>(y) * static_cast<size_t>(dstW);

            for (int x = 0; x < dstW; ++x) {
                const int ix0 = x0_[static_cast<size_t>(x)];
                const int ix1 = x1_[static_cast<size_t>(x)];
                const unsigned int wx1 = fx_[static_cast<size_t>(x)];
                const unsigned int wx0 = 256u - wx1;

                const unsigned int p00 = row0[ix0];
                const unsigned int p01 = row0[ix1];
                const unsigned int p10 = row1[ix0];
                const unsigned int p11 = row1[ix1];

                const unsigned int rb0 = (((p00 & 0x00FF00FFu) * wx0 + (p01 & 0x00FF00FFu) * wx1) >> 8) & 0x00FF00FFu;
                const unsigned int g0  = ((((p00 >> 8) & 0xFFu) * wx0 + ((p01 >> 8) & 0xFFu) * wx1) >> 8);
                const unsigned int rb1 = (((p10 & 0x00FF00FFu) * wx0 + (p11 & 0x00FF00FFu) * wx1) >> 8) & 0x00FF00FFu;
                const unsigned int g1  = ((((p10 >> 8) & 0xFFu) * wx0 + ((p11 >> 8) & 0xFFu) * wx1) >> 8);

                const unsigned int rb  = ((rb0 * wy0 + rb1 * wy1) >> 8) & 0x00FF00FFu;
                const unsigned int g   = ((g0  * wy0 + g1  * wy1) >> 8) & 0xFFu;
                outRow[x] = 0xFF000000u | rb | (g << 8);
            }
        }
    }

private:
    int cachedSrcW_;
    int cachedDstW_;
    std::vector<int> x0_;
    std::vector<int> x1_;
    std::vector<unsigned int> fx_;
};

DWORD WINAPI bgVideoDecoderThreadProc(LPVOID param) {
    BgVideoSlot *slot = static_cast<BgVideoSlot *>(param);
    if (slot == nullptr || !ensureMfApiLoaded()) {
        return 0;
    }

    // 降低后台解码线程优先级，优先保障游戏 GUI 主线程、Lua 房间逻辑与音频线程
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    HRESULT hrCom = g_mfApi.coInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool comInited = SUCCEEDED(hrCom);

    EnterCriticalSection(&g_mfApiCs);
    HRESULT hrMf = g_mfApi.mfStartup(MF_VERSION, MFSTARTUP_LITE);
    if (hrMf == MF_E_BAD_STARTUP_VERSION) {
        // 兼容 Windows 7（Win10 SDK 编译的二进制在 Win7 上回退至 MF 0x00010070）
        hrMf = g_mfApi.mfStartup((0x0001u << 16) | 0x0070u, MFSTARTUP_LITE);
    }
    LeaveCriticalSection(&g_mfApiCs);
    if (FAILED(hrMf)) {
        if (comInited) g_mfApi.coUninitialize();
        return 0;
    }

    IMFAttributes   *attrs  = nullptr;
    IMFSourceReader *reader = nullptr;
    IMFMediaType    *outType = nullptr;

    HRESULT hr = g_mfApi.mfCreateAttributes(&attrs, 1);
    if (SUCCEEDED(hr) && attrs != nullptr) {
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    }

    hr = g_mfApi.mfCreateSourceReaderFromURL(slot->videoPath.c_str(), attrs, &reader);
    if (attrs != nullptr) {
        attrs->Release();
        attrs = nullptr;
    }

    int nativeHintW = 0;
    int nativeHintH = 0;

    if (SUCCEEDED(hr) && reader != nullptr) {
        reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

        // 在切换到 RGB32 之前记录 MP4 容器原始可见尺寸
        IMFMediaType *nativeType = nullptr;
        if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nativeType)) &&
            nativeType != nullptr) {
            UINT32 nw = 0;
            UINT32 nh = 0;
            if (SUCCEEDED(MFGetAttributeSize(nativeType, MF_MT_FRAME_SIZE, &nw, &nh)) && nw > 0 && nh > 0) {
                nativeHintW = static_cast<int>(nw);
                nativeHintH = static_cast<int>(nh);
                int ox = 0, oy = 0, cx = 0, cy = 0;
                if (tryReadApertureFromType(nativeType, nativeHintW, nativeHintH, ox, oy, cx, cy)) {
                    nativeHintW = cx;
                    nativeHintH = cy;
                }
            }
            nativeType->Release();
        }

        hr = g_mfApi.mfCreateMediaType(&outType);
        if (SUCCEEDED(hr) && outType != nullptr) {
            outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outType);
            outType->Release();
            outType = nullptr;
        }
    }

    MfVideoFormatInfo fmt;

    if (SUCCEEDED(hr) && reader != nullptr &&
        readMfVideoFormat(reader, nativeHintW, nativeHintH, fmt)) {
        std::vector<unsigned char> scratch;
        std::vector<unsigned char> scaledScratch;
        BgFastScaler scaler;

        const DWORD minPublishMs = (slot->target == kBgTargetTable) ? kTableMinPublishMs : kMenuMinPublishMs;
        bool hasDecodedFirst = false;
        LONGLONG firstPtsMs = -1;
        LONGLONG lastPublishedPtsMs = -1000000;
        DWORD loopAnchorMs = GetTickCount();
        DWORD lastFrameTick = loopAnchorMs;
        DWORD lastPublishedTick = 0;
        int consecutiveEof = 0;

        HANDLE waitHandles[2] = { slot->hStopEvent, slot->hWakeEvent };

        while (!g_bgShuttingDown.load(std::memory_order_acquire)) {
            if (WaitForSingleObject(slot->hStopEvent, 0) == WAIT_OBJECT_0) {
                break;
            }

            // 首帧先预解码入缓冲（消除场景刚出现时的静态闪屏），之后在目标场景不可见或最小化时自动挂起零占用
            if (hasDecodedFirst && !isBgSlotTargetVisible(slot->target)) {
                DWORD wres = WaitForMultipleObjects(2, waitHandles, FALSE, 250);
                if (wres == WAIT_OBJECT_0) break;
                firstPtsMs = -1;
                lastPublishedPtsMs = -1000000;
                lastFrameTick = GetTickCount();
                continue;
            }

            DWORD streamIdx = 0;
            DWORD flags = 0;
            LONGLONG llTimestamp = 0;
            IMFSample *sample = nullptr;
            hr = reader->ReadSample(
                MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                0,
                &streamIdx,
                &flags,
                &llTimestamp,
                &sample);

            if (FAILED(hr)) {
                if (sample != nullptr) sample->Release();
                break;
            }

            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                readMfVideoFormat(reader, nativeHintW, nativeHintH, fmt);
            }

            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                if (sample != nullptr) sample->Release();
                if (slot->playMode == kBgModeOnce) {
                    // 单次播放完成：保持最后一帧显示，直接退出解码线程释放 CPU
                    break;
                }
                if (slot->playMode == kBgModeOnceRestore) {
                    // 单次播放完成并恢复原静态背景
                    if (WaitForSingleObject(slot->hStopEvent, fmt.frameIntervalMs) != WAIT_OBJECT_0) {
                        slot->active.store(false, std::memory_order_release);
                        HWND msgHwnd = g_bgMsgHwnd.load(std::memory_order_acquire);
                        if (msgHwnd != nullptr) {
                            PostMessageW(msgHwnd, kMsgBgRestore, slot->target, 0);
                        }
                    }
                    break;
                }
                ++consecutiveEof;
                if (consecutiveEof >= 3) {
                    break; // 防止坏视频或 0 帧文件死循环空转
                }
                PROPVARIANT varZero;
                PropVariantInit(&varZero);
                varZero.vt = VT_I8;
                varZero.hVal.QuadPart = 0;
                if (FAILED(reader->SetCurrentPosition(kBgGuidNull, varZero))) {
                    break;
                }
                firstPtsMs = -1;
                lastPublishedPtsMs = -1000000;
                continue;
            }

            if (sample == nullptr) {
                continue;
            }

            consecutiveEof = 0;

            // 先按视频真实 PTS 决定是否跳过冗余中间帧（例如 60fps/30fps 牌桌自动按 20fps 抽取，保持原速播放但大幅降低重绘）
            DWORD nowTick = GetTickCount();
            bool shouldPublish = !hasDecodedFirst;
            if (!shouldPublish) {
                if (slot->postPending.load(std::memory_order_acquire)) {
                    // Qt 主线程上一帧尚未画完，跳过本帧避免堆积
                    shouldPublish = false;
                } else if (llTimestamp >= 0) {
                    LONGLONG ptsMs = llTimestamp / 10000;
                    if ((ptsMs - lastPublishedPtsMs) >= static_cast<LONGLONG>(minPublishMs) ||
                        ptsMs < lastPublishedPtsMs) {
                        shouldPublish = true;
                    }
                } else if ((nowTick - lastPublishedTick) >= minPublishMs) {
                    shouldPublish = true;
                }
            }

            if (shouldPublish && fmt.visW > 0 && fmt.visH > 0) {
                IMFMediaBuffer *mediaBuf = nullptr;
                hr = sample->ConvertToContiguousBuffer(&mediaBuf);
                if (SUCCEEDED(hr) && mediaBuf != nullptr) {
                    size_t rowBytes   = static_cast<size_t>(fmt.visW) * 4;
                    size_t xByteOff   = static_cast<size_t>(fmt.cropX) * 4;
                    size_t minStride  = static_cast<size_t>(fmt.cropX + fmt.visW) * 4;
                    size_t totalBytes = rowBytes * static_cast<size_t>(fmt.visH);
                    if (scratch.size() != totalBytes) {
                        scratch.resize(totalBytes);
                    }

                    bool copied = false;
                    IMF2DBuffer *buf2d = nullptr;
                    if (SUCCEEDED(mediaBuf->QueryInterface(__uuidof(IMF2DBuffer), reinterpret_cast<void **>(&buf2d))) &&
                        buf2d != nullptr) {
                        BYTE *scanline0 = nullptr;
                        LONG pitch = 0;
                        if (SUCCEEDED(buf2d->Lock2D(&scanline0, &pitch)) && scanline0 != nullptr) {
                            LONG absPitch = (pitch >= 0) ? pitch : -pitch;
                            if (static_cast<size_t>(absPitch) >= minStride) {
                                for (int y = 0; y < fmt.visH; ++y) {
                                    int srcY = fmt.cropY + y;
                                    std::memcpy(
                                        &scratch[static_cast<size_t>(y) * rowBytes],
                                        scanline0 + static_cast<ptrdiff_t>(srcY) * static_cast<ptrdiff_t>(pitch) + xByteOff,
                                        rowBytes);
                                }
                                copied = true;
                            }
                            buf2d->Unlock2D();
                        }
                        buf2d->Release();
                    }

                    if (!copied) {
                        BYTE *rawData = nullptr;
                        DWORD curLen = 0;
                        if (SUCCEEDED(mediaBuf->Lock(&rawData, nullptr, &curLen)) && rawData != nullptr) {
                            LONG stride = (fmt.defaultStride != 0) ? fmt.defaultStride : static_cast<LONG>(fmt.codedW * 4);
                            size_t absStride = (stride >= 0) ? static_cast<size_t>(stride) : static_cast<size_t>(-stride);
                            if (absStride >= minStride && curLen >= absStride * static_cast<size_t>(fmt.codedH)) {
                                if (stride >= 0) {
                                    for (int y = 0; y < fmt.visH; ++y) {
                                        int srcY = fmt.cropY + y;
                                        std::memcpy(
                                            &scratch[static_cast<size_t>(y) * rowBytes],
                                            rawData + static_cast<size_t>(srcY) * absStride + xByteOff,
                                            rowBytes);
                                    }
                                } else {
                                    for (int y = 0; y < fmt.visH; ++y) {
                                        int srcY = fmt.codedH - 1 - (fmt.cropY + y);
                                        std::memcpy(
                                            &scratch[static_cast<size_t>(y) * rowBytes],
                                            rawData + static_cast<size_t>(srcY) * absStride + xByteOff,
                                            rowBytes);
                                    }
                                }
                                copied = true;
                            }
                            mediaBuf->Unlock();
                        }
                    }

                    mediaBuf->Release();

                    if (copied) {
                        // 后台线程按当前牌桌/主菜单目标尺寸 1:1 预缩放，大幅减少传给 GUI 主线程的像素量并免除主线程滤镜缩放
                        int tgtW = (slot->target == kBgTargetTable)
                            ? g_tableTargetWAtomic.load(std::memory_order_acquire)
                            : g_menuTargetWAtomic.load(std::memory_order_acquire);
                        int tgtH = (slot->target == kBgTargetTable)
                            ? g_tableTargetHAtomic.load(std::memory_order_acquire)
                            : g_menuTargetHAtomic.load(std::memory_order_acquire);

                        bool doPrescale = (
                            tgtW >= 64 && tgtH >= 64 &&
                            (tgtW != fmt.visW || tgtH != fmt.visH) &&
                            tgtW <= fmt.visW * 2 && tgtH <= fmt.visH * 2 &&
                            static_cast<long long>(tgtW) * static_cast<long long>(tgtH) <= 1920LL * 1080LL
                        );

                        if (doPrescale) {
                            size_t dstBytes = static_cast<size_t>(tgtW) * static_cast<size_t>(tgtH) * 4;
                            if (scaledScratch.size() != dstBytes) {
                                scaledScratch.resize(dstBytes);
                            }
                            scaler.scale(scratch.data(), fmt.visW, fmt.visH, scaledScratch.data(), tgtW, tgtH);

                            EnterCriticalSection(&slot->frameCs);
                            slot->pixels.swap(scaledScratch);
                            slot->width = tgtW;
                            slot->height = tgtH;
                            ++slot->frameSeq;
                            slot->hasNewFrame = true;
                            LeaveCriticalSection(&slot->frameCs);
                        } else {
                            EnterCriticalSection(&slot->frameCs);
                            slot->pixels.swap(scratch);
                            slot->width = fmt.visW;
                            slot->height = fmt.visH;
                            ++slot->frameSeq;
                            slot->hasNewFrame = true;
                            LeaveCriticalSection(&slot->frameCs);
                        }

                        hasDecodedFirst = true;
                        lastPublishedTick = GetTickCount();
                        if (llTimestamp >= 0) {
                            lastPublishedPtsMs = llTimestamp / 10000;
                        }

                        HWND msgHwnd = g_bgMsgHwnd.load(std::memory_order_acquire);
                        if (msgHwnd != nullptr && isBgSlotTargetVisible(slot->target)) {
                            if (!slot->postPending.exchange(true, std::memory_order_acq_rel)) {
                                if (!PostMessageW(msgHwnd, kMsgBgFrame, slot->target, 0)) {
                                    slot->postPending.store(false, std::memory_order_release);
                                }
                            }
                        }
                    }
                }
            }

            // 帧率节拍控制（无论该帧是否跳过绘制，均按 PTS 原速推进，保证播放倍速准确）
            nowTick = GetTickCount();
            DWORD sleepMs = 0;
            if (llTimestamp >= 0) {
                LONGLONG ptsMs = llTimestamp / 10000;
                if (firstPtsMs < 0) {
                    firstPtsMs = ptsMs;
                    loopAnchorMs = nowTick;
                } else {
                    LONGLONG targetElapsed = ptsMs - firstPtsMs;
                    DWORD actualElapsed = nowTick - loopAnchorMs;
                    if (targetElapsed > static_cast<LONGLONG>(actualElapsed) &&
                        (targetElapsed - static_cast<LONGLONG>(actualElapsed)) < 2000) {
                        sleepMs = static_cast<DWORD>(targetElapsed - static_cast<LONGLONG>(actualElapsed));
                    } else if (static_cast<LONGLONG>(actualElapsed) > targetElapsed + 500) {
                        firstPtsMs = ptsMs;
                        loopAnchorMs = nowTick;
                    }
                }
            } else {
                DWORD dt = nowTick - lastFrameTick;
                if (dt < fmt.frameIntervalMs) {
                    sleepMs = fmt.frameIntervalMs - dt;
                }
            }
            lastFrameTick = nowTick;

            sample->Release();

            if (sleepMs > 0) {
                if (WaitForSingleObject(slot->hStopEvent, sleepMs) == WAIT_OBJECT_0) {
                    break;
                }
            }
        }
    }

    if (reader != nullptr) {
        reader->Release();
    }
    EnterCriticalSection(&g_mfApiCs);
    g_mfApi.mfShutdown();
    LeaveCriticalSection(&g_mfApiCs);
    if (comInited) {
        g_mfApi.coUninitialize();
    }
    return 0;
}

bool isStaticBgImagePath(const std::wstring &path) {
    size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos && dot < slash) return false;

    std::wstring ext = path.substr(dot);
    return (_wcsicmp(ext.c_str(), L".jpg")  == 0 ||
            _wcsicmp(ext.c_str(), L".jpeg") == 0 ||
            _wcsicmp(ext.c_str(), L".png")  == 0 ||
            _wcsicmp(ext.c_str(), L".bmp")  == 0);
}

bool loadBgStaticImagePixels(const std::wstring &filePath, std::vector<unsigned char> &outPixels, int &outW, int &outH) {
    GdiplusGuard gdip;
    if (!gdip.ok()) return false;

    std::unique_ptr<Gdiplus::Bitmap> bmp(new Gdiplus::Bitmap(filePath.c_str()));
    if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) return false;

    int w = static_cast<int>(bmp->GetWidth());
    int h = static_cast<int>(bmp->GetHeight());
    if (w <= 0 || h <= 0) return false;

    Gdiplus::BitmapData bd;
    Gdiplus::Rect lockRect(0, 0, w, h);
    if (bmp->LockBits(&lockRect, Gdiplus::ImageLockModeRead, PixelFormat32bppPARGB, &bd) != Gdiplus::Ok) {
        return false;
    }

    const size_t rowBytes = static_cast<size_t>(w) * 4;
    outPixels.resize(rowBytes * static_cast<size_t>(h));
    const unsigned char *srcBase = static_cast<const unsigned char *>(bd.Scan0);
    for (int y = 0; y < h; ++y) {
        std::memcpy(
            &outPixels[static_cast<size_t>(y) * rowBytes],
            srcBase + static_cast<ptrdiff_t>(y) * static_cast<ptrdiff_t>(bd.Stride),
            rowBytes);
    }
    bmp->UnlockBits(&bd);

    outW = w;
    outH = h;
    return true;
}

std::wstring tryProbeBgFileWithExts(const std::wstring &basePath) {
    if (fileExists(basePath)) return basePath;
    static const wchar_t *const kExts[4] = { L".mp4", L".png", L".jpg", L".jpeg" };
    for (int i = 0; i < 4; ++i) {
        std::wstring cand = basePath + kExts[i];
        if (fileExists(cand)) return cand;
    }
    return L"";
}

std::wstring resolveBgVideoPath(const std::wstring &rawInput) {
    std::wstring s = rawInput;
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L'\r' || s.front() == L'\n' || s.front() == L'"')) {
        s.erase(s.begin());
    }
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r' || s.back() == L'\n' || s.back() == L'"')) {
        s.pop_back();
    }
    if (s.empty() || s == L"." || _wcsicmp(s.c_str(), L"stop") == 0) {
        return L"";
    }
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'/') s[i] = L'\\';
    }

    bool isAbs = (s.size() >= 2 && s[1] == L':') ||
                 (s.size() >= 2 && s[0] == L'\\' && s[1] == L'\\');
    if (isAbs) {
        return tryProbeBgFileWithExts(s);
    }

    std::wstring exeDir = getExeDir();
    std::wstring hit = tryProbeBgFileWithExts(exeDir + L"\\" + s);
    if (!hit.empty()) return hit;

    return tryProbeBgFileWithExts(exeDir + L"\\image\\system\\backdrop\\" + s);
}

void stopBgSlotLocked(BgVideoSlot &slot) {
    slot.active.store(false, std::memory_order_release);
    if (slot.hThread != nullptr) {
        if (slot.hStopEvent != nullptr) {
            SetEvent(slot.hStopEvent);
        }
        WaitForSingleObject(slot.hThread, 4000);
        CloseHandle(slot.hThread);
        slot.hThread = nullptr;
    }
    if (slot.hStopEvent != nullptr) {
        ResetEvent(slot.hStopEvent);
    }
    EnterCriticalSection(&slot.frameCs);
    slot.pixels.clear();
    slot.width = 0;
    slot.height = 0;
    slot.frameSeq = 0;
    ++slot.mediaGen;
    slot.hasNewFrame = false;
    LeaveCriticalSection(&slot.frameCs);
    slot.postPending.store(false, std::memory_order_release);
    slot.videoPath.clear();
    slot.isImage = false;
}

void configureBgSlot(BgVideoSlot &slot, const std::wstring &rawPath, int playMode, unsigned int myGen) {
    if (!g_bgCtrlCsInit || g_bgShuttingDown.load(std::memory_order_acquire)) return;

    EnterCriticalSection(&g_bgCtrlCs);
    if (myGen != slot.requestGen.load(std::memory_order_acquire)) {
        LeaveCriticalSection(&g_bgCtrlCs);
        return;
    }

    std::wstring trimmed = rawPath;
    while (!trimmed.empty() && (trimmed.front() == L' ' || trimmed.front() == L'\t' || trimmed.front() == L'\r' || trimmed.front() == L'\n')) {
        trimmed.erase(trimmed.begin());
    }
    while (!trimmed.empty() && (trimmed.back() == L' ' || trimmed.back() == L'\t' || trimmed.back() == L'\r' || trimmed.back() == L'\n')) {
        trimmed.pop_back();
    }

    bool isStop = trimmed.empty() || trimmed == L"." || _wcsicmp(trimmed.c_str(), L"stop") == 0;
    if (isStop) {
        stopBgSlotLocked(slot);
        LeaveCriticalSection(&g_bgCtrlCs);
        HWND msgHwnd = g_bgMsgHwnd.load(std::memory_order_acquire);
        if (msgHwnd != nullptr) {
            PostMessageW(msgHwnd, kMsgBgRestore, slot.target, 0);
        }
        return;
    }

    std::wstring fullPath = resolveBgVideoPath(trimmed);
    if (fullPath.empty()) {
        LeaveCriticalSection(&g_bgCtrlCs);
        return;
    }

    // 分支 1：静态图片背景（.jpg / .jpeg / .png / .bmp）—— 单次解码入缓冲，零后台线程占用
    if (isStaticBgImagePath(fullPath)) {
        std::vector<unsigned char> imgPixels;
        int imgW = 0;
        int imgH = 0;
        if (!loadBgStaticImagePixels(fullPath, imgPixels, imgW, imgH)) {
            LeaveCriticalSection(&g_bgCtrlCs);
            return;
        }

        stopBgSlotLocked(slot);
        EnterCriticalSection(&slot.frameCs);
        slot.pixels.swap(imgPixels);
        slot.width = imgW;
        slot.height = imgH;
        ++slot.frameSeq;
        slot.hasNewFrame = true;
        slot.isImage = true;
        LeaveCriticalSection(&slot.frameCs);

        slot.videoPath = fullPath;
        slot.playMode  = kBgModeOnce;
        slot.active.store(true, std::memory_order_release);
        LeaveCriticalSection(&g_bgCtrlCs);

        HWND msgHwnd = g_bgMsgHwnd.load(std::memory_order_acquire);
        if (msgHwnd != nullptr) {
            PostMessageW(msgHwnd, kMsgBgFrame, slot.target, 0);
        }
        return;
    }

    // 分支 2：MP4 动态背景
    // 同一视频在相同播放模式下仍在运行则不重复重启（若为单次播放已结束，hThread 已退出，会重新从头播放）
    if (slot.active.load(std::memory_order_acquire) &&
        !slot.isImage &&
        slot.hThread != nullptr &&
        WaitForSingleObject(slot.hThread, 0) == WAIT_TIMEOUT &&
        slot.playMode == playMode &&
        _wcsicmp(slot.videoPath.c_str(), fullPath.c_str()) == 0) {
        if (slot.hWakeEvent != nullptr) SetEvent(slot.hWakeEvent);
        LeaveCriticalSection(&g_bgCtrlCs);
        return;
    }

    stopBgSlotLocked(slot);
    slot.videoPath = fullPath;
    slot.playMode  = playMode;
    slot.isImage   = false;
    slot.active.store(true, std::memory_order_release);

    HANDLE hThread = CreateThread(nullptr, 0, bgVideoDecoderThreadProc, &slot, 0, nullptr);
    if (hThread != nullptr) {
        slot.hThread = hThread;
    } else {
        slot.active.store(false, std::memory_order_release);
        slot.videoPath.clear();
    }

    LeaveCriticalSection(&g_bgCtrlCs);
}

struct BgControlTask {
    bool forMenu;
    bool forTable;
    int  playMode;
    std::wstring path;
    unsigned int menuGen;
    unsigned int tableGen;
};

DWORD WINAPI bgControlThreadProc(LPVOID param) {
    std::unique_ptr<BgControlTask> task(static_cast<BgControlTask *>(param));
    if (task->forMenu) {
        configureBgSlot(g_menuBgSlot, task->path, task->playMode, task->menuGen);
    }
    if (task->forTable) {
        configureBgSlot(g_tableBgSlot, task->path, task->playMode, task->tableGen);
    }
    return 0;
}

bool matchBgTargetToken(const std::wstring &tok, bool &forMenu, bool &forTable) {
    if (_wcsicmp(tok.c_str(), L"menu") == 0) {
        forMenu = true;
        return true;
    }
    if (_wcsicmp(tok.c_str(), L"table") == 0) {
        forTable = true;
        return true;
    }
    if (_wcsicmp(tok.c_str(), L"all") == 0 || _wcsicmp(tok.c_str(), L"both") == 0) {
        forMenu = true;
        forTable = true;
        return true;
    }
    return false;
}

bool matchBgPlayModeToken(const std::wstring &tok, int &outMode) {
    if (_wcsicmp(tok.c_str(), L"loop") == 0 ||
        _wcsicmp(tok.c_str(), L"true") == 0 ||
        tok == L"1") {
        outMode = kBgModeLoop;
        return true;
    }
    if (_wcsicmp(tok.c_str(), L"once") == 0 ||
        _wcsicmp(tok.c_str(), L"false") == 0 ||
        _wcsicmp(tok.c_str(), L"noloop") == 0 ||
        tok == L"0") {
        outMode = kBgModeOnce;
        return true;
    }
    if (_wcsicmp(tok.c_str(), L"once_restore") == 0 ||
        _wcsicmp(tok.c_str(), L"restore") == 0) {
        outMode = kBgModeOnceRestore;
        return true;
    }
    return false;
}

void trimWideSpaces(std::wstring &s) {
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L'\r' || s.front() == L'\n')) {
        s.erase(s.begin());
    }
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r' || s.back() == L'\n')) {
        s.pop_back();
    }
}

void dispatchBgPayloadAsync(const std::wstring &payload) {
    std::unique_ptr<BgControlTask> task(new BgControlTask());
    task->forMenu  = false;
    task->forTable = false;
    task->playMode = kBgModeLoop;
    task->path     = payload;
    task->menuGen  = 0;
    task->tableGen = 0;

    std::vector<std::wstring> parts;
    size_t pos = 0;
    while (pos <= payload.size()) {
        size_t bar = payload.find(L'|', pos);
        if (bar == std::wstring::npos) {
            std::wstring seg = payload.substr(pos);
            trimWideSpaces(seg);
            parts.push_back(seg);
            break;
        }
        std::wstring seg = payload.substr(pos, bar - pos);
        trimWideSpaces(seg);
        parts.push_back(seg);
        pos = bar + 1;
    }

    if (parts.size() >= 3) {
        if (matchBgTargetToken(parts[0], task->forMenu, task->forTable)) {
            task->path = parts[1];
            matchBgPlayModeToken(parts[2], task->playMode);
        } else if (matchBgTargetToken(parts[1], task->forMenu, task->forTable)) {
            task->path = parts[0];
            matchBgPlayModeToken(parts[2], task->playMode);
        } else {
            task->forMenu = true;
            task->path = parts[0];
            matchBgPlayModeToken(parts[2], task->playMode);
        }
    } else if (parts.size() == 2) {
        if (matchBgTargetToken(parts[0], task->forMenu, task->forTable)) {
            task->path = parts[1];
        } else if (matchBgTargetToken(parts[1], task->forMenu, task->forTable)) {
            // 兼容误把 path 与 target 写反的情况（如 ChangeBG("xxx.mp4", "all")）
            task->path = parts[0];
        } else if (matchBgPlayModeToken(parts[1], task->playMode)) {
            task->forMenu = true;
            task->path = parts[0];
        } else {
            task->forMenu = true;
            task->path = payload;
        }
    } else {
        // 未写前缀时默认当作主菜单路径
        task->forMenu = true;
    }

    if (task->forMenu) {
        task->menuGen = g_menuBgSlot.requestGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    if (task->forTable) {
        task->tableGen = g_tableBgSlot.requestGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    }

    HANDLE hThread = CreateThread(nullptr, 0, bgControlThreadProc, task.get(), 0, nullptr);
    if (hThread != nullptr) {
        task.release();
        CloseHandle(hThread);
    }
}

bool patchIatEntry(HMODULE hMod, const char *targetDll, const char *funcName, void *newFunc, void **outOrig) {
    if (hMod == nullptr) return false;
    auto *base = reinterpret_cast<unsigned char *>(hMod);
    auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto *nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    DWORD impRva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (impRva == 0) return false;

    auto *desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + impRva);
    for (; desc->Name != 0; ++desc) {
        const char *dllName = reinterpret_cast<const char *>(base + desc->Name);
        if (_stricmp(dllName, targetDll) != 0) continue;

        auto *origThunk = reinterpret_cast<IMAGE_THUNK_DATA *>(
            base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto *iatThunk = reinterpret_cast<IMAGE_THUNK_DATA *>(base + desc->FirstThunk);

        for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            auto *impByName = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + origThunk->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char *>(impByName->Name), funcName) == 0) {
                DWORD oldProt = 0;
                if (!VirtualProtect(&iatThunk->u1.Function, sizeof(void *), PAGE_READWRITE, &oldProt)) {
                    return false;
                }
                if (outOrig != nullptr) {
                    *outOrig = reinterpret_cast<void *>(iatThunk->u1.Function);
                }
                iatThunk->u1.Function = reinterpret_cast<ULONG_PTR>(newFunc);
                VirtualProtect(&iatThunk->u1.Function, sizeof(void *), oldProt, &oldProt);
                return true;
            }
        }
    }
    return false;
}

void installBgmHooks() {
    if (g_bgmHookInstalled) return;
    HMODULE hExe = GetModuleHandleW(nullptr);
    patchIatEntry(hExe, "fmodex.dll",  "FMOD_System_Init",              reinterpret_cast<void *>(hook_FMOD_System_Init),         reinterpret_cast<void **>(&orig_FMOD_System_Init));
    patchIatEntry(hExe, "fmodex.dll",  "FMOD_System_Release",           reinterpret_cast<void *>(hook_FMOD_System_Release),      reinterpret_cast<void **>(&orig_FMOD_System_Release));
    patchIatEntry(hExe, "fmodex.dll",  "FMOD_System_CreateStream",      reinterpret_cast<void *>(hook_FMOD_System_CreateStream), reinterpret_cast<void **>(&orig_FMOD_System_CreateStream));
    patchIatEntry(hExe, "fmodex.dll",  "FMOD_System_PlaySound",         reinterpret_cast<void *>(hook_FMOD_System_PlaySound),    reinterpret_cast<void **>(&orig_FMOD_System_PlaySound));
    patchIatEntry(hExe, "fmodex.dll",  "FMOD_Channel_Stop",             reinterpret_cast<void *>(hook_FMOD_Channel_Stop),        reinterpret_cast<void **>(&orig_FMOD_Channel_Stop));
    patchIatEntry(hExe, "fmodex.dll",  "FMOD_Channel_SetVolume",        reinterpret_cast<void *>(hook_FMOD_Channel_SetVolume),   reinterpret_cast<void **>(&orig_FMOD_Channel_SetVolume));
    patchIatEntry(hExe, "Qt5Core.dll", "?readLine@QIODevice@@QAE_JPAD_J@Z", reinterpret_cast<void *>(hook_QIODevice_readLine),   reinterpret_cast<void **>(&orig_QIODevice_readLine));

    // Qt5Widgets 动态背景 Hook（拦截 StartScene 背景与 RoomScene m_tableBg 牌桌背景）
    patchIatEntry(hExe, "Qt5Widgets.dll", "?setScene@QGraphicsView@@QAEXPAVQGraphicsScene@@@Z",      reinterpret_cast<void *>(hook_QGraphicsView_setScene),           reinterpret_cast<void **>(&orig_QGraphicsView_setScene));
    patchIatEntry(hExe, "Qt5Widgets.dll", "?setBackgroundBrush@QGraphicsScene@@QAEXABVQBrush@@@Z",   reinterpret_cast<void *>(hook_QGraphicsScene_setBackgroundBrush), reinterpret_cast<void **>(&orig_QGraphicsScene_setBackgroundBrush));
    patchIatEntry(hExe, "Qt5Widgets.dll", "??1QGraphicsScene@@UAE@XZ",                               reinterpret_cast<void *>(hook_QGraphicsScene_dtor),              reinterpret_cast<void **>(&orig_QGraphicsScene_dtor));
    patchIatEntry(hExe, "Qt5Widgets.dll", "?setZValue@QGraphicsItem@@QAEXN@Z",                       reinterpret_cast<void *>(hook_QGraphicsItem_setZValue),          reinterpret_cast<void **>(&orig_QGraphicsItem_setZValue));
    patchIatEntry(hExe, "Qt5Widgets.dll", "?setPixmap@QGraphicsPixmapItem@@QAEXABVQPixmap@@@Z",      reinterpret_cast<void *>(hook_QGraphicsPixmapItem_setPixmap),    reinterpret_cast<void **>(&orig_QGraphicsPixmapItem_setPixmap));
    patchIatEntry(hExe, "Qt5Widgets.dll", "??1QGraphicsPixmapItem@@UAE@XZ",                          reinterpret_cast<void *>(hook_QGraphicsPixmapItem_dtor),         reinterpret_cast<void **>(&orig_QGraphicsPixmapItem_dtor));

    g_bgmHookInstalled = true;
}

DWORD WINAPI bgmSwitchThreadProc(LPVOID param) {
    std::unique_ptr<BgmRequest> req(static_cast<BgmRequest *>(param));

    // 启动阶段调用时等待 Audio::init() 完成；局内调用时 g_gameSystem 已就绪，立刻执行
    DWORD waitStart = GetTickCount();
    while ((GetTickCount() - waitStart) < 30000) {
        bool ready = false;
        {
            BgmLock lock;
            ready = (g_gameSystem != nullptr);
        }
        if (ready) break;
        Sleep(50);
    }

    switchBgmOnGameSystem(*req);
    return 0;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hInst = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
        InitializeCriticalSection(&g_bgmCs);
        g_bgmCsInit = true;
        initBgSlots();
        installBgmHooks(); // 早于 Audio::init() 和 MainWindow 初始化安装 IAT Hook
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        g_bgShuttingDown.store(true, std::memory_order_release);
        if (g_menuBgSlot.hStopEvent != nullptr) SetEvent(g_menuBgSlot.hStopEvent);
        if (g_tableBgSlot.hStopEvent != nullptr) SetEvent(g_tableBgSlot.hStopEvent);
        UnregisterClassW(kToastClass, g_hInst);
        UnregisterClassW(kEmotionClass, g_hInst);
        UnregisterClassW(kBgMsgClass, g_hInst);
        if (lpvReserved == nullptr) {
            if (g_bgmCsInit) {
                DeleteCriticalSection(&g_bgmCs);
                g_bgmCsInit = false;
            }
            if (g_bgCtrlCsInit) {
                DeleteCriticalSection(&g_bgCtrlCs);
                g_bgCtrlCsInit = false;
            }
            if (g_mfApiCsInit) {
                DeleteCriticalSection(&g_mfApiCs);
                g_mfApiCsInit = false;
            }
            if (g_menuBgSlot.frameCsInit) {
                DeleteCriticalSection(&g_menuBgSlot.frameCs);
                g_menuBgSlot.frameCsInit = false;
            }
            if (g_tableBgSlot.frameCsInit) {
                DeleteCriticalSection(&g_tableBgSlot.frameCs);
                g_tableBgSlot.frameCsInit = false;
            }
        }
    }
    return TRUE;
}

extern "C" __declspec(dllexport) int show_hello_toast(lua_State *L) {
    (void)L;
    std::wstring msg = readAndConsumeTempUtf8("qsgs_toast.utf8", kMaxToastBytes);
    if (msg.empty()) msg = L"Hello World";

    std::unique_ptr<std::wstring> text(new std::wstring(std::move(msg)));
    HANDLE hThread = CreateThread(nullptr, 0, toastThreadProc, text.get(), 0, nullptr);
    if (hThread != nullptr) {
        text.release();
        CloseHandle(hThread);
    }
    return 0;
}

extern "C" __declspec(dllexport) int play_emotion(lua_State *L) {
    (void)L;
    std::wstring line = readAndConsumeTempUtf8("qsgs_emotion.utf8", kMaxEmotionBytes);
    std::unique_ptr<PlayRequest> req(new PlayRequest(parseEmotionRequest(std::move(line))));
    HANDLE hThread = CreateThread(nullptr, 0, emotionThreadProc, req.get(), 0, nullptr);
    if (hThread != nullptr) {
        req.release();
        CloseHandle(hThread);
    }
    return 0;
}

extern "C" __declspec(dllexport) int play_audio(lua_State *L) {
    (void)L;
    std::wstring line = readAndConsumeTempUtf8("qsgs_audio.utf8", kMaxAudioBytes);
    if (line.empty()) return 0;

    std::unique_ptr<AudioRequest> req(new AudioRequest(parseAudioRequest(std::move(line))));
    HANDLE hThread = CreateThread(nullptr, 0, audioThreadProc, req.get(), 0, nullptr);
    if (hThread != nullptr) {
        req.release();
        CloseHandle(hThread);
    }
    return 0;
}

extern "C" __declspec(dllexport) int change_bgm(lua_State *L) {
    (void)L;
    std::wstring line = readAndConsumeTempUtf8("qsgs_bgm.utf8", kMaxBgmBytes);
    if (line.empty()) return 0;

    std::unique_ptr<BgmRequest> req(new BgmRequest(parseBgmPayload(std::move(line), false)));
    HANDLE hThread = CreateThread(nullptr, 0, bgmSwitchThreadProc, req.get(), 0, nullptr);
    if (hThread != nullptr) {
        req.release();
        CloseHandle(hThread);
    }
    return 0;
}

extern "C" __declspec(dllexport) int change_bg(lua_State *L) {
    (void)L;
    std::wstring line = readAndConsumeTempUtf8("qsgs_bg.utf8", kMaxBgBytes);
    if (line.empty()) return 0;

    dispatchBgPayloadAsync(line);
    return 0;
}
