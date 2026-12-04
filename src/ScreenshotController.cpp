#include "ScreenshotController.h"

#include <ShObjIdl.h>
#include <ShlObj.h>
#include <dwmapi.h>
#include <shellscalingapi.h>
#include <wincodec.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

using namespace screenshot;

constexpr wchar_t kOverlayClassName[] = L"LiquidGlassDockScreenshotOverlay";
constexpr wchar_t kPreviewClassName[] = L"LiquidGlassDockScreenshotPreview";
constexpr wchar_t kEditorClassName[] = L"LiquidGlassDockScreenshotEditor";

constexpr UINT_PTR kPreviewAnimTimerId = 1;
constexpr UINT_PTR kEditorToastTimerId = 2;
constexpr double kPreviewShowAnimMs = 180.0;
constexpr double kPreviewHideAnimMs = 150.0;
constexpr double kPreviewAutoHideMs = 5500.0;
constexpr double kCopiedToastDurationSec = 1.4;

constexpr ColorRgba kAccentBlue{10, 132, 255, 255};
constexpr ColorRgba kSuccessGreen{52, 199, 89, 255};
constexpr ColorRgba kInkWhite{245, 245, 247, 255};
constexpr ColorRgba kInkDark{33, 34, 36, 255};

template <typename T>
class LocalComPtr {
public:
    LocalComPtr() = default;
    ~LocalComPtr() {
        if (m_ptr != nullptr) {
            m_ptr->Release();
        }
    }
    LocalComPtr(const LocalComPtr&) = delete;
    LocalComPtr& operator=(const LocalComPtr&) = delete;
    T** Put() noexcept { return &m_ptr; }
    T* Get() const noexcept { return m_ptr; }
    T* operator->() const noexcept { return m_ptr; }

private:
    T* m_ptr = nullptr;
};

double NowSeconds() noexcept {
    static const double invFreq = []() noexcept {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        return freq.QuadPart > 0 ? 1.0 / static_cast<double>(freq.QuadPart) : 0.0;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) * invFreq;
}

int ScaledInt(float pt, float scale) noexcept {
    return static_cast<int>(std::lround(pt * scale));
}

HFONT CreateUiFont(int pixelHeight, int weight) noexcept {
    LOGFONTW lf{};
    lf.lfHeight = -std::max(8, pixelHeight);
    lf.lfWeight = weight;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lf.lfCharSet = DEFAULT_CHARSET;
    wcscpy_s(lf.lfFaceName, L"Segoe UI");
    return CreateFontIndirectW(&lf);
}

// Draws crisp GDI text directly onto an opaque or premultiplied 32bpp DIB DC,
// preserving valid alpha values for layered windows.
void DrawDibText(HDC dc, uint8_t* bits, int surfaceW, int surfaceH,
    RectI rect, const std::wstring& text, HFONT font, ColorRgba color,
    UINT format, bool premultiplied) noexcept {
    if (dc == nullptr || bits == nullptr || rect.Empty() || text.empty()) {
        return;
    }
    const RectI clipped = ClampRectToBounds(rect, RectI{0, 0, surfaceW, surfaceH});
    if (clipped.Empty()) {
        return;
    }

    if (!premultiplied) {
        HGDIOBJ oldFont = font != nullptr ? SelectObject(dc, font) : nullptr;
        const int oldBk = SetBkMode(dc, TRANSPARENT);
        const COLORREF oldColor = SetTextColor(dc, RGB(color.r, color.g, color.b));
        RECT rc{rect.left, rect.top, rect.right, rect.bottom};
        DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &rc, format);
        SetTextColor(dc, oldColor);
        SetBkMode(dc, oldBk);
        if (oldFont != nullptr) {
            SelectObject(dc, oldFont);
        }
        // GDI DrawText clears alpha bytes to 0; restore opaque alpha.
        for (int y = clipped.top; y < clipped.bottom; ++y) {
            uint8_t* row = bits + static_cast<size_t>(y) * static_cast<size_t>(surfaceW) * 4U;
            for (int x = clipped.left; x < clipped.right; ++x) {
                row[static_cast<size_t>(x) * 4U + 3U] = 255;
            }
        }
        return;
    }

    // For premultiplied layered windows, render white text onto a scratch black
    // DIB and composite its luminance as clean anti-aliased glyph coverage.
    const int rw = clipped.Width();
    const int rh = clipped.Height();
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = rw;
    bmi.bmiHeader.biHeight = -rh;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* rawScratch = nullptr;
    HBITMAP scratchBmp = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &rawScratch, nullptr, 0);
    if (scratchBmp == nullptr || rawScratch == nullptr) {
        if (scratchBmp != nullptr) {
            DeleteObject(scratchBmp);
        }
        return;
    }
    HDC scratchDc = CreateCompatibleDC(dc);
    if (scratchDc == nullptr) {
        DeleteObject(scratchBmp);
        return;
    }
    HGDIOBJ oldBmp = SelectObject(scratchDc, scratchBmp);
    std::memset(rawScratch, 0, static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4U);
    HGDIOBJ oldFont = font != nullptr ? SelectObject(scratchDc, font) : nullptr;
    SetBkMode(scratchDc, TRANSPARENT);
    SetTextColor(scratchDc, RGB(255, 255, 255));
    RECT localRc{
        rect.left - clipped.left,
        rect.top - clipped.top,
        rect.right - clipped.left,
        rect.bottom - clipped.top,
    };
    DrawTextW(scratchDc, text.c_str(), static_cast<int>(text.size()), &localRc, format);
    GdiFlush();

    const auto* src = static_cast<const uint8_t*>(rawScratch);
    const float baseAlpha = static_cast<float>(color.a) / 255.0F;
    for (int y = 0; y < rh; ++y) {
        const uint8_t* sRow = src + static_cast<size_t>(y) * static_cast<size_t>(rw) * 4U;
        uint8_t* dRow = bits + static_cast<size_t>(clipped.top + y) * static_cast<size_t>(surfaceW) * 4U;
        for (int x = 0; x < rw; ++x) {
            const uint8_t* sp = sRow + static_cast<size_t>(x) * 4U;
            const unsigned luma = (static_cast<unsigned>(sp[2]) * 77U +
                static_cast<unsigned>(sp[1]) * 150U + static_cast<unsigned>(sp[0]) * 29U) >> 8U;
            if (luma == 0) {
                continue;
            }
            const float cov = (static_cast<float>(luma) / 255.0F) * baseAlpha;
            BlendPremulPixel(dRow + static_cast<size_t>(clipped.left + x) * 4U,
                color.r, color.g, color.b, cov);
        }
    }

    if (oldFont != nullptr) {
        SelectObject(scratchDc, oldFont);
    }
    SelectObject(scratchDc, oldBmp);
    DeleteDC(scratchDc);
    DeleteObject(scratchBmp);
}

// ---- Crisp vector icon primitives (DPI-independent, no icon font dependency) ----

void DrawIconCrosshair(uint8_t* px, int w, int h, float cx, float cy, float s, ColorRgba col) noexcept {
    const float r = 4.6F * s;
    const float arm = 8.2F * s;
    const float gap = 2.6F * s;
    const float stroke = std::max(1.2F, 1.4F * s);
    StrokeCircleBgra(px, w, h, cx, cy, r, stroke, col);
    DrawCapsuleBgra(px, w, h, {cx - arm, cy}, {cx - gap, cy}, stroke * 0.5F, col);
    DrawCapsuleBgra(px, w, h, {cx + gap, cy}, {cx + arm, cy}, stroke * 0.5F, col);
    DrawCapsuleBgra(px, w, h, {cx, cy - arm}, {cx, cy - gap}, stroke * 0.5F, col);
    DrawCapsuleBgra(px, w, h, {cx, cy + gap}, {cx, cy + arm}, stroke * 0.5F, col);
}

void DrawIconWindow(uint8_t* px, int w, int h, float cx, float cy, float s, ColorRgba col) noexcept {
    const int hw = ScaledInt(8.0F, s);
    const int hh = ScaledInt(6.5F, s);
    const RectI r{static_cast<int>(cx) - hw, static_cast<int>(cy) - hh,
        static_cast<int>(cx) + hw, static_cast<int>(cy) + hh};
    const float stroke = std::max(1.2F, 1.4F * s);
    StrokeRoundedRectBgra(px, w, h, r, 2.5F * s, stroke, col);
    const float barY = static_cast<float>(r.top) + 4.2F * s;
    DrawCapsuleBgra(px, w, h, {static_cast<float>(r.left) + 1.0F, barY},
        {static_cast<float>(r.right) - 1.0F, barY}, stroke * 0.45F, col);
}

void DrawIconFullScreen(uint8_t* px, int w, int h, float cx, float cy, float s, ColorRgba col) noexcept {
    const float hw = 7.5F * s;
    const float hh = 5.5F * s;
    const float arm = 3.5F * s;
    const float t = std::max(0.75F, 0.85F * s);
    // Four crisp corner brackets.
    DrawCapsuleBgra(px, w, h, {cx - hw, cy - hh}, {cx - hw + arm, cy - hh}, t, col);
    DrawCapsuleBgra(px, w, h, {cx - hw, cy - hh}, {cx - hw, cy - hh + arm}, t, col);
    DrawCapsuleBgra(px, w, h, {cx + hw, cy - hh}, {cx + hw - arm, cy - hh}, t, col);
    DrawCapsuleBgra(px, w, h, {cx + hw, cy - hh}, {cx + hw, cy - hh + arm}, t, col);
    DrawCapsuleBgra(px, w, h, {cx - hw, cy + hh}, {cx - hw + arm, cy + hh}, t, col);
    DrawCapsuleBgra(px, w, h, {cx - hw, cy + hh}, {cx - hw, cy + hh - arm}, t, col);
    DrawCapsuleBgra(px, w, h, {cx + hw, cy + hh}, {cx + hw - arm, cy + hh}, t, col);
    DrawCapsuleBgra(px, w, h, {cx + hw, cy + hh}, {cx + hw, cy + hh - arm}, t, col);
}

void DrawIconClose(uint8_t* px, int w, int h, float cx, float cy, float radius, float thickness,
    ColorRgba col, bool premultiplied = false) noexcept {
    DrawCapsuleBgra(px, w, h, {cx - radius, cy - radius}, {cx + radius, cy + radius},
        thickness, col, premultiplied);
    DrawCapsuleBgra(px, w, h, {cx + radius, cy - radius}, {cx - radius, cy + radius},
        thickness, col, premultiplied);
}

void DrawIconPencil(uint8_t* px, int w, int h, float cx, float cy, float s, ColorRgba col,
    bool premultiplied = false) noexcept {
    const float t = std::max(0.85F, 0.9F * s);
    // Diagonal pen body from bottom-left tip to top-right eraser.
    const PointF tip{cx - 6.5F * s, cy + 6.5F * s};
    const PointF shoulderA{cx - 5.2F * s, cy + 2.2F * s};
    const PointF shoulderB{cx - 2.2F * s, cy + 5.2F * s};
    const PointF topA{cx + 2.8F * s, cy - 5.8F * s};
    const PointF topB{cx + 5.8F * s, cy - 2.8F * s};
    DrawCapsuleBgra(px, w, h, tip, shoulderA, t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, tip, shoulderB, t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, shoulderA, topA, t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, shoulderB, topB, t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, topA, topB, t, col, premultiplied);
    // Nib collar line.
    DrawCapsuleBgra(px, w, h, shoulderA, shoulderB, t * 0.8F, col, premultiplied);
}

void DrawIconRedact(uint8_t* px, int w, int h, float cx, float cy, float s, ColorRgba col,
    bool premultiplied = false) noexcept {
    // 3x3 mosaic / censor block icon (immediately recognizable as Redact).
    const int cell = std::max(3, ScaledInt(4.2F, s));
    const int gap = std::max(1, ScaledInt(1.3F, s));
    const int total = cell * 3 + gap * 2;
    const int x0 = static_cast<int>(std::lround(cx)) - total / 2;
    const int y0 = static_cast<int>(std::lround(cy)) - total / 2;
    for (int gy = 0; gy < 3; ++gy) {
        for (int gx = 0; gx < 3; ++gx) {
            const bool strong = ((gx + gy) % 2) == 0;
            ColorRgba c = col;
            if (!strong) {
                c.a = static_cast<uint8_t>(static_cast<unsigned>(col.a) * 110U / 255U);
            }
            const RectI r{
                x0 + gx * (cell + gap),
                y0 + gy * (cell + gap),
                x0 + gx * (cell + gap) + cell,
                y0 + gy * (cell + gap) + cell,
            };
            FillRoundedRectBgra(px, w, h, r, 1.0F * s, c, premultiplied);
        }
    }
}

void DrawIconUndoRedo(uint8_t* px, int w, int h, float cx, float cy, float s, ColorRgba col,
    bool redo, bool premultiplied = false) noexcept {
    const float dir = redo ? 1.0F : -1.0F;
    const float t = std::max(0.85F, 0.9F * s);
    // Arrow head at top-left (undo) or top-right (redo).
    const PointF head{cx + dir * 5.8F * s, cy - 2.6F * s};
    DrawCapsuleBgra(px, w, h, head, {head.x - dir * 3.4F * s, head.y - 3.0F * s}, t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, head, {head.x - dir * 3.4F * s, head.y + 3.0F * s}, t, col, premultiplied);
    // Curved shaft across and down.
    const PointF mid{cx - dir * 2.2F * s, cy - 2.6F * s};
    const PointF arc{cx - dir * 5.6F * s, cy + 0.8F * s};
    const PointF tail{cx - dir * 2.0F * s, cy + 4.8F * s};
    const PointF end{cx + dir * 3.6F * s, cy + 4.8F * s};
    DrawCapsuleBgra(px, w, h, head, mid, t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, mid, arc, t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, arc, tail, t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, tail, end, t, col, premultiplied);
}

void DrawIconCopy(uint8_t* px, int w, int h, float cx, float cy, float s, ColorRgba col,
    bool premultiplied = false) noexcept {
    const float stroke = std::max(1.2F, 1.35F * s);
    const float halfT = stroke * 0.5F;
    const int box = ScaledInt(9.0F, s);
    const int off = ScaledInt(2.8F, s);
    const RectI front{
        static_cast<int>(cx) - box / 2 + off / 2,
        static_cast<int>(cy) - box / 2 + off / 2,
        static_cast<int>(cx) + box / 2 + off / 2,
        static_cast<int>(cy) + box / 2 + off / 2,
    };
    // Open top-left back sheet (transparent interior so Liquid Glass shows cleanly through).
    ColorRgba backCol = col;
    backCol.a = static_cast<uint8_t>(static_cast<unsigned>(col.a) * 185U / 255U);
    const float bx0 = static_cast<float>(front.left - off) + 0.5F;
    const float by0 = static_cast<float>(front.top - off) + 0.5F;
    const float bx1 = static_cast<float>(front.right - off) - 1.0F;
    const float by1 = static_cast<float>(front.bottom - off) - 1.0F;
    DrawCapsuleBgra(px, w, h, {bx0, by0}, {bx1, by0}, halfT, backCol, premultiplied);
    DrawCapsuleBgra(px, w, h, {bx0, by0}, {bx0, by1}, halfT, backCol, premultiplied);
    StrokeRoundedRectBgra(px, w, h, front, 2.0F * s, stroke, col, premultiplied);
}

void DrawIconSave(uint8_t* px, int w, int h, float cx, float cy, float s, ColorRgba col,
    bool premultiplied = false) noexcept {
    const float t = std::max(0.85F, 0.9F * s);
    // Down arrow into tray.
    DrawCapsuleBgra(px, w, h, {cx, cy - 6.0F * s}, {cx, cy + 2.2F * s}, t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, {cx - 3.4F * s, cy - 1.0F * s}, {cx, cy + 2.4F * s}, t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, {cx + 3.4F * s, cy - 1.0F * s}, {cx, cy + 2.4F * s}, t, col, premultiplied);
    // Tray bottom + side lips.
    const float trayY = cy + 5.8F * s;
    const float trayW = 6.2F * s;
    DrawCapsuleBgra(px, w, h, {cx - trayW, trayY - 2.6F * s}, {cx - trayW, trayY}, t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, {cx - trayW, trayY}, {cx + trayW, trayY}, t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, {cx + trayW, trayY}, {cx + trayW, trayY - 2.6F * s}, t, col, premultiplied);
}

void DrawIconCheck(uint8_t* px, int w, int h, float cx, float cy, float s, ColorRgba col,
    bool premultiplied = false) noexcept {
    const float t = std::max(0.85F, 0.95F * s);
    DrawCapsuleBgra(px, w, h, {cx - 3.6F * s, cy + 0.2F * s}, {cx - 1.0F * s, cy + 3.0F * s},
        t, col, premultiplied);
    DrawCapsuleBgra(px, w, h, {cx - 1.0F * s, cy + 3.0F * s}, {cx + 4.0F * s, cy - 2.8F * s},
        t, col, premultiplied);
}

// Encodes opaque BGRA pixels into PNG bytes using WIC.
bool EncodeBgraToPngBytes(const std::vector<uint8_t>& bgra, int width, int height,
    std::vector<uint8_t>& pngOut) {
    if (width <= 0 || height <= 0 ||
        bgra.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 4U) {
        return false;
    }
    LocalComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(factory.Put())))) {
        return false;
    }
    LocalComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, stream.Put()))) {
        return false;
    }
    LocalComPtr<IWICBitmapEncoder> encoder;
    LocalComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.Put())) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(frame.Put(), nullptr)) ||
        FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height)))) {
        return false;
    }
    WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&pixelFormat)) ||
        pixelFormat != GUID_WICPixelFormat32bppBGRA) {
        return false;
    }
    const UINT stride = static_cast<UINT>(width) * 4U;
    const UINT totalBytes = stride * static_cast<UINT>(height);
    if (FAILED(frame->WritePixels(static_cast<UINT>(height), stride, totalBytes,
            const_cast<BYTE*>(bgra.data()))) ||
        FAILED(frame->Commit()) ||
        FAILED(encoder->Commit())) {
        return false;
    }
    ULARGE_INTEGER endPos{};
    const LARGE_INTEGER zero{};
    if (FAILED(stream->Seek(zero, STREAM_SEEK_CUR, &endPos)) || endPos.QuadPart == 0 ||
        FAILED(stream->Seek(zero, STREAM_SEEK_SET, nullptr))) {
        return false;
    }
    pngOut.resize(static_cast<size_t>(endPos.QuadPart));
    ULONG bytesRead = 0;
    return SUCCEEDED(stream->Read(pngOut.data(), static_cast<ULONG>(pngOut.size()), &bytesRead)) &&
        bytesRead == pngOut.size();
}

// Builds a 24bpp bottom-up CF_DIB HGLOBAL (universally compatible across Win32 apps).
HGLOBAL BuildDib24Global(const std::vector<uint8_t>& bgra, int width, int height) noexcept {
    if (width <= 0 || height <= 0 ||
        bgra.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 4U) {
        return nullptr;
    }
    const size_t dstStride = (static_cast<size_t>(width) * 3U + 3U) & ~size_t{3U};
    const size_t pixelBytes = dstStride * static_cast<size_t>(height);
    const size_t totalBytes = sizeof(BITMAPINFOHEADER) + pixelBytes;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, totalBytes);
    if (mem == nullptr) {
        return nullptr;
    }
    auto* dst = static_cast<uint8_t*>(GlobalLock(mem));
    if (dst == nullptr) {
        GlobalFree(mem);
        return nullptr;
    }
    BITMAPINFOHEADER header{};
    header.biSize = sizeof(BITMAPINFOHEADER);
    header.biWidth = width;
    header.biHeight = height;  // positive = bottom-up DIB
    header.biPlanes = 1;
    header.biBitCount = 24;
    header.biCompression = BI_RGB;
    header.biSizeImage = static_cast<DWORD>(pixelBytes);
    std::memcpy(dst, &header, sizeof(header));

    uint8_t* dstPixels = dst + sizeof(header);
    std::memset(dstPixels, 0, pixelBytes);
    for (int y = 0; y < height; ++y) {
        const uint8_t* srcRow = bgra.data() +
            static_cast<size_t>(height - 1 - y) * static_cast<size_t>(width) * 4U;
        uint8_t* dstRow = dstPixels + static_cast<size_t>(y) * dstStride;
        for (int x = 0; x < width; ++x) {
            const size_t sx = static_cast<size_t>(x) * 4U;
            const size_t dx = static_cast<size_t>(x) * 3U;
            dstRow[dx + 0U] = srcRow[sx + 0U];
            dstRow[dx + 1U] = srcRow[sx + 1U];
            dstRow[dx + 2U] = srcRow[sx + 2U];
        }
    }
    GlobalUnlock(mem);
    return mem;
}

std::wstring DefaultScreenshotFileName() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[64]{};
    swprintf_s(buf, L"Screenshot %04u-%02u-%02u %02u-%02u-%02u.png",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

std::wstring DefaultScreenshotsDirectory() {
    PWSTR picturesPath = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Pictures, KF_FLAG_CREATE, nullptr, &picturesPath)) ||
        picturesPath == nullptr) {
        return {};
    }
    std::wstring dir(picturesPath);
    CoTaskMemFree(picturesPath);
    if (!dir.empty() && dir.back() != L'\\') {
        dir.push_back(L'\\');
    }
    dir += L"Screenshots";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

}  // namespace

HFONT ScreenshotController::CachedFont::Get(int px, int w) noexcept {
    const int clamped = std::max(8, px);
    if (handle != nullptr && pixelHeight == clamped && weight == w) {
        return handle;
    }
    Release();
    handle = CreateUiFont(clamped, w);
    if (handle != nullptr) {
        pixelHeight = clamped;
        weight = w;
    }
    return handle;
}

void ScreenshotController::CachedFont::Release() noexcept {
    if (handle != nullptr) {
        DeleteObject(handle);
        handle = nullptr;
    }
    pixelHeight = 0;
    weight = 0;
}

ScreenshotController::~ScreenshotController() {
    Shutdown();
}

void ScreenshotController::Shutdown() noexcept {
    CloseOverlay();
    ClosePreview();
    CloseEditor();
    m_uiFont.Release();
    m_capturedPixels.clear();
    m_capturedW = 0;
    m_capturedH = 0;
    m_capturedMonitor = nullptr;
}

void ScreenshotController::Toggle(HWND ownerWindow) {
    m_ownerWindow = ownerWindow;
    if (m_instance == nullptr) {
        m_instance = GetModuleHandleW(nullptr);
    }
    if (IsSelectionActive()) {
        CloseOverlay();
        return;
    }
    // Dismiss any lingering preview or editor before capturing the desktop so
    // the new screenshot is completely clean.
    ClosePreview();
    CloseEditor();
    OpenOverlay();
}

bool ScreenshotController::EnsureDibSurface(DibSurface& surface, int width, int height) noexcept {
    if (width <= 0 || height <= 0) {
        return false;
    }
    if (surface.dc != nullptr && surface.bitmap != nullptr && surface.bits != nullptr &&
        surface.width == width && surface.height == height) {
        return true;
    }
    ReleaseDibSurface(surface);
    HDC screen = GetDC(nullptr);
    if (screen == nullptr) {
        return false;
    }
    HDC mem = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    if (mem == nullptr) {
        return false;
    }
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;  // top-down BGRA
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* rawBits = nullptr;
    HBITMAP bmp = CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, &rawBits, nullptr, 0);
    if (bmp == nullptr || rawBits == nullptr) {
        if (bmp != nullptr) {
            DeleteObject(bmp);
        }
        DeleteDC(mem);
        return false;
    }
    surface.dc = mem;
    surface.bitmap = bmp;
    surface.previous = SelectObject(mem, bmp);
    surface.bits = static_cast<uint8_t*>(rawBits);
    surface.width = width;
    surface.height = height;
    return true;
}

void ScreenshotController::ReleaseDibSurface(DibSurface& surface) noexcept {
    if (surface.dc != nullptr) {
        if (surface.previous != nullptr) {
            SelectObject(surface.dc, surface.previous);
        }
        if (surface.bitmap != nullptr) {
            DeleteObject(surface.bitmap);
        }
        DeleteDC(surface.dc);
    }
    surface = {};
}

float ScreenshotController::ScaleForMonitor(HMONITOR monitor) noexcept {
    UINT dpiX = 96;
    UINT dpiY = 96;
    if (monitor != nullptr && SUCCEEDED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) &&
        dpiX >= 72 && dpiX <= 480) {
        return static_cast<float>(dpiX) / 96.0F;
    }
    return 1.0F;
}

RectI ScreenshotController::MonitorRectForPoint(POINT pt, bool workArea, float* outScale) noexcept {
    HMONITOR monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (outScale != nullptr) {
        *outScale = ScaleForMonitor(monitor);
    }
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor != nullptr && GetMonitorInfoW(monitor, &info) != FALSE) {
        const RECT& r = workArea ? info.rcWork : info.rcMonitor;
        return RectI{r.left, r.top, r.right, r.bottom};
    }
    return RectI{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
}

// ---- Screen capture & export -----------------------------------------------

bool ScreenshotController::CaptureVirtualDesktop() {
    m_virtualLeft = GetSystemMetrics(SM_XVIRTUALSCREEN);
    m_virtualTop = GetSystemMetrics(SM_YVIRTUALSCREEN);
    m_virtualW = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    m_virtualH = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (m_virtualW <= 0 || m_virtualH <= 0) {
        return false;
    }

    // Capture directly into m_overlaySurface (avoids an extra full-screen DIB
    // allocation and an extra 33 MB copy on 4K displays).
    if (!EnsureDibSurface(m_overlaySurface, m_virtualW, m_virtualH)) {
        return false;
    }
    HDC screen = GetDC(nullptr);
    if (screen == nullptr) {
        return false;
    }
    const BOOL ok = BitBlt(m_overlaySurface.dc, 0, 0, m_virtualW, m_virtualH, screen,
        m_virtualLeft, m_virtualTop, SRCCOPY);
    ReleaseDC(nullptr, screen);
    if (ok == FALSE) {
        return false;
    }
    GdiFlush();

    const size_t pixelCount = static_cast<size_t>(m_virtualW) * static_cast<size_t>(m_virtualH);
    const size_t byteCount = pixelCount * 4U;
    m_overlayFrozen.resize(byteCount);
    // Copy while normalizing unstable BitBlt alpha bytes to 255 in one pass.
    for (size_t i = 0; i < pixelCount; ++i) {
        uint32_t px = 0;
        std::memcpy(&px, m_overlaySurface.bits + i * 4U, sizeof(px));
        px |= 0xFF000000U;
        std::memcpy(m_overlayFrozen.data() + i * 4U, &px, sizeof(px));
    }
    m_overlayDimmed.resize(byteCount);
    DimBgra(m_overlayFrozen.data(), m_overlayDimmed.data(), pixelCount, 0.54F);
    return true;
}

void ScreenshotController::EnumerateCaptureWindows() {
    m_captureWindows.clear();
    struct Context {
        ScreenshotController* self;
        DWORD selfPid;
        RectI virtualBounds;
    };
    Context ctx{this, GetCurrentProcessId(), RectI{0, 0, m_virtualW, m_virtualH}};

    EnumWindows(
        [](HWND hwnd, LPARAM lParam) -> BOOL {
            auto* c = reinterpret_cast<Context*>(lParam);
            if (IsWindowVisible(hwnd) == FALSE || IsIconic(hwnd) != FALSE) {
                return TRUE;
            }
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == c->selfPid) {
                return TRUE;
            }
            DWORD cloaked = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
                cloaked != 0) {
                return TRUE;
            }
            const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if ((exStyle & WS_EX_TOOLWINDOW) != 0) {
                return TRUE;
            }
            RECT raw{};
            if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &raw, sizeof(raw)))) {
                if (GetWindowRect(hwnd, &raw) == FALSE) {
                    return TRUE;
                }
            }
            const RectI local{
                raw.left - c->self->m_virtualLeft,
                raw.top - c->self->m_virtualTop,
                raw.right - c->self->m_virtualLeft,
                raw.bottom - c->self->m_virtualTop,
            };
            const RectI clamped = ClampRectToBounds(local, c->virtualBounds);
            if (clamped.Width() < 32 || clamped.Height() < 32) {
                return TRUE;
            }
            wchar_t titleBuf[128]{};
            GetWindowTextW(hwnd, titleBuf, 128);
            if (titleBuf[0] == L'\0') {
                return TRUE;
            }
            c->self->m_captureWindows.push_back(CaptureWindowInfo{hwnd, clamped, titleBuf});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
}

const ScreenshotController::CaptureWindowInfo* ScreenshotController::FindWindowAtVirtualPoint(
    int vx, int vy) const noexcept {
    for (const auto& win : m_captureWindows) {
        if (win.rect.Contains(vx, vy)) {
            return &win;
        }
    }
    return nullptr;
}

bool ScreenshotController::CopyBgraToClipboard(
    HWND owner, const std::vector<uint8_t>& bgra, int width, int height) {
    if (width <= 0 || height <= 0 || bgra.empty()) {
        return false;
    }

    std::vector<uint8_t> pngBytes;
    const bool havePng = EncodeBgraToPngBytes(bgra, width, height, pngBytes);
    HGLOBAL dibMem = BuildDib24Global(bgra, width, height);
    HGLOBAL pngMem = nullptr;
    if (havePng && !pngBytes.empty()) {
        pngMem = GlobalAlloc(GMEM_MOVEABLE, pngBytes.size());
        if (pngMem != nullptr) {
            if (void* dst = GlobalLock(pngMem)) {
                std::memcpy(dst, pngBytes.data(), pngBytes.size());
                GlobalUnlock(pngMem);
            } else {
                GlobalFree(pngMem);
                pngMem = nullptr;
            }
        }
    }
    if (dibMem == nullptr && pngMem == nullptr) {
        return false;
    }

    bool opened = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (OpenClipboard(owner) != FALSE) {
            opened = true;
            break;
        }
        Sleep(10);
    }
    if (!opened) {
        if (dibMem != nullptr) {
            GlobalFree(dibMem);
        }
        if (pngMem != nullptr) {
            GlobalFree(pngMem);
        }
        return false;
    }
    EmptyClipboard();
    bool copied = false;
    if (pngMem != nullptr) {
        const UINT pngFormat = RegisterClipboardFormatW(L"PNG");
        if (pngFormat != 0 && SetClipboardData(pngFormat, pngMem) != nullptr) {
            copied = true;
            pngMem = nullptr;  // clipboard now owns it
        } else {
            GlobalFree(pngMem);
        }
    }
    if (dibMem != nullptr) {
        if (SetClipboardData(CF_DIB, dibMem) != nullptr) {
            copied = true;
            dibMem = nullptr;
        } else {
            GlobalFree(dibMem);
        }
    }
    CloseClipboard();
    return copied;
}

bool ScreenshotController::SaveBgraWithDialog(
    HWND owner, const std::vector<uint8_t>& bgra, int width, int height) {
    std::vector<uint8_t> pngBytes;
    if (!EncodeBgraToPngBytes(bgra, width, height, pngBytes) || pngBytes.empty()) {
        return false;
    }

    LocalComPtr<IFileSaveDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(dialog.Put())))) {
        return false;
    }
    const COMDLG_FILTERSPEC filters[] = {
        {L"PNG image (*.png)", L"*.png"},
    };
    dialog->SetFileTypes(1, filters);
    dialog->SetDefaultExtension(L"png");
    dialog->SetTitle(L"Save Screenshot");
    const std::wstring defaultName = DefaultScreenshotFileName();
    dialog->SetFileName(defaultName.c_str());

    const std::wstring defaultDir = DefaultScreenshotsDirectory();
    if (!defaultDir.empty()) {
        LocalComPtr<IShellItem> folderItem;
        if (SUCCEEDED(SHCreateItemFromParsingName(defaultDir.c_str(), nullptr,
                IID_PPV_ARGS(folderItem.Put())))) {
            dialog->SetDefaultFolder(folderItem.Get());
        }
    }

    if (FAILED(dialog->Show(owner))) {
        return false;
    }
    LocalComPtr<IShellItem> resultItem;
    PWSTR savePath = nullptr;
    if (FAILED(dialog->GetResult(resultItem.Put())) ||
        FAILED(resultItem->GetDisplayName(SIGDN_FILESYSPATH, &savePath)) ||
        savePath == nullptr) {
        return false;
    }
    const std::wstring path(savePath);
    CoTaskMemFree(savePath);

    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(file, pngBytes.data(), static_cast<DWORD>(pngBytes.size()),
        &written, nullptr);
    CloseHandle(file);
    return ok != FALSE && written == pngBytes.size();
}

// ---- Selection overlay -----------------------------------------------------

void ScreenshotController::OpenOverlay() {
    if (!CaptureVirtualDesktop()) {
        return;
    }
    EnumerateCaptureWindows();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &ScreenshotController::OverlayWndProc;
    wc.hInstance = m_instance;
    wc.lpszClassName = kOverlayClassName;
    wc.hCursor = nullptr;
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        CloseOverlay();
        return;
    }

    m_captureMode = CaptureMode::Area;
    m_overlayScrimKind = OverlayScrimKind::None;
    m_overlayPrevSelection = {};
    m_overlayPrevWindowRect = {};
    m_overlayPrevCrosshairRect = {};
    m_overlayPrevBadgeRect = {};
    m_overlayPrevToolbarRect = {};
    m_dragging = false;
    m_selectionRect = {};
    m_hoveredToolbarBtn = OverlayButton::None;
    m_hoveredWindowIndex = -1;
    m_activeMonitorLocal = {0, 0, m_virtualW, m_virtualH};
    m_overlayScale = 1.0F;

    POINT cursor{};
    m_hasCursor = GetCursorPos(&cursor) != FALSE;
    if (m_hasCursor) {
        m_cursorLocal = {cursor.x - m_virtualLeft, cursor.y - m_virtualTop};
        UpdateOverlayToolbarGeometry(cursor);
    }

    m_overlayWindow = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kOverlayClassName,
        L"Hoverdock Screenshot",
        WS_POPUP,
        m_virtualLeft, m_virtualTop, m_virtualW, m_virtualH,
        nullptr, nullptr, m_instance, this);
    if (m_overlayWindow == nullptr) {
        CloseOverlay();
        return;
    }

    PaintOverlay();
    SetWindowPos(m_overlayWindow, HWND_TOPMOST, m_virtualLeft, m_virtualTop,
        m_virtualW, m_virtualH, SWP_SHOWWINDOW);
    SetForegroundWindow(m_overlayWindow);
    SetFocus(m_overlayWindow);
}

void ScreenshotController::CloseOverlay() noexcept {
    if (m_overlayWindow != nullptr) {
        if (GetCapture() == m_overlayWindow) {
            ReleaseCapture();
        }
        DestroyWindow(m_overlayWindow);
        m_overlayWindow = nullptr;
    }
    ReleaseDibSurface(m_overlaySurface);
    std::vector<uint8_t>().swap(m_overlayFrozen);
    std::vector<uint8_t>().swap(m_overlayDimmed);
    m_captureWindows.clear();
    m_overlayScrimKind = OverlayScrimKind::None;
    m_overlayPrevSelection = {};
    m_overlayPrevWindowRect = {};
    m_overlayPrevCrosshairRect = {};
    m_overlayPrevBadgeRect = {};
    m_overlayPrevToolbarRect = {};
    m_dragging = false;
    m_selectionRect = {};
    m_hoveredToolbarBtn = OverlayButton::None;
    m_hoveredWindowIndex = -1;
}

void ScreenshotController::UpdateOverlayToolbarGeometry(POINT cursorScreen) noexcept {
    float scale = 1.0F;
    const RectI monScreen = MonitorRectForPoint(cursorScreen, false, &scale);
    m_overlayScale = scale;
    m_activeMonitorLocal = RectI{
        monScreen.left - m_virtualLeft,
        monScreen.top - m_virtualTop,
        monScreen.right - m_virtualLeft,
        monScreen.bottom - m_virtualTop,
    };

    const int padX = ScaledInt(8.0F, scale);
    const int btnW = ScaledInt(42.0F, scale);
    const int btnH = ScaledInt(34.0F, scale);
    const int gap = ScaledInt(4.0F, scale);
    const int dividerW = ScaledInt(11.0F, scale);
    const int barH = ScaledInt(46.0F, scale);
    const int barW = padX * 2 + btnW * 4 + gap * 2 + dividerW;
    const int bottomMargin = ScaledInt(34.0F, scale);

    m_toolbarRect = ComputeOverlayToolbarRect(m_activeMonitorLocal, {barW, barH}, bottomMargin);
    const int top = m_toolbarRect.top + (barH - btnH) / 2;
    int x = m_toolbarRect.left + padX;
    m_toolbarBtnRects[0] = {x, top, x + btnW, top + btnH};
    x += btnW + gap;
    m_toolbarBtnRects[1] = {x, top, x + btnW, top + btnH};
    x += btnW + gap;
    m_toolbarBtnRects[2] = {x, top, x + btnW, top + btnH};
    x += btnW + dividerW;
    m_toolbarBtnRects[3] = {x, top, x + btnW, top + btnH};
}

ScreenshotController::OverlayButton ScreenshotController::HitTestOverlayToolbar(
    int vx, int vy) const noexcept {
    if (m_dragging || !m_toolbarRect.Contains(vx, vy)) {
        return OverlayButton::None;
    }
    if (m_toolbarBtnRects[0].Contains(vx, vy)) {
        return OverlayButton::Area;
    }
    if (m_toolbarBtnRects[1].Contains(vx, vy)) {
        return OverlayButton::Window;
    }
    if (m_toolbarBtnRects[2].Contains(vx, vy)) {
        return OverlayButton::FullScreen;
    }
    if (m_toolbarBtnRects[3].Contains(vx, vy)) {
        return OverlayButton::Close;
    }
    return OverlayButton::None;
}

void ScreenshotController::CommitCaptureRect(RectI virtualLocalRect) {
    const RectI clamped = ClampRectToBounds(virtualLocalRect, RectI{0, 0, m_virtualW, m_virtualH});
    if (!IsMeaningfulSelection(clamped) || m_overlayFrozen.empty()) {
        CloseOverlay();
        return;
    }
    const POINT centerScreen{
        m_virtualLeft + (clamped.left + clamped.right) / 2,
        m_virtualTop + (clamped.top + clamped.bottom) / 2,
    };
    HMONITOR targetMonitor = MonitorFromPoint(centerScreen, MONITOR_DEFAULTTONEAREST);

    std::vector<uint8_t> cropped = CropBgra(m_overlayFrozen.data(), m_virtualW, m_virtualH, clamped);
    const int w = clamped.Width();
    const int h = clamped.Height();

    CloseOverlay();

    if (cropped.empty()) {
        return;
    }
    m_capturedPixels = std::move(cropped);
    m_capturedW = w;
    m_capturedH = h;
    m_capturedMonitor = targetMonitor;

    // Automatically copy to clipboard immediately upon capture.
    static_cast<void>(CopyBgraToClipboard(m_ownerWindow, m_capturedPixels, m_capturedW, m_capturedH));

    // Show macOS-style floating preview in the bottom-right corner.
    OpenPreview(targetMonitor);
}

void ScreenshotController::PaintOverlay() {
    if (m_overlayWindow == nullptr || m_overlayFrozen.empty() ||
        !EnsureDibSurface(m_overlaySurface, m_virtualW, m_virtualH)) {
        return;
    }
    uint8_t* dst = m_overlaySurface.bits;
    const RectI fullBounds{0, 0, m_virtualW, m_virtualH};
    const size_t totalPixels = static_cast<size_t>(m_virtualW) * static_cast<size_t>(m_virtualH);

    const bool hasSelection = m_dragging && !m_selectionRect.Empty();
    const CaptureWindowInfo* hoveredWin = (!m_dragging && m_captureMode == CaptureMode::Window &&
        m_hoveredWindowIndex >= 0 && static_cast<size_t>(m_hoveredWindowIndex) < m_captureWindows.size())
        ? &m_captureWindows[static_cast<size_t>(m_hoveredWindowIndex)]
        : nullptr;
    const OverlayScrimKind desiredScrim = (hasSelection || hoveredWin != nullptr)
        ? OverlayScrimKind::Full
        : OverlayScrimKind::Aim;
    const bool fullRepaint = desiredScrim != m_overlayScrimKind;
    RectI dirtyRect = fullRepaint ? fullBounds : RectI{};

    auto copyRectFrom = [&](const std::vector<uint8_t>& srcBuf, RectI r) noexcept {
        const RectI c = ClampRectToBounds(r, fullBounds);
        if (c.Empty()) {
            return;
        }
        const size_t rowBytes = static_cast<size_t>(c.Width()) * 4U;
        for (int y = c.top; y < c.bottom; ++y) {
            const size_t off = (static_cast<size_t>(y) * static_cast<size_t>(m_virtualW) +
                static_cast<size_t>(c.left)) * 4U;
            std::memcpy(dst + off, srcBuf.data() + off, rowBytes);
        }
    };

    auto restoreScrimRect = [&](RectI r) noexcept {
        const RectI c = ClampRectToBounds(r, fullBounds);
        if (c.Empty()) {
            return;
        }
        if (desiredScrim == OverlayScrimKind::Full) {
            copyRectFrom(m_overlayDimmed, c);
        } else {
            DimBgraRect(m_overlayFrozen.data(), dst, m_virtualW, m_virtualH, c, 0.86F);
        }
        dirtyRect = UnionRectI(dirtyRect, c);
    };

    // 1. Update background scrim (full copy only on open or scrim mode switch;
    //    otherwise restore only the dirty regions from the previous frame).
    if (fullRepaint) {
        if (desiredScrim == OverlayScrimKind::Full) {
            std::memcpy(dst, m_overlayDimmed.data(), totalPixels * 4U);
        } else {
            DimBgra(m_overlayFrozen.data(), dst, totalPixels, 0.86F);
        }
        m_overlayScrimKind = desiredScrim;
    } else {
        restoreScrimRect(m_overlayPrevCrosshairRect);
        restoreScrimRect(m_overlayPrevBadgeRect);
        if (!m_overlayPrevToolbarRect.Empty() && (m_dragging || m_overlayPrevToolbarRect.left != m_toolbarRect.left ||
                m_overlayPrevToolbarRect.top != m_toolbarRect.top)) {
            restoreScrimRect(m_overlayPrevToolbarRect);
        }
        if (!m_overlayPrevWindowRect.Empty() &&
            (hoveredWin == nullptr ||
                hoveredWin->rect.left != m_overlayPrevWindowRect.left ||
                hoveredWin->rect.top != m_overlayPrevWindowRect.top ||
                hoveredWin->rect.right != m_overlayPrevWindowRect.right ||
                hoveredWin->rect.bottom != m_overlayPrevWindowRect.bottom)) {
            restoreScrimRect(ExpandRectI(m_overlayPrevWindowRect, 4));
        }
        if (!m_overlayPrevSelection.Empty()) {
            const RectI prevOuter = ExpandRectI(m_overlayPrevSelection, 2);
            if (!hasSelection) {
                restoreScrimRect(prevOuter);
            } else {
                // Keep the unchanged interior of prev ∩ cur untouched; only
                // restore the symmetric-difference strips + 2px border rings.
                const RectI cur = m_selectionRect;
                const RectI keep{
                    std::max(m_overlayPrevSelection.left, cur.left) + 2,
                    std::max(m_overlayPrevSelection.top, cur.top) + 2,
                    std::min(m_overlayPrevSelection.right, cur.right) - 2,
                    std::min(m_overlayPrevSelection.bottom, cur.bottom) - 2,
                };
                if (keep.Empty()) {
                    restoreScrimRect(prevOuter);
                } else {
                    const RectI both = UnionRectI(prevOuter, ExpandRectI(cur, 2));
                    restoreScrimRect({both.left, both.top, both.right, keep.top});
                    restoreScrimRect({both.left, keep.bottom, both.right, both.bottom});
                    restoreScrimRect({both.left, keep.top, keep.left, keep.bottom});
                    restoreScrimRect({keep.right, keep.top, both.right, keep.bottom});
                }
            }
        }
    }

    // 2. Illuminate selected area or hovered window at 100% crisp brightness.
    if (hasSelection) {
        const RectI cur = ClampRectToBounds(m_selectionRect, fullBounds);
        if (fullRepaint || m_overlayPrevSelection.Empty()) {
            copyRectFrom(m_overlayFrozen, cur);
        } else {
            const RectI keep{
                std::max(m_overlayPrevSelection.left, cur.left) + 2,
                std::max(m_overlayPrevSelection.top, cur.top) + 2,
                std::min(m_overlayPrevSelection.right, cur.right) - 2,
                std::min(m_overlayPrevSelection.bottom, cur.bottom) - 2,
            };
            if (keep.Empty()) {
                copyRectFrom(m_overlayFrozen, cur);
            } else {
                copyRectFrom(m_overlayFrozen, {cur.left, cur.top, cur.right, keep.top});
                copyRectFrom(m_overlayFrozen, {cur.left, keep.bottom, cur.right, cur.bottom});
                copyRectFrom(m_overlayFrozen, {cur.left, keep.top, keep.left, keep.bottom});
                copyRectFrom(m_overlayFrozen, {keep.right, keep.top, cur.right, keep.bottom});
                // Re-brighten any area of `keep` that previous crosshair/badge overlapped.
                const RectI prevHud = UnionRectI(m_overlayPrevCrosshairRect, m_overlayPrevBadgeRect);
                if (!prevHud.Empty()) {
                    const RectI hudInKeep{
                        std::max(prevHud.left, cur.left),
                        std::max(prevHud.top, cur.top),
                        std::min(prevHud.right, cur.right),
                        std::min(prevHud.bottom, cur.bottom),
                    };
                    copyRectFrom(m_overlayFrozen, hudInKeep);
                }
            }
        }
        const RectI outer{m_selectionRect.left - 1, m_selectionRect.top - 1,
            m_selectionRect.right + 1, m_selectionRect.bottom + 1};
        StrokeRoundedRectBgra(dst, m_virtualW, m_virtualH, outer, 0.0F, 1.0F, {0, 0, 0, 140});
        StrokeRoundedRectBgra(dst, m_virtualW, m_virtualH, m_selectionRect, 0.0F, 1.0F,
            {255, 255, 255, 235});
        dirtyRect = UnionRectI(dirtyRect, ExpandRectI(m_selectionRect, 2));
        m_overlayPrevSelection = m_selectionRect;
    } else {
        m_overlayPrevSelection = {};
    }

    if (!hasSelection && hoveredWin != nullptr) {
        const bool sameWin = !fullRepaint &&
            hoveredWin->rect.left == m_overlayPrevWindowRect.left &&
            hoveredWin->rect.top == m_overlayPrevWindowRect.top &&
            hoveredWin->rect.right == m_overlayPrevWindowRect.right &&
            hoveredWin->rect.bottom == m_overlayPrevWindowRect.bottom;
        if (!sameWin) {
            copyRectFrom(m_overlayFrozen, hoveredWin->rect);
            FillRoundedRectBgra(dst, m_virtualW, m_virtualH, hoveredWin->rect, 0.0F, {10, 132, 255, 48});
            StrokeRoundedRectBgra(dst, m_virtualW, m_virtualH, hoveredWin->rect, 0.0F,
                std::max(2.0F, 2.0F * m_overlayScale), kAccentBlue);
            dirtyRect = UnionRectI(dirtyRect, ExpandRectI(hoveredWin->rect, 4));
        }
        m_overlayPrevWindowRect = hoveredWin->rect;
    } else {
        m_overlayPrevWindowRect = {};
    }

    // 3. macOS floating Liquid Glass capture toolbar (hidden while dragging).
    const float s = m_overlayScale;
    if (!m_dragging && !m_toolbarRect.Empty()) {
        const float barRadius = 15.0F * s;
        const RectI shadowRect{
            m_toolbarRect.left - ScaledInt(2.0F, s),
            m_toolbarRect.top + ScaledInt(3.0F, s),
            m_toolbarRect.right + ScaledInt(2.0F, s),
            m_toolbarRect.bottom + ScaledInt(6.0F, s),
        };
        const RectI toolbarBounds = UnionRectI(m_toolbarRect, shadowRect);
        if (!fullRepaint) {
            restoreScrimRect(toolbarBounds);
        }
        FillRoundedRectBgra(dst, m_virtualW, m_virtualH, shadowRect, barRadius + 2.0F * s, {0, 0, 0, 95});
        PaintFrostedGlassPillOnDesktop(dst, m_overlayFrozen.data(), m_virtualW, m_virtualH,
            m_toolbarRect, barRadius, s);

        const OverlayButton ids[4] = {
            OverlayButton::Area, OverlayButton::Window, OverlayButton::FullScreen, OverlayButton::Close};
        for (int i = 0; i < 4; ++i) {
            const RectI& br = m_toolbarBtnRects[i];
            const bool active = (i == 0 && m_captureMode == CaptureMode::Area) ||
                (i == 1 && m_captureMode == CaptureMode::Window);
            const bool hovered = m_hoveredToolbarBtn == ids[i];
            if (active) {
                FillRoundedRectBgra(dst, m_virtualW, m_virtualH, br, 10.0F * s,
                    {255, 255, 255, 44});
                StrokeRoundedRectBgra(dst, m_virtualW, m_virtualH, br, 10.0F * s, 1.0F,
                    {255, 255, 255, 72});
            } else if (hovered) {
                FillRoundedRectBgra(dst, m_virtualW, m_virtualH, br, 10.0F * s,
                    {255, 255, 255, 24});
            }
            const float cx = 0.5F * static_cast<float>(br.left + br.right);
            const float cy = 0.5F * static_cast<float>(br.top + br.bottom);
            const ColorRgba iconCol = (active || hovered) ? kInkWhite : ColorRgba{210, 214, 222, 235};
            if (i == 0) {
                DrawIconCrosshair(dst, m_virtualW, m_virtualH, cx, cy, s, iconCol);
            } else if (i == 1) {
                DrawIconWindow(dst, m_virtualW, m_virtualH, cx, cy, s, iconCol);
            } else if (i == 2) {
                DrawIconFullScreen(dst, m_virtualW, m_virtualH, cx, cy, s, iconCol);
            } else {
                DrawIconClose(dst, m_virtualW, m_virtualH, cx, cy, 4.8F * s, std::max(0.85F, 0.9F * s),
                    iconCol);
            }
        }
        const int sepX = (m_toolbarBtnRects[2].right + m_toolbarBtnRects[3].left) / 2;
        const RectI sepRect{sepX, m_toolbarRect.top + ScaledInt(12.0F, s),
            sepX + 1, m_toolbarRect.bottom - ScaledInt(12.0F, s)};
        FillRoundedRectBgra(dst, m_virtualW, m_virtualH, sepRect, 0.0F, {255, 255, 255, 42});
        dirtyRect = UnionRectI(dirtyRect, toolbarBounds);
        m_overlayPrevToolbarRect = toolbarBounds;
    } else {
        m_overlayPrevToolbarRect = {};
    }

    // 4. macOS precision crosshair + live coordinate / W × H pill badge.
    m_overlayPrevCrosshairRect = {};
    m_overlayPrevBadgeRect = {};
    const bool overToolbar = !m_dragging && m_toolbarRect.Contains(m_cursorLocal.x, m_cursorLocal.y);
    if (m_hasCursor && !overToolbar && (m_captureMode == CaptureMode::Area || m_dragging)) {
        const float cx = static_cast<float>(m_cursorLocal.x) + 0.5F;
        const float cy = static_cast<float>(m_cursorLocal.y) + 0.5F;
        const float ringR = 5.5F * s;
        const float armLen = 13.0F * s;
        StrokeCircleBgra(dst, m_virtualW, m_virtualH, cx, cy, ringR, 2.4F, {0, 0, 0, 165});
        DrawCapsuleBgra(dst, m_virtualW, m_virtualH, {cx - armLen, cy}, {cx + armLen, cy}, 1.3F, {0, 0, 0, 155});
        DrawCapsuleBgra(dst, m_virtualW, m_virtualH, {cx, cy - armLen}, {cx, cy + armLen}, 1.3F, {0, 0, 0, 155});
        StrokeCircleBgra(dst, m_virtualW, m_virtualH, cx, cy, ringR, 1.2F, {255, 255, 255, 245});
        DrawCapsuleBgra(dst, m_virtualW, m_virtualH, {cx - armLen, cy}, {cx + armLen, cy}, 0.55F,
            {255, 255, 255, 240});
        DrawCapsuleBgra(dst, m_virtualW, m_virtualH, {cx, cy - armLen}, {cx, cy + armLen}, 0.55F,
            {255, 255, 255, 240});
        const int armPad = static_cast<int>(std::ceil(armLen)) + 4;
        m_overlayPrevCrosshairRect = {
            m_cursorLocal.x - armPad, m_cursorLocal.y - armPad,
            m_cursorLocal.x + armPad + 1, m_cursorLocal.y + armPad + 1,
        };
        dirtyRect = UnionRectI(dirtyRect, m_overlayPrevCrosshairRect);

        wchar_t label[48]{};
        if (hasSelection) {
            swprintf_s(label, L"%d \u00D7 %d", m_selectionRect.Width(), m_selectionRect.Height());
        } else {
            swprintf_s(label, L"%d, %d",
                m_cursorLocal.x - m_activeMonitorLocal.left,
                m_cursorLocal.y - m_activeMonitorLocal.top);
        }
        const SizeI pillSize{ScaledInt(hasSelection ? 84.0F : 76.0F, s), ScaledInt(24.0F, s)};
        const PointI pillOrigin = ComputeBadgeOrigin(m_cursorLocal, pillSize, m_activeMonitorLocal,
            ScaledInt(18.0F, s), ScaledInt(10.0F, s));
        const RectI pillRect{pillOrigin.x, pillOrigin.y,
            pillOrigin.x + pillSize.width, pillOrigin.y + pillSize.height};
        FillRoundedRectBgra(dst, m_virtualW, m_virtualH, pillRect, 8.0F * s, {18, 20, 25, 224});
        StrokeRoundedRectBgra(dst, m_virtualW, m_virtualH, pillRect, 8.0F * s, 1.0F,
            {255, 255, 255, 52});
        HFONT font = m_uiFont.Get(ScaledInt(12.0F, s), FW_SEMIBOLD);
        DrawDibText(m_overlaySurface.dc, dst, m_virtualW, m_virtualH, pillRect, label, font,
            kInkWhite, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, false);
        m_overlayPrevBadgeRect = ExpandRectI(pillRect, 2);
        dirtyRect = UnionRectI(dirtyRect, m_overlayPrevBadgeRect);
    } else if (hoveredWin != nullptr && !overToolbar) {
        const std::wstring label = hoveredWin->title.size() > 38U
            ? hoveredWin->title.substr(0, 35) + L"\u2026"
            : hoveredWin->title;
        const int pillW = std::min(hoveredWin->rect.Width() - ScaledInt(24.0F, s),
            ScaledInt(240.0F, s));
        const int pillH = ScaledInt(26.0F, s);
        if (pillW > ScaledInt(72.0F, s)) {
            const int px = (hoveredWin->rect.left + hoveredWin->rect.right - pillW) / 2;
            const int py = hoveredWin->rect.top + ScaledInt(12.0F, s);
            const RectI pillRect{px, py, px + pillW, py + pillH};
            FillRoundedRectBgra(dst, m_virtualW, m_virtualH, pillRect, 9.0F * s, {18, 20, 25, 228});
            StrokeRoundedRectBgra(dst, m_virtualW, m_virtualH, pillRect, 9.0F * s, 1.0F,
                {255, 255, 255, 56});
            HFONT font = m_uiFont.Get(ScaledInt(12.0F, s), FW_SEMIBOLD);
            const RectI textRect{pillRect.left + ScaledInt(8.0F, s), pillRect.top,
                pillRect.right - ScaledInt(8.0F, s), pillRect.bottom};
            DrawDibText(m_overlaySurface.dc, dst, m_virtualW, m_virtualH, textRect, label, font,
                kInkWhite, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX,
                false);
            m_overlayPrevBadgeRect = ExpandRectI(pillRect, 2);
            dirtyRect = UnionRectI(dirtyRect, m_overlayPrevBadgeRect);
        }
    }

    const RectI clampedDirty = ClampRectToBounds(dirtyRect, fullBounds);
    if (!clampedDirty.Empty()) {
        const RECT winDirty{clampedDirty.left, clampedDirty.top, clampedDirty.right, clampedDirty.bottom};
        InvalidateRect(m_overlayWindow, &winDirty, FALSE);
        UpdateWindow(m_overlayWindow);
    }
}

LRESULT CALLBACK ScreenshotController::OverlayWndProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ScreenshotController* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<ScreenshotController*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ScreenshotController*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self != nullptr ? self->HandleOverlayMessage(hwnd, msg, wParam, lParam)
                           : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT ScreenshotController::HandleOverlayMessage(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_SETCURSOR: {
        if (LOWORD(lParam) == HTCLIENT) {
            const bool overToolbar = !m_dragging &&
                m_toolbarRect.Contains(m_cursorLocal.x, m_cursorLocal.y);
            if (overToolbar) {
                SetCursor(LoadCursorW(nullptr, m_hoveredToolbarBtn != OverlayButton::None
                        ? IDC_HAND : IDC_ARROW));
            } else if (m_captureMode == CaptureMode::Window && !m_dragging) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
            } else {
                // Custom macOS crosshair is rendered directly onto the overlay.
                SetCursor(nullptr);
            }
            return TRUE;
        }
        break;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        if (dc != nullptr && m_overlaySurface.dc != nullptr) {
            const int x = ps.rcPaint.left;
            const int y = ps.rcPaint.top;
            const int w = ps.rcPaint.right - ps.rcPaint.left;
            const int h = ps.rcPaint.bottom - ps.rcPaint.top;
            BitBlt(dc, x, y, w, h, m_overlaySurface.dc, x, y, SRCCOPY);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_MOUSEMOVE: {
        const int vx = GET_X_LPARAM(lParam);
        const int vy = GET_Y_LPARAM(lParam);
        m_cursorLocal = {vx, vy};
        m_hasCursor = true;

        const POINT cursorScreen{m_virtualLeft + vx, m_virtualTop + vy};
        if (!m_dragging && !m_activeMonitorLocal.Contains(vx, vy)) {
            UpdateOverlayToolbarGeometry(cursorScreen);
        }

        if (m_dragging) {
            const bool spaceHeld = (GetAsyncKeyState(VK_SPACE) & 0x8000) != 0;
            const bool shiftHeld = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            const RectI bounds{0, 0, m_virtualW, m_virtualH};
            if (spaceHeld && !m_selectionRect.Empty()) {
                const int dx = vx - m_dragLast.x;
                const int dy = vy - m_dragLast.y;
                const RectI moved = MoveSelectionRect(m_selectionRect, dx, dy, bounds);
                const int actualDx = moved.left - m_selectionRect.left;
                const int actualDy = moved.top - m_selectionRect.top;
                m_selectionRect = moved;
                m_dragAnchor.x += actualDx;
                m_dragAnchor.y += actualDy;
            } else {
                m_selectionRect = NormalizeSelectionRect(m_dragAnchor, {vx, vy}, bounds, shiftHeld);
            }
            m_dragLast = {vx, vy};
        } else {
            m_hoveredToolbarBtn = HitTestOverlayToolbar(vx, vy);
            if (m_captureMode == CaptureMode::Window && !m_toolbarRect.Contains(vx, vy)) {
                const CaptureWindowInfo* win = FindWindowAtVirtualPoint(vx, vy);
                m_hoveredWindowIndex = win != nullptr
                    ? static_cast<int>(win - m_captureWindows.data())
                    : -1;
            } else {
                m_hoveredWindowIndex = -1;
            }
        }
        PaintOverlay();
        return 0;
    }

    case WM_LBUTTONDOWN: {
        const int vx = GET_X_LPARAM(lParam);
        const int vy = GET_Y_LPARAM(lParam);
        m_cursorLocal = {vx, vy};
        m_hasCursor = true;

        if (m_toolbarRect.Contains(vx, vy)) {
            const OverlayButton btn = HitTestOverlayToolbar(vx, vy);
            if (btn == OverlayButton::Area) {
                m_captureMode = CaptureMode::Area;
                m_hoveredWindowIndex = -1;
                PaintOverlay();
            } else if (btn == OverlayButton::Window) {
                m_captureMode = CaptureMode::Window;
                PaintOverlay();
            } else if (btn == OverlayButton::FullScreen) {
                CommitCaptureRect(m_activeMonitorLocal);
            } else if (btn == OverlayButton::Close) {
                CloseOverlay();
            }
            return 0;
        }

        if (m_captureMode == CaptureMode::Window) {
            if (const CaptureWindowInfo* win = FindWindowAtVirtualPoint(vx, vy)) {
                CommitCaptureRect(win->rect);
            } else {
                CommitCaptureRect(m_activeMonitorLocal);
            }
            return 0;
        }

        m_dragging = true;
        m_dragAnchor = {vx, vy};
        m_dragLast = {vx, vy};
        m_selectionRect = {vx, vy, vx, vy};
        SetCapture(hwnd);
        PaintOverlay();
        return 0;
    }

    case WM_LBUTTONUP: {
        if (m_dragging) {
            m_dragging = false;
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
            if (IsMeaningfulSelection(m_selectionRect)) {
                CommitCaptureRect(m_selectionRect);
            } else {
                m_selectionRect = {};
                PaintOverlay();
            }
        }
        return 0;
    }

    case WM_RBUTTONDOWN:
        CloseOverlay();
        return 0;

    case WM_CAPTURECHANGED:
        if (m_dragging) {
            m_dragging = false;
            m_selectionRect = {};
            PaintOverlay();
        }
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            CloseOverlay();
            return 0;
        }
        if (wParam == VK_SPACE && !m_dragging) {
            m_captureMode = m_captureMode == CaptureMode::Area
                ? CaptureMode::Window
                : CaptureMode::Area;
            if (m_captureMode == CaptureMode::Window && m_hasCursor) {
                const CaptureWindowInfo* win = FindWindowAtVirtualPoint(
                    m_cursorLocal.x, m_cursorLocal.y);
                m_hoveredWindowIndex = win != nullptr
                    ? static_cast<int>(win - m_captureWindows.data())
                    : -1;
            } else {
                m_hoveredWindowIndex = -1;
            }
            PaintOverlay();
            return 0;
        }
        if (wParam == VK_RETURN) {
            if (m_captureMode == CaptureMode::Window && m_hoveredWindowIndex >= 0 &&
                static_cast<size_t>(m_hoveredWindowIndex) < m_captureWindows.size()) {
                CommitCaptureRect(m_captureWindows[static_cast<size_t>(m_hoveredWindowIndex)].rect);
            } else {
                CommitCaptureRect(m_activeMonitorLocal);
            }
            return 0;
        }
        break;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ---- Floating bottom-right preview -----------------------------------------

void ScreenshotController::OpenPreview(HMONITOR targetMonitor) {
    ClosePreview();
    if (m_capturedPixels.empty() || m_capturedW <= 0 || m_capturedH <= 0) {
        return;
    }

    m_previewScale = ScaleForMonitor(targetMonitor);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RectI workArea{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    if (targetMonitor != nullptr && GetMonitorInfoW(targetMonitor, &mi) != FALSE) {
        workArea = {mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom};
    }

    m_previewLayout = ComputePreviewLayout({m_capturedW, m_capturedH}, workArea, m_previewScale);
    if (!m_previewLayout.valid) {
        return;
    }

    const int tw = m_previewLayout.thumbRect.Width();
    const int th = m_previewLayout.thumbRect.Height();
    m_previewThumbPixels.resize(static_cast<size_t>(tw) * static_cast<size_t>(th) * 4U);
    ScaleBgra(m_capturedPixels.data(), m_capturedW, m_capturedH, m_previewThumbPixels.data(), tw, th);

    // Bake the main dock's real D3D12 Liquid Glass directly behind the preview
    // before showing the window so the backdrop capture is completely clean.
    m_previewGlassBg.clear();
    m_previewDarkInk = false;
    if (m_glassBaker) {
        const RECT screenRect{
            m_previewLayout.outerLeft,
            m_previewLayout.outerTop,
            m_previewLayout.outerLeft + m_previewLayout.outerWidth,
            m_previewLayout.outerTop + m_previewLayout.outerHeight,
        };
        static_cast<void>(m_glassBaker(screenRect, m_previewLayout.cardRadius, m_previewScale,
            nullptr, m_previewGlassBg, m_previewDarkInk));
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &ScreenshotController::PreviewWndProc;
    wc.hInstance = m_instance;
    wc.lpszClassName = kPreviewClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return;
    }

    m_previewHovered = false;
    m_previewCloseHovered = false;
    m_previewTrackingMouse = false;
    m_previewDismissing = false;
    m_previewAnimStart = NowSeconds();
    m_previewLastTick = m_previewAnimStart;
    m_previewIdleRemainingMs = kPreviewAutoHideMs;

    m_previewWindow = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kPreviewClassName,
        L"Hoverdock Screenshot Preview",
        WS_POPUP,
        m_previewLayout.outerLeft, m_previewLayout.outerTop,
        m_previewLayout.outerWidth, m_previewLayout.outerHeight,
        nullptr, nullptr, m_instance, this);
    if (m_previewWindow == nullptr) {
        return;
    }

    RenderPreviewSurface();
    PresentPreviewLayered();
    ShowWindow(m_previewWindow, SW_SHOWNOACTIVATE);
    SetTimer(m_previewWindow, kPreviewAnimTimerId, 16, nullptr);
}

void ScreenshotController::ClosePreview() noexcept {
    if (m_previewWindow != nullptr) {
        KillTimer(m_previewWindow, kPreviewAnimTimerId);
        DestroyWindow(m_previewWindow);
        m_previewWindow = nullptr;
    }
    ReleaseDibSurface(m_previewSurface);
    m_previewGlassBg.clear();
    m_previewDarkInk = false;
    m_previewThumbPixels.clear();
    m_previewHovered = false;
    m_previewCloseHovered = false;
    m_previewTrackingMouse = false;
    m_previewDismissing = false;
}

void ScreenshotController::BeginPreviewDismiss() noexcept {
    if (m_previewWindow == nullptr || m_previewDismissing) {
        return;
    }
    m_previewDismissing = true;
    m_previewAnimStart = NowSeconds();
}

void ScreenshotController::RenderPreviewSurface() {
    if (m_previewWindow == nullptr || !m_previewLayout.valid ||
        !EnsureDibSurface(m_previewSurface, m_previewLayout.outerWidth, m_previewLayout.outerHeight)) {
        return;
    }
    const int w = m_previewLayout.outerWidth;
    const int h = m_previewLayout.outerHeight;
    uint8_t* dst = m_previewSurface.bits;
    const size_t totalBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4U;

    const float s = m_previewScale;
    const RectI& card = m_previewLayout.cardRect;
    const RectI& thumb = m_previewLayout.thumbRect;

    // 1. Start from the main dock's real D3D12 Liquid Glass plate (including
    //    real desktop refraction, blur, vibrancy, diagonal specular rim, and
    //    drop shadow), falling back cleanly only if D3D12 is not yet ready.
    if (m_previewGlassBg.size() == totalBytes) {
        std::memcpy(dst, m_previewGlassBg.data(), totalBytes);
    } else {
        RenderLiquidGlassFallback(dst, w, h, card, m_previewLayout.cardRadius,
            m_previewLayout.shadowMargin, s);
    }

    // 2. Rounded aspect-fitted screenshot thumbnail framed by the Liquid Glass bezel.
    const int tw = thumb.Width();
    const int th = thumb.Height();
    if (m_previewThumbPixels.size() >= static_cast<size_t>(tw) * static_cast<size_t>(th) * 4U) {
        BlitRoundedBgraPremul(dst, w, h, thumb, m_previewLayout.thumbRadius,
            m_previewThumbPixels.data(), tw, th);
    }
    StrokeRoundedRectBgra(dst, w, h, thumb, m_previewLayout.thumbRadius, 1.0F,
        m_previewDarkInk ? ColorRgba{0, 0, 0, 38} : ColorRgba{255, 255, 255, 48}, true);

    // 3. Subtle extra rim gleam on hover to invite clicking into Markup.
    if (m_previewHovered) {
        StrokeRoundedRectBgra(dst, w, h, card, m_previewLayout.cardRadius, std::max(1.2F, 1.25F * s),
            {255, 255, 255, 110}, true);
    }

    // 4. Subtle "Copied" / "Markup" glass badge pill in bottom-left of the thumbnail.
    const int badgeW = ScaledInt(m_previewHovered ? 72.0F : 68.0F, s);
    const int badgeH = ScaledInt(22.0F, s);
    const int badgeInset = ScaledInt(7.0F, s);
    const RectI badgeRect{
        thumb.left + badgeInset,
        thumb.bottom - badgeInset - badgeH,
        thumb.left + badgeInset + badgeW,
        thumb.bottom - badgeInset,
    };
    if (badgeRect.right <= thumb.right - badgeInset && badgeRect.top >= thumb.top + badgeInset) {
        FillRoundedRectBgra(dst, w, h, badgeRect, 11.0F * s, {20, 22, 28, 206}, true);
        StrokeRoundedRectBgra(dst, w, h, badgeRect, 11.0F * s, 1.0F, {255, 255, 255, 72}, true);
        const float dotCx = static_cast<float>(badgeRect.left) + 11.0F * s;
        const float dotCy = 0.5F * static_cast<float>(badgeRect.top + badgeRect.bottom);
        FillCircleBgra(dst, w, h, dotCx, dotCy, 3.4F * s,
            m_previewHovered ? kAccentBlue : kSuccessGreen, true);
        HFONT font = m_uiFont.Get(ScaledInt(11.0F, s), FW_SEMIBOLD);
        const RectI textRect{badgeRect.left + ScaledInt(16.0F, s), badgeRect.top,
            badgeRect.right - ScaledInt(4.0F, s), badgeRect.bottom};
        DrawDibText(m_previewSurface.dc, dst, w, h, textRect,
            m_previewHovered ? L"Markup" : L"Copied", font, kInkWhite,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, true);
    }

    // 5. Hover close button in top-right corner of the card.
    if (m_previewHovered) {
        const RectI& cr = m_previewLayout.closeRect;
        const float cx = 0.5F * static_cast<float>(cr.left + cr.right);
        const float cy = 0.5F * static_cast<float>(cr.top + cr.bottom);
        const float r = 0.5F * static_cast<float>(cr.Width());
        FillCircleBgra(dst, w, h, cx, cy, r,
            m_previewCloseHovered ? ColorRgba{225, 62, 54, 240} : ColorRgba{24, 26, 32, 212}, true);
        StrokeCircleBgra(dst, w, h, cx, cy, r - 0.5F, 1.0F, {255, 255, 255, 92}, true);
        DrawIconClose(dst, w, h, cx, cy, 4.0F * s, std::max(0.8F, 0.85F * s), kInkWhite, true);
    }
}

void ScreenshotController::PresentPreviewLayered() {
    if (m_previewWindow == nullptr || !m_previewLayout.valid || m_previewSurface.dc == nullptr) {
        return;
    }
    const double elapsedMs = (NowSeconds() - m_previewAnimStart) * 1000.0;
    float alphaFactor = 1.0F;
    int offsetX = 0;
    const float slideDist = 36.0F * m_previewScale;
    if (m_previewDismissing) {
        const float t = static_cast<float>(std::clamp(elapsedMs / kPreviewHideAnimMs, 0.0, 1.0));
        const float e = EaseInCubic(t);
        alphaFactor = 1.0F - e;
        offsetX = static_cast<int>(std::lround(slideDist * e));
    } else if (elapsedMs < kPreviewShowAnimMs) {
        const float t = static_cast<float>(std::clamp(elapsedMs / kPreviewShowAnimMs, 0.0, 1.0));
        const float e = EaseOutCubic(t);
        alphaFactor = e;
        offsetX = static_cast<int>(std::lround(slideDist * (1.0F - e)));
    }

    POINT ptSrc{0, 0};
    POINT ptDst{m_previewLayout.outerLeft + offsetX, m_previewLayout.outerTop};
    SIZE size{m_previewLayout.outerWidth, m_previewLayout.outerHeight};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = static_cast<BYTE>(std::clamp(std::lround(alphaFactor * 255.0F), 0L, 255L));
    blend.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(m_previewWindow, nullptr, &ptDst, &size, m_previewSurface.dc, &ptSrc, 0,
        &blend, ULW_ALPHA);
}

LRESULT CALLBACK ScreenshotController::PreviewWndProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ScreenshotController* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<ScreenshotController*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ScreenshotController*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self != nullptr ? self->HandlePreviewMessage(hwnd, msg, wParam, lParam)
                           : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT ScreenshotController::HandlePreviewMessage(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(hwnd, &pt);
        return m_previewLayout.cardRect.Contains(pt.x, pt.y) ? HTCLIENT : HTTRANSPARENT;
    }

    case WM_MOUSEMOVE: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (!m_previewTrackingMouse) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);
            m_previewTrackingMouse = true;
        }
        const bool wasHover = m_previewHovered;
        const bool wasClose = m_previewCloseHovered;
        m_previewHovered = true;
        m_previewCloseHovered = m_previewLayout.closeRect.Contains(x, y);
        if (m_previewDismissing) {
            m_previewDismissing = false;
            m_previewIdleRemainingMs = 2500.0;
            PresentPreviewLayered();
        }
        if (wasHover != m_previewHovered || wasClose != m_previewCloseHovered) {
            RenderPreviewSurface();
            PresentPreviewLayered();
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        m_previewTrackingMouse = false;
        m_previewHovered = false;
        m_previewCloseHovered = false;
        RenderPreviewSurface();
        PresentPreviewLayered();
        return 0;

    case WM_LBUTTONDOWN: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        if (m_previewLayout.closeRect.Contains(x, y)) {
            BeginPreviewDismiss();
        } else {
            // Selected the preview -> open lean markup editor!
            ClosePreview();
            OpenEditor();
        }
        return 0;
    }

    case WM_RBUTTONDOWN:
        BeginPreviewDismiss();
        return 0;

    case WM_TIMER:
        if (wParam == kPreviewAnimTimerId) {
            const double now = NowSeconds();
            const double dtMs = std::clamp((now - m_previewLastTick) * 1000.0, 0.0, 100.0);
            m_previewLastTick = now;
            const double elapsedMs = (now - m_previewAnimStart) * 1000.0;

            if (m_previewDismissing) {
                if (elapsedMs >= kPreviewHideAnimMs) {
                    ClosePreview();
                    return 0;
                }
                PresentPreviewLayered();
                return 0;
            }
            if (elapsedMs < kPreviewShowAnimMs + 20.0) {
                PresentPreviewLayered();
                return 0;
            }
            if (!m_previewHovered) {
                m_previewIdleRemainingMs -= dtMs;
                if (m_previewIdleRemainingMs <= 0.0) {
                    BeginPreviewDismiss();
                    PresentPreviewLayered();
                }
            }
            return 0;
        }
        break;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ---- Lean Markup Editor ----------------------------------------------------

void ScreenshotController::OpenEditor() {
    CloseEditor();
    if (m_capturedPixels.empty() || m_capturedW <= 0 || m_capturedH <= 0) {
        return;
    }

    m_editorScale = ScaleForMonitor(m_capturedMonitor);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RectI workArea{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    if (m_capturedMonitor != nullptr && GetMonitorInfoW(m_capturedMonitor, &mi) != FALSE) {
        workArea = {mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom};
    }

    m_editorLayout = ComputeEditorLayout({m_capturedW, m_capturedH}, workArea, m_editorScale);
    if (!m_editorLayout.valid) {
        return;
    }

    m_doc.Reset();
    m_editorHoveredKind = EditorHitKind::None;
    m_editorHoveredIndex = 0;
    m_editorDrawing = false;
    m_editorHoverInCanvas = false;
    m_editorTrackingMouse = false;
    m_editorCopiedToastUntil = 0.0;

    RebuildEditorCommittedCache();
    RebuildEditorToolbarHits();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &ScreenshotController::EditorWndProc;
    wc.hInstance = m_instance;
    wc.lpszClassName = kEditorClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return;
    }

    // Bake the main dock's real D3D12 Liquid Glass directly behind the markup
    // sheet before showing the window so the backdrop capture is clean.
    BakeEditorGlass();

    m_editorWindow = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_APPWINDOW,
        kEditorClassName,
        L"Hoverdock Markup",
        WS_POPUP | WS_CLIPCHILDREN | WS_SYSMENU,
        m_editorLayout.windowRect.left,
        m_editorLayout.windowRect.top,
        m_editorLayout.windowRect.Width(),
        m_editorLayout.windowRect.Height(),
        nullptr, nullptr, m_instance, this);
    if (m_editorWindow == nullptr) {
        return;
    }

    PaintEditor(false);
    ShowWindow(m_editorWindow, SW_SHOWNORMAL);
    SetForegroundWindow(m_editorWindow);
    SetFocus(m_editorWindow);
}

void ScreenshotController::CloseEditor() noexcept {
    if (m_editorWindow != nullptr) {
        KillTimer(m_editorWindow, kEditorToastTimerId);
        if (GetCapture() == m_editorWindow) {
            ReleaseCapture();
        }
        DestroyWindow(m_editorWindow);
        m_editorWindow = nullptr;
    }
    ReleaseDibSurface(m_editorSurface);
    m_editorGlassBg.clear();
    m_editorDarkInk = false;
    m_editorCommittedScaled.clear();
    m_editorLiveScaled.clear();
    m_editorHits.clear();
    m_editorDrawing = false;
}

void ScreenshotController::BakeEditorGlass() {
    m_editorGlassBg.clear();
    m_editorDarkInk = false;
    if (!m_editorLayout.valid || !m_glassBaker) {
        return;
    }
    const RECT screenRect{
        m_editorLayout.windowRect.left,
        m_editorLayout.windowRect.top,
        m_editorLayout.windowRect.right,
        m_editorLayout.windowRect.bottom,
    };
    static_cast<void>(m_glassBaker(screenRect, m_editorLayout.panelRadius, m_editorScale,
        m_editorWindow, m_editorGlassBg, m_editorDarkInk));
}

void ScreenshotController::RebuildEditorCommittedCache() {
    if (!m_editorLayout.valid || m_capturedPixels.empty()) {
        return;
    }
    const std::vector<uint8_t> fullRes = RenderAnnotatedImage(
        m_capturedPixels, m_capturedW, m_capturedH, m_doc, false);
    const int dw = m_editorLayout.imageRect.Width();
    const int dh = m_editorLayout.imageRect.Height();
    m_editorCommittedScaled.resize(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4U);
    ScaleBgra(fullRes.data(), m_capturedW, m_capturedH, m_editorCommittedScaled.data(), dw, dh);
}

void ScreenshotController::RebuildEditorToolbarHits() {
    m_editorHits.clear();
    if (!m_editorLayout.valid) {
        return;
    }
    const float s = m_editorScale;
    const RectI& bar = m_editorLayout.toolbarRect;
    const int barH = bar.Height();
    const int padX = ScaledInt(14.0F, s);
    const int btnH = ScaledInt(32.0F, s);
    const int top = bar.top + (barH - btnH) / 2;
    const int toolW = ScaledInt(34.0F, s);
    const int gap = ScaledInt(5.0F, s);

    int x = bar.left + padX;
    // Left group: Pencil & Redact.
    m_editorHits.push_back({EditorHitKind::Pencil, {x, top, x + toolW, top + btnH}, 0});
    x += toolW + gap;
    m_editorHits.push_back({EditorHitKind::Redact, {x, top, x + toolW, top + btnH}, 0});
    x += toolW + ScaledInt(10.0F, s);

    // Contextual sub-control: stroke thickness (Pencil) or Solid/Mosaic (Redact).
    if (m_doc.Tool() == AnnotationTool::Pencil) {
        const int dotBtnW = ScaledInt(24.0F, s);
        m_editorHits.push_back({EditorHitKind::StrokeThin, {x, top, x + dotBtnW, top + btnH}, 0});
        x += dotBtnW + ScaledInt(2.0F, s);
        m_editorHits.push_back({EditorHitKind::StrokeMedium, {x, top, x + dotBtnW, top + btnH}, 0});
        x += dotBtnW + ScaledInt(2.0F, s);
        m_editorHits.push_back({EditorHitKind::StrokeThick, {x, top, x + dotBtnW, top + btnH}, 0});
        x += dotBtnW + ScaledInt(14.0F, s);
    } else {
        const int segW = ScaledInt(52.0F, s);
        m_editorHits.push_back({EditorHitKind::RedactSolid, {x, top, x + segW, top + btnH}, 0});
        x += segW + ScaledInt(2.0F, s);
        m_editorHits.push_back({EditorHitKind::RedactMosaic, {x, top, x + segW, top + btnH}, 0});
        x += segW + ScaledInt(14.0F, s);
    }

    // Curated 7-color UI swatch strip.
    const int swatchBox = ScaledInt(22.0F, s);
    const int swatchGap = ScaledInt(4.0F, s);
    for (size_t i = 0; i < kUiPalette.size(); ++i) {
        m_editorHits.push_back({EditorHitKind::Swatch, {x, top, x + swatchBox, top + btnH}, i});
        x += swatchBox + swatchGap;
    }

    // Right group (laid out right-to-left inside panelRect): Close, Done, Save, Copy, Redo, Undo.
    int rx = bar.right - padX;
    const int closeW = ScaledInt(30.0F, s);
    m_editorHits.push_back({EditorHitKind::Close, {rx - closeW, top, rx, top + btnH}, 0});
    rx -= closeW + ScaledInt(6.0F, s);

    const int doneW = ScaledInt(58.0F, s);
    m_editorHits.push_back({EditorHitKind::Done, {rx - doneW, top, rx, top + btnH}, 0});
    rx -= doneW + ScaledInt(8.0F, s);

    const int actionW = ScaledInt(32.0F, s);
    m_editorHits.push_back({EditorHitKind::Save, {rx - actionW, top, rx, top + btnH}, 0});
    rx -= actionW + gap;

    m_editorHits.push_back({EditorHitKind::Copy, {rx - actionW, top, rx, top + btnH}, 0});
    rx -= actionW + ScaledInt(12.0F, s);

    m_editorHits.push_back({EditorHitKind::Redo, {rx - actionW, top, rx, top + btnH}, 0});
    rx -= actionW + ScaledInt(3.0F, s);

    m_editorHits.push_back({EditorHitKind::Undo, {rx - actionW, top, rx, top + btnH}, 0});
}

ScreenshotController::EditorHit ScreenshotController::HitTestEditorToolbar(int x, int y) const noexcept {
    for (const auto& hit : m_editorHits) {
        if (hit.rect.Contains(x, y)) {
            return hit;
        }
    }
    return {};
}

void ScreenshotController::CopyEditorImageToClipboard(bool showToast) {
    const std::vector<uint8_t> finalPixels = RenderAnnotatedImage(
        m_capturedPixels, m_capturedW, m_capturedH, m_doc, false);
    if (CopyBgraToClipboard(m_editorWindow != nullptr ? m_editorWindow : m_ownerWindow,
            finalPixels, m_capturedW, m_capturedH) && showToast && m_editorWindow != nullptr) {
        m_editorCopiedToastUntil = NowSeconds() + kCopiedToastDurationSec;
        SetTimer(m_editorWindow, kEditorToastTimerId, 150, nullptr);
        PaintEditor(false);
    }
}

void ScreenshotController::PaintEditor(bool canvasOnly) {
    if (m_editorWindow == nullptr || !m_editorLayout.valid) {
        return;
    }
    const int winW = m_editorLayout.windowRect.Width();
    const int winH = m_editorLayout.windowRect.Height();
    const bool surfaceCreated = m_editorSurface.width != winW || m_editorSurface.height != winH ||
        m_editorSurface.bits == nullptr;
    if (!EnsureDibSurface(m_editorSurface, winW, winH)) {
        return;
    }
    if (surfaceCreated) {
        canvasOnly = false;
    }
    uint8_t* dst = m_editorSurface.bits;
    const size_t totalBytes = static_cast<size_t>(winW) * static_cast<size_t>(winH) * 4U;
    const float s = m_editorScale;
    const RectI& panelRect = m_editorLayout.panelRect;
    const RectI& imgRect = m_editorLayout.imageRect;

    // Adaptive chrome ink matching the main dock (dark #212224 ink on light glass,
    // light #F5F5F7 ink on dark glass).
    const ColorRgba inkPrimary = m_editorDarkInk ? kInkDark : kInkWhite;
    const ColorRgba inkMuted = m_editorDarkInk
        ? ColorRgba{68, 72, 82, 232}
        : ColorRgba{208, 213, 224, 232};
    const ColorRgba inkDisabled = m_editorDarkInk
        ? ColorRgba{33, 34, 36, 84}
        : ColorRgba{245, 245, 247, 84};
    const ColorRgba chipHover = m_editorDarkInk
        ? ColorRgba{0, 0, 0, 22}
        : ColorRgba{255, 255, 255, 34};
    const ColorRgba chipActive = m_editorDarkInk
        ? ColorRgba{0, 0, 0, 38}
        : ColorRgba{255, 255, 255, 52};
    const ColorRgba hairline = m_editorDarkInk
        ? ColorRgba{0, 0, 0, 28}
        : ColorRgba{255, 255, 255, 38};

    const bool hasBakedGlass = m_editorGlassBg.size() == totalBytes;
    if (!hasBakedGlass) {
        canvasOnly = false;
    }
    const RectI imgRestoreRect = ExpandRectI(imgRect, 4);

    // 1. Paint Liquid Glass backdrop (full plate on full repaint; only the image
    //    region on canvasOnly live drawing/hover so the toolbar stays untouched).
    if (!canvasOnly) {
        if (hasBakedGlass) {
            std::memcpy(dst, m_editorGlassBg.data(), totalBytes);
        } else {
            RenderLiquidGlassFallback(dst, winW, winH, panelRect, m_editorLayout.panelRadius,
                m_editorLayout.shadowMargin, s);
        }
        // Subtle hairline separating the lean top toolbar from the canvas.
        const int sepY = m_editorLayout.toolbarRect.bottom - 1;
        FillRoundedRectBgra(dst, winW, winH,
            {panelRect.left + ScaledInt(12.0F, s), sepY,
                panelRect.right - ScaledInt(12.0F, s), sepY + 1},
            0.0F, hairline, true);
    } else if (hasBakedGlass) {
        const RectI c = ClampRectToBounds(imgRestoreRect, {0, 0, winW, winH});
        const size_t rowBytes = static_cast<size_t>(c.Width()) * 4U;
        for (int y = c.top; y < c.bottom; ++y) {
            const size_t off = (static_cast<size_t>(y) * static_cast<size_t>(winW) +
                static_cast<size_t>(c.left)) * 4U;
            std::memcpy(dst + off, m_editorGlassBg.data() + off, rowBytes);
        }
    }

    // 2. Render screenshot image with rounded corners framed by the Liquid Glass.
    const int dw = imgRect.Width();
    const int dh = imgRect.Height();
    const uint8_t* imgSrc = m_editorCommittedScaled.data();

    if (m_doc.HasActiveOp() && m_editorCommittedScaled.size() ==
            static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4U) {
        m_editorLiveScaled = m_editorCommittedScaled;
        const float sx = static_cast<float>(dw) / static_cast<float>(m_capturedW);
        const float sy = static_cast<float>(dh) / static_cast<float>(m_capturedH);
        if (const PencilStroke* activeStroke = m_doc.ActiveStroke()) {
            PencilStroke scaledStroke;
            scaledStroke.color = activeStroke->color;
            scaledStroke.radius = std::max(0.85F, activeStroke->radius * sx);
            scaledStroke.points.reserve(activeStroke->points.size());
            for (const PointF& p : activeStroke->points) {
                scaledStroke.points.push_back({p.x * sx, p.y * sy});
            }
            RasterizePencilStroke(m_editorLiveScaled.data(), dw, dh, scaledStroke);
        }
        if (const RedactBox* activeRedact = m_doc.ActiveRedact()) {
            RedactBox scaledBox = *activeRedact;
            scaledBox.rect = RectI{
                static_cast<int>(std::lround(static_cast<float>(activeRedact->rect.left) * sx)),
                static_cast<int>(std::lround(static_cast<float>(activeRedact->rect.top) * sy)),
                static_cast<int>(std::lround(static_cast<float>(activeRedact->rect.right) * sx)),
                static_cast<int>(std::lround(static_cast<float>(activeRedact->rect.bottom) * sy)),
            };
            scaledBox.blockSize = std::max(4, static_cast<int>(std::lround(
                static_cast<float>(activeRedact->blockSize) * sx)));
            RasterizeRedactBox(m_editorLiveScaled.data(), dw, dh, scaledBox);
            StrokeRoundedRectBgra(m_editorLiveScaled.data(), dw, dh, scaledBox.rect, 0.0F, 1.0F,
                {255, 255, 255, 210});
        }
        imgSrc = m_editorLiveScaled.data();
    }

    if (imgSrc != nullptr && m_editorCommittedScaled.size() >=
            static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4U) {
        BlitRoundedBgraPremul(dst, winW, winH, imgRect, m_editorLayout.imageRadius,
            imgSrc, dw, dh);
        StrokeRoundedRectBgra(dst, winW, winH, imgRect, m_editorLayout.imageRadius, 1.0F,
            m_editorDarkInk ? ColorRgba{0, 0, 0, 42} : ColorRgba{255, 255, 255, 52}, true);
    }

    // Brush preview ring when hovering over canvas with Pencil.
    if (m_editorHoverInCanvas && !m_editorDrawing && m_doc.Tool() == AnnotationTool::Pencil &&
        imgRect.Contains(m_editorCursorClient.x, m_editorCursorClient.y)) {
        const float imgRadius = PencilRadiusForImage(
            m_doc.StrokePreset(), {m_capturedW, m_capturedH}, m_editorLayout.imageScale);
        const float brushR = std::max(2.5F, imgRadius * m_editorLayout.imageScale);
        const float cx = static_cast<float>(m_editorCursorClient.x) + 0.5F;
        const float cy = static_cast<float>(m_editorCursorClient.y) + 0.5F;
        StrokeCircleBgra(dst, winW, winH, cx, cy, brushR + 0.8F, 1.4F, {0, 0, 0, 160}, true);
        StrokeCircleBgra(dst, winW, winH, cx, cy, brushR, 1.2F, m_doc.ActiveColor(), true);
    }

    // 3. Draw lean toolbar controls over the Liquid Glass (skipped on canvasOnly).
    HFONT uiFont = m_uiFont.Get(ScaledInt(12.0F, s), FW_SEMIBOLD);
    const size_t activeColorIdx = m_doc.ActiveColorIndex();
    const bool showCopiedToast = NowSeconds() < m_editorCopiedToastUntil;

    if (!canvasOnly) {
        for (const auto& hit : m_editorHits) {
            const RectI& r = hit.rect;
            const float cx = 0.5F * static_cast<float>(r.left + r.right);
            const float cy = 0.5F * static_cast<float>(r.top + r.bottom);
            const bool hovered = m_editorHoveredKind == hit.kind && m_editorHoveredIndex == hit.index;
            const float pillR = 10.0F * s;

            switch (hit.kind) {
            case EditorHitKind::Pencil: {
                const bool active = m_doc.Tool() == AnnotationTool::Pencil;
                if (active) {
                    FillRoundedRectBgra(dst, winW, winH, r, pillR, kAccentBlue, true);
                } else if (hovered) {
                    FillRoundedRectBgra(dst, winW, winH, r, pillR, chipHover, true);
                }
                DrawIconPencil(dst, winW, winH, cx, cy, s, active ? kInkWhite : inkPrimary, true);
                break;
            }
            case EditorHitKind::Redact: {
                const bool active = m_doc.Tool() == AnnotationTool::Redact;
                if (active) {
                    FillRoundedRectBgra(dst, winW, winH, r, pillR, kAccentBlue, true);
                } else if (hovered) {
                    FillRoundedRectBgra(dst, winW, winH, r, pillR, chipHover, true);
                }
                DrawIconRedact(dst, winW, winH, cx, cy, s, active ? kInkWhite : inkPrimary, true);
                break;
            }
            case EditorHitKind::StrokeThin:
            case EditorHitKind::StrokeMedium:
            case EditorHitKind::StrokeThick: {
                const StrokeWidthPreset preset = hit.kind == EditorHitKind::StrokeThin
                    ? StrokeWidthPreset::Thin
                    : (hit.kind == EditorHitKind::StrokeThick
                        ? StrokeWidthPreset::Thick : StrokeWidthPreset::Medium);
                const bool active = m_doc.StrokePreset() == preset;
                if (active) {
                    FillRoundedRectBgra(dst, winW, winH, r, pillR, chipActive, true);
                } else if (hovered) {
                    FillRoundedRectBgra(dst, winW, winH, r, pillR, chipHover, true);
                }
                const float dotR = (preset == StrokeWidthPreset::Thin ? 2.2F
                    : (preset == StrokeWidthPreset::Thick ? 5.2F : 3.6F)) * s;
                FillCircleBgra(dst, winW, winH, cx, cy, dotR, active ? inkPrimary : inkMuted, true);
                break;
            }
            case EditorHitKind::RedactSolid:
            case EditorHitKind::RedactMosaic: {
                const RedactStyle st = hit.kind == EditorHitKind::RedactSolid
                    ? RedactStyle::Solid : RedactStyle::Mosaic;
                const bool active = m_doc.CurrentRedactStyle() == st;
                if (active) {
                    FillRoundedRectBgra(dst, winW, winH, r, pillR, chipActive, true);
                    StrokeRoundedRectBgra(dst, winW, winH, r, pillR, 1.0F, hairline, true);
                } else if (hovered) {
                    FillRoundedRectBgra(dst, winW, winH, r, pillR, chipHover, true);
                }
                DrawDibText(m_editorSurface.dc, dst, winW, winH, r,
                    st == RedactStyle::Solid ? L"Solid" : L"Mosaic", uiFont,
                    active ? inkPrimary : inkMuted,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, true);
                break;
            }
            case EditorHitKind::Swatch: {
                const ColorRgba sw = kUiPalette[hit.index];
                const bool isMosaic = m_doc.Tool() == AnnotationTool::Redact &&
                    m_doc.CurrentRedactStyle() == RedactStyle::Mosaic;
                const bool selected = !isMosaic && hit.index == activeColorIdx;
                const float dotR = (hovered ? 8.2F : 7.4F) * s;
                if (selected) {
                    StrokeCircleBgra(dst, winW, winH, cx, cy, dotR + 2.4F * s, 1.6F * s,
                        inkPrimary, true);
                }
                FillCircleBgra(dst, winW, winH, cx, cy, dotR, sw, true);
                StrokeCircleBgra(dst, winW, winH, cx, cy, dotR, 1.0F,
                    m_editorDarkInk ? ColorRgba{0, 0, 0, 56} : ColorRgba{255, 255, 255, 86}, true);
                break;
            }
            case EditorHitKind::Undo:
            case EditorHitKind::Redo: {
                const bool isRedo = hit.kind == EditorHitKind::Redo;
                const bool enabled = isRedo ? m_doc.CanRedo() : m_doc.CanUndo();
                if (enabled && hovered) {
                    FillRoundedRectBgra(dst, winW, winH, r, pillR, chipHover, true);
                }
                DrawIconUndoRedo(dst, winW, winH, cx, cy, s,
                    enabled ? inkPrimary : inkDisabled, isRedo, true);
                break;
            }
            case EditorHitKind::Copy: {
                if (showCopiedToast) {
                    FillRoundedRectBgra(dst, winW, winH, r, pillR, {52, 199, 89, 58}, true);
                    StrokeRoundedRectBgra(dst, winW, winH, r, pillR, 1.0F, kSuccessGreen, true);
                    DrawIconCheck(dst, winW, winH, cx, cy, s, kSuccessGreen, true);
                } else {
                    if (hovered) {
                        FillRoundedRectBgra(dst, winW, winH, r, pillR, chipHover, true);
                    }
                    DrawIconCopy(dst, winW, winH, cx, cy, s, inkPrimary, true);
                }
                break;
            }
            case EditorHitKind::Save: {
                if (hovered) {
                    FillRoundedRectBgra(dst, winW, winH, r, pillR, chipHover, true);
                }
                DrawIconSave(dst, winW, winH, cx, cy, s, inkPrimary, true);
                break;
            }
            case EditorHitKind::Done: {
                const ColorRgba bg = hovered ? ColorRgba{30, 146, 255, 255} : kAccentBlue;
                FillRoundedRectBgra(dst, winW, winH, r, 10.0F * s, bg, true);
                DrawDibText(m_editorSurface.dc, dst, winW, winH, r, L"Done", uiFont, kInkWhite,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, true);
                break;
            }
            case EditorHitKind::Close: {
                if (hovered) {
                    FillRoundedRectBgra(dst, winW, winH, r, pillR, {225, 62, 54, 210}, true);
                }
                DrawIconClose(dst, winW, winH, cx, cy, 4.5F * s, std::max(0.85F, 0.9F * s),
                    hovered ? kInkWhite : inkMuted, true);
                break;
            }
            case EditorHitKind::None:
                break;
            }
        }
    }

    // Subtle "Copied image" glass pill floating at bottom-center of canvas briefly after Ctrl+C / Copy.
    if (showCopiedToast) {
        const int toastW = ScaledInt(132.0F, s);
        const int toastH = ScaledInt(28.0F, s);
        const int tx = panelRect.left + (panelRect.Width() - toastW) / 2;
        const int ty = panelRect.bottom - ScaledInt(18.0F, s) - toastH;
        const RectI toastRect{tx, ty, tx + toastW, ty + toastH};
        FillRoundedRectBgra(dst, winW, winH, toastRect, 14.0F * s, {20, 22, 28, 226}, true);
        StrokeRoundedRectBgra(dst, winW, winH, toastRect, 14.0F * s, 1.0F, {52, 199, 89, 185}, true);
        DrawIconCheck(dst, winW, winH, static_cast<float>(tx) + 16.0F * s,
            0.5F * static_cast<float>(toastRect.top + toastRect.bottom), s * 0.9F,
            kSuccessGreen, true);
        const RectI labelRect{tx + ScaledInt(24.0F, s), ty, toastRect.right - ScaledInt(8.0F, s),
            toastRect.bottom};
        DrawDibText(m_editorSurface.dc, dst, winW, winH, labelRect, L"Copied image", uiFont,
            kInkWhite, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, true);
    }

    // Present layered premultiplied Liquid Glass surface (partial dirty rect on canvasOnly).
    POINT ptSrc{0, 0};
    POINT ptDst{m_editorLayout.windowRect.left, m_editorLayout.windowRect.top};
    SIZE size{winW, winH};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    if (canvasOnly) {
        const RectI c = ClampRectToBounds(imgRestoreRect, {0, 0, winW, winH});
        const RECT dirtyRc{c.left, c.top, c.right, c.bottom};
        UPDATELAYEREDWINDOWINFO info{};
        info.cbSize = sizeof(info);
        info.pptDst = &ptDst;
        info.psize = &size;
        info.hdcSrc = m_editorSurface.dc;
        info.pptSrc = &ptSrc;
        info.pblend = &blend;
        info.dwFlags = ULW_ALPHA;
        info.prcDirty = &dirtyRc;
        UpdateLayeredWindowIndirect(m_editorWindow, &info);
    } else {
        UpdateLayeredWindow(m_editorWindow, nullptr, &ptDst, &size, m_editorSurface.dc, &ptSrc, 0,
            &blend, ULW_ALPHA);
    }
}

LRESULT CALLBACK ScreenshotController::EditorWndProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ScreenshotController* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<ScreenshotController*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ScreenshotController*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self != nullptr ? self->HandleEditorMessage(hwnd, msg, wParam, lParam)
                           : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT ScreenshotController::HandleEditorMessage(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(hwnd, &pt);
        return m_editorLayout.panelRect.Contains(pt.x, pt.y) ? HTCLIENT : HTTRANSPARENT;
    }

    case WM_MOVE: {
        RECT wr{};
        if (GetWindowRect(hwnd, &wr) != FALSE) {
            const int w = m_editorLayout.windowRect.Width();
            const int h = m_editorLayout.windowRect.Height();
            m_editorLayout.windowRect = {wr.left, wr.top, wr.left + w, wr.top + h};
        }
        return 0;
    }

    case WM_EXITSIZEMOVE: {
        RECT wr{};
        if (GetWindowRect(hwnd, &wr) != FALSE) {
            const int w = m_editorLayout.windowRect.Width();
            const int h = m_editorLayout.windowRect.Height();
            m_editorLayout.windowRect = {wr.left, wr.top, wr.left + w, wr.top + h};
            BakeEditorGlass();
            PaintEditor(false);
        }
        return 0;
    }

    case WM_SETCURSOR: {
        if (LOWORD(lParam) == HTCLIENT) {
            if (m_editorHoveredKind != EditorHitKind::None) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
            } else if (m_editorLayout.imageRect.Contains(
                           m_editorCursorClient.x, m_editorCursorClient.y)) {
                SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            } else {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            }
            return TRUE;
        }
        break;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_MOUSEMOVE: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        m_editorCursorClient = {x, y};
        if (!m_editorTrackingMouse) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);
            m_editorTrackingMouse = true;
        }

        if (m_editorDrawing) {
            const PointF imgPt = CanvasToImagePoint(
                {static_cast<float>(x), static_cast<float>(y)},
                m_editorLayout, {m_capturedW, m_capturedH});
            if (m_doc.Tool() == AnnotationTool::Pencil) {
                m_doc.ExtendPencilStroke(imgPt);
            } else {
                m_doc.UpdateRedact(
                    {static_cast<int>(std::lround(imgPt.x)), static_cast<int>(std::lround(imgPt.y))},
                    {m_capturedW, m_capturedH});
            }
            PaintEditor(true);
            return 0;
        }

        const EditorHit hit = HitTestEditorToolbar(x, y);
        const bool inCanvas = m_editorLayout.imageRect.Contains(x, y);
        const bool toolbarChanged = hit.kind != m_editorHoveredKind || hit.index != m_editorHoveredIndex;
        const bool canvasChanged = inCanvas != m_editorHoverInCanvas ||
            (inCanvas && m_doc.Tool() == AnnotationTool::Pencil);
        m_editorHoveredKind = hit.kind;
        m_editorHoveredIndex = hit.index;
        m_editorHoverInCanvas = inCanvas;
        if (toolbarChanged) {
            PaintEditor(false);
        } else if (canvasChanged) {
            PaintEditor(true);
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        m_editorTrackingMouse = false;
        m_editorHoveredKind = EditorHitKind::None;
        m_editorHoverInCanvas = false;
        PaintEditor();
        return 0;

    case WM_LBUTTONDOWN: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        m_editorCursorClient = {x, y};

        if (m_editorLayout.toolbarRect.Contains(x, y)) {
            const EditorHit hit = HitTestEditorToolbar(x, y);
            switch (hit.kind) {
            case EditorHitKind::Pencil:
                m_doc.SetTool(AnnotationTool::Pencil);
                RebuildEditorToolbarHits();
                PaintEditor();
                return 0;
            case EditorHitKind::Redact:
                m_doc.SetTool(AnnotationTool::Redact);
                RebuildEditorToolbarHits();
                PaintEditor();
                return 0;
            case EditorHitKind::StrokeThin:
                m_doc.SetStrokePreset(StrokeWidthPreset::Thin);
                PaintEditor();
                return 0;
            case EditorHitKind::StrokeMedium:
                m_doc.SetStrokePreset(StrokeWidthPreset::Medium);
                PaintEditor();
                return 0;
            case EditorHitKind::StrokeThick:
                m_doc.SetStrokePreset(StrokeWidthPreset::Thick);
                PaintEditor();
                return 0;
            case EditorHitKind::RedactSolid:
                m_doc.SetRedactStyle(RedactStyle::Solid);
                PaintEditor();
                return 0;
            case EditorHitKind::RedactMosaic:
                m_doc.SetRedactStyle(RedactStyle::Mosaic);
                PaintEditor();
                return 0;
            case EditorHitKind::Swatch:
                m_doc.SelectColorIndex(hit.index);
                PaintEditor();
                return 0;
            case EditorHitKind::Undo:
                if (m_doc.Undo()) {
                    RebuildEditorCommittedCache();
                    PaintEditor();
                }
                return 0;
            case EditorHitKind::Redo:
                if (m_doc.Redo()) {
                    RebuildEditorCommittedCache();
                    PaintEditor();
                }
                return 0;
            case EditorHitKind::Copy:
                CopyEditorImageToClipboard(true);
                return 0;
            case EditorHitKind::Save: {
                const std::vector<uint8_t> finalPixels = RenderAnnotatedImage(
                    m_capturedPixels, m_capturedW, m_capturedH, m_doc, false);
                static_cast<void>(SaveBgraWithDialog(hwnd, finalPixels, m_capturedW, m_capturedH));
                return 0;
            }
            case EditorHitKind::Done:
                CopyEditorImageToClipboard(false);
                CloseEditor();
                return 0;
            case EditorHitKind::Close:
                CloseEditor();
                return 0;
            case EditorHitKind::None:
                // Empty toolbar space acts as a smooth window drag handle.
                ReleaseCapture();
                SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                return 0;
            }
        }

        if (m_editorLayout.imageRect.Contains(x, y)) {
            const PointF imgPt = CanvasToImagePoint(
                {static_cast<float>(x), static_cast<float>(y)},
                m_editorLayout, {m_capturedW, m_capturedH});
            if (m_doc.Tool() == AnnotationTool::Pencil) {
                const float radius = PencilRadiusForImage(
                    m_doc.StrokePreset(), {m_capturedW, m_capturedH}, m_editorLayout.imageScale);
                m_doc.BeginPencilStroke(imgPt, radius);
            } else {
                m_doc.BeginRedact(
                    {static_cast<int>(std::lround(imgPt.x)), static_cast<int>(std::lround(imgPt.y))},
                    {m_capturedW, m_capturedH});
            }
            m_editorDrawing = true;
            SetCapture(hwnd);
            PaintEditor();
            return 0;
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        if (m_editorDrawing) {
            m_editorDrawing = false;
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
            const bool committed = m_doc.Tool() == AnnotationTool::Pencil
                ? m_doc.EndPencilStroke()
                : m_doc.EndRedact();
            if (committed) {
                RebuildEditorCommittedCache();
            }
            PaintEditor();
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (m_editorDrawing) {
            m_editorDrawing = false;
            m_doc.CancelActive();
            PaintEditor();
        }
        return 0;

    case WM_KEYDOWN: {
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (wParam == VK_ESCAPE) {
            CloseEditor();
            return 0;
        }
        if (wParam == VK_RETURN) {
            CopyEditorImageToClipboard(false);
            CloseEditor();
            return 0;
        }
        if (ctrl && wParam == 'Z') {
            const bool changed = shift ? m_doc.Redo() : m_doc.Undo();
            if (changed) {
                RebuildEditorCommittedCache();
                PaintEditor();
            }
            return 0;
        }
        if (ctrl && wParam == 'Y') {
            if (m_doc.Redo()) {
                RebuildEditorCommittedCache();
                PaintEditor();
            }
            return 0;
        }
        if (ctrl && wParam == 'C') {
            CopyEditorImageToClipboard(true);
            return 0;
        }
        if (ctrl && wParam == 'S') {
            const std::vector<uint8_t> finalPixels = RenderAnnotatedImage(
                m_capturedPixels, m_capturedW, m_capturedH, m_doc, false);
            static_cast<void>(SaveBgraWithDialog(hwnd, finalPixels, m_capturedW, m_capturedH));
            return 0;
        }
        if (!ctrl) {
            if (wParam == 'P' || wParam == '1') {
                m_doc.SetTool(AnnotationTool::Pencil);
                RebuildEditorToolbarHits();
                PaintEditor();
                return 0;
            }
            if (wParam == 'R' || wParam == '2') {
                m_doc.SetTool(AnnotationTool::Redact);
                RebuildEditorToolbarHits();
                PaintEditor();
                return 0;
            }
            if (wParam == 'M' && m_doc.Tool() == AnnotationTool::Redact) {
                m_doc.SetRedactStyle(m_doc.CurrentRedactStyle() == RedactStyle::Solid
                        ? RedactStyle::Mosaic : RedactStyle::Solid);
                PaintEditor();
                return 0;
            }
            if (wParam == VK_OEM_4 && m_doc.Tool() == AnnotationTool::Pencil) {  // '['
                const auto cur = static_cast<int>(m_doc.StrokePreset());
                m_doc.SetStrokePreset(static_cast<StrokeWidthPreset>(std::max(0, cur - 1)));
                PaintEditor();
                return 0;
            }
            if (wParam == VK_OEM_6 && m_doc.Tool() == AnnotationTool::Pencil) {  // ']'
                const auto cur = static_cast<int>(m_doc.StrokePreset());
                m_doc.SetStrokePreset(static_cast<StrokeWidthPreset>(std::min(2, cur + 1)));
                PaintEditor();
                return 0;
            }
        }
        break;
    }

    case WM_TIMER:
        if (wParam == kEditorToastTimerId) {
            if (NowSeconds() >= m_editorCopiedToastUntil) {
                KillTimer(hwnd, kEditorToastTimerId);
                m_editorCopiedToastUntil = 0.0;
                PaintEditor();
            }
            return 0;
        }
        break;

    case WM_CLOSE:
        CloseEditor();
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
