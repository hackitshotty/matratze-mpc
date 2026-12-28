// Desktop (Windows) editor for MPC SDK plugins: draws the plugin's MPC touch-screen skin in a resizable
// VST2 editor window, so desktop hosts (FL Studio, MPC Software, ...) show the real pages instead of a
// generic list of knobs. make_desktop_ui.py (the N Tune desktop tool)
// copies it into a plugin's src/ next to the generated desktop_skin.h.
//
// Include it once, at the very end of the plugin's .cpp, on Windows only:
//     #if defined(_WIN32)
//     #include "desktop_editor.h"
//     MPC_DESKTOP_PLUGIN_ENTRY(ClassName)
//     #else
//     MPC_PLUGIN_ENTRY(ClassName)
//     #endif
// The MPC (ARM Linux) build never sees this file. The SDK framework is not modified: the entry point wraps
// the framework's dispatcher, answers the editor opcodes and passes every other opcode through.
//
// The SDK's Windows build (zig, x86_64-windows-gnu) links kernel32 and user32 only, so gdi32 and ole32
// functions are looked up at run time.

#pragma once
#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace mpcdesk {

struct ImageData { const unsigned char* data; unsigned size; };
struct FontData { const unsigned char* data; unsigned size; const wchar_t* face; int weight; int bold; };
struct Widget
{
    int kind, x, y, w, h, param, img, img2, frames;
    unsigned colour, colour2;
    float font, thick, inset;
    int bold, just, control;
    const char* text;
};
struct Control { int x, y, w, h, param, kind; };
struct Page { const char* name; int w0, nw, c0, nc; unsigned accent; int group, sub, nsub; };  // group = bottom-bar tab
struct ChoiceList { int param; const char* const* names; int count; };
enum { kImage, kFilm, kButton, kText, kValue, kFocus };
enum { kDrag, kMenu, kToggle };

} // namespace mpcdesk

#include "desktop_skin.h"

namespace mpcdesk {

// ------------------------------------------------------------------------------------------ run-time APIs
template <class T> inline void loadProc(HMODULE m, const char* name, T& fn)
{
    FARPROC p = m ? GetProcAddress(m, name) : nullptr;
    static_assert(sizeof(p) == sizeof(fn), "function pointer size");
    std::memcpy(&fn, &p, sizeof(fn));
}

struct Api
{
    decltype(&::CreateCompatibleDC) CreateCompatibleDC_ = nullptr;
    decltype(&::DeleteDC) DeleteDC_ = nullptr;
    decltype(&::CreateDIBSection) CreateDIBSection_ = nullptr;
    decltype(&::SelectObject) SelectObject_ = nullptr;
    decltype(&::DeleteObject) DeleteObject_ = nullptr;
    decltype(&::BitBlt) BitBlt_ = nullptr;
    decltype(&::StretchBlt) StretchBlt_ = nullptr;
    decltype(&::SetStretchBltMode) SetStretchBltMode_ = nullptr;
    decltype(&::SetBrushOrgEx) SetBrushOrgEx_ = nullptr;
    decltype(&::CreateFontW) CreateFontW_ = nullptr;
    decltype(&::SetTextColor) SetTextColor_ = nullptr;
    decltype(&::SetBkMode) SetBkMode_ = nullptr;
    decltype(&::AddFontMemResourceEx) AddFontMemResourceEx_ = nullptr;
    decltype(&::CoInitializeEx) CoInitializeEx_ = nullptr;
    decltype(&::CoUninitialize) CoUninitialize_ = nullptr;
    decltype(&::CoCreateInstance) CoCreateInstance_ = nullptr;
    bool gdiOk = false, oleOk = false;

    static Api& get() { static Api a; return a; }

private:
    Api()
    {
        HMODULE g = LoadLibraryW(L"gdi32.dll");
        loadProc(g, "CreateCompatibleDC", CreateCompatibleDC_);
        loadProc(g, "DeleteDC", DeleteDC_);
        loadProc(g, "CreateDIBSection", CreateDIBSection_);
        loadProc(g, "SelectObject", SelectObject_);
        loadProc(g, "DeleteObject", DeleteObject_);
        loadProc(g, "BitBlt", BitBlt_);
        loadProc(g, "StretchBlt", StretchBlt_);
        loadProc(g, "SetStretchBltMode", SetStretchBltMode_);
        loadProc(g, "SetBrushOrgEx", SetBrushOrgEx_);
        loadProc(g, "CreateFontW", CreateFontW_);
        loadProc(g, "SetTextColor", SetTextColor_);
        loadProc(g, "SetBkMode", SetBkMode_);
        loadProc(g, "AddFontMemResourceEx", AddFontMemResourceEx_);
        gdiOk = CreateCompatibleDC_ && DeleteDC_ && CreateDIBSection_ && SelectObject_ && DeleteObject_ && BitBlt_
             && StretchBlt_ && SetStretchBltMode_ && SetBrushOrgEx_ && CreateFontW_ && SetTextColor_ && SetBkMode_;
        HMODULE o = LoadLibraryW(L"ole32.dll");
        loadProc(o, "CoInitializeEx", CoInitializeEx_);
        loadProc(o, "CoUninitialize", CoUninitialize_);
        loadProc(o, "CoCreateInstance", CoCreateInstance_);
        oleOk = CoInitializeEx_ && CoUninitialize_ && CoCreateInstance_;
    }
};

// ------------------------------------------------------------------------------------------ images, fonts
struct Bitmap { int w = 0, h = 0; std::vector<uint32_t> px; };   // premultiplied BGRA, top-down

// Written out rather than taken from the SDK headers' import libraries, which this build does not link.
static const GUID kClsidWicFactory = {0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};
static const GUID kIidWicFactory = {0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}};
static const GUID kFormatPbgra32 = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x10}};

template <class T> inline void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

inline bool decodePng(IWICImagingFactory* f, const ImageData& d, Bitmap& out)
{
    IWICStream* s = nullptr; IWICBitmapDecoder* dec = nullptr; IWICBitmapFrameDecode* fr = nullptr; IWICFormatConverter* cv = nullptr;
    bool ok = SUCCEEDED(f->CreateStream(&s))
           && SUCCEEDED(s->InitializeFromMemory(const_cast<BYTE*>(d.data), d.size))
           && SUCCEEDED(f->CreateDecoderFromStream(s, nullptr, WICDecodeMetadataCacheOnLoad, &dec))
           && SUCCEEDED(dec->GetFrame(0, &fr))
           && SUCCEEDED(f->CreateFormatConverter(&cv))
           && SUCCEEDED(cv->Initialize(fr, kFormatPbgra32, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom));
    UINT w = 0, h = 0;
    if (ok) ok = SUCCEEDED(cv->GetSize(&w, &h)) && w > 0 && h > 0;
    if (ok)
    {
        out.w = (int)w; out.h = (int)h; out.px.assign((size_t)w * h, 0);
        ok = SUCCEEDED(cv->CopyPixels(nullptr, w * 4, w * h * 4, reinterpret_cast<BYTE*>(out.px.data())));
    }
    release(cv); release(fr); release(dec); release(s);
    return ok;
}

// Decoded once per process and shared by every editor instance.
inline const std::vector<Bitmap>& images()
{
    static std::vector<Bitmap> imgs;
    static std::once_flag once;
    std::call_once(once, [] {
        const int n = (int)(sizeof(skin::kImages) / sizeof(skin::kImages[0]));
        imgs.resize((size_t)n);
        Api& a = Api::get();
        if (!a.oleOk) return;
        HRESULT init = a.CoInitializeEx_(nullptr, COINIT_APARTMENTTHREADED);
        IWICImagingFactory* f = nullptr;
        if (SUCCEEDED(a.CoCreateInstance_(kClsidWicFactory, nullptr, CLSCTX_INPROC_SERVER, kIidWicFactory, reinterpret_cast<void**>(&f))))
        {
            for (int i = 0; i < n; ++i) decodePng(f, skin::kImages[i], imgs[(size_t)i]);
            release(f);
        }
        if (SUCCEEDED(init)) a.CoUninitialize_();
    });
    return imgs;
}

inline void registerFonts()
{
    static std::once_flag once;
    std::call_once(once, [] {
        Api& a = Api::get();
        if (!a.AddFontMemResourceEx_) return;
        for (int i = 0; i < skin::kNumFonts; ++i)
        {
            DWORD count = 0;
            a.AddFontMemResourceEx_(const_cast<unsigned char*>(skin::kFonts[i].data), skin::kFonts[i].size, nullptr, &count);
        }
    });
}

inline std::wstring widen(const std::string& s)
{
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

// Editor size and page, remembered per plugin in %APPDATA%\RW BECKOM\Desktop UI.ini.
inline std::wstring iniPath()
{
    wchar_t buf[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return std::wstring();
    std::wstring dir = std::wstring(buf) + L"\\RW BECKOM";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\Desktop UI.ini";
}
inline double readSetting(const wchar_t* key, double def)
{
    std::wstring p = iniPath();
    if (p.empty()) return def;
    wchar_t v[64] = {0};
    GetPrivateProfileStringW(widen(skin::kTitle).c_str(), key, L"", v, 64, p.c_str());
    if (v[0] == 0) return def;
    return _wtof(v);
}
inline void writeSetting(const wchar_t* key, double value)
{
    std::wstring p = iniPath();
    if (p.empty()) return;
    wchar_t v[64];
    swprintf(v, 64, L"%.3f", value);
    WritePrivateProfileStringW(widen(skin::kTitle).c_str(), key, v, p.c_str());
}

// ------------------------------------------------------------------------------------------ the editor
class Editor
{
public:
    static constexpr int kW = 1280, kPageH = 628, kBarH = 60, kH = kPageH + kBarH;

    Editor(AEffect* e, mpc::Plugin* p) : e_(e), p_(p)
    {
        scale_ = readSetting(L"Scale", 1.0);
        page_ = std::clamp((int)readSetting(L"Page", 0), 0, std::max(0, skin::kNumPages - 1));
        for (int i = 0; i < skin::kNumPages; ++i)
            if (skin::kPages[i].sub == 0) tabPage_[skin::kPages[i].group] = i;
        if (skin::kNumPages > 0) tabPage_[page().group] = page_;
        fitScale(nullptr);
        last_.assign((size_t)p_->numParams(), -1.0f);
    }
    ~Editor() { close(); }

    ERect* rect()
    {
        if (!hwnd_) fitScale(nullptr);
        rect_.top = 0; rect_.left = 0;
        rect_.right = (VstInt16)width(); rect_.bottom = (VstInt16)height();
        return &rect_;
    }

    bool open(HWND parent)
    {
        close();
        Api& a = Api::get();
        if (!a.gdiOk || parent == nullptr) return false;
        images();
        registerFonts();
        fitScale(parent);
        static const wchar_t* kClass = L"RWBECKOM_MpcDesktopEditor";
        HINSTANCE inst = moduleHandle();
        WNDCLASSEXW wc;
        if (!GetClassInfoExW(inst, kClass, &wc))
        {
            std::memset(&wc, 0, sizeof(wc));
            wc.cbSize = sizeof(wc);
            wc.style = CS_DBLCLKS;
            wc.lpfnWndProc = &Editor::wndProc;
            wc.hInstance = inst;
            wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            wc.lpszClassName = kClass;
            RegisterClassExW(&wc);
        }
        hwnd_ = CreateWindowExW(0, kClass, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0, width(), height(),
                                parent, nullptr, inst, this);
        if (!hwnd_) return false;
        makeBuffers();
        render();
        SetTimer(hwnd_, 1, 40, nullptr);
        return true;
    }

    void close()
    {
        if (hwnd_)
        {
            if (dragging_ >= 0) endEdit(dragging_);
            dragging_ = -1;
            KillTimer(hwnd_, 1);
            SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        freeBuffers();
        Api& a = Api::get();
        for (auto& f : fonts_) if (a.DeleteObject_) a.DeleteObject_(f.second);
        fonts_.clear();
    }

private:
    AEffect* e_;
    mpc::Plugin* p_;
    HWND hwnd_ = nullptr;
    ERect rect_ = {0, 0, 0, 0};
    double scale_ = 1.0;
    int page_ = 0;
    int tabPage_[skin::kNumPages > 0 ? skin::kNumPages : 1] = {};   // per tab: the sub-page last shown
    int hover_ = -1, dragging_ = -1;       // control indexes into skin::kControls
    int dragY_ = 0;
    float dragStart_ = 0.0f;
    bool tracking_ = false;
    int lastProgram_ = -1;
    std::vector<float> last_;
    // Compose buffer at the skin's own size, and the window-size buffer it is scaled into.
    HDC cdc_ = nullptr, wdc_ = nullptr;
    HBITMAP cbmp_ = nullptr, wbmp_ = nullptr, cold_ = nullptr, wold_ = nullptr;
    uint32_t* cpx_ = nullptr;
    std::map<int, HFONT> fonts_;

    int width() const { return (int)std::lround(kW * scale_); }
    int height() const { return (int)std::lround(kH * scale_); }

    static HINSTANCE moduleHandle()
    {
        HMODULE m = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&Editor::wndProc), &m);
        return (HINSTANCE)m;
    }

    // The largest size that still fits the screen the editor is on, so it never runs off the page.
    double maxScale(HWND anchor) const
    {
        HMONITOR mon = anchor ? MonitorFromWindow(anchor, MONITOR_DEFAULTTONEAREST) : nullptr;
        if (!mon) { POINT pt; GetCursorPos(&pt); mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY); }
        MONITORINFO mi; mi.cbSize = sizeof(mi);
        if (!mon || !GetMonitorInfoW(mon, &mi)) return 1.0;
        const double ww = mi.rcWork.right - mi.rcWork.left, wh = mi.rcWork.bottom - mi.rcWork.top;
        // Leave room for the host's own window frame, title bar and toolbar.
        return std::max(0.4, std::min(0.94 * ww / kW, (wh - 150.0) / kH));
    }
    void fitScale(HWND anchor) { scale_ = std::clamp(scale_, 0.4, std::min(2.0, maxScale(anchor))); }

    void setScale(double s)
    {
        scale_ = s;
        fitScale(hwnd_ ? GetParent(hwnd_) : nullptr);
        writeSetting(L"Scale", scale_);
        if (!hwnd_) return;
        if (e_ && p_->host_) p_->host_(e_, audioMasterSizeWindow, width(), height(), nullptr, 0.0f);
        SetWindowPos(hwnd_, nullptr, 0, 0, width(), height(), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        Api& a = Api::get();
        for (auto& f : fonts_) a.DeleteObject_(f.second);
        fonts_.clear();
        makeBuffers();
        render();
    }

    // ---- buffers
    HBITMAP dib(HDC dc, int w, int h, uint32_t** bits)
    {
        BITMAPINFO bi;
        std::memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        void* p = nullptr;
        HBITMAP b = Api::get().CreateDIBSection_(dc, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
        if (bits) *bits = static_cast<uint32_t*>(p);
        return b;
    }
    void makeBuffers()
    {
        freeBuffers();
        Api& a = Api::get();
        HDC screen = GetDC(hwnd_);
        cdc_ = a.CreateCompatibleDC_(screen);
        wdc_ = a.CreateCompatibleDC_(screen);
        cbmp_ = dib(screen, kW, kH, &cpx_);
        wbmp_ = dib(screen, width(), height(), nullptr);
        ReleaseDC(hwnd_, screen);
        cold_ = (HBITMAP)a.SelectObject_(cdc_, cbmp_);
        wold_ = (HBITMAP)a.SelectObject_(wdc_, wbmp_);
    }
    void freeBuffers()
    {
        Api& a = Api::get();
        if (cdc_) { a.SelectObject_(cdc_, cold_); a.DeleteDC_(cdc_); cdc_ = nullptr; }
        if (wdc_) { a.SelectObject_(wdc_, wold_); a.DeleteDC_(wdc_); wdc_ = nullptr; }
        if (cbmp_) { a.DeleteObject_(cbmp_); cbmp_ = nullptr; cpx_ = nullptr; }
        if (wbmp_) { a.DeleteObject_(wbmp_); wbmp_ = nullptr; }
    }

    // ---- software drawing into the compose buffer (premultiplied BGRA)
    static uint32_t argbToPremul(unsigned argb)
    {
        uint32_t a = argb >> 24, r = (argb >> 16) & 255, g = (argb >> 8) & 255, b = argb & 255;
        return (a << 24) | ((r * a / 255) << 16) | ((g * a / 255) << 8) | (b * a / 255);
    }
    static uint32_t over(uint32_t s, uint32_t d)
    {
        uint32_t a = s >> 24;
        if (a == 255) return s;
        if (a == 0) return d;
        uint32_t ia = 255 - a;
        uint32_t rb = (((d & 0x00ff00ffu) * ia + 0x00800080u) >> 8) & 0x00ff00ffu;
        uint32_t g = (((d & 0x0000ff00u) * ia + 0x00008000u) >> 8) & 0x0000ff00u;
        return (s + rb + g) | 0xff000000u;
    }
    void fill(int x, int y, int w, int h, unsigned argb)
    {
        const uint32_t s = argbToPremul(argb);
        int x0 = std::max(0, x), y0 = std::max(0, y), x1 = std::min(kW, x + w), y1 = std::min(kH, y + h);
        for (int yy = y0; yy < y1; ++yy)
            for (int xx = x0; xx < x1; ++xx) cpx_[(size_t)yy * kW + xx] = over(s, cpx_[(size_t)yy * kW + xx]);
    }
    void frame(int x, int y, int w, int h, int t, unsigned argb)
    {
        fill(x, y, w, t, argb); fill(x, y + h - t, w, t, argb);
        fill(x, y + t, t, h - 2 * t, argb); fill(x + w - t, y + t, t, h - 2 * t, argb);
    }
    void arrow(int cx, int cy, int half, unsigned argb)     // a small downward triangle, for menus
    {
        for (int r = 0; r <= half; ++r) fill(cx - (half - r), cy - half / 2 + r, 2 * (half - r) + 1, 1, argb);
    }
    void blit(const Bitmap& b, int sy, int sh, int dx, int dy)
    {
        for (int yy = 0; yy < sh; ++yy)
        {
            int ty = dy + yy;
            if (ty < 0 || ty >= kH || sy + yy >= b.h) continue;
            const uint32_t* src = &b.px[(size_t)(sy + yy) * b.w];
            uint32_t* dst = &cpx_[(size_t)ty * kW];
            for (int xx = 0; xx < b.w; ++xx)
            {
                int tx = dx + xx;
                if (tx >= 0 && tx < kW) dst[tx] = over(src[xx], dst[tx]);
            }
        }
    }

    // ---- parameters
    float norm(int i) const { return (i >= 0 && i < p_->numParams()) ? p_->getNormalised(i) : 0.0f; }
    int steps(int i) const
    {
        const mpc::Param& pr = p_->param(i);
        switch (pr.kind)
        {
            case mpc::Param::Kind::Bool: return 1;
            case mpc::Param::Kind::Choice: return std::max(0, (int)pr.choices.size() - 1);
            case mpc::Param::Kind::Int: return std::max(0, (int)std::lround(pr.max - pr.min));
            default: return 0;
        }
    }
    float quantise(int i, float v) const
    {
        v = std::clamp(v, 0.0f, 1.0f);
        int n = steps(i);
        return n > 0 ? std::round(v * n) / (float)n : v;
    }
    void beginEdit(int c) { if (p_->host_) p_->host_(e_, audioMasterBeginEdit, skin::kControls[c].param, 0, nullptr, 0.0f); }
    void endEdit(int c) { if (p_->host_) p_->host_(e_, audioMasterEndEdit, skin::kControls[c].param, 0, nullptr, 0.0f); }
    void setValue(int i, float v)
    {
        v = quantise(i, v);
        if (std::fabs(v - norm(i)) < 1e-7f) return;
        p_->setNormalised(i, v);
        p_->notifyHostParameterChanged(i);
        render();
    }
    float defaultNorm(int i) const { const mpc::Param& pr = p_->param(i); return pr.toNormalised(pr.def); }
    void editTo(int c, float v) { beginEdit(c); setValue(skin::kControls[c].param, v); endEdit(c); }

    std::string valueText(int i) const
    {
        for (int k = 0; k < skin::kNumChoices; ++k)
            if (skin::kChoices[k].param == i && skin::kChoices[k].count > 0)
            {
                int n = skin::kChoices[k].count;
                int idx = std::clamp((int)std::lround(norm(i) * (n - 1)), 0, n - 1);
                return skin::kChoices[k].names[idx];
            }
        char disp[64] = {0}, unit[64] = {0};
        mpc::detail::dispatcher(e_, effGetParamDisplay, i, 0, disp, 0.0f);
        mpc::detail::dispatcher(e_, effGetParamLabel, i, 0, unit, 0.0f);
        std::string s = disp;
        if (unit[0]) s += std::string(" ") + unit;
        return s;
    }
    std::string programName(int i) const
    {
        char buf[64] = {0};
        mpc::detail::dispatcher(e_, effGetProgramNameIndexed, i, 0, buf, 0.0f);
        return buf;
    }

    // ---- layout of the bottom bar (skin coordinates)
    static constexpr int kBarY = kPageH;
    static constexpr int kProgX = 760, kProgW = 380, kSizeX = 1152, kSizeW = 112;
    // Tabs share the space left of the program menu: 176 px apart up to 4 pages, closer for more.
    static constexpr int kTabStep = std::min(176, (kProgX - 16) / (skin::kNumTabs > 0 ? skin::kNumTabs : 1));
    static int tabX(int i) { return 16 + i * kTabStep; }
    static constexpr int kTabW = kTabStep - 12, kTabY = kBarY + 10, kTabH = 40;

    const Page& page() const { return skin::kPages[page_]; }
    unsigned accent() const { return skin::kNumPages > 0 ? page().accent : 0xffffffffu; }

    // ---- rendering
    void compose()
    {
        std::fill(cpx_, cpx_ + (size_t)kW * kH, 0xff000000u);
        const auto& imgs = images();
        if (skin::kNumPages > 0)
        {
            const Page& pg = page();
            for (int k = pg.w0; k < pg.w0 + pg.nw; ++k)
            {
                const Widget& w = skin::kWidgets[k];
                if (w.kind == kImage && w.img >= 0 && !imgs[(size_t)w.img].px.empty())
                {
                    const Bitmap& b = imgs[(size_t)w.img];
                    blit(b, 0, b.h, w.x, w.y);
                }
                else if (w.kind == kFilm && w.img >= 0 && w.frames > 0 && !imgs[(size_t)w.img].px.empty())
                {
                    const Bitmap& b = imgs[(size_t)w.img];
                    int fh = b.h / w.frames;
                    int f = std::clamp((int)std::lround(norm(w.param) * (w.frames - 1)), 0, w.frames - 1);
                    blit(b, f * fh, fh, w.x + (w.w - b.w) / 2, w.y + (w.h - fh) / 2);
                }
                else if (w.kind == kButton)
                {
                    int n = std::max(w.frames, 2);
                    bool on = (int)std::lround(norm(w.param) * (n - 1)) == (int)w.colour;
                    int id = on ? w.img : w.img2;
                    if (id >= 0 && !imgs[(size_t)id].px.empty()) blit(imgs[(size_t)id], 0, imgs[(size_t)id].h, w.x, w.y);
                }
                else if (w.kind == kFocus && w.control >= 0 && (w.control == hover_ || w.control == dragging_))
                {
                    int in = (int)std::lround(w.inset), t = std::max(1, (int)std::lround(w.thick));
                    if (w.colour) fill(w.x + in, w.y + in, w.w - 2 * in, w.h - 2 * in, w.colour);
                    frame(w.x, w.y, w.w, w.h, t, w.colour2 ? w.colour2 : 0xffffffffu);
                }
            }
        }
        // Bottom bar: the pages (the MPC's function-key tabs), the program, and the editor size.
        fill(0, kBarY, kW, kBarH, 0xff0b0d12u);
        fill(0, kBarY, kW, 1, 0xff262b38u);
        for (int i = 0; i < skin::kNumTabs; ++i)
        {
            const Page& tp = skin::kPages[tabPage_[i]];
            bool cur = skin::kNumPages > 0 && page().group == i;
            fill(tabX(i), kTabY, kTabW, kTabH, cur ? 0xff1a1e28u : 0xff11141bu);
            frame(tabX(i), kTabY, kTabW, kTabH, 1, cur ? 0xff353c4cu : 0xff222733u);
            if (cur) fill(tabX(i), kTabY + kTabH - 4, kTabW, 4, tp.accent);
            // Sub-pages: one dot each; click the tab again for the next one.
            for (int k = 0; k < tp.nsub; ++k)
            {
                if (tp.nsub < 2) break;
                int dx = tabX(i) + kTabW / 2 - (tp.nsub * 12 - 4) / 2 + k * 12;
                fill(dx, kTabY + 27, 8, 4, k == tp.sub ? (cur ? tp.accent : 0xff8a93a6u) : 0xff2e3442u);
            }
        }
        fill(kProgX, kTabY, kProgW, kTabH, 0xff11141bu);
        frame(kProgX, kTabY, kProgW, kTabH, 1, 0xff2a303du);
        fill(kSizeX, kTabY, kSizeW, kTabH, 0xff11141bu);
        frame(kSizeX, kTabY, kSizeW, kTabH, 1, 0xff2a303du);
        arrow(kProgX + kProgW - 24, kTabY + kTabH / 2, 6, accent());
        arrow(kSizeX + kSizeW - 20, kTabY + kTabH / 2, 5, 0xff8a93a6u);
    }

    HFONT font(int px, bool bold)
    {
        int key = px * 2 + (bold ? 1 : 0);
        auto it = fonts_.find(key);
        if (it != fonts_.end()) return it->second;
        const wchar_t* face = L"Segoe UI";
        int weight = bold ? FW_BOLD : FW_SEMIBOLD;
        for (int i = 0; i < skin::kNumFonts; ++i)
            if ((skin::kFonts[i].bold != 0) == bold) { face = skin::kFonts[i].face; weight = skin::kFonts[i].weight; }
        HFONT f = Api::get().CreateFontW_(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                          CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
        fonts_[key] = f;
        return f;
    }
    void text(const std::string& s, int x, int y, int w, int h, float size, bool bold, unsigned argb, int just)
    {
        if (s.empty()) return;
        Api& a = Api::get();
        // The skin gives a JUCE font height; the em size is about 0.86 of it (matches build_skin.py's preview).
        int px = std::max(6, (int)std::lround(size * 0.86 * scale_));
        HGDIOBJ old = a.SelectObject_(wdc_, font(px, bold));
        a.SetTextColor_(wdc_, RGB((argb >> 16) & 255, (argb >> 8) & 255, argb & 255));
        RECT r = {(LONG)std::lround(x * scale_), (LONG)std::lround(y * scale_),
                  (LONG)std::lround((x + w) * scale_), (LONG)std::lround((y + h) * scale_)};
        UINT fl = DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_NOCLIP | (just == 1 ? DT_LEFT : just == 2 ? DT_RIGHT : DT_CENTER);
        std::wstring ws = widen(s);
        DrawTextW(wdc_, ws.c_str(), (int)ws.size(), &r, fl);
        a.SelectObject_(wdc_, old);
    }

    void render()
    {
        if (!hwnd_ || !cpx_) return;
        Api& a = Api::get();
        for (int i = 0; i < p_->numParams(); ++i) last_[(size_t)i] = norm(i);
        lastProgram_ = p_->currentProgram();
        compose();
        a.SetStretchBltMode_(wdc_, HALFTONE);
        a.SetBrushOrgEx_(wdc_, 0, 0, nullptr);
        a.StretchBlt_(wdc_, 0, 0, width(), height(), cdc_, 0, 0, kW, kH, SRCCOPY);
        a.SetBkMode_(wdc_, TRANSPARENT);
        if (skin::kNumPages > 0)
        {
            const Page& pg = page();
            for (int k = pg.w0; k < pg.w0 + pg.nw; ++k)
            {
                const Widget& w = skin::kWidgets[k];
                if (w.kind == kText) text(w.text, w.x, w.y, w.w, w.h, w.font, w.bold != 0, w.colour, w.just);
                else if (w.kind == kValue && w.param >= 0)
                    text(valueText(w.param), w.x, w.y, w.w, w.h, w.font, w.bold != 0, w.colour, w.just);
            }
        }
        for (int i = 0; i < skin::kNumTabs; ++i)
        {
            const Page& tp = skin::kPages[tabPage_[i]];
            bool cur = page().group == i;
            text(tp.name, tabX(i), kTabY - (tp.nsub > 1 ? 5 : 0), kTabW, kTabH - 2, 20.0f, true, cur ? 0xfff2f4f8u : 0xff8a93a6u, 0);
        }
        int prog = p_->currentProgram();
        char num[16];
        std::snprintf(num, sizeof(num), "%02d  ", prog + 1);
        text(std::string(num) + programName(prog), kProgX + 16, kTabY, kProgW - 48, kTabH, 20.0f, true, 0xfff2f4f8u, 1);
        char sz[16];
        std::snprintf(sz, sizeof(sz), "%d%%", (int)std::lround(scale_ * 100.0));
        text(sz, kSizeX, kTabY, kSizeW - 20, kTabH, 18.0f, true, 0xff8a93a6u, 0);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    // ---- input
    int controlAt(int x, int y) const
    {
        if (skin::kNumPages == 0) return -1;
        const Page& pg = page();
        for (int c = pg.c0 + pg.nc - 1; c >= pg.c0; --c)
        {
            const Control& k = skin::kControls[c];
            if (x >= k.x && x < k.x + k.w && y >= k.y && y < k.y + k.h) return c;
        }
        return -1;
    }
    void toSkin(LPARAM lp, int& x, int& y) const
    {
        x = (int)std::floor(GET_X_LPARAM(lp) / scale_);
        y = (int)std::floor(GET_Y_LPARAM(lp) / scale_);
    }
    int popup(HMENU m)
    {
        POINT pt; GetCursorPos(&pt);
        int r = (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
        DestroyMenu(m);
        return r;
    }
    void choiceMenu(int c)
    {
        int i = skin::kControls[c].param, n = steps(i);
        HMENU m = CreatePopupMenu();
        const mpc::Param& pr = p_->param(i);
        int cur = (int)std::lround(norm(i) * std::max(1, n));
        for (int k = 0; k <= n; ++k)
        {
            std::string label = k < (int)pr.choices.size() ? pr.choices[(size_t)k] : std::to_string(k);
            for (int q = 0; q < skin::kNumChoices; ++q)
                if (skin::kChoices[q].param == i && k < skin::kChoices[q].count) label = skin::kChoices[q].names[k];
            AppendMenuW(m, MF_STRING | (k == cur ? MF_CHECKED : 0), (UINT_PTR)(k + 1), widen(label).c_str());
        }
        int r = popup(m);
        if (r > 0 && n > 0) editTo(c, (float)(r - 1) / (float)n);
    }
    int tabAt(int x, int y) const
    {
        for (int i = 0; i < skin::kNumTabs; ++i)
            if (x >= tabX(i) && x < tabX(i) + kTabW && y >= kTabY && y < kTabY + kTabH) return i;
        return -1;
    }
    void subPageMenu(int t)
    {
        HMENU m = CreatePopupMenu();
        for (int i = 0; i < skin::kNumPages; ++i)
        {
            const Page& q = skin::kPages[i];
            if (q.group != t) continue;
            wchar_t s[64];
            swprintf(s, 64, L"%s  %d of %d", widen(q.name).c_str(), q.sub + 1, q.nsub);
            AppendMenuW(m, MF_STRING | (i == page_ ? MF_CHECKED : 0), (UINT_PTR)(i + 1), s);
        }
        int r = popup(m);
        if (r > 0) setPage(r - 1);
    }
    void sizeMenu(int c)
    {
        static const int kSizes[] = {50, 60, 70, 80, 90, 100, 110, 125};
        HMENU m = CreatePopupMenu();
        const double mx = maxScale(GetParent(hwnd_));
        if (c >= 0)
        {
            std::wstring nm = widen(p_->param(skin::kControls[c].param).name);
            AppendMenuW(m, MF_STRING, 1, (L"Reset " + nm + L" to default").c_str());
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        }
        for (int s : kSizes)
        {
            wchar_t t[32];
            swprintf(t, 32, L"Size %d%%", s);
            bool fits = s / 100.0 <= mx + 1e-6;
            AppendMenuW(m, MF_STRING | (std::lround(scale_ * 100) == s ? MF_CHECKED : 0) | (fits ? 0 : MF_GRAYED), (UINT_PTR)(100 + s), t);
        }
        wchar_t t[48];
        swprintf(t, 48, L"Fit to screen (%d%%)", (int)std::floor(mx * 100.0));
        AppendMenuW(m, MF_STRING, 300, t);
        int r = popup(m);
        if (r == 1 && c >= 0) editTo(c, defaultNorm(skin::kControls[c].param));
        else if (r > 100 && r < 300) setScale((r - 100) / 100.0);
        else if (r == 300) setScale(std::floor(mx * 100.0) / 100.0);
    }
    void programMenu()
    {
        HMENU m = CreatePopupMenu();
        int cur = p_->currentProgram();
        for (int i = 0; i < p_->numPrograms(); ++i)
        {
            char num[16];
            std::snprintf(num, sizeof(num), "%02d  ", i + 1);
            AppendMenuW(m, MF_STRING | (i == cur ? MF_CHECKED : 0), (UINT_PTR)(i + 1), widen(num + programName(i)).c_str());
        }
        int r = popup(m);
        if (r > 0)
        {
            mpc::detail::dispatcher(e_, effSetProgram, 0, r - 1, nullptr, 0.0f);
            if (p_->host_) p_->host_(e_, audioMasterUpdateDisplay, 0, 0, nullptr, 0.0f);
            render();
        }
    }
    void setPage(int i)
    {
        if (i == page_ || i < 0 || i >= skin::kNumPages) return;
        page_ = i;
        tabPage_[page().group] = i;
        hover_ = -1;
        writeSetting(L"Page", page_);
        render();
    }

    void mouseDown(LPARAM lp, WPARAM wp, bool dbl)
    {
        int x, y; toSkin(lp, x, y);
        if (y >= kBarY)
        {
            int t = tabAt(x, y);
            if (t >= 0)
            {
                const Page& tp = skin::kPages[tabPage_[t]];
                if (page().group == t && tp.nsub > 1)      // same tab again: next sub-page
                {
                    int want = (tp.sub + 1) % tp.nsub;
                    for (int i = 0; i < skin::kNumPages; ++i)
                        if (skin::kPages[i].group == t && skin::kPages[i].sub == want) { setPage(i); break; }
                }
                else setPage(tabPage_[t]);
                return;
            }
            if (x >= kProgX && x < kProgX + kProgW && y >= kTabY && y < kTabY + kTabH) { programMenu(); return; }
            if (x >= kSizeX && x < kSizeX + kSizeW && y >= kTabY && y < kTabY + kTabH) { sizeMenu(-1); return; }
            return;
        }
        int c = controlAt(x, y);
        if (c < 0) return;
        const Control& k = skin::kControls[c];
        if (dbl || (wp & MK_CONTROL)) { editTo(c, defaultNorm(k.param)); return; }
        if (k.kind == kToggle) { editTo(c, norm(k.param) >= 0.5f ? 0.0f : 1.0f); return; }
        if (k.kind == kMenu) { choiceMenu(c); return; }
        // A click on one of the control's segment buttons (a radio group) picks that segment.
        const Page& pg = page();
        for (int i = pg.w0; i < pg.w0 + pg.nw; ++i)
        {
            const Widget& w = skin::kWidgets[i];
            if (w.kind != kButton || w.param != k.param || w.frames < 2) continue;
            if (x >= w.x && x < w.x + w.w && y >= w.y && y < w.y + w.h)
            {
                editTo(c, (float)w.colour / (float)(w.frames - 1));
                return;
            }
        }
        dragging_ = c;
        dragY_ = GET_Y_LPARAM(lp);
        dragStart_ = norm(k.param);
        SetCapture(hwnd_);
        beginEdit(c);
        render();
    }
    void mouseMove(LPARAM lp, WPARAM wp)
    {
        if (!tracking_)
        {
            TRACKMOUSEEVENT t = {sizeof(t), TME_LEAVE, hwnd_, 0};
            tracking_ = TrackMouseEvent(&t) != 0;
        }
        if (dragging_ >= 0)
        {
            // 250 skin pixels of travel for the whole range; Shift for fine control.
            double range = 250.0 * scale_ * ((wp & MK_SHIFT) ? 10.0 : 1.0);
            float v = dragStart_ + (float)((dragY_ - GET_Y_LPARAM(lp)) / range);
            setValue(skin::kControls[dragging_].param, v);
            return;
        }
        int x, y; toSkin(lp, x, y);
        int c = y < kBarY ? controlAt(x, y) : -1;
        if (c != hover_) { hover_ = c; render(); }
    }
    void mouseUp()
    {
        if (dragging_ < 0) return;
        endEdit(dragging_);
        dragging_ = -1;
        ReleaseCapture();
        render();
    }
    void wheel(WPARAM wp)
    {
        if (hover_ < 0 || dragging_ >= 0) return;
        int i = skin::kControls[hover_].param, n = steps(i);
        double notches = GET_WHEEL_DELTA_WPARAM(wp) / (double)WHEEL_DELTA;
        double step = n > 0 ? 1.0 / n : ((GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) ? 0.002 : 0.02);
        editTo(hover_, (float)(norm(i) + notches * step));
    }
    void timer()
    {
        // Picks up automation, host presets and MIDI-learned moves.
        bool changed = p_->currentProgram() != lastProgram_;
        for (int i = 0; i < p_->numParams() && !changed; ++i) changed = std::fabs(norm(i) - last_[(size_t)i]) > 1e-6f;
        if (changed) render();
    }

    static LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_NCCREATE)
        {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return DefWindowProcW(h, msg, wp, lp);
        }
        auto* ed = reinterpret_cast<Editor*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (!ed) return DefWindowProcW(h, msg, wp, lp);
        switch (msg)
        {
            case WM_ERASEBKGND: return 1;
            case WM_PAINT:
            {
                PAINTSTRUCT ps;
                HDC dc = BeginPaint(h, &ps);
                if (ed->wdc_) Api::get().BitBlt_(dc, 0, 0, ed->width(), ed->height(), ed->wdc_, 0, 0, SRCCOPY);
                EndPaint(h, &ps);
                return 0;
            }
            case WM_LBUTTONDOWN: SetFocus(h); ed->mouseDown(lp, wp, false); return 0;
            case WM_LBUTTONDBLCLK: ed->mouseDown(lp, wp, true); return 0;
            case WM_MOUSEMOVE: ed->mouseMove(lp, wp); return 0;
            case WM_LBUTTONUP: ed->mouseUp(); return 0;
            case WM_CAPTURECHANGED: if (ed->dragging_ >= 0 && (HWND)lp != h) ed->mouseUp(); return 0;
            case WM_MOUSELEAVE: ed->tracking_ = false; if (ed->dragging_ < 0 && ed->hover_ >= 0) { ed->hover_ = -1; ed->render(); } return 0;
            case WM_MOUSEWHEEL: ed->wheel(wp); return 0;
            case WM_RBUTTONUP:
            {
                int x, y; ed->toSkin(lp, x, y);
                int t = y >= kBarY ? ed->tabAt(x, y) : -1;
                if (t >= 0 && skin::kPages[ed->tabPage_[t]].nsub > 1) ed->subPageMenu(t);
                else ed->sizeMenu(y < kBarY ? ed->controlAt(x, y) : -1);
                return 0;
            }
            case WM_TIMER: ed->timer(); return 0;
            default: break;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

// ------------------------------------------------------------------------------------------ entry point
namespace detail {

inline std::mutex& editorsLock() { static std::mutex m; return m; }
inline std::map<AEffect*, Editor*>& editors() { static std::map<AEffect*, Editor*> m; return m; }

inline Editor* editorFor(AEffect* e, bool create)
{
    std::lock_guard<std::mutex> lock(editorsLock());
    auto it = editors().find(e);
    if (it != editors().end()) return it->second;
    if (!create || e->object == nullptr) return nullptr;
    Editor* ed = new Editor(e, static_cast<mpc::Plugin*>(e->object));
    editors()[e] = ed;
    return ed;
}

inline VstIntPtr dispatcher(AEffect* e, VstInt32 opcode, VstInt32 index, VstIntPtr value, void* ptr, float opt)
{
    switch (opcode)
    {
        case effEditGetRect:
        {
            if (ptr == nullptr) return 0;
            Editor* ed = editorFor(e, true);
            *static_cast<ERect**>(ptr) = ed ? ed->rect() : nullptr;
            return ed ? 1 : 0;
        }
        case effEditOpen: { Editor* ed = editorFor(e, true); return (ed && ed->open(static_cast<HWND>(ptr))) ? 1 : 0; }
        case effEditClose: { Editor* ed = editorFor(e, false); if (ed) ed->close(); return 1; }
        case effEditIdle: return 0;
        case effClose:
        {
            Editor* ed = nullptr;
            {
                std::lock_guard<std::mutex> lock(editorsLock());
                auto it = editors().find(e);
                if (it != editors().end()) { ed = it->second; editors().erase(it); }
            }
            delete ed;
            break;
        }
        default: break;
    }
    return mpc::detail::dispatcher(e, opcode, index, value, ptr, opt);
}

inline AEffect* create(mpc::Plugin* plugin, audioMasterCallback host)
{
    AEffect* e = mpc::detail::createEffect(plugin, host);
    if (e == nullptr) return nullptr;
    e->dispatcher = &dispatcher;
    if (Api::get().gdiOk) e->flags |= effFlagsHasEditor;   // without GDI the host's own knobs are still there
    return e;
}

} // namespace detail
} // namespace mpcdesk

#define MPC_DESKTOP_PLUGIN_ENTRY(PluginClass)                                                \
    extern "C" MPC_EXPORT AEffect* VSTPluginMain(audioMasterCallback host)                   \
    {                                                                                        \
        if (host != nullptr && host(nullptr, audioMasterVersion, 0, 0, nullptr, 0.0f) == 0)  \
            return nullptr; /* host is VST1 only */                                          \
        return mpcdesk::detail::create(new PluginClass(), host);                             \
    }

#endif // _WIN32
