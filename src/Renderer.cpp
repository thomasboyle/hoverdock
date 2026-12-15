#include "Renderer.h"
#include "ActiveDockPolicy.h"
#include "DeviceLostPolicy.h"
#include "DockTheme.hlsli"
#include "Profile.h"

#include <Shellapi.h>
#include <ShObjIdl.h>
#include <ShlObj.h>
#include <CommonControls.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <magnification.h>
#include <wincodec.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "glass_ps_60.h"
#include "glass_ps_66.h"
#include "glass_vs_60.h"
#include "glass_vs_66.h"
#include "icon_ps_60.h"
#include "icon_ps_66.h"
#include "icon_vs_60.h"
#include "icon_vs_66.h"
#include "blur_ps_60.h"
#include "blur_ps_66.h"
#include "blurv_ps_60.h"
#include "blurv_ps_66.h"
#include "blurh2_ps_60.h"
#include "blurh2_ps_66.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kStartTarget[] = L"dock:start";
constexpr wchar_t kSearchTarget[] = L"dock:search";
constexpr uint32_t kPsoCacheMagic = 0x314F5350U;  // "PSO1"
constexpr uint32_t kPsoCacheVersion = 1U;
constexpr size_t kMaxPsoCacheBytes = 64U * 1024U * 1024U;

struct PsoCacheHeader {
    uint32_t magic = kPsoCacheMagic;
    uint32_t version = kPsoCacheVersion;
    uint64_t shaderHash = 0;
};
static_assert(sizeof(PsoCacheHeader) == 16);

void Fnv1aUpdate(uint64_t& hash, const void* data, size_t size) noexcept {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= static_cast<uint64_t>(bytes[i]);
        hash *= 1099511628211ULL;
    }
}

std::wstring PsoCachePath(D3D_SHADER_MODEL shaderModel) {
    std::wstring dir;
    const DWORD needed = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (needed > 1) {
        dir.resize(needed);
        const DWORD copied = GetEnvironmentVariableW(L"LOCALAPPDATA", dir.data(), needed);
        if (copied > 0 && copied < needed) {
            dir.resize(copied);
        } else {
            dir.clear();
        }
    }
    if (dir.empty()) {
        PWSTR base = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &base)) ||
            base == nullptr) {
            return {};
        }
        dir.assign(base);
        CoTaskMemFree(base);
    }
    dir += L"\\Hoverdock";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + (shaderModel == D3D_SHADER_MODEL_6_6
        ? L"\\pso-cache-sm66.bin"
        : L"\\pso-cache-sm60.bin");
}

bool ReadPsoCacheFile(const std::wstring& path, uint64_t expectedHash,
    std::vector<uint8_t>& outBytes) {
    outBytes.clear();
    if (path.empty()) {
        return false;
    }
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER fileSize{};
    if (GetFileSizeEx(file, &fileSize) == FALSE ||
        fileSize.QuadPart <= static_cast<LONGLONG>(sizeof(PsoCacheHeader)) ||
        fileSize.QuadPart > static_cast<LONGLONG>(kMaxPsoCacheBytes)) {
        CloseHandle(file);
        return false;
    }
    const auto totalBytes = static_cast<DWORD>(fileSize.QuadPart);
    outBytes.resize(totalBytes);
    DWORD bytesRead = 0;
    const BOOL ok = ReadFile(file, outBytes.data(), totalBytes, &bytesRead, nullptr);
    CloseHandle(file);
    if (ok == FALSE || bytesRead != totalBytes) {
        outBytes.clear();
        return false;
    }
    PsoCacheHeader header{};
    std::memcpy(&header, outBytes.data(), sizeof(header));
    if (header.magic != kPsoCacheMagic || header.version != kPsoCacheVersion ||
        header.shaderHash != expectedHash) {
        outBytes.clear();
        return false;
    }
    return true;
}

void WritePsoCacheFileAsync(std::wstring path, std::vector<uint8_t> bytes) {
    if (path.empty() || bytes.size() <= sizeof(PsoCacheHeader) ||
        bytes.size() > kMaxPsoCacheBytes) {
        return;
    }
    std::thread([path = std::move(path), bytes = std::move(bytes)]() {
        const std::wstring tempPath = path + L".tmp";
        HANDLE file = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return;
        }
        const auto totalBytes = static_cast<DWORD>(bytes.size());
        DWORD written = 0;
        const bool ok =
            WriteFile(file, bytes.data(), totalBytes, &written, nullptr) != FALSE &&
            written == totalBytes;
        CloseHandle(file);
        if (!ok || MoveFileExW(tempPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) == FALSE) {
            DeleteFileW(tempPath.c_str());
        }
    }).detach();
}

UINT16 TextureArraySize(UINT arraySize) {
    return static_cast<UINT16>(std::min(arraySize, static_cast<UINT>(UINT16_MAX)));
}

class ComApartment {
public:
    ComApartment()
        : m_result(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {
    }

    ~ComApartment() {
        if (m_result == S_OK) {
            CoUninitialize();
        }
    }

private:
    HRESULT m_result = E_FAIL;
};

class DeviceLostException final : public std::runtime_error {
public:
    DeviceLostException(HRESULT operationResult, HRESULT reason, const char* operation)
        : std::runtime_error(std::string(operation) + " failed due to GPU device loss (HRESULT " +
              std::to_string(static_cast<unsigned long>(operationResult)) + ", reason " +
              std::to_string(static_cast<unsigned long>(reason)) + ")") {}
};

[[noreturn]] void ThrowFailure(HRESULT result, const char* operation) {
    throw std::runtime_error(std::string(operation) + " failed (HRESULT " +
        std::to_string(static_cast<unsigned long>(result)) + ")");
}

D3D12_HEAP_PROPERTIES HeapProperties(D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES properties{};
    properties.Type = type;
    properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    properties.CreationNodeMask = 1;
    properties.VisibleNodeMask = 1;
    return properties;
}

D3D12_RESOURCE_DESC BufferDescription(UINT64 size) {
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Alignment = 0;
    description.Width = size;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.Format = DXGI_FORMAT_UNKNOWN;
    description.SampleDesc.Count = 1;
    description.SampleDesc.Quality = 0;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    description.Flags = D3D12_RESOURCE_FLAG_NONE;
    return description;
}

D3D12_RESOURCE_DESC TextureDescription(UINT width, UINT height, UINT16 arraySize = 1) {
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = width;
    description.Height = height;
    description.DepthOrArraySize = arraySize;
    description.MipLevels = 1;
    description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.SampleDesc.Quality = 0;
    description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    description.Flags = D3D12_RESOURCE_FLAG_NONE;
    return description;
}

D3D12_RASTERIZER_DESC RasterizerDescription() {
    D3D12_RASTERIZER_DESC description{};
    description.FillMode = D3D12_FILL_MODE_SOLID;
    description.CullMode = D3D12_CULL_MODE_NONE;
    description.FrontCounterClockwise = FALSE;
    description.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
    description.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
    description.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
    description.DepthClipEnable = TRUE;
    description.MultisampleEnable = FALSE;
    description.AntialiasedLineEnable = FALSE;
    description.ForcedSampleCount = 0;
    description.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    return description;
}

D3D12_BLEND_DESC PremultipliedBlendDescription() {
    D3D12_BLEND_DESC description{};
    description.AlphaToCoverageEnable = FALSE;
    description.IndependentBlendEnable = FALSE;
    D3D12_RENDER_TARGET_BLEND_DESC& target = description.RenderTarget[0];
    target.BlendEnable = TRUE;
    target.LogicOpEnable = FALSE;
    target.SrcBlend = D3D12_BLEND_ONE;
    target.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    target.BlendOp = D3D12_BLEND_OP_ADD;
    target.SrcBlendAlpha = D3D12_BLEND_ONE;
    target.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    target.LogicOp = D3D12_LOGIC_OP_NOOP;
    target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    return description;
}

UINT IconAtlasExtent(UINT displayExtent) {
    const UINT doubled = displayExtent > 128U ? 256U : displayExtent * 2U;
    return std::min(256U, std::max(1U, doubled));
}

UINT IconSourceExtent(UINT displayExtent) {
    return std::min(256U, std::max(128U, IconAtlasExtent(displayExtent)));
}

BITMAPV5HEADER IconBitmapHeader(UINT width, UINT height) {
    BITMAPV5HEADER header{};
    header.bV5Size = sizeof(header);
    header.bV5Width = static_cast<LONG>(width);
    header.bV5Height = -static_cast<LONG>(height);
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00ff0000U;
    header.bV5GreenMask = 0x0000ff00U;
    header.bV5BlueMask = 0x000000ffU;
    header.bV5AlphaMask = 0xff000000U;
    header.bV5CSType = LCS_sRGB;
    return header;
}

// Explicit sRGB V5 DIB for desktop / panel capture - avoids GDI probing the
// default ICM profile (GetFileAttributesW / IcmGetDefaultCamp) on every create.
BITMAPV5HEADER CaptureDibHeader(UINT width, UINT height) {
    return IconBitmapHeader(width, height);
}


void ClearTransparentRgb(std::vector<uint8_t>& pixels) {
    for (size_t index = 0; index + 3 < pixels.size(); index += 4) {
        if (pixels[index + 3] == 0) {
            pixels[index] = 0;
            pixels[index + 1] = 0;
            pixels[index + 2] = 0;
        }
    }
}

bool HasAnyNonZeroAlpha(const std::vector<uint8_t>& pixels) {
    for (size_t index = 3; index < pixels.size(); index += 4) {
        if (pixels[index] != 0) {
            return true;
        }
    }
    return false;
}

bool LooksPremultiplied(const std::vector<uint8_t>& pixels) {
    size_t partial = 0;
    size_t exceeds = 0;
    for (size_t index = 0; index + 3 < pixels.size(); index += 4) {
        const unsigned alpha = pixels[index + 3];
        if (alpha == 0 || alpha == 255) {
            continue;
        }
        ++partial;
        if (pixels[index] > alpha || pixels[index + 1] > alpha || pixels[index + 2] > alpha) {
            ++exceeds;
        }
    }
    return partial == 0 || exceeds * 4 <= partial;
}

void ConvertToPremultiplied(std::vector<uint8_t>& pixels) {
    if (!LooksPremultiplied(pixels)) {
        for (size_t index = 0; index + 3 < pixels.size(); index += 4) {
            const unsigned alpha = pixels[index + 3];
            pixels[index] = static_cast<uint8_t>(pixels[index] * alpha / 255U);
            pixels[index + 1] = static_cast<uint8_t>(pixels[index + 1] * alpha / 255U);
            pixels[index + 2] = static_cast<uint8_t>(pixels[index + 2] * alpha / 255U);
        }
    }
    ClearTransparentRgb(pixels);
}

bool CopyBitmapPixels(HBITMAP bitmap, std::vector<uint8_t>& out, UINT& width, UINT& height) {
    BITMAP info{};
    if (GetObjectW(bitmap, sizeof(info), &info) == 0 || info.bmWidth <= 0 || info.bmHeight == 0) {
        return false;
    }

    width = static_cast<UINT>(info.bmWidth);
    height = static_cast<UINT>(std::abs(info.bmHeight));
    out.resize(static_cast<size_t>(width) * height * 4U);

    if (info.bmBitsPixel == 32 && info.bmBits != nullptr) {
        const size_t stride = static_cast<size_t>(info.bmWidthBytes);
        if (stride < static_cast<size_t>(width) * 4U) {
            return false;
        }
        const auto* src = static_cast<const uint8_t*>(info.bmBits);
        const bool bottomUp = info.bmHeight > 0;
        for (UINT y = 0; y < height; ++y) {
            const UINT srcY = bottomUp ? (height - 1U - y) : y;
            std::memcpy(out.data() + static_cast<size_t>(y) * width * 4U, src + srcY * stride,
                static_cast<size_t>(width) * 4U);
        }
        return true;
    }

    BITMAPV5HEADER header = IconBitmapHeader(width, height);
    HDC dc = CreateCompatibleDC(nullptr);
    if (dc == nullptr) {
        return false;
    }
    const int lines = GetDIBits(dc, bitmap, 0, height, out.data(), reinterpret_cast<BITMAPINFO*>(&header),
        DIB_RGB_COLORS);
    DeleteDC(dc);
    return lines == static_cast<int>(height);
}

std::vector<uint8_t> ScalePremultipliedPixels(const std::vector<uint8_t>& source, UINT sourceWidth,
    UINT sourceHeight, UINT extent) {
    if (source.empty() || sourceWidth == 0 || sourceHeight == 0 || extent == 0) {
        return {};
    }
    if (sourceWidth > 16384 || sourceHeight > 16384 || extent > 4096 ||
        source.size() < static_cast<size_t>(sourceWidth) * sourceHeight * 4U) {
        return {};
    }

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&factory))) ||
        factory == nullptr) {
        return {};
    }

    ComPtr<IWICBitmap> bitmap;
    if (FAILED(factory->CreateBitmapFromMemory(sourceWidth, sourceHeight, GUID_WICPixelFormat32bppPBGRA,
            sourceWidth * 4U, static_cast<UINT>(source.size()), const_cast<BYTE*>(source.data()),
            &bitmap))) {
        return {};
    }

    const UINT maxDim = std::max(sourceWidth, sourceHeight);
    const UINT destWidth = std::max(1U, extent * sourceWidth / maxDim);
    const UINT destHeight = std::max(1U, extent * sourceHeight / maxDim);
    ComPtr<IWICBitmapSource> sized = bitmap;
    ComPtr<IWICBitmapScaler> scaler;
    if (destWidth != sourceWidth || destHeight != sourceHeight) {
        if (FAILED(factory->CreateBitmapScaler(&scaler))) {
            return {};
        }
        const WICBitmapInterpolationMode filter =
            destWidth < sourceWidth || destHeight < sourceHeight
            ? WICBitmapInterpolationModeFant
            : WICBitmapInterpolationModeHighQualityCubic;
        if (FAILED(scaler->Initialize(bitmap.Get(), destWidth, destHeight, filter))) {
            return {};
        }
        sized = scaler;
    }

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(sized.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
            nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return {};
    }

    std::vector<uint8_t> fitted(static_cast<size_t>(destWidth) * destHeight * 4U);
    if (FAILED(converter->CopyPixels(nullptr, destWidth * 4U, static_cast<UINT>(fitted.size()),
            fitted.data()))) {
        return {};
    }
    if (destWidth == extent && destHeight == extent) {
        return fitted;
    }

    std::vector<uint8_t> canvas(static_cast<size_t>(extent) * extent * 4U, 0);
    const UINT offsetX = (extent - destWidth) / 2U;
    const UINT offsetY = (extent - destHeight) / 2U;
    for (UINT y = 0; y < destHeight; ++y) {
        std::memcpy(canvas.data() + ((offsetY + y) * extent + offsetX) * 4U,
            fitted.data() + static_cast<size_t>(y) * destWidth * 4U,
            static_cast<size_t>(destWidth) * 4U);
    }
    return canvas;
}

std::vector<uint8_t> RasterizeIconGdi(HICON icon, UINT extent) {
    BITMAPV5HEADER header = IconBitmapHeader(extent, extent);
    HDC screen = GetDC(nullptr);
    if (screen == nullptr) {
        return {};
    }
    HDC memory = CreateCompatibleDC(screen);
    void* bitmapBits = nullptr;
    HBITMAP bitmap = CreateDIBSection(screen, reinterpret_cast<BITMAPINFO*>(&header), DIB_RGB_COLORS,
        &bitmapBits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (memory == nullptr || bitmap == nullptr || bitmapBits == nullptr) {
        if (memory != nullptr) {
            DeleteDC(memory);
        }
        if (bitmap != nullptr) {
            DeleteObject(bitmap);
        }
        return {};
    }

    const HGDIOBJ previous = SelectObject(memory, bitmap);
    if (previous == nullptr || previous == HGDI_ERROR) {
        DeleteObject(bitmap);
        DeleteDC(memory);
        return {};
    }
    std::memset(bitmapBits, 0, static_cast<size_t>(extent) * static_cast<size_t>(extent) * 4U);
    const BOOL drawn = DrawIconEx(memory, 0, 0, icon, static_cast<int>(extent), static_cast<int>(extent),
        0, nullptr, DI_NORMAL);

    std::vector<uint8_t> pixels;
    if (drawn != FALSE) {
        pixels.resize(static_cast<size_t>(extent) * static_cast<size_t>(extent) * 4U);
        std::memcpy(pixels.data(), bitmapBits, pixels.size());
    }
    SelectObject(memory, previous);
    DeleteObject(bitmap);
    DeleteDC(memory);
    if (pixels.empty()) {
        return {};
    }

    if (!HasAnyNonZeroAlpha(pixels)) {
        ICONINFO info{};
        if (GetIconInfo(icon, &info) != FALSE) {
            if (info.hbmMask != nullptr) {
                UINT maskWidth = 0;
                UINT maskHeight = 0;
                std::vector<uint8_t> maskPixels;
                if (CopyBitmapPixels(info.hbmMask, maskPixels, maskWidth, maskHeight) && maskWidth > 0 &&
                    maskHeight > 0) {
                    const UINT maskRows = info.hbmColor == nullptr ? maskHeight / 2U : maskHeight;
                    if (maskRows == 0) {
                        DeleteObject(info.hbmMask);
                        if (info.hbmColor != nullptr) {
                            DeleteObject(info.hbmColor);
                        }
                        return pixels;
                    }
                    for (UINT y = 0; y < extent; ++y) {
                        const UINT maskY = std::min(maskRows - 1U, y * maskRows / extent);
                        for (UINT x = 0; x < extent; ++x) {
                            const UINT maskX = std::min(maskWidth - 1U, x * maskWidth / extent);
                            const size_t maskOffset = (static_cast<size_t>(maskY) * maskWidth + maskX) * 4U;
                            const bool transparent =
                                (maskPixels[maskOffset] | maskPixels[maskOffset + 1] |
                                    maskPixels[maskOffset + 2]) != 0;
                            const size_t offset = (static_cast<size_t>(y) * extent + x) * 4U;
                            if (transparent) {
                                pixels[offset] = 0;
                                pixels[offset + 1] = 0;
                                pixels[offset + 2] = 0;
                                pixels[offset + 3] = 0;
                            } else {
                                pixels[offset + 3] = 255;
                            }
                        }
                    }
                }
            }
            if (info.hbmColor != nullptr) {
                DeleteObject(info.hbmColor);
            }
            if (info.hbmMask != nullptr) {
                DeleteObject(info.hbmMask);
            }
        }
    }

    if (!HasAnyNonZeroAlpha(pixels)) {
        return {};
    }
    ConvertToPremultiplied(pixels);
    return pixels;
}

std::vector<uint8_t> RasterizeIcon(HICON icon, UINT extent) {
    if (icon == nullptr) {
        return {};
    }

    ComPtr<IWICImagingFactory> factory;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&factory))) &&
        factory != nullptr) {
        ComPtr<IWICBitmap> bitmap;
        if (SUCCEEDED(factory->CreateBitmapFromHICON(icon, &bitmap)) && bitmap != nullptr) {
            UINT width = 0;
            UINT height = 0;
            if (SUCCEEDED(bitmap->GetSize(&width, &height)) && width > 0 && height > 0) {
                ComPtr<IWICFormatConverter> converter;
                if (SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
                    SUCCEEDED(converter->Initialize(bitmap.Get(), GUID_WICPixelFormat32bppBGRA,
                        WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                    std::vector<uint8_t> source(static_cast<size_t>(width) * height * 4U);
                    if (SUCCEEDED(converter->CopyPixels(nullptr, width * 4U,
                            static_cast<UINT>(source.size()), source.data()))) {
                        ConvertToPremultiplied(source);
                        std::vector<uint8_t> scaled = ScalePremultipliedPixels(source, width, height, extent);
                        if (!scaled.empty()) {
                            return scaled;
                        }
                    }
                }
            }
        }
    }

    return RasterizeIconGdi(icon, extent);
}

std::vector<uint8_t> RasterizeBitmap(HBITMAP sourceBitmap, UINT extent) {
    if (sourceBitmap == nullptr) {
        return {};
    }

    UINT width = 0;
    UINT height = 0;
    std::vector<uint8_t> source;
    if (!CopyBitmapPixels(sourceBitmap, source, width, height) || !HasAnyNonZeroAlpha(source)) {
        return {};
    }
    ConvertToPremultiplied(source);
    return ScalePremultipliedPixels(source, width, height, extent);
}

// Start/Search tiles: Start is the authentic Windows 11 logo (four flat panes,
// narrow cross gap, rounded outer silhouette, blue gradient) with no rim or
// glow - pure mark on transparency; Search is a charcoal two-tone magnifier
// with a solid white rim + soft outer glow. Buffers are premultiplied for the
// (ONE, INV_SRC_ALPHA) icon blend. Search grays stay neutral so byte order is
// moot there; Start writes explicit BGRA bytes (B first) to match the WIC
// BGRA / B8G8R8A8 atlas. Full color is intentional: DockApp leaves these two
// icons non-adaptive so they keep their own colors on any wallpaper.
float GlyphClamp01(float value) {
    return value < 0.0F ? 0.0F : (value > 1.0F ? 1.0F : value);
}

float GlyphSmoothstep(float edge0, float edge1, float value) {
    const float t = GlyphClamp01((value - edge0) / (edge1 - edge0));
    return t * t * (3.0F - 2.0F * t);
}

float SdRoundedBox(float px, float py, float halfX, float halfY, float radius) {
    const float qx = std::fabs(px) - (halfX - radius);
    const float qy = std::fabs(py) - (halfY - radius);
    const float ax = qx > 0.0F ? qx : 0.0F;
    const float ay = qy > 0.0F ? qy : 0.0F;
    const float outside = std::sqrt(ax * ax + ay * ay);
    const float maxQ = qx > qy ? qx : qy;
    const float inside = maxQ < 0.0F ? maxQ : 0.0F;
    return outside + inside - radius;
}

float SdCapsule(float px, float py, float ax, float ay, float bx, float by, float radius) {
    const float pax = px - ax;
    const float pay = py - ay;
    const float bax = bx - ax;
    const float bay = by - ay;
    const float denom = bax * bax + bay * bay;
    float h = denom > 0.0F ? (pax * bax + pay * bay) / denom : 0.0F;
    h = GlyphClamp01(h);
    const float dx = pax - bax * h;
    const float dy = pay - bay * h;
    return std::sqrt(dx * dx + dy * dy) - radius;
}

void CompositeGlyphPixel(std::vector<uint8_t>& pixels, UINT extent, int x, int y, float darkShade,
    float darkCoverage, float whiteCoverage) {
    darkCoverage = GlyphClamp01(darkCoverage);
    whiteCoverage = GlyphClamp01(whiteCoverage);
    const float uncovered = 1.0F - darkCoverage;
    const float alpha = darkCoverage + whiteCoverage * uncovered;
    if (alpha <= 0.003F) {
        return;
    }
    const float premul = darkShade * darkCoverage + 255.0F * whiteCoverage * uncovered;
    const size_t offset = (static_cast<size_t>(y) * extent + static_cast<UINT>(x)) * 4U;
    const unsigned char channel = static_cast<unsigned char>(std::lround(GlyphClamp01(premul / 255.0F) * 255.0F));
    // Neutral gray: identical in every channel so RGB/BGRA order cannot shift hue.
    pixels[offset] = channel;
    pixels[offset + 1] = channel;
    pixels[offset + 2] = channel;
    pixels[offset + 3] = static_cast<unsigned char>(std::lround(GlyphClamp01(alpha) * 255.0F));
}

std::vector<uint8_t> CreateStartGlyph(UINT extent) {
    // Authentic Windows 11 Start button geometry (from the 400-unit official
    // artwork): four flat panes, narrow cross gap, rounded outer silhouette
    // with sharp inner corners, blue gradient, no rim or glow. Maximized to
    // ~0.81 of the texture so it reads as large as a normal app icon.
    const float extentF = static_cast<float>(extent);
    const float total = extentF * 0.810F;
    const float gap = total * 0.0275F;
    const float cell = (total - gap) / 2.0F;
    const float gridLeft = (extentF - total) / 2.0F;
    const float gridTop = (extentF - total) / 2.0F;
    const float outerR = total * 0.0495F;
    const float aa = std::max(0.75F, extentF / 112.0F);
    const float half = cell / 2.0F;
    const float centerX = gridLeft + total / 2.0F;
    const float centerY = gridTop + total / 2.0F;

    std::vector<uint8_t> pixels(static_cast<size_t>(extent) * static_cast<size_t>(extent) * 4U, 0);
    for (int y = 0; y < static_cast<int>(extent); ++y) {
        for (int x = 0; x < static_cast<int>(extent); ++x) {
            const float px = static_cast<float>(x) + 0.5F;
            const float py = static_cast<float>(y) + 0.5F;
            // Union of the four sharp panes, intersected with the rounded
            // outer silhouette: sharp cross gap, rounded outer corners.
            float panes = 1e9F;
            for (int row = 0; row < 2; ++row) {
                for (int col = 0; col < 2; ++col) {
                    const float cx = gridLeft + col * (cell + gap) + half;
                    const float cy = gridTop + row * (cell + gap) + half;
                    const float d = SdRoundedBox(px - cx, py - cy, half, half, 0.0F);
                    panes = d < panes ? d : panes;
                }
            }
            const float outer = SdRoundedBox(px - centerX, py - centerY, total / 2.0F, total / 2.0F, outerR);
            const float nearest = panes > outer ? panes : outer;
            // No rim or glow: pure mark, AA only.
            const float darkClamped = GlyphClamp01(1.0F - GlyphSmoothstep(-aa, aa, nearest));
            if (darkClamped <= 0.003F) {
                continue;
            }
            // Official blue gradient: light icy top to #0078D3 bottom.
            const float shadeT = GlyphClamp01((py - gridTop) / total);
            const float blueR = 77.0F + (0.0F - 77.0F) * shadeT;
            const float blueG = 196.0F + (120.0F - 196.0F) * shadeT;
            const float blueB = 238.0F + (211.0F - 238.0F) * shadeT;
            const size_t offset = (static_cast<size_t>(y) * extent + static_cast<UINT>(x)) * 4U;
            pixels[offset] = static_cast<unsigned char>(std::lround(GlyphClamp01(blueB * darkClamped / 255.0F) * 255.0F));
            pixels[offset + 1] = static_cast<unsigned char>(std::lround(GlyphClamp01(blueG * darkClamped / 255.0F) * 255.0F));
            pixels[offset + 2] = static_cast<unsigned char>(std::lround(GlyphClamp01(blueR * darkClamped / 255.0F) * 255.0F));
            pixels[offset + 3] = static_cast<unsigned char>(std::lround(darkClamped * 255.0F));
        }
    }
    return pixels;
}

std::vector<uint8_t> CreateSearchGlyph(UINT extent) {
    const float extentF = static_cast<float>(extent);
    // Maximized: lens+handle union spans ~0.82 of the texture (same visual
    // weight as the Start tile and normal app icons). Center re-tuned to
    // 0.405 so the larger union stays centered with glow margin intact.
    const float cx = extentF * 0.405F;
    const float cy = extentF * 0.405F;
    const float outerR = extentF * 0.315F;
    const float innerR = extentF * 0.249F;
    const float stroke = std::max(1.5F, extentF * 0.020F);
    const float glow = std::max(2.0F, extentF * 0.035F);
    const float aa = std::max(0.75F, extentF / 112.0F);
    static constexpr float kDiag = 0.70710678F;
    const float handleOuterR = extentF * 0.077F;
    const float handleInnerR = std::max(1.0F, handleOuterR - stroke);
    const float hx0 = cx + kDiag * outerR * 0.30F;
    const float hy0 = cy + kDiag * outerR * 0.30F;
    const float hx1 = cx + kDiag * (outerR + extentF * 0.292F);
    const float hy1 = cy + kDiag * (outerR + extentF * 0.292F);
    const float ix0 = cx + kDiag * innerR * 0.20F;
    const float iy0 = cy + kDiag * innerR * 0.20F;

    std::vector<uint8_t> pixels(static_cast<size_t>(extent) * static_cast<size_t>(extent) * 4U, 0);
    for (int y = 0; y < static_cast<int>(extent); ++y) {
        for (int x = 0; x < static_cast<int>(extent); ++x) {
            const float px = static_cast<float>(x) + 0.5F;
            const float py = static_cast<float>(y) + 0.5F;
            const float dx = px - cx;
            const float dy = py - cy;
            const float lensOuter = std::sqrt(dx * dx + dy * dy) - outerR;
            const float lensInner = std::sqrt(dx * dx + dy * dy) - innerR;
            const float handleOuter =
                SdCapsule(px, py, hx0, hy0, hx1, hy1, handleOuterR);
            const float handleInner =
                SdCapsule(px, py, ix0, iy0, hx1, hy1, handleInnerR);
            const float whiteDist = lensOuter < handleOuter ? lensOuter : handleOuter;
            const float darkDist = lensInner < handleInner ? lensInner : handleInner;
            const float darkCoverage = 1.0F - GlyphSmoothstep(-aa, aa, darkDist);
            float whiteSolid = 1.0F - GlyphSmoothstep(-aa, aa, whiteDist);
            float glowAlpha = 0.0F;
            if (whiteDist > 0.0F && whiteDist < glow) {
                const float u = 1.0F - whiteDist / glow;
                glowAlpha = u * u * 0.55F;
            }
            const float whiteCoverage = whiteSolid > glowAlpha ? whiteSolid : glowAlpha;
            if (darkCoverage <= 0.003F && whiteCoverage <= 0.003F) {
                continue;
            }
            const float shadeT = GlyphClamp01((py - (cy - innerR)) / (2.0F * innerR));
            const float darkShade = 68.0F + (34.0F - 68.0F) * shadeT;
            CompositeGlyphPixel(pixels, extent, x, y, darkShade, darkCoverage, whiteCoverage);
        }
    }
    return pixels;
}

std::vector<uint8_t> CreateDockGlyph(const std::wstring& target, UINT extent) {
    if (target == kStartTarget) {
        return CreateStartGlyph(extent);
    }
    if (target == kSearchTarget) {
        return CreateSearchGlyph(extent);
    }
    return {};
}

HBITMAP SafeShellImageBitmap(const wchar_t* target, UINT sourceExtent, SIIGBF flags) noexcept {
    // SEH guard: shell image extraction runs third-party handler code
    // in-process (notably on the background refresh worker triggered after a
    // click). A corrupt handler must not take the dock down. This helper uses
    // only POD/raw pointers so it can legally use __try (C2712); references
    // intentionally leak on a fault and the caller falls through.
    __try {
        IShellItem* item = nullptr;
        if (FAILED(SHCreateItemFromParsingName(target, nullptr, IID_PPV_ARGS(&item))) ||
            item == nullptr) {
            return nullptr;
        }
        IShellItemImageFactory* factory = nullptr;
        const HRESULT queried = item->QueryInterface(IID_PPV_ARGS(&factory));
        item->Release();
        if (FAILED(queried) || factory == nullptr) {
            return nullptr;
        }
        SIZE size{static_cast<LONG>(sourceExtent), static_cast<LONG>(sourceExtent)};
        HBITMAP bitmap = nullptr;
        const HRESULT imaged = factory->GetImage(size, flags, &bitmap);
        factory->Release();
        if (FAILED(imaged) || bitmap == nullptr) {
            return nullptr;
        }
        return bitmap;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

HICON SafeSystemImageListIcon(int iconIndex) noexcept {
    __try {
        IImageList* imageList = nullptr;
        if (FAILED(SHGetImageList(SHIL_JUMBO, IID_PPV_ARGS(&imageList)))) {
            if (FAILED(SHGetImageList(SHIL_EXTRALARGE, IID_PPV_ARGS(&imageList)))) {
                return nullptr;
            }
        }
        if (imageList == nullptr) {
            return nullptr;
        }
        HICON icon = nullptr;
        const HRESULT got = imageList->GetIcon(iconIndex, ILD_TRANSPARENT, &icon);
        imageList->Release();
        if (FAILED(got) || icon == nullptr) {
            return nullptr;
        }
        return icon;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

std::vector<uint8_t> ExtractShellItemImage(const std::wstring& target, UINT sourceExtent,
    UINT displayExtent, SIIGBF flags) {
    HBITMAP bitmap = SafeShellImageBitmap(target.c_str(), sourceExtent, flags);
    if (bitmap == nullptr) {
        return {};
    }
    const std::vector<uint8_t> pixels = RasterizeBitmap(bitmap, displayExtent);
    DeleteObject(bitmap);
    return pixels;
}

std::vector<uint8_t> ExtractShellItemImage(const std::wstring& target, UINT sourceExtent,
    UINT displayExtent) {
    const std::array<SIIGBF, 2> flagSets = {
        static_cast<SIIGBF>(SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK),
        static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK),
    };
    for (const SIIGBF flags : flagSets) {
        const std::vector<uint8_t> pixels = ExtractShellItemImage(target, sourceExtent, displayExtent, flags);
        if (!pixels.empty()) {
            return pixels;
        }
    }
    return {};
}

DWORD_PTR SafeShellFileInfo(const wchar_t* target, DWORD fileAttributes,
    SHFILEINFOW* information, UINT flags) noexcept {
    // Shell icon lookup executes third-party handler code in-process; a corrupt
    // handler must not take the dock down. SHFILEINFOW is POD, so it can cross
    // the SEH boundary safely. Overlays are deliberately never requested: the
    // overlay manager has faulted here before, and the overlay index is never
    // consumed (only hIcon is rasterized).
    __try {
        return SHGetFileInfoW(target, fileAttributes, information, sizeof(SHFILEINFOW), flags);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

std::vector<uint8_t> ExtractSystemImageListIcon(const std::wstring& target, UINT displayExtent) {
    SHFILEINFOW information{};
    if (SafeShellFileInfo(target.c_str(), FILE_ATTRIBUTE_NORMAL, &information,
            SHGFI_SYSICONINDEX) == 0) {
        return {};
    }

    HICON icon = SafeSystemImageListIcon(information.iIcon);
    if (icon == nullptr) {
        return {};
    }
    const std::vector<uint8_t> pixels = RasterizeIcon(icon, displayExtent);
    DestroyIcon(icon);
    return pixels;
}

std::vector<uint8_t> ExtractExecutableIcon(const std::wstring& target, UINT sourceExtent,
    UINT displayExtent) {
    if (target.empty() || target.rfind(L"shell:", 0) == 0) {
        return {};
    }

    const DWORD attributes = GetFileAttributesW(target.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return {};
    }

    const int sourceSize = static_cast<int>(sourceExtent);
    HICON icon = nullptr;
    UINT iconId = 0;
    if (PrivateExtractIconsW(target.c_str(), 0, sourceSize, sourceSize, &icon, &iconId, 1,
            LR_DEFAULTCOLOR) > 0 &&
        icon != nullptr) {
        const std::vector<uint8_t> pixels = RasterizeIcon(icon, displayExtent);
        DestroyIcon(icon);
        if (!pixels.empty()) {
            return pixels;
        }
    }

    HICON largeIcon = nullptr;
    const UINT extracted = ExtractIconExW(target.c_str(), 0, &largeIcon, nullptr, 1);
    if (extracted > 0 && largeIcon != nullptr) {
        const std::vector<uint8_t> pixels = RasterizeIcon(largeIcon, displayExtent);
        DestroyIcon(largeIcon);
        if (!pixels.empty()) {
            return pixels;
        }
    }

    return {};
}

std::vector<uint8_t> ExtractShellFallbackIcon(const std::wstring& target, UINT displayExtent) {
    SHFILEINFOW information{};
    if (SafeShellFileInfo(target.c_str(), FILE_ATTRIBUTE_NORMAL, &information,
            SHGFI_ICON | SHGFI_LARGEICON) == 0 || information.hIcon == nullptr) {
        return {};
    }
    const std::vector<uint8_t> pixels = RasterizeIcon(information.hIcon, displayExtent);
    DestroyIcon(information.hIcon);
    return pixels;
}

std::vector<uint8_t> ExtractIconPixelsImpl(const std::wstring& target, UINT sourceExtent,
    UINT displayExtent) {
    ComApartment apartment;
    std::vector<uint8_t> pixels = CreateDockGlyph(target, displayExtent);
    if (!pixels.empty()) {
        return pixels;
    }
    pixels = ExtractShellItemImage(target, sourceExtent, displayExtent);
    if (!pixels.empty()) {
        return pixels;
    }
    pixels = ExtractSystemImageListIcon(target, displayExtent);
    if (!pixels.empty()) {
        return pixels;
    }
    pixels = ExtractExecutableIcon(target, sourceExtent, displayExtent);
    if (!pixels.empty()) {
        return pixels;
    }
    pixels = ExtractShellFallbackIcon(target, displayExtent);
    if (!pixels.empty()) {
        return pixels;
    }

    SHFILEINFOW information{};
    if (SafeShellFileInfo(target.c_str(), FILE_ATTRIBUTE_NORMAL, &information,
            SHGFI_ICON | SHGFI_LARGEICON | SHGFI_USEFILEATTRIBUTES) != 0 &&
        information.hIcon != nullptr) {
        pixels = RasterizeIcon(information.hIcon, displayExtent);
        DestroyIcon(information.hIcon);
    }
    return pixels;
}

std::vector<uint8_t> ExtractIconPixelsFromCandidates(const std::vector<std::wstring>& candidates,
    UINT sourceExtent, UINT displayExtent) {
    for (const std::wstring& candidate : candidates) {
        const std::vector<uint8_t> pixels = ExtractIconPixelsImpl(candidate, sourceExtent, displayExtent);
        if (!pixels.empty()) {
            return pixels;
        }
    }
    return {};
}

const D3D12_SHADER_BYTECODE Shader(const unsigned char* bytes, size_t size) {
    return {bytes, size};
}

// Table 0: [iconAtlas, backdrop, blurTemp, null]; Table 1: [iconAtlas, backdrop, null, blurTemp2].
void InitDualSrvTables(ID3D12Device* device, UINT descriptorSize, ID3D12DescriptorHeap* heap,
    ID3D12Resource* iconAtlas, UINT iconCount, ID3D12Resource* backdrop,
    ID3D12Resource* blurTemp, ID3D12Resource* blurTemp2) {
    D3D12_SHADER_RESOURCE_VIEW_DESC arrayDesc{};
    arrayDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    arrayDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    arrayDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    arrayDesc.Texture2DArray.MipLevels = 1;
    arrayDesc.Texture2DArray.ArraySize = std::max(iconCount, 1U);

    D3D12_SHADER_RESOURCE_VIEW_DESC texDesc{};
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    texDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    texDesc.Texture2D.MipLevels = 1;

    const D3D12_CPU_DESCRIPTOR_HANDLE start = heap->GetCPUDescriptorHandleForHeapStart();
    ID3D12Resource* const slots[8] = {
        iconAtlas, backdrop, blurTemp, nullptr,
        iconAtlas, backdrop, nullptr, blurTemp2,
    };
    for (UINT i = 0; i < 8; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE dst = start;
        dst.ptr += static_cast<SIZE_T>(i) * descriptorSize;
        device->CreateShaderResourceView(slots[i], (i % 4 == 0) ? &arrayDesc : &texDesc, dst);
    }
}

void RecordFrostBlur(ID3D12GraphicsCommandList* cmd, float frostAmt,
    D3D12_CPU_DESCRIPTOR_HANDLE rtvBase, UINT rtvStride,
    D3D12_GPU_DESCRIPTOR_HANDLE srvTable0, UINT srvStride,
    ID3D12Resource* temp1, bool& temp1IsSrv, ID3D12Resource* temp2, bool& temp2IsSrv,
    ID3D12PipelineState* h1Pso, ID3D12PipelineState* vPso, ID3D12PipelineState* h2Pso,
    bool finalVPass = false, const D3D12_RECT* hScissor = nullptr,
    const D3D12_RECT* vScissor = nullptr) {
    D3D12_GPU_DESCRIPTOR_HANDLE srvTable1 = srvTable0;
    srvTable1.ptr += 4ULL * srvStride;

    auto pass = [&](ID3D12Resource* target, bool& isSrv, SIZE_T rtvOffset,
                    D3D12_GPU_DESCRIPTOR_HANDLE table, ID3D12PipelineState* pso) {
        if (isSrv) {
            D3D12_RESOURCE_BARRIER toRt{};
            toRt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toRt.Transition.pResource = target;
            toRt.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            toRt.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            toRt.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            cmd->ResourceBarrier(1, &toRt);
            isSrv = false;
        }
        cmd->SetGraphicsRootDescriptorTable(2, table);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvBase;
        rtv.ptr += rtvOffset * rtvStride;
        cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cmd->SetPipelineState(pso);
        cmd->DrawInstanced(3, 1, 0, 0);

        D3D12_RESOURCE_BARRIER toSrv{};
        toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrv.Transition.pResource = target;
        toSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cmd->ResourceBarrier(1, &toSrv);
        isSrv = true;
    };

    const int extraPairs = static_cast<int>(std::lround(
        std::clamp((frostAmt - 0.5F) * 2.0F, 0.0F, 1.0F) * 4.0F));
    if (extraPairs == 0 && hScissor != nullptr) {
        cmd->RSSetScissorRects(1, hScissor);
    }
    pass(temp1, temp1IsSrv, 0, srvTable1, h1Pso);
    for (int pair = 0; pair < extraPairs; ++pair) {
        pass(temp2, temp2IsSrv, 1, srvTable0, vPso);
        pass(temp1, temp1IsSrv, 0, srvTable1, h2Pso);
    }
    if (finalVPass) {
        if (extraPairs == 0 && vScissor != nullptr) {
            cmd->RSSetScissorRects(1, vScissor);
        }
        pass(temp2, temp2IsSrv, 1, srvTable0, vPso);
    }
}

}  // namespace

void Renderer::BeginDeviceCreation(HWND notifyWindow, UINT notifyMessage) {
    {
        const std::lock_guard lock(m_deviceNotifyMutex);
        if (notifyWindow != nullptr && notifyMessage != 0) {
            m_deviceNotifyWindow = notifyWindow;
            m_deviceNotifyMessage = notifyMessage;
        }
    }
    if (!m_deviceCreation.valid() && m_device == nullptr) {
        {
            const std::lock_guard lock(m_deviceNotifyMutex);
            m_deviceCreationDone = false;
        }
        m_deviceCreation = std::async(std::launch::async, [this] {
            struct NotifyGuard {
                Renderer* self = nullptr;
                ~NotifyGuard() {
                    HWND window = nullptr;
                    UINT message = 0;
                    {
                        const std::lock_guard lock(self->m_deviceNotifyMutex);
                        self->m_deviceCreationDone = true;
                        window = self->m_deviceNotifyWindow;
                        message = self->m_deviceNotifyMessage;
                    }
                    if (window != nullptr && message != 0 && IsWindow(window) != FALSE) {
                        PostMessageW(window, message, 0, 0);
                    }
                }
            } guard{this};
            CreateDevice();
            CreateFrameResources();
            CreateRootSignatureAndPipelines();
        });
    }
}

void Renderer::Check(HRESULT result, const char* operation) {
    if (SUCCEEDED(result)) {
        return;
    }
    const HRESULT removedReason =
        m_device != nullptr ? m_device->GetDeviceRemovedReason() : S_OK;
    if (device_lost_policy::IsDeviceLost(
            static_cast<uint32_t>(result),
            static_cast<uint32_t>(removedReason))) {
        const HRESULT effectiveReason = static_cast<HRESULT>(
            device_lost_policy::EffectiveDeviceLostReason(
                static_cast<uint32_t>(result),
                static_cast<uint32_t>(removedReason)));
        MarkDeviceLost(effectiveReason);
        throw DeviceLostException(result, effectiveReason, operation);
    }
    ThrowFailure(result, operation);
}

void Renderer::MarkDeviceLost(HRESULT reason) noexcept {
    m_deviceLost.store(true, std::memory_order_release);
    HWND window = nullptr;
    UINT message = 0;
    {
        const std::lock_guard lock(m_deviceNotifyMutex);
        if (m_deviceLostReason == S_OK && FAILED(reason)) {
            m_deviceLostReason = reason;
        }
        if (m_deviceInitialized && !m_deviceLostNotified &&
            m_deviceNotifyWindow != nullptr && m_deviceLostMessage != 0) {
            m_deviceLostNotified = true;
            window = m_deviceNotifyWindow;
            message = m_deviceLostMessage;
        }
    }
    if (window != nullptr && message != 0 && IsWindow(window) != FALSE) {
        PostMessageW(window, message, 0, 0);
    }
}

bool Renderer::TryReadCompletedFence(UINT64& outCompleted) noexcept {
    outCompleted = 0;
    if (m_deviceLost.load(std::memory_order_acquire) || m_fence == nullptr) {
        return false;
    }
    const UINT64 completed = m_fence->GetCompletedValue();
    if (device_lost_policy::IsFenceDeviceRemoved(completed)) {
        const HRESULT reason =
            m_device != nullptr ? m_device->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED;
        MarkDeviceLost(FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED);
        return false;
    }
    outCompleted = completed;
    return true;
}

void Renderer::SetDeviceCreationNotify(HWND notifyWindow, UINT notifyMessage,
    UINT lostMessage) noexcept {
    if (notifyWindow == nullptr || notifyMessage == 0) {
        return;
    }
    bool alreadyDone = false;
    {
        const std::lock_guard lock(m_deviceNotifyMutex);
        m_deviceNotifyWindow = notifyWindow;
        m_deviceNotifyMessage = notifyMessage;
        if (lostMessage != 0) {
            m_deviceLostMessage = lostMessage;
        }
        alreadyDone = m_deviceCreationDone;
    }
    if (alreadyDone && IsWindow(notifyWindow) != FALSE) {
        PostMessageW(notifyWindow, notifyMessage, 0, 0);
    }
}

bool Renderer::IsDeviceCreationReady() const noexcept {
    return m_deviceCreation.valid() &&
        m_deviceCreation.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

bool Renderer::IsDeviceCreationInFlight() const noexcept {
    return m_deviceCreation.valid();
}

bool Renderer::IsDeviceLost() const noexcept {
    return m_deviceLost.load(std::memory_order_acquire);
}

HRESULT Renderer::DeviceLostReason() const noexcept {
    const std::lock_guard lock(m_deviceNotifyMutex);
    return m_deviceLostReason;
}

UINT Renderer::IconAtlasExtentForDisplay(UINT displayExtent) noexcept {
    return IconAtlasExtent(std::max(1U, displayExtent));
}

void Renderer::ResetDevice() noexcept {
    if (m_deviceCreation.valid()) {
        try {
            m_deviceCreation.get();
        } catch (...) {
        }
    }
    {
        const std::lock_guard lock(m_deviceNotifyMutex);
        m_deviceInitialized = false;
        m_deviceCreationDone = false;
    }

    if (!m_deviceLost.load(std::memory_order_acquire)) {
        try {
            Flush();
        } catch (...) {
        }
    }

    m_panelBakePending = false;
    m_panelBakeTag = -1;
    m_panelBakeWidth = 0;
    m_panelBakeHeight = 0;
    m_panelFenceValue = 0;
    m_panelListFence[0] = 0;
    m_panelListFence[1] = 0;
    for (auto& entry : m_panelPool) {
        entry.gpuPending = false;
        entry.gpuFence = 0;
        entry.gpuTag = -1;
    }
    ReleasePanelGlassResources();
    ReleasePanelGlassPool();
    ReleasePanelCapturePool();
    ReleasePanelPipelineResources();
    ReleaseBackdropResources();

    m_pendingUploads.clear();
    m_iconAtlas.Reset();
    m_iconCount = 0;
    m_iconAtlasCapacity = 0;
    m_iconBatchActive = false;
    m_iconAtlasRebuildPending = false;
    m_iconTextureByTarget.clear();
    m_validIconTargets.clear();
    m_stagedBatchIcons.clear();
    m_stagedBatchIcons.rehash(0);
    ++m_iconCacheSerial;

    for (FrameResource& frame : m_frames) {
        if (frame.uploadBuffer != nullptr && frame.mappedConstants != nullptr) {
            frame.uploadBuffer->Unmap(0, nullptr);
        }
        frame.mappedConstants = nullptr;
        frame.mappedIcons = nullptr;
        frame.uploadBuffer.Reset();
        frame.allocator.Reset();
        frame.fenceValue = 0;
    }
    for (ComPtr<ID3D12Resource>& backBuffer : m_backBuffers) {
        backBuffer.Reset();
    }

    m_commandList.Reset();
    m_glassPipeline.Reset();
    m_iconPipeline.Reset();
    m_blurPipeline.Reset();
    m_blurVPipeline.Reset();
    m_blurH2Pipeline.Reset();
    m_rootSignature.Reset();
    m_srvHeap.Reset();
    m_rtvHeap.Reset();
    m_rtvDescriptorSize = 0;
    m_srvDescriptorSize = 0;

    if (m_compositionVisual != nullptr) {
        static_cast<void>(m_compositionVisual->SetContent(nullptr));
    }
    if (m_compositionTarget != nullptr) {
        static_cast<void>(m_compositionTarget->SetRoot(nullptr));
    }
    if (m_compositionDevice != nullptr) {
        static_cast<void>(m_compositionDevice->Commit());
    }
    m_compositionVisual.Reset();
    m_compositionTarget.Reset();
    m_compositionDevice.Reset();
    m_contentOffsetY = 0.0F;
    m_contentOffsetValid = false;

    m_swapChain.Reset();
    if (m_frameLatencyWaitableObject != nullptr) {
        CloseHandle(m_frameLatencyWaitableObject);
        m_frameLatencyWaitableObject = nullptr;
    }
    m_fence.Reset();
    m_fenceValue = 0;
    if (m_fenceEvent != nullptr) {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }
    m_queue.Reset();
    m_device.Reset();
    m_factory.Reset();

    {
        const std::lock_guard lock(m_deviceNotifyMutex);
        m_deviceLostReason = S_OK;
        m_deviceLostNotified = false;
    }
    m_deviceLost.store(false, std::memory_order_release);
}

Renderer::~Renderer() {
    {
        const std::lock_guard lock(m_deviceNotifyMutex);
        m_deviceNotifyWindow = nullptr;
        m_deviceNotifyMessage = 0;
        m_deviceLostMessage = 0;
    }
    ResetDevice();
}

void Renderer::Initialize(HWND window, UINT width, UINT height) {
    {
        const std::lock_guard lock(m_deviceNotifyMutex);
        m_deviceInitialized = false;
    }
    m_window = window;
    m_width = std::max(width, 1U);
    m_height = std::max(height, 1U);
    m_dpiScale = static_cast<float>(std::max(GetDpiForWindow(window), 96U)) / 96.0F;
    if (m_deviceCreation.valid()) {
        m_deviceCreation.get();
    } else if (m_device == nullptr) {
        CreateDevice();
        CreateFrameResources();
        CreateRootSignatureAndPipelines();
    }
    CreateCompositionSwapChain(window, m_width, m_height);
    CreateRenderTargets();
    CreateBackdropResources();
    {
        const std::lock_guard lock(m_deviceNotifyMutex);
        m_deviceInitialized = true;
    }
}

void Renderer::Resize(UINT width, UINT height) {
    width = std::max(width, 1U);
    height = std::max(height, 1U);
    if (m_width == width && m_height == height) {
        return;
    }
    if (m_deviceLost.load(std::memory_order_acquire) || m_device == nullptr ||
        m_swapChain == nullptr) {
        return;
    }

    try {
        FlushInternal();
        for (ComPtr<ID3D12Resource>& backBuffer : m_backBuffers) {
            backBuffer.Reset();
        }
        ReleaseBackdropResources();

        const UINT flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        Check(m_swapChain->ResizeBuffers(kBufferCount, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, flags),
            "IDXGISwapChain::ResizeBuffers");
        m_width = width;
        m_height = height;
        m_dpiScale = static_cast<float>(std::max(GetDpiForWindow(m_window), 96U)) / 96.0F;
        CreateRenderTargets();
        CreateBackdropResources();
    } catch (const DeviceLostException&) {
        return;
    }
}

void Renderer::LoadIcons(const std::vector<std::wstring>& cacheKeys,
    const std::vector<std::vector<uint8_t>>& pixelBuffers, UINT iconPixelExtent) {
    static_assert(kMaximumIcons <= UINT16_MAX,
        "The maximum icon count must fit in a D3D12 texture array.");

    if (cacheKeys.size() != pixelBuffers.size()) {
        throw std::runtime_error("Icon cache keys do not match pixel buffers.");
    }
    if (cacheKeys.size() > kMaximumIcons) {
        throw std::runtime_error("The dock supports at most 512 visible icons.");
    }

    m_iconPixelExtent = IconAtlasExtent(std::max(1U, iconPixelExtent));
    UploadIcons(cacheKeys, pixelBuffers);
}

std::vector<std::vector<uint8_t>> Renderer::ExtractIconPixelBuffers(
    const std::vector<std::vector<std::wstring>>& iconCandidates, UINT iconPixelExtent) {
    ComApartment apartment;
    const UINT displayExtent = std::max(1U, iconPixelExtent);
    const UINT atlasExtent = IconAtlasExtent(displayExtent);
    const UINT sourceExtent = IconSourceExtent(displayExtent);
    std::vector<std::vector<uint8_t>> pixelBuffers;
    pixelBuffers.reserve(iconCandidates.size());
    for (const std::vector<std::wstring>& candidates : iconCandidates) {
        pixelBuffers.push_back(ExtractIconPixelsFromCandidates(candidates, sourceExtent, atlasExtent));
    }
    return pixelBuffers;
}

void Renderer::BeginIconBatch() noexcept {
    m_iconBatchActive = true;
}

void Renderer::EndIconBatch() {
    m_iconBatchActive = false;
    if (m_iconAtlasRebuildPending) {
        m_iconAtlasRebuildPending = false;
        RebuildIconAtlasFromStaged();
    }
    m_stagedBatchIcons.clear();
    m_stagedBatchIcons.rehash(0);
}

void Renderer::CancelIconBatch() noexcept {
    m_iconBatchActive = false;
    m_iconAtlasRebuildPending = false;
    m_stagedBatchIcons.clear();
    m_stagedBatchIcons.rehash(0);
}

void Renderer::RequestIconAtlasRebuild() {
    if (m_iconBatchActive) {
        m_iconAtlasRebuildPending = true;
        return;
    }
    RebuildIconAtlasFromStaged();
    m_stagedBatchIcons.clear();
    m_stagedBatchIcons.rehash(0);
}

void Renderer::UploadIcons(const std::vector<std::wstring>& targets,
    const std::vector<std::vector<uint8_t>>& pixelBuffers) {
    static_assert(kMaximumIcons <= UINT16_MAX,
        "The maximum icon count must fit in a D3D12 texture array.");

    if (targets.size() != pixelBuffers.size()) {
        throw std::runtime_error("Icon upload buffers do not match targets.");
    }
    if (targets.size() > kMaximumIcons) {
        throw std::runtime_error("The dock supports at most 512 visible icons.");
    }

    m_iconTextureByTarget.clear();
    m_validIconTargets.clear();
    m_stagedBatchIcons.clear();
    for (UINT index = 0; index < targets.size(); ++index) {
        m_iconTextureByTarget[targets[index]] = index;
        if (!pixelBuffers[index].empty()) {
            m_validIconTargets.insert(targets[index]);
            m_stagedBatchIcons[targets[index]] = pixelBuffers[index];
        }
    }
    ++m_iconCacheSerial;
    // Publish the high-water mark before a deferred rebuild. Tray and trash
    // icons are appended while the batch is open, and they must not reuse
    // slices 0..N-1 that the app icons already own.
    m_iconCount = targets.empty() ? 1U : static_cast<UINT>(targets.size());
    RequestIconAtlasRebuild();
}

UINT Renderer::NextFreeIconSlot() const noexcept {
    UINT next = m_iconCount;
    for (const auto& entry : m_iconTextureByTarget) {
        next = std::max(next, entry.second + 1U);
    }
    return next;
}

void Renderer::UpdateIconAtlasSrvs() noexcept {
    if (m_device == nullptr || m_srvHeap == nullptr || m_iconAtlas == nullptr) {
        return;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    view.Texture2DArray.MipLevels = 1;
    view.Texture2DArray.ArraySize = std::max(m_iconCount, 1U);
    D3D12_CPU_DESCRIPTOR_HANDLE iconDescriptor = m_srvHeap->GetCPUDescriptorHandleForHeapStart();
    iconDescriptor.ptr += static_cast<SIZE_T>(kIconTextureDescriptor) * m_srvDescriptorSize;
    m_device->CreateShaderResourceView(m_iconAtlas.Get(), &view, iconDescriptor);
    D3D12_CPU_DESCRIPTOR_HANDLE iconDescriptorTable1 = iconDescriptor;
    iconDescriptorTable1.ptr += static_cast<SIZE_T>(kSrvDescriptorsPerTable) * m_srvDescriptorSize;
    m_device->CreateShaderResourceView(m_iconAtlas.Get(), &view, iconDescriptorTable1);
}

void Renderer::RebuildIconAtlasFromStaged() {
    if (m_deviceLost.load(std::memory_order_acquire) || m_device == nullptr ||
        m_queue == nullptr) {
        return;
    }
    UINT iconCount = 1U;
    if (!m_iconTextureByTarget.empty()) {
        UINT maxSlot = 0;
        for (const auto& entry : m_iconTextureByTarget) {
            maxSlot = std::max(maxSlot, entry.second);
        }
        iconCount = maxSlot + 1U;
    }
    if (iconCount > kMaximumIcons) {
        throw std::runtime_error("The dock supports at most 512 visible icons.");
    }
    m_iconCount = iconCount;
    m_iconAtlasCapacity = std::min(kMaximumIcons, std::max(8U, ((m_iconCount + 7U) / 8U) * 8U));

    try {
        ComApartment apartment;
        WaitForAllFrames();
        if (m_deviceLost.load(std::memory_order_acquire)) {
            return;
        }
        FlushInternal();
        m_iconAtlas.Reset();
        m_pendingUploads.clear();
        const UINT displayExtent = m_iconPixelExtent;

        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> commandList;
        Check(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
            "Create icon upload allocator");
        Check(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                  IID_PPV_ARGS(&commandList)),
            "Create icon upload command list");

        const D3D12_RESOURCE_DESC atlas =
            TextureDescription(displayExtent, displayExtent, TextureArraySize(m_iconAtlasCapacity));
        const D3D12_HEAP_PROPERTIES defaultHeap = HeapProperties(D3D12_HEAP_TYPE_DEFAULT);
        Check(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &atlas,
                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_iconAtlas)),
            "Create icon texture array");

        UpdateIconAtlasSrvs();

        if (m_iconTextureByTarget.empty()) {
            CreateFallbackIcon(0, commandList.Get());
        } else {
            std::vector<bool> populated(m_iconCount, false);
            std::vector<std::pair<UINT, std::wstring>> slots;
            slots.reserve(m_iconTextureByTarget.size());
            for (const auto& entry : m_iconTextureByTarget) {
                slots.emplace_back(entry.second, entry.first);
            }
            std::ranges::sort(slots, {}, &std::pair<UINT, std::wstring>::first);
            for (const auto& [slot, target] : slots) {
                if (slot >= m_iconCount || populated[slot]) {
                    continue;
                }
                populated[slot] = true;
                const auto staged = m_stagedBatchIcons.find(target);
                if (staged != m_stagedBatchIcons.end() && !staged->second.empty()) {
                    UploadIconTexture(slot, staged->second.data(), displayExtent, displayExtent, commandList.Get());
                } else {
                    CreateFallbackIcon(slot, commandList.Get());
                }
            }
            for (UINT slot = 0; slot < m_iconCount; ++slot) {
                if (!populated[slot]) {
                    CreateFallbackIcon(slot, commandList.Get());
                }
            }
        }

        D3D12_RESOURCE_BARRIER atlasBarrier{};
        atlasBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        atlasBarrier.Transition.pResource = m_iconAtlas.Get();
        atlasBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        atlasBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        atlasBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        commandList->ResourceBarrier(1, &atlasBarrier);

        Check(commandList->Close(), "Close icon upload command list");
        ID3D12CommandList* lists[] = {commandList.Get()};
        m_queue->ExecuteCommandLists(1, lists);
        FlushInternal();
        m_pendingUploads.clear();
    } catch (const DeviceLostException&) {
        m_pendingUploads.clear();
    }
}

void Renderer::ApplyIncrementalIconUploads(
    const std::vector<std::pair<UINT, const std::vector<uint8_t>*>>& uploads,
    UINT newIconCount) {
    if (m_deviceLost.load(std::memory_order_acquire) || m_device == nullptr ||
        m_queue == nullptr || newIconCount == 0 || newIconCount > kMaximumIcons) {
        return;
    }
    if (m_iconAtlas == nullptr) {
        RebuildIconAtlasFromStaged();
        return;
    }

    try {
        ComApartment apartment;
        WaitForAllFrames();
        if (m_deviceLost.load(std::memory_order_acquire)) {
            return;
        }
        m_pendingUploads.clear();

        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> commandList;
        Check(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
            "Create incremental icon allocator");
        Check(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                  IID_PPV_ARGS(&commandList)),
            "Create incremental icon command list");

        const UINT displayExtent = m_iconPixelExtent;
        const UINT oldIconCount = m_iconCount;
        ComPtr<ID3D12Resource> oldAtlas;

        if (newIconCount <= m_iconAtlasCapacity) {
            D3D12_RESOURCE_BARRIER toCopy{};
            toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toCopy.Transition.pResource = m_iconAtlas.Get();
            toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            commandList->ResourceBarrier(1, &toCopy);
            m_iconCount = newIconCount;
            if (m_iconCount != oldIconCount) {
                UpdateIconAtlasSrvs();
            }
        } else {
            const UINT newCapacity =
                std::min(kMaximumIcons, std::max(8U, ((newIconCount + 7U) / 8U) * 8U));
            const D3D12_RESOURCE_DESC atlasDesc =
                TextureDescription(displayExtent, displayExtent, TextureArraySize(newCapacity));
            const D3D12_HEAP_PROPERTIES defaultHeap = HeapProperties(D3D12_HEAP_TYPE_DEFAULT);
            ComPtr<ID3D12Resource> newAtlas;
            Check(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &atlasDesc,
                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&newAtlas)),
                "Grow icon texture array");

            D3D12_RESOURCE_BARRIER oldToSrc{};
            oldToSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            oldToSrc.Transition.pResource = m_iconAtlas.Get();
            oldToSrc.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            oldToSrc.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            oldToSrc.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            commandList->ResourceBarrier(1, &oldToSrc);

            std::vector<bool> replaced(newIconCount, false);
            for (const auto& [slot, pixels] : uploads) {
                static_cast<void>(pixels);
                if (slot < newIconCount) {
                    replaced[slot] = true;
                }
            }
            for (UINT slice = 0; slice < oldIconCount && slice < newIconCount; ++slice) {
                if (replaced[slice]) {
                    continue;
                }
                D3D12_TEXTURE_COPY_LOCATION src{};
                src.pResource = m_iconAtlas.Get();
                src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                src.SubresourceIndex = slice;
                D3D12_TEXTURE_COPY_LOCATION dst{};
                dst.pResource = newAtlas.Get();
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst.SubresourceIndex = slice;
                commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            }

            oldAtlas = std::exchange(m_iconAtlas, std::move(newAtlas));
            m_iconAtlasCapacity = newCapacity;
            m_iconCount = newIconCount;
            UpdateIconAtlasSrvs();

            for (UINT slice = oldIconCount; slice < newIconCount; ++slice) {
                if (!replaced[slice]) {
                    CreateFallbackIcon(slice, commandList.Get());
                }
            }
        }

        for (const auto& [slot, pixels] : uploads) {
            if (slot >= m_iconCount) {
                continue;
            }
            if (pixels != nullptr && !pixels->empty()) {
                UploadIconTexture(slot, pixels->data(), displayExtent, displayExtent, commandList.Get());
            } else {
                CreateFallbackIcon(slot, commandList.Get());
            }
        }

        D3D12_RESOURCE_BARRIER toSrv{};
        toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrv.Transition.pResource = m_iconAtlas.Get();
        toSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        toSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        commandList->ResourceBarrier(1, &toSrv);

        Check(commandList->Close(), "Close incremental icon command list");
        ID3D12CommandList* lists[] = {commandList.Get()};
        m_queue->ExecuteCommandLists(1, lists);
        FlushInternal();
        m_pendingUploads.clear();
        oldAtlas.Reset();
    } catch (const DeviceLostException&) {
        m_pendingUploads.clear();
    }
}

void Renderer::AppendMissingIcons(const std::vector<std::wstring>& targets,
    const std::vector<std::vector<uint8_t>>& pixelBuffers) {
    if (targets.size() != pixelBuffers.size()) {
        throw std::runtime_error("Append icon upload buffers do not match targets.");
    }
    if (m_deviceLost.load(std::memory_order_acquire) || m_device == nullptr) {
        return;
    }

    std::vector<std::pair<UINT, const std::vector<uint8_t>*>> uploads;
    uploads.reserve(targets.size());
    UINT slot = NextFreeIconSlot();
    for (size_t index = 0; index < targets.size(); ++index) {
        if (m_validIconTargets.contains(targets[index])) {
            continue;
        }
        const auto existingSlot = m_iconTextureByTarget.find(targets[index]);
        if (existingSlot != m_iconTextureByTarget.end()) {
            if (!pixelBuffers[index].empty()) {
                m_validIconTargets.insert(targets[index]);
                if (m_iconBatchActive) {
                    m_stagedBatchIcons[targets[index]] = pixelBuffers[index];
                }
                uploads.emplace_back(existingSlot->second, &pixelBuffers[index]);
            }
            continue;
        }
        if (slot >= kMaximumIcons) {
            throw std::runtime_error("The dock supports at most 512 visible icons.");
        }
        if (!pixelBuffers[index].empty()) {
            m_validIconTargets.insert(targets[index]);
            if (m_iconBatchActive) {
                m_stagedBatchIcons[targets[index]] = pixelBuffers[index];
            }
        }
        m_iconTextureByTarget[targets[index]] = slot;
        uploads.emplace_back(slot, &pixelBuffers[index]);
        ++slot;
    }
    if (uploads.empty()) {
        return;
    }
    ++m_iconCacheSerial;
    const UINT newIconCount = std::max(m_iconCount, slot);
    if (m_iconBatchActive) {
        m_iconCount = newIconCount;
        m_iconAtlasRebuildPending = true;
        return;
    }
    ApplyIncrementalIconUploads(uploads, newIconCount);
}

void Renderer::UpdateCachedIcons(const std::vector<std::wstring>& targets,
    const std::vector<std::vector<uint8_t>>& pixelBuffers) {
    if (targets.size() != pixelBuffers.size() || m_deviceLost.load(std::memory_order_acquire) ||
        m_device == nullptr || (m_iconAtlas == nullptr && !m_iconBatchActive)) {
        return;
    }

    std::vector<std::pair<UINT, const std::vector<uint8_t>*>> uploads;
    uploads.reserve(targets.size());
    UINT slot = NextFreeIconSlot();
    for (size_t index = 0; index < targets.size(); ++index) {
        const auto found = m_iconTextureByTarget.find(targets[index]);
        UINT dstSlot = 0;
        if (found == m_iconTextureByTarget.end()) {
            if (slot >= kMaximumIcons) {
                throw std::runtime_error("The dock supports at most 512 visible icons.");
            }
            dstSlot = slot++;
            m_iconTextureByTarget[targets[index]] = dstSlot;
        } else {
            dstSlot = found->second;
        }
        if (!pixelBuffers[index].empty()) {
            m_validIconTargets.insert(targets[index]);
            if (m_iconBatchActive) {
                m_stagedBatchIcons[targets[index]] = pixelBuffers[index];
            }
        } else {
            m_validIconTargets.erase(targets[index]);
            if (m_iconBatchActive) {
                m_stagedBatchIcons.erase(targets[index]);
            }
        }
        uploads.emplace_back(dstSlot, &pixelBuffers[index]);
    }

    if (uploads.empty()) {
        return;
    }
    ++m_iconCacheSerial;
    const UINT newIconCount = std::max(m_iconCount, slot);
    if (m_iconBatchActive) {
        m_iconCount = newIconCount;
        m_iconAtlasRebuildPending = true;
        return;
    }
    ApplyIncrementalIconUploads(uploads, newIconCount);
}

UINT Renderer::IconAtlasPixelExtent() const noexcept {
    return std::max(1U, m_iconPixelExtent);
}

std::vector<std::wstring> Renderer::IconTargetKeys() const {
    std::vector<std::wstring> keys;
    keys.reserve(m_iconTextureByTarget.size());
    for (const auto& entry : m_iconTextureByTarget) {
        keys.push_back(entry.first);
    }
    return keys;
}

std::vector<std::wstring> Renderer::CachedIconTargetKeys() const {
    std::vector<std::wstring> keys;
    keys.reserve(m_validIconTargets.size());
    for (const std::wstring& target : m_validIconTargets) {
        keys.push_back(target);
    }
    return keys;
}

void Renderer::InvalidateBackdrop() noexcept {
    // Drop the cached frost source so the next CaptureBackdrop BitBlts again and
    // Render cannot sample a desktop frame from a previous reveal.
    m_backdropValid = false;
    m_backdropOriginValid = false;
    m_backdropChangeSerial = 0;
    m_backdropDwmFrameValid = false;
    m_backdropDwmFrame = 0;
    m_backdropRefreshRequested = false;
    m_backdropDirtPending = false;
    m_backdropCommittedSamples.clear();
    m_blurCache = {};
}

UINT Renderer::TextureIndexForTarget(const std::wstring& target) const noexcept {
    const auto found = m_iconTextureByTarget.find(target);
    return found != m_iconTextureByTarget.end() ? found->second : 0;
}

bool Renderer::HasIconForTarget(const std::wstring& target) const noexcept {
    return m_iconTextureByTarget.contains(target);
}

bool Renderer::HasCachedIconPixels(const std::wstring& target) const noexcept {
    return m_validIconTargets.contains(target);
}

std::vector<std::vector<uint8_t>> Renderer::ReadIconPixelsBatch(
    std::span<const std::wstring> targets) {
    std::vector<std::vector<uint8_t>> results(targets.size());
    if (targets.empty() || m_deviceLost.load(std::memory_order_acquire) || m_device == nullptr ||
        m_queue == nullptr || m_iconAtlas == nullptr || m_iconPixelExtent == 0) {
        return results;
    }

    struct ReadReq {
        size_t resultIndex = 0;
        UINT slot = 0;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    };
    std::vector<ReadReq> requests;
    requests.reserve(targets.size());
    const UINT extent = m_iconPixelExtent;
    const D3D12_RESOURCE_DESC atlasDesc =
        TextureDescription(extent, extent, TextureArraySize(std::max(m_iconAtlasCapacity, m_iconCount)));
    UINT64 totalBytes = 0;

    for (size_t i = 0; i < targets.size(); ++i) {
        if (!m_validIconTargets.contains(targets[i])) {
            continue;
        }
        const auto found = m_iconTextureByTarget.find(targets[i]);
        if (found == m_iconTextureByTarget.end() || found->second >= m_iconCount) {
            continue;
        }
        totalBytes = (totalBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1ULL) &
            ~(static_cast<UINT64>(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) - 1ULL);
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows = 0;
        UINT64 rowSize = 0;
        UINT64 sliceSize = 0;
        m_device->GetCopyableFootprints(&atlasDesc, found->second, 1, totalBytes, &fp, &rows, &rowSize,
            &sliceSize);
        totalBytes = fp.Offset + static_cast<UINT64>(fp.Footprint.RowPitch) * std::max(rows, 1U);
        requests.push_back({i, found->second, fp});
    }
    if (requests.empty() || totalBytes == 0) {
        return results;
    }

    try {
        WaitForAllFrames();
        if (m_deviceLost.load(std::memory_order_acquire)) {
            return results;
        }
        const D3D12_HEAP_PROPERTIES readbackHeap = HeapProperties(D3D12_HEAP_TYPE_READBACK);
        const D3D12_RESOURCE_DESC readbackDesc = BufferDescription(totalBytes);
        ComPtr<ID3D12Resource> readback;
        Check(m_device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &readbackDesc,
                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)),
            "Create icon readback buffer");

        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        Check(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
            "Create icon readback allocator");
        Check(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                  IID_PPV_ARGS(&cmd)),
            "Create icon readback command list");

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = m_iconAtlas.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmd->ResourceBarrier(1, &barrier);

        for (const ReadReq& req : requests) {
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = m_iconAtlas.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.SubresourceIndex = req.slot;
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = readback.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = req.footprint;
            cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }

        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        cmd->ResourceBarrier(1, &barrier);
        Check(cmd->Close(), "Close icon readback command list");
        ID3D12CommandList* lists[] = {cmd.Get()};
        m_queue->ExecuteCommandLists(1, lists);
        FlushInternal();

        const uint8_t* mapped = nullptr;
        Check(readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&mapped))),
            "Map icon readback buffer");
        const size_t rowBytes = static_cast<size_t>(extent) * 4U;
        for (const ReadReq& req : requests) {
            std::vector<uint8_t>& out = results[req.resultIndex];
            out.resize(rowBytes * extent);
            for (UINT y = 0; y < extent; ++y) {
                std::memcpy(out.data() + static_cast<size_t>(y) * rowBytes,
                    mapped + req.footprint.Offset +
                        static_cast<size_t>(y) * req.footprint.Footprint.RowPitch,
                    rowBytes);
            }
        }
        readback->Unmap(0, nullptr);
    } catch (...) {
    }
    return results;
}

std::vector<uint8_t> Renderer::ExtractIconPixels(const std::vector<std::wstring>& candidates,
    UINT iconPixelExtent) {
    const UINT displayExtent = std::max(1U, iconPixelExtent);
    return ExtractIconPixelsFromCandidates(candidates, IconSourceExtent(displayExtent),
        IconAtlasExtent(displayExtent));
}

namespace {

// Desktop BitBlt writes an unstable alpha byte. The glass shaders sample RGB
// only, so change detection must ignore alpha or a static desktop looks dirty
// forever and the 8 ms timer keeps allocating GDI mirrors and presenting.
constexpr uint32_t kBackdropRgbMask = 0x00FFFFFFu;

bool BackdropRgbDiffers(uint32_t left, uint32_t right) noexcept {
    return (left & kBackdropRgbMask) != (right & kBackdropRgbMask);
}

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
// GDI sample. Toggling WDA_EXCLUDEFROMCAPTURE hides those HWNDs from every
// capturer for a frame, which flickers them in recordings. The dock strip must
// not pass the dock HWND here. Menu plates pass only their layered popups.
// POD-only so __try is legal (C2712).
BOOL BitBltExcludingByAffinity(HDC destDc, int width, int height, int left, int top,
    const HWND* exclude, UINT excludeCount) noexcept {
    constexpr UINT kMaxExclude = 8;
    HWND windows[kMaxExclude]{};
    DWORD previous[kMaxExclude]{};
    bool armed[kMaxExclude]{};
    UINT count = 0;
    for (UINT index = 0; index < excludeCount && count < kMaxExclude; ++index) {
        if (exclude == nullptr || exclude[index] == nullptr) {
            continue;
        }
        bool duplicate = false;
        for (UINT seen = 0; seen < count; ++seen) {
            if (windows[seen] == exclude[index]) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        windows[count] = exclude[index];
        if (GetWindowDisplayAffinity(windows[count], &previous[count]) != FALSE) {
            SetWindowDisplayAffinity(windows[count], WDA_EXCLUDEFROMCAPTURE);
            armed[count] = true;
        }
        ++count;
    }

    HDC screen = GetDC(nullptr);
    BOOL copied = FALSE;
    __try {
        if (screen != nullptr) {
            copied = BitBlt(destDc, 0, 0, width, height, screen, left, top, SRCCOPY);
        }
    } __finally {
        for (UINT index = 0; index < count; ++index) {
            if (armed[index]) {
                SetWindowDisplayAffinity(windows[index], previous[index]);
            }
        }
        if (screen != nullptr) {
            ReleaseDC(nullptr, screen);
        }
    }
    return copied;
}

struct MagFrameTarget {
    uint8_t* pixels = nullptr;
    UINT width = 0;
    UINT height = 0;
    bool copied = false;
};

MagFrameTarget g_magFrame{};

BOOL CALLBACK OnMagnifierFrame(HWND, void* srcdata, MAGIMAGEHEADER srcheader, void*, MAGIMAGEHEADER,
    RECT, RECT, HRGN) {
    if (srcdata == nullptr || g_magFrame.pixels == nullptr || srcheader.width != g_magFrame.width ||
        srcheader.height != g_magFrame.height || srcheader.stride < srcheader.width * 4U) {
        return FALSE;
    }
    if (srcheader.offset > (1ULL << 30) || srcheader.stride > (1ULL << 30)) {
        return FALSE;
    }
    const auto* src = static_cast<const uint8_t*>(srcdata) + srcheader.offset;
    const size_t rowBytes = static_cast<size_t>(srcheader.width) * 4U;
    const size_t totalBytes = static_cast<size_t>(srcheader.offset) +
        (static_cast<size_t>(srcheader.height) - 1U) * static_cast<size_t>(srcheader.stride) + rowBytes;
    if (totalBytes < rowBytes || totalBytes > (1ULL << 30)) {
        return FALSE;
    }
    for (UINT row = 0; row < srcheader.height; ++row) {
        std::memcpy(g_magFrame.pixels + static_cast<size_t>(row) * rowBytes,
            src + static_cast<size_t>(row) * srcheader.stride, rowBytes);
    }
    g_magFrame.copied = true;
    // TRUE skips the magnifier's own paint. The host is layered at alpha 0.
    return TRUE;
}

struct MagnifierSampler {
    HWND host = nullptr;
    HWND magnifier = nullptr;
    bool unavailable = false;
    bool placed = false;
    RECT source{};
    HWND filters[8]{};
    int filterCount = -1;
};

MagnifierSampler g_magnifier{};
std::atomic<bool> g_resetMagnifierPlacement{false};

bool EnsureMagnifierSampler() noexcept {
    if (g_magnifier.magnifier != nullptr) {
        return true;
    }
    if (g_magnifier.unavailable) {
        return false;
    }
    if (MagInitialize() == FALSE) {
        g_magnifier.unavailable = true;
        return false;
    }

    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.lpfnWndProc = DefWindowProcW;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"LiquidGlassDockMagHost";
    if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        g_magnifier.unavailable = true;
        return false;
    }

    g_magnifier.host = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        windowClass.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, windowClass.hInstance,
        nullptr);
    if (g_magnifier.host == nullptr ||
        SetLayeredWindowAttributes(g_magnifier.host, 0, 0, LWA_ALPHA) == FALSE) {
        g_magnifier.unavailable = true;
        return false;
    }

    g_magnifier.magnifier = CreateWindowW(WC_MAGNIFIER, L"", WS_CHILD | WS_VISIBLE, 0, 0, 0, 0,
        g_magnifier.host, nullptr, windowClass.hInstance, nullptr);
    if (g_magnifier.magnifier == nullptr) {
        g_magnifier.unavailable = true;
        return false;
    }
    // The magnifier child is an opaque HWND. Keep DWM from rounding it and
    // filling the parent's corner wedges with black while it is on screen.
    const DWORD magCorner = DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(g_magnifier.host, DWMWA_WINDOW_CORNER_PREFERENCE, &magCorner,
        sizeof(magCorner));
    DwmSetWindowAttribute(g_magnifier.magnifier, DWMWA_WINDOW_CORNER_PREFERENCE, &magCorner,
        sizeof(magCorner));
    const DWORD magBackdrop = DWMSBT_NONE;
    DwmSetWindowAttribute(g_magnifier.host, DWMWA_SYSTEMBACKDROP_TYPE, &magBackdrop,
        sizeof(magBackdrop));
    DWM_BLURBEHIND magBlur{};
    magBlur.dwFlags = DWM_BB_ENABLE;
    magBlur.fEnable = FALSE;
    DwmEnableBlurBehindWindow(g_magnifier.host, &magBlur);

    MAGTRANSFORM identity{};
    identity.v[0][0] = 1.0F;
    identity.v[1][1] = 1.0F;
    identity.v[2][2] = 1.0F;
    if (MagSetWindowTransform(g_magnifier.magnifier, &identity) == FALSE ||
        MagSetImageScalingCallback(g_magnifier.magnifier, OnMagnifierFrame) == FALSE) {
        g_magnifier.unavailable = true;
        return false;
    }
    return true;
}

bool SampleWithMagnifier(const RECT& screen, uint8_t* destBits, const HWND* exclude,
    UINT excludeCount) noexcept {
    const LONG width = screen.right - screen.left;
    const LONG height = screen.bottom - screen.top;
    if (destBits == nullptr || width <= 0 || height <= 0 || width > 16384 || height > 16384) {
        return false;
    }
    if (!EnsureMagnifierSampler()) {
        return false;
    }

    const bool sameRect = g_magnifier.placed && g_magnifier.source.left == screen.left &&
        g_magnifier.source.top == screen.top && g_magnifier.source.right == screen.right &&
        g_magnifier.source.bottom == screen.bottom;
    if (!sameRect) {
        // The scaling callback returns screen only when the magnifier child's
        // screen origin is (0, 0): host at -origin, child at +origin. The host
        // stays hidden, so that child is not visible and does not take clicks,
        // while the exclude list still omits the dock from the sample.
        // The host must stay shown. A hidden magnifier keeps returning the first
        // frame from MagSetWindowSource, which is the frozen plate under the dock.
        // Alpha 0 + WS_EX_TRANSPARENT keeps it from drawing or taking clicks; the
        // child is placed so its screen origin is (0, 0), which the callback requires.
        if (SetWindowPos(g_magnifier.host, HWND_TOPMOST, -static_cast<int>(screen.left),
                -static_cast<int>(screen.top), static_cast<int>(width), static_cast<int>(height),
                SWP_NOACTIVATE | SWP_SHOWWINDOW) == FALSE) {
            return false;
        }
        if (SetWindowPos(g_magnifier.magnifier, nullptr, static_cast<int>(screen.left),
                static_cast<int>(screen.top), static_cast<int>(width), static_cast<int>(height),
                SWP_NOACTIVATE | SWP_NOZORDER) == FALSE) {
            return false;
        }
        g_magnifier.source = screen;
        g_magnifier.placed = true;
    }
    if (IsWindowVisible(g_magnifier.host) == FALSE) {
        ShowWindow(g_magnifier.host, SW_SHOWNOACTIVATE);
    }

    HWND filters[8]{};
    int filterCount = 0;
    auto pushFilter = [&](HWND window) noexcept {
        if (window == nullptr || filterCount >= 8) {
            return;
        }
        for (int index = 0; index < filterCount; ++index) {
            if (filters[index] == window) {
                return;
            }
        }
        filters[filterCount++] = window;
    };
    for (UINT index = 0; index < excludeCount; ++index) {
        pushFilter(exclude == nullptr ? nullptr : exclude[index]);
    }
    pushFilter(g_magnifier.host);

    const bool sameFilter = g_magnifier.filterCount == filterCount &&
        (filterCount == 0 ||
            std::memcmp(g_magnifier.filters, filters, static_cast<size_t>(filterCount) * sizeof(HWND)) ==
                0);
    if (!sameFilter) {
        if (MagSetWindowFilterList(g_magnifier.magnifier, MW_FILTERMODE_EXCLUDE, filterCount,
                filterCount > 0 ? filters : nullptr) == FALSE) {
            return false;
        }
        std::memcpy(g_magnifier.filters, filters, sizeof(filters));
        g_magnifier.filterCount = filterCount;
    }

    auto sample = [&]() noexcept {
        g_magFrame.pixels = destBits;
        g_magFrame.width = static_cast<UINT>(width);
        g_magFrame.height = static_cast<UINT>(height);
        g_magFrame.copied = false;
        if (MagSetWindowSource(g_magnifier.magnifier, screen) == FALSE) {
            return false;
        }
        return g_magFrame.copied;
    };
    // The first sample after a move or a new exclude list still contains the
    // previous frame. Discard it.
    if (!sameRect || !sameFilter) {
        if (!sample()) {
            return false;
        }
    }
    return sample();
}

// Screen samples run on a private thread. The UI thread owns WH_MOUSE_LL, so a
// magnifier or BitBlt there drops cursor rate for the whole sample. While the
// sample runs, this thread only dispatches sent messages, which is how the
// hook is delivered.
enum class ScreenSampleKind : uint8_t { Magnifier, BitBlt, ReleaseIdle };
enum class ScreenSampleStatus : uint8_t { Ok, Failed, Busy };

struct ScreenSampleJob {
    RECT screen{};
    HWND exclude[8]{};
    UINT excludeCount = 0;
    uint8_t* dest = nullptr;
    ScreenSampleKind kind = ScreenSampleKind::Magnifier;
    bool hideMagnifierHost = false;
    bool ok = false;
};

struct WorkerBlitTarget {
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ previous = nullptr;
    uint8_t* bits = nullptr;
    int width = 0;
    int height = 0;
};

ScreenSampleJob g_sampleJob{};
WorkerBlitTarget g_workerBlit{};
HANDLE g_sampleRequest = nullptr;
HANDLE g_sampleDone = nullptr;
HANDLE g_sampleThread = nullptr;
int g_sampleWaitDepth = 0;

void ReleaseWorkerBlitTargetOnSampleThread() noexcept {
    if (g_workerBlit.dc != nullptr && g_workerBlit.previous != nullptr) {
        SelectObject(g_workerBlit.dc, g_workerBlit.previous);
        g_workerBlit.previous = nullptr;
    }
    if (g_workerBlit.bitmap != nullptr) {
        DeleteObject(g_workerBlit.bitmap);
        g_workerBlit.bitmap = nullptr;
    }
    if (g_workerBlit.dc != nullptr) {
        DeleteDC(g_workerBlit.dc);
        g_workerBlit.dc = nullptr;
    }
    g_workerBlit.bits = nullptr;
    g_workerBlit.width = 0;
    g_workerBlit.height = 0;
}

bool EnsureWorkerBlitTarget(int width, int height) noexcept {
    if (g_workerBlit.bits != nullptr && g_workerBlit.width == width && g_workerBlit.height == height) {
        return true;
    }
    if (g_workerBlit.dc != nullptr && g_workerBlit.previous != nullptr) {
        SelectObject(g_workerBlit.dc, g_workerBlit.previous);
        g_workerBlit.previous = nullptr;
    }
    if (g_workerBlit.bitmap != nullptr) {
        DeleteObject(g_workerBlit.bitmap);
        g_workerBlit.bitmap = nullptr;
    }
    g_workerBlit.bits = nullptr;
    g_workerBlit.width = 0;
    g_workerBlit.height = 0;

    HDC screen = GetDC(nullptr);
    if (screen == nullptr) {
        return false;
    }
    SetICMMode(screen, ICM_OFF);
    if (g_workerBlit.dc == nullptr) {
        g_workerBlit.dc = CreateCompatibleDC(screen);
    }
    BITMAPV5HEADER header = CaptureDibHeader(static_cast<UINT>(width), static_cast<UINT>(height));
    void* bits = nullptr;
    g_workerBlit.bitmap = CreateDIBSection(screen, reinterpret_cast<const BITMAPINFO*>(&header),
        DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (g_workerBlit.dc == nullptr || g_workerBlit.bitmap == nullptr || bits == nullptr) {
        return false;
    }
    g_workerBlit.previous = SelectObject(g_workerBlit.dc, g_workerBlit.bitmap);
    g_workerBlit.bits = static_cast<uint8_t*>(bits);
    g_workerBlit.width = width;
    g_workerBlit.height = height;
    return true;
}

bool BlitScreenToBuffer(const RECT& screen, uint8_t* dest, const HWND* exclude,
    UINT excludeCount) noexcept {
    const int width = static_cast<int>(screen.right - screen.left);
    const int height = static_cast<int>(screen.bottom - screen.top);
    if (dest == nullptr || width <= 0 || height <= 0 || width > 16384 || height > 16384) {
        return false;
    }
    if (!EnsureWorkerBlitTarget(width, height)) {
        return false;
    }
    if (BitBltExcludingByAffinity(g_workerBlit.dc, width, height, static_cast<int>(screen.left),
            static_cast<int>(screen.top), exclude, excludeCount) == FALSE) {
        return false;
    }
    std::memcpy(dest, g_workerBlit.bits,
        static_cast<size_t>(width) * static_cast<size_t>(height) * 4U);
    return true;
}

DWORD WINAPI ScreenSampleThread(void*) noexcept {
    MSG message{};
    PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
    for (;;) {
        // g_magnifier.host is a top-level WS_POPUP owned by this thread: pump
        // incoming messages while idle so HWND_BROADCAST (WM_SETTINGCHANGE,
        // WM_DISPLAYCHANGE, WM_POWERBROADCAST) never stalls here for 5 seconds.
        const DWORD wait = MsgWaitForMultipleObjects(1, &g_sampleRequest, FALSE, INFINITE, QS_ALLINPUT);
        if (wait == WAIT_OBJECT_0) {
            if (g_resetMagnifierPlacement.exchange(false, std::memory_order_acq_rel)) {
                g_magnifier.placed = false;
                g_magnifier.filterCount = -1;
            }
            bool ok = true;
            if (g_sampleJob.kind == ScreenSampleKind::ReleaseIdle) {
                ReleaseWorkerBlitTargetOnSampleThread();
                if (g_sampleJob.hideMagnifierHost && g_magnifier.host != nullptr &&
                    IsWindowVisible(g_magnifier.host) != FALSE) {
                    ShowWindow(g_magnifier.host, SW_HIDE);
                    g_magnifier.placed = false;
                    g_magnifier.filterCount = -1;
                }
            } else if (g_sampleJob.kind == ScreenSampleKind::Magnifier) {
                ok = SampleWithMagnifier(g_sampleJob.screen, g_sampleJob.dest, g_sampleJob.exclude,
                    g_sampleJob.excludeCount);
            } else {
                ok = BlitScreenToBuffer(g_sampleJob.screen, g_sampleJob.dest, g_sampleJob.exclude,
                    g_sampleJob.excludeCount);
            }
            g_sampleJob.ok = ok;
            SetEvent(g_sampleDone);
            continue;
        }
        if (wait != WAIT_OBJECT_0 + 1) {
            return 0;
        }
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE) {
            if (message.message == WM_QUIT) {
                return 0;
            }
            if (message.message == WM_DISPLAYCHANGE || message.message == WM_DPICHANGED) {
                if (message.message == WM_DISPLAYCHANGE && g_magnifier.host != nullptr &&
                    IsWindowVisible(g_magnifier.host) != FALSE) {
                    ShowWindow(g_magnifier.host, SW_HIDE);
                }
                g_magnifier.placed = false;
                g_magnifier.filterCount = -1;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
}

bool EnsureSampleThread() noexcept {
    if (g_sampleThread != nullptr) {
        return true;
    }
    g_sampleRequest = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_sampleDone = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_sampleRequest == nullptr || g_sampleDone == nullptr) {
        return false;
    }
    g_sampleThread = CreateThread(nullptr, 0, ScreenSampleThread, nullptr, 0, nullptr);
    return g_sampleThread != nullptr;
}

bool WaitForSampleDone() noexcept {
    for (;;) {
        const DWORD wake = MsgWaitForMultipleObjects(1, &g_sampleDone, FALSE, INFINITE, QS_SENDMESSAGE);
        if (wake == WAIT_OBJECT_0) {
            return true;
        }
        if (wake != WAIT_OBJECT_0 + 1) {
            return false;
        }
        bool pumped = false;
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE | PM_QS_SENDMESSAGE) != FALSE) {
            DispatchMessageW(&message);
            pumped = true;
        }
        if (!pumped) {
            if (WaitForSingleObject(g_sampleDone, 0) == WAIT_OBJECT_0) {
                return true;
            }
            SwitchToThread();
        }
    }
}

ScreenSampleStatus RunScreenSample(ScreenSampleKind kind, const RECT& screen, uint8_t* dest,
    const HWND* exclude, UINT excludeCount) noexcept {
    if (g_sampleWaitDepth > 0 || dest == nullptr) {
        return ScreenSampleStatus::Busy;
    }
    if (!EnsureSampleThread()) {
        return ScreenSampleStatus::Failed;
    }
    g_sampleJob = {};
    g_sampleJob.screen = screen;
    g_sampleJob.dest = dest;
    g_sampleJob.kind = kind;
    g_sampleJob.excludeCount = excludeCount < 8U ? excludeCount : 8U;
    if (exclude != nullptr) {
        std::memcpy(g_sampleJob.exclude, exclude, static_cast<size_t>(g_sampleJob.excludeCount) * sizeof(HWND));
    }
    SetEvent(g_sampleRequest);
    ++g_sampleWaitDepth;
    const bool finished = WaitForSampleDone();
    --g_sampleWaitDepth;
    if (!finished) {
        return ScreenSampleStatus::Failed;
    }
    return g_sampleJob.ok ? ScreenSampleStatus::Ok : ScreenSampleStatus::Failed;
}

void TrimSampleWorkerResources(bool hideMagnifierHost) noexcept {
    if (g_sampleThread == nullptr || g_sampleWaitDepth > 0) {
        return;
    }
    g_sampleJob = {};
    g_sampleJob.kind = ScreenSampleKind::ReleaseIdle;
    g_sampleJob.hideMagnifierHost = hideMagnifierHost;
    SetEvent(g_sampleRequest);
    ++g_sampleWaitDepth;
    static_cast<void>(WaitForSampleDone());
    --g_sampleWaitDepth;
}

// Desktop pixels for `screen`, with exclude[] omitted, written top-down into
// destBits (stride = width * 4). Does not change display affinity, so video
// and Snipping Tool keep seeing those windows. Falls back to an affinity
// BitBlt only if the magnifier cannot sample.
bool CaptureScreenExcluding(const RECT& screen, uint8_t* destBits, HDC fallbackDc,
    const HWND* exclude, UINT excludeCount) noexcept {
    // Filter to windows that are actually visible. During BeginShow() all dock
    // windows are still SW_HIDE, so plain SRCCOPY BitBlt captures the clean
    // desktop in ~1 ms without activating WC_MAGNIFIER (which can perturb DWM
    // hardware cursor / MPO composition on Windows 11) and without toggling
    // SetWindowDisplayAffinity.
    HWND visibleExclude[8]{};
    UINT visibleCount = 0;
    for (UINT i = 0; i < excludeCount && visibleCount < 8U; ++i) {
        if (exclude != nullptr && exclude[i] != nullptr && IsWindowVisible(exclude[i]) != FALSE) {
            visibleExclude[visibleCount++] = exclude[i];
        }
    }
    if (visibleCount == 0U) {
        const int width = static_cast<int>(screen.right - screen.left);
        const int height = static_cast<int>(screen.bottom - screen.top);
        if (width <= 0 || height <= 0) {
            return false;
        }
        return RunScreenSample(ScreenSampleKind::BitBlt, screen, destBits, nullptr, 0U) ==
            ScreenSampleStatus::Ok;
    }

    const ScreenSampleStatus magnified = RunScreenSample(
        ScreenSampleKind::Magnifier, screen, destBits, visibleExclude, visibleCount);
    if (magnified == ScreenSampleStatus::Ok) {
        return true;
    }
    if (magnified == ScreenSampleStatus::Busy || fallbackDc == nullptr) {
        return false;
    }
    const int width = static_cast<int>(screen.right - screen.left);
    const int height = static_cast<int>(screen.bottom - screen.top);
    if (width <= 0 || height <= 0) {
        return false;
    }
    return RunScreenSample(ScreenSampleKind::BitBlt, screen, destBits, visibleExclude,
               visibleCount) == ScreenSampleStatus::Ok;
}

struct StripWatchState {
    ComPtr<ID3D11Device> device;
    ComPtr<IDXGIOutputDuplication> duplication;
    RECT desktop{};
    HMONITOR monitor = nullptr;
    ULONGLONG retryAfter = 0;
    // Dirt maps 1:1 onto desktop coordinates only for an unrotated output.
    bool identityRotation = false;
    // Becomes true once a frame of this duplication has been acquired; the
    // first frame after (re)creation may not account for earlier changes.
    bool primed = false;
};

struct StripWatchAsyncState {
    std::mutex mutex;
    uint64_t generation = 0;
    bool inFlight = false;
    bool ready = false;
    bool failed = false;
    HMONITOR monitor = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<IDXGIOutputDuplication> duplication;
    RECT desktop{};
    bool identityRotation = false;
};

std::shared_ptr<StripWatchAsyncState>& StripWatchAsync() {
    static auto state = std::make_shared<StripWatchAsyncState>();
    return state;
}

StripWatchState g_stripWatch{};

void ResetStripWatch() noexcept {
    g_stripWatch.duplication.Reset();
    g_stripWatch.device.Reset();
    g_stripWatch.monitor = nullptr;
    g_stripWatch.desktop = {};
    g_stripWatch.retryAfter = 0;
    g_stripWatch.identityRotation = false;
    g_stripWatch.primed = false;
    try {
        auto& asyncState = StripWatchAsync();
        const std::lock_guard lock(asyncState->mutex);
        ++asyncState->generation;
        asyncState->inFlight = false;
        asyncState->ready = false;
        asyncState->failed = false;
        asyncState->monitor = nullptr;
        asyncState->duplication.Reset();
        asyncState->device.Reset();
        asyncState->desktop = {};
        asyncState->identityRotation = false;
    } catch (...) {
    }
}

bool RectsIntersect(const RECT& left, const RECT& right) noexcept {
    RECT intersection{};
    return IntersectRect(&intersection, &left, &right) != FALSE;
}

bool RectContainsRect(const RECT& outer, const RECT& inner) noexcept {
    return inner.left >= outer.left && inner.top >= outer.top && inner.right <= outer.right &&
        inner.bottom <= outer.bottom && inner.left < inner.right && inner.top < inner.bottom;
}

bool EnsureStripWatch(HMONITOR monitor) {
    if (monitor == nullptr) {
        return false;
    }
    if (g_stripWatch.duplication != nullptr && g_stripWatch.monitor == monitor) {
        return true;
    }
    const ULONGLONG now = GetTickCount64();
    if (g_stripWatch.duplication == nullptr && g_stripWatch.monitor == monitor &&
        g_stripWatch.retryAfter != 0 && now < g_stripWatch.retryAfter) {
        return false;
    }

    auto& asyncState = StripWatchAsync();
    uint64_t launchGen = 0;
    {
        const std::lock_guard lock(asyncState->mutex);
        if (asyncState->ready && asyncState->monitor == monitor) {
            asyncState->ready = false;
            if (asyncState->failed || asyncState->duplication == nullptr) {
                g_stripWatch.duplication.Reset();
                g_stripWatch.device.Reset();
                g_stripWatch.monitor = monitor;
                g_stripWatch.desktop = {};
                g_stripWatch.identityRotation = false;
                g_stripWatch.primed = false;
                g_stripWatch.retryAfter = now + 30000ULL;
                asyncState->duplication.Reset();
                asyncState->device.Reset();
                return false;
            }
            g_stripWatch.device = std::move(asyncState->device);
            g_stripWatch.duplication = std::move(asyncState->duplication);
            g_stripWatch.desktop = asyncState->desktop;
            g_stripWatch.identityRotation = asyncState->identityRotation;
            g_stripWatch.monitor = monitor;
            g_stripWatch.retryAfter = 0;
            g_stripWatch.primed = false;
            return true;
        }
        if (asyncState->inFlight && asyncState->monitor == monitor) {
            return false;
        }
        g_stripWatch.duplication.Reset();
        g_stripWatch.device.Reset();
        g_stripWatch.monitor = monitor;
        g_stripWatch.desktop = {};
        g_stripWatch.identityRotation = false;
        g_stripWatch.primed = false;

        launchGen = ++asyncState->generation;
        asyncState->inFlight = true;
        asyncState->ready = false;
        asyncState->failed = false;
        asyncState->monitor = monitor;
        asyncState->duplication.Reset();
        asyncState->device.Reset();
        asyncState->desktop = {};
        asyncState->identityRotation = false;
    }

    // Offload cold D3D11CreateDevice + IDXGIOutput1::DuplicateOutput off the UI
    // thread; meanwhile PollDesktopDirt falls back to DwmGetCompositionTimingInfo.
    try {
        std::thread([state = asyncState, monitor, launchGen]() noexcept {
            ComPtr<ID3D11Device> device;
            ComPtr<IDXGIOutputDuplication> duplication;
            RECT desktop{};
            bool identityRotation = false;
            bool ok = false;

            ComPtr<IDXGIFactory1> factory;
            if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
                ComPtr<IDXGIAdapter1> matchAdapter;
                ComPtr<IDXGIOutput> matchOutput;
                DXGI_OUTPUT_DESC matchDesc{};
                bool found = false;
                for (UINT adapterIndex = 0; !found; ++adapterIndex) {
                    ComPtr<IDXGIAdapter1> adapter;
                    if (factory->EnumAdapters1(adapterIndex, adapter.GetAddressOf()) ==
                        DXGI_ERROR_NOT_FOUND) {
                        break;
                    }
                    for (UINT outputIndex = 0; !found; ++outputIndex) {
                        ComPtr<IDXGIOutput> output;
                        if (adapter->EnumOutputs(outputIndex, output.GetAddressOf()) ==
                            DXGI_ERROR_NOT_FOUND) {
                            break;
                        }
                        DXGI_OUTPUT_DESC desc{};
                        if (FAILED(output->GetDesc(&desc)) || desc.Monitor != monitor) {
                            continue;
                        }
                        matchAdapter = adapter;
                        matchOutput = output;
                        matchDesc = desc;
                        found = true;
                    }
                }
                if (found) {
                    constexpr D3D_FEATURE_LEVEL kDupLevel = D3D_FEATURE_LEVEL_11_0;
                    if (SUCCEEDED(D3D11CreateDevice(matchAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN,
                            nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &kDupLevel, 1,
                            D3D11_SDK_VERSION, device.GetAddressOf(), nullptr, nullptr))) {
                        ComPtr<IDXGIOutput1> output1;
                        if (SUCCEEDED(matchOutput.As(&output1)) &&
                            SUCCEEDED(output1->DuplicateOutput(
                                device.Get(), duplication.GetAddressOf()))) {
                            desktop = matchDesc.DesktopCoordinates;
                            DXGI_OUTDUPL_DESC duplicationDesc{};
                            duplication->GetDesc(&duplicationDesc);
                            identityRotation =
                                duplicationDesc.Rotation == DXGI_MODE_ROTATION_IDENTITY ||
                                duplicationDesc.Rotation == DXGI_MODE_ROTATION_UNSPECIFIED;
                            ok = true;
                        } else {
                            duplication.Reset();
                            device.Reset();
                        }
                    }
                }
            }

            const std::lock_guard lock(state->mutex);
            if (state->generation == launchGen) {
                state->inFlight = false;
                state->ready = true;
                state->failed = !ok;
                if (ok) {
                    state->device = std::move(device);
                    state->duplication = std::move(duplication);
                    state->desktop = desktop;
                    state->identityRotation = identityRotation;
                }
            }
        }).detach();
    } catch (...) {
        const std::lock_guard lock(asyncState->mutex);
        if (asyncState->generation == launchGen) {
            asyncState->inFlight = false;
        }
        g_stripWatch.retryAfter = now + 30000ULL;
    }
    return false;
}

// One duplication acquire per backdrop tick, shared by the dock strip and any
// open menu plate. A second AcquireNextFrame in the same tick would time out
// and the plates would miss the frame the dock just consumed.
struct DesktopDirtPoll {
    bool valid = false;
    bool fresh = false;
    bool failed = false;
    bool overflow = false;
    // Complete, correctly mapped dirt for g_stripWatch.desktop: absence of
    // dirt over a region contained in that output proves its pixels held.
    bool trusted = false;
    // The delivered frame carried a desktop image update (not pointer-only).
    bool imageUpdate = false;
    RECT rects[32]{};
    UINT count = 0;
};

DesktopDirtPoll g_desktopDirt{};

void PollDesktopDirt(HMONITOR monitor) noexcept {
    g_desktopDirt = {};
    g_desktopDirt.valid = true;
    if (!EnsureStripWatch(monitor)) {
        g_desktopDirt.failed = true;
        return;
    }

    DXGI_OUTDUPL_FRAME_INFO frame{};
    ComPtr<IDXGIResource> resource;
    const HRESULT acquired =
        g_stripWatch.duplication->AcquireNextFrame(0, &frame, resource.GetAddressOf());
    if (acquired == DXGI_ERROR_WAIT_TIMEOUT) {
        // No desktop update since the last acquired frame.
        g_desktopDirt.trusted = g_stripWatch.primed && g_stripWatch.identityRotation;
        return;
    }
    if (FAILED(acquired)) {
        g_stripWatch.duplication.Reset();
        g_stripWatch.primed = false;
        if (acquired != DXGI_ERROR_ACCESS_LOST) {
            g_stripWatch.retryAfter = GetTickCount64() + 30000ULL;
        }
        g_desktopDirt.failed = true;
        return;
    }
    resource.Reset();
    g_desktopDirt.fresh = true;
    g_desktopDirt.imageUpdate = frame.LastPresentTime.QuadPart != 0;
    bool metadataComplete = true;
    if (frame.LastPresentTime.QuadPart != 0 && frame.TotalMetadataBufferSize == 0) {
        // An image update without dirt metadata cannot vouch for any region.
        metadataComplete = false;
    }

    auto pushRect = [](const RECT& virtualRect) {
        if (g_desktopDirt.count >= 32) {
            g_desktopDirt.overflow = true;
            return;
        }
        g_desktopDirt.rects[g_desktopDirt.count++] = virtualRect;
    };

    RECT dirtyRects[32]{};
    UINT dirtyBytes = 0;
    const HRESULT dirtyHr = g_stripWatch.duplication->GetFrameDirtyRects(sizeof(dirtyRects),
        dirtyRects, &dirtyBytes);
    if (dirtyHr == DXGI_ERROR_MORE_DATA) {
        g_desktopDirt.overflow = true;
    } else if (FAILED(dirtyHr)) {
        metadataComplete = false;
    } else {
        const UINT count = dirtyBytes / static_cast<UINT>(sizeof(RECT));
        for (UINT index = 0; index < count; ++index) {
            const RECT& local = dirtyRects[index];
            pushRect(RECT{
                g_stripWatch.desktop.left + local.left,
                g_stripWatch.desktop.top + local.top,
                g_stripWatch.desktop.left + local.right,
                g_stripWatch.desktop.top + local.bottom});
        }
    }

    DXGI_OUTDUPL_MOVE_RECT moves[32]{};
    UINT moveBytes = 0;
    const HRESULT moveHr = g_stripWatch.duplication->GetFrameMoveRects(sizeof(moves), moves,
        &moveBytes);
    if (moveHr == DXGI_ERROR_MORE_DATA) {
        g_desktopDirt.overflow = true;
    } else if (FAILED(moveHr)) {
        metadataComplete = false;
    } else {
        const UINT count = moveBytes / static_cast<UINT>(sizeof(DXGI_OUTDUPL_MOVE_RECT));
        for (UINT index = 0; index < count; ++index) {
            const RECT& local = moves[index].DestinationRect;
            pushRect(RECT{
                g_stripWatch.desktop.left + local.left,
                g_stripWatch.desktop.top + local.top,
                g_stripWatch.desktop.left + local.right,
                g_stripWatch.desktop.top + local.bottom});
        }
    }

    g_stripWatch.duplication->ReleaseFrame();
    g_desktopDirt.trusted =
        metadataComplete && g_stripWatch.primed && g_stripWatch.identityRotation;
    g_stripWatch.primed = true;
}

// Unknown: no usable poll. Quiet: trusted, but no image frame was delivered
// this tick (a DWM frame may still be in flight; pointer-only frames do not
// vouch for it). Clean / Dirty: a delivered image frame's accumulated dirt
// does not / does touch the region.
enum class StripVerdict { Unknown, Quiet, Clean, Dirty };

StripVerdict StripVerdictFor(const RECT& region, uint64_t nowMs, uint64_t lastSelfPresentMs,
    const RECT& hoverBounds, uint64_t lastHoverSelfPresentMs,
    uint64_t& deferredSelfCheckDueMs) noexcept {
    if (!g_desktopDirt.valid || g_desktopDirt.failed || !g_desktopDirt.trusted ||
        !RectContainsRect(g_stripWatch.desktop, region)) {
        return StripVerdict::Unknown;
    }
    if (g_desktopDirt.overflow) {
        deferredSelfCheckDueMs = 0;
        return StripVerdict::Dirty;
    }
    if (deferredSelfCheckDueMs != 0 && nowMs >= deferredSelfCheckDueMs) {
        deferredSelfCheckDueMs = 0;
        return StripVerdict::Dirty;
    }
    if (!g_desktopDirt.fresh || !g_desktopDirt.imageUpdate) {
        return StripVerdict::Quiet;
    }
    bool sawSuppressedSelf = false;
    for (UINT index = 0; index < g_desktopDirt.count; ++index) {
        if (!RectsIntersect(g_desktopDirt.rects[index], region)) {
            continue;
        }
        if (!active_dock_policy::IsSuppressedDockOrHoverDirt(
                g_desktopDirt.rects[index], region, nowMs, lastSelfPresentMs,
                hoverBounds, lastHoverSelfPresentMs)) {
            deferredSelfCheckDueMs = 0;
            return StripVerdict::Dirty;
        }
        sawSuppressedSelf = true;
    }
    if (sawSuppressedSelf) {
        const uint64_t latestSelf = (std::max)(lastSelfPresentMs, lastHoverSelfPresentMs);
        deferredSelfCheckDueMs =
            latestSelf + active_dock_policy::kSelfPresentCatchUpDelayMs;
    }
    return StripVerdict::Clean;
}

}  // namespace

void Renderer::SetHoverLabelWindow(HWND window) noexcept {
    m_hoverLabelWindow = window;
    if (window == nullptr) {
        m_hoverLabelBounds = {};
        m_lastHoverLabelSelfPresentMs = 0;
    }
}

void Renderer::SetHoverPreviewWindow(HWND window) noexcept {
    m_hoverPreviewWindow = window;
}

void Renderer::NoteHoverLabelSelfPresent(const RECT& bounds) noexcept {
    if (active_dock_policy::RectIsEmpty(bounds)) {
        return;
    }
    const uint64_t nowMs = GetTickCount64();
    if (m_lastHoverLabelSelfPresentMs != 0 && nowMs >= m_lastHoverLabelSelfPresentMs &&
        (nowMs - m_lastHoverLabelSelfPresentMs) <= active_dock_policy::kSelfPresentSuppressWindowMs) {
        m_hoverLabelBounds = active_dock_policy::UnionRects(m_hoverLabelBounds, bounds);
    } else {
        m_hoverLabelBounds = bounds;
    }
    m_lastHoverLabelSelfPresentMs = nowMs;
}

void Renderer::NotePopupSelfPresent(int popupIndex, const RECT& screenBounds) noexcept {
    if (popupIndex >= 0 && popupIndex < 4) {
        active_dock_policy::NotePopupSelfPresent(
            m_popupSelfDirt[popupIndex], screenBounds, GetTickCount64());
    }
}

void Renderer::RequestBackdropRefresh() noexcept {
    m_backdropRefreshRequested = true;
}

void Renderer::ResetAfterWake() noexcept {
    InvalidateBackdrop();
    ResetStripWatch();
    g_resetMagnifierPlacement.store(true, std::memory_order_release);
    m_contentOffsetValid = false;
    if (m_deviceLost.load(std::memory_order_acquire)) {
        return;
    }
    if (m_device != nullptr) {
        const HRESULT reason = m_device->GetDeviceRemovedReason();
        if (FAILED(reason)) {
            MarkDeviceLost(reason);
            return;
        }
    }
    if (m_compositionDevice != nullptr) {
        BOOL dcompValid = TRUE;
        if (SUCCEEDED(m_compositionDevice->CheckDeviceState(&dcompValid)) && dcompValid == FALSE) {
            MarkDeviceLost(DXGI_ERROR_DEVICE_RESET);
        }
    }
}

void Renderer::PollDesktopChanges(HMONITOR hostMonitor) noexcept {
    const HMONITOR monitor = hostMonitor != nullptr
        ? hostMonitor
        : (m_window != nullptr ? MonitorFromWindow(m_window, MONITOR_DEFAULTTONEAREST) : nullptr);
    PollDesktopDirt(monitor);
}

void Renderer::WarmDesktopChangeWatch(HMONITOR hostMonitor) noexcept {
    const HMONITOR monitor = hostMonitor != nullptr
        ? hostMonitor
        : (m_window != nullptr ? MonitorFromWindow(m_window, MONITOR_DEFAULTTONEAREST) : nullptr);
    try {
        static_cast<void>(EnsureStripWatch(monitor));
    } catch (...) {
    }
}

void Renderer::FinishDesktopChangePoll() noexcept {
    g_desktopDirt.valid = false;
}

bool Renderer::HadDesktopActivity() const noexcept {
    // Only escalate to monitor-refresh backdrop cadence when real strip dirt
    // is pending retry. Self-presents (glint, hover label), unrelated desktop
    // updates outside the dock, and deferred catch-up checks run fine on the
    // 33 ms resting timer without waking at 120-240 Hz.
    return m_backdropDirtPending;
}

bool Renderer::DesktopRegionChanged(const RECT& region, int popupIndex) noexcept {
    if (!g_desktopDirt.valid || g_desktopDirt.failed || g_desktopDirt.overflow) {
        if (popupIndex >= 0 && popupIndex < 4) {
            m_popupSelfDirt[popupIndex].deferredCheckDueMs = 0;
        }
        return true;
    }
    const bool hasImageUpdate = g_desktopDirt.fresh && g_desktopDirt.imageUpdate;
    if (popupIndex >= 0 && popupIndex < 4) {
        return active_dock_policy::EvaluatePopupRegionDirt(region,
            std::span<const RECT>{g_desktopDirt.rects, g_desktopDirt.count},
            hasImageUpdate, GetTickCount64(), m_popupSelfDirt[popupIndex]);
    }
    if (!hasImageUpdate) {
        return false;
    }
    for (UINT index = 0; index < g_desktopDirt.count; ++index) {
        if (RectsIntersect(g_desktopDirt.rects[index], region)) {
            return true;
        }
    }
    return false;
}

bool Renderer::CaptureBackdrop(const RECT& screenRectangle, bool* changed) {
    ProfileScope scope("Renderer::CaptureBackdrop");
    if (m_deviceLost.load(std::memory_order_acquire)) {
        return false;
    }
    const LONG width = screenRectangle.right - screenRectangle.left;
    const LONG height = screenRectangle.bottom - screenRectangle.top;
    if (m_backdropDc == nullptr || m_backdropDibPixels == nullptr || m_backdropTexture == nullptr ||
        width != static_cast<LONG>(m_width) || height != static_cast<LONG>(m_height)) {
        return false;
    }

    uint64_t composedFrame = 0;
    bool haveComposedFrame = false;
    if (m_backdropValid && !m_backdropRefreshRequested) {
        const StripVerdict verdict = StripVerdictFor(screenRectangle, GetTickCount64(),
            m_lastDockSelfPresentMs, m_hoverLabelBounds, m_lastHoverLabelSelfPresentMs,
            m_deferredSelfCheckDueMs);
        if (verdict == StripVerdict::Dirty) {
            m_backdropDirtPending = true;
        }
        if (!m_backdropDirtPending) {
            if (verdict == StripVerdict::Clean || verdict == StripVerdict::Quiet) {
                m_backdropDwmFrameValid = false;
                if (changed != nullptr) {
                    *changed = false;
                }
                return true;
            }
            DWM_TIMING_INFO timing{};
            timing.cbSize = sizeof(timing);
            if (SUCCEEDED(DwmGetCompositionTimingInfo(m_window, &timing))) {
                composedFrame = timing.cFrame;
                haveComposedFrame = true;
            }
            if (haveComposedFrame && m_backdropDwmFrameValid &&
                composedFrame == m_backdropDwmFrame) {
                if (changed != nullptr) {
                    *changed = false;
                }
                return true;
            }
        } else {
            DWM_TIMING_INFO timing{};
            timing.cbSize = sizeof(timing);
            if (SUCCEEDED(DwmGetCompositionTimingInfo(m_window, &timing))) {
                composedFrame = timing.cFrame;
                haveComposedFrame = true;
            }
        }
    } else {
        m_backdropRefreshRequested = false;
        DWM_TIMING_INFO timing{};
        timing.cbSize = sizeof(timing);
        if (SUCCEEDED(DwmGetCompositionTimingInfo(m_window, &timing))) {
            composedFrame = timing.cFrame;
            haveComposedFrame = true;
        }
    }
    const auto commitComposedFrame = [&]() noexcept {
        m_backdropDirtPending = false;
        if (haveComposedFrame) {
            m_backdropDwmFrame = composedFrame;
            m_backdropDwmFrameValid = true;
        }
    };

    // SRCCOPY-equivalent sample of the composed desktop. The render window is
    // omitted here so its swapchain does not refract back through the glass.
    // Magnifier exclusion leaves display affinity at WDA_NONE, so a recording
    // still sees the dock on every frame.
    ProfileScope::Mark("Renderer::BackdropBitBlt");
    HWND excludeDock[3] = {m_window};
    UINT excludeCount = 1U;
    if (m_hoverLabelWindow != nullptr) {
        excludeDock[excludeCount++] = m_hoverLabelWindow;
    }
    if (m_hoverPreviewWindow != nullptr) {
        excludeDock[excludeCount++] = m_hoverPreviewWindow;
    }
    if (!CaptureScreenExcluding(
            screenRectangle, m_backdropDibPixels, m_backdropDc, excludeDock, excludeCount)) {
        return false;
    }
    m_backdropOriginX = screenRectangle.left;
    m_backdropOriginY = screenRectangle.top;
    m_backdropOriginValid = true;

    // Noise-tolerant change check (preferred over raw FNV hash): a few flapping
    // pixels must not upload or advance BackdropChangeSerial.
    const size_t sampleDiffs = CountBackdropSampleDiffs();
    const bool meaningfullyChanged =
        !m_backdropValid || sampleDiffs > kBackdropChangeMinSamples;
    if (!meaningfullyChanged) {
        commitComposedFrame();
        if (changed != nullptr) {
            *changed = false;
        }
        return true;
    }
    {
        ProfileScope uploadScope("Renderer::UploadBackdropPixels");
        if (!UploadBackdropPixels()) {
            // GPU saturated: keep the previous backdrop; the next capture tick
            // retries instead of stalling the UI thread. Leave cFrame
            // unconsumed so that retry is not skipped.
            ProfileScope::Mark("Renderer::SkipBackdropUpload");
            return false;
        }
    }
    commitComposedFrame();
    m_backdropValid = true;
    CommitBackdropSamplesFromDib();
    ++m_backdropChangeSerial;
    if (changed != nullptr) {
        *changed = true;
    }
    return true;
}

bool Renderer::Render(const DockRenderState& state) {
    ProfileScope scope("Renderer::Render");
    if (state.width == 0 || state.height == 0 ||
        m_deviceLost.load(std::memory_order_acquire) ||
        m_device == nullptr || m_swapChain == nullptr || m_queue == nullptr ||
        m_fence == nullptr || m_commandList == nullptr ||
        m_rtvHeap == nullptr || m_srvHeap == nullptr || m_rootSignature == nullptr ||
        m_glassPipeline == nullptr || m_iconPipeline == nullptr) {
        return false;
    }

    try {
        if (m_frameLatencyWaitableObject != nullptr) {
            const DWORD timeout = 0;
            DWORD waitResult = WAIT_OBJECT_0;
            {
                ProfileScope waitScope("Renderer::WaitLatency");
                waitResult = WaitForSingleObject(m_frameLatencyWaitableObject, timeout);
            }
            if (waitResult == WAIT_TIMEOUT && state.skipIfGpuBusy) {
                ProfileScope::Mark("Renderer::SkipWaitable");
                return false;
            }
        }

        const UINT frameIndex = m_swapChain->GetCurrentBackBufferIndex();
        if (frameIndex >= kBufferCount || m_backBuffers[frameIndex] == nullptr) {
            return false;
        }
        FrameResource& frame = m_frames[frameIndex];
        UINT64 completed = 0;
        if (!TryReadCompletedFence(completed)) {
            return false;
        }
        if (frame.fenceValue != 0 && completed < frame.fenceValue) {
            if (state.skipIfGpuBusy) {
                ProfileScope::Mark("Renderer::SkipFence");
                return false;
            }
            static constexpr DWORD kFrameFenceWaitMs = 50;
            if (!WaitForFrame(frame, kFrameFenceWaitMs)) {
                ProfileScope::Mark("Renderer::DropContention");
                return false;
            }
        }

        Check(frame.allocator->Reset(), "Reset frame allocator");
        Check(m_commandList->Reset(frame.allocator.Get(), nullptr), "Reset command list");

    frame.mappedConstants->scene0[0] = static_cast<float>(state.width);
    frame.mappedConstants->scene0[1] = static_cast<float>(state.height);
    frame.mappedConstants->scene0[2] = state.glassAlpha;
    frame.mappedConstants->scene0[3] = state.dockScale;
    frame.mappedConstants->scene1[0] = static_cast<float>(state.fxFlags);
    frame.mappedConstants->scene1[1] = m_dpiScale;
    frame.mappedConstants->scene1[2] = state.showDevBounds ? 1.0F : 0.0F;
    frame.mappedConstants->scene1[3] = m_backdropValid ? 1.0F : 0.0F;
    frame.mappedConstants->scene2[0] = state.glintX;
    frame.mappedConstants->scene2[1] = state.glintY;
    frame.mappedConstants->scene2[2] = state.glintStrength;
    frame.mappedConstants->scene2[3] = std::max(0.0F, state.pillHalfWidthInsetPx);
    frame.mappedConstants->scene3[0] = std::clamp(state.chromeDarkInk, 0.0F, 1.0F);
    frame.mappedConstants->scene3[1] = 0.0F;
    frame.mappedConstants->scene3[2] = state.macosLiquidGlass ? 1.0F : 0.0F;
    frame.mappedConstants->scene3[3] = 0.0F;

    const bool uploadedBackdrop = m_backdropUploadDirty && m_backdropUpload != nullptr;
    if (uploadedBackdrop) {
        if (m_backdropInitialized) {
            D3D12_RESOURCE_BARRIER toCopy{};
            toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toCopy.Transition.pResource = m_backdropTexture.Get();
            toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            m_commandList->ResourceBarrier(1, &toCopy);
        }
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = m_backdropUpload.Get();
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint = m_backdropFootprint;
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = m_backdropTexture.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = 0;
        m_commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);

        D3D12_RESOURCE_BARRIER toShader{};
        toShader.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toShader.Transition.pResource = m_backdropTexture.Get();
        toShader.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toShader.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        toShader.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        m_commandList->ResourceBarrier(1, &toShader);

        m_backdropInitialized = true;
        m_backdropUploadDirty = false;
    }

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = m_backBuffers[frameIndex].Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    m_commandList->ResourceBarrier(1, &barrier);

    D3D12_CPU_DESCRIPTOR_HANDLE renderTarget = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    renderTarget.ptr += static_cast<SIZE_T>(frameIndex) * m_rtvDescriptorSize;
    m_commandList->OMSetRenderTargets(1, &renderTarget, FALSE, nullptr);

    D3D12_VIEWPORT viewport{0.0F, 0.0F, static_cast<float>(state.width),
        static_cast<float>(state.height), 0.0F, 1.0F};
    D3D12_RECT scissor{0, 0, static_cast<LONG>(state.width), static_cast<LONG>(state.height)};
    m_commandList->RSSetViewports(1, &viewport);
    m_commandList->RSSetScissorRects(1, &scissor);
    m_commandList->SetGraphicsRootSignature(m_rootSignature.Get());
    const D3D12_GPU_VIRTUAL_ADDRESS frameUploadGpu = frame.uploadBuffer->GetGPUVirtualAddress();
    m_commandList->SetGraphicsRootConstantBufferView(0, frameUploadGpu);
    m_commandList->SetGraphicsRootShaderResourceView(1, frameUploadGpu + sizeof(FrameConstants));
    ID3D12DescriptorHeap* heaps[] = {m_srvHeap.Get()};
    m_commandList->SetDescriptorHeaps(1, heaps);
    const D3D12_GPU_DESCRIPTOR_HANDLE srvTable0 = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
    m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // macOS 26 Liquid Glass dock runs a fixed 4-pair Gaussian stack (extraFrostPairs = 3)
    // in the half-resolution quadrant (height-scaled sigma >= 11.75 pt is well below
    // half-res Nyquist). Both dock modes finish the final vertical pass into m_blurTemp2
    // so GlassPS / MacosLiquidGlassDockPS sample m_blurTemp2 directly with a single fetch
    // on every frame (eliminating 17-51 taps/pixel on cached-blur hover, glint, and icon frames).
    const float frostAmt = state.macosLiquidGlass
        ? 0.875F
        : static_cast<float>((state.fxFlags >> 16) & 0xFFu) / 255.0F;
    const int extraFrostPairs = static_cast<int>(std::lround(
        std::clamp((frostAmt - 0.5F) * 2.0F, 0.0F, 1.0F) * 4.0F));
    const bool wantsBlur = state.macosLiquidGlass || (state.fxFlags & DOCK_FX_BLUR) != 0;
    if (wantsBlur && m_backdropValid && m_blurTemp2 == nullptr) {
        EnsureDockBlurTemp2();
    }
    const bool frostPass = wantsBlur && m_backdropValid &&
        m_blurTemp != nullptr && (extraFrostPairs == 0 || m_blurTemp2 != nullptr);
    const bool precomputedFinalV = frostPass && m_blurTemp2 != nullptr;
    frame.mappedConstants->scene3[3] = precomputedFinalV ? 1.0F : 0.0F;
    if (frostPass) {
        const BlurCacheKey blurKey{m_backdropGpuSerial, state.width, state.height,
            state.macosLiquidGlass ? 0u : (state.fxFlags & ~(0x3Fu << 8)),
            state.macosLiquidGlass ? 0 : static_cast<int>(std::lround(std::max(0.0F, state.pillHalfWidthInsetPx) * 4.0F)),
            state.macosLiquidGlass};
        const bool cachedReady = precomputedFinalV
            ? m_blurTemp2IsShaderResource
            : m_blurTempIsShaderResource;
        if (cachedReady && blurKey == m_blurCache) {
            ProfileScope::Mark("Renderer::ReuseCachedBlur");
        } else {
            D3D12_CPU_DESCRIPTOR_HANDLE blurRtvBase =
                m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
            blurRtvBase.ptr += static_cast<SIZE_T>(kBufferCount) * m_rtvDescriptorSize;
            if (state.macosLiquidGlass) {
                const UINT halfW = (state.width + 1U) / 2U;
                const UINT halfH = (state.height + 1U) / 2U;
                D3D12_VIEWPORT halfViewport{0.0F, 0.0F, static_cast<float>(halfW),
                    static_cast<float>(halfH), 0.0F, 1.0F};
                D3D12_RECT halfScissor{0, 0, static_cast<LONG>(halfW), static_cast<LONG>(halfH)};
                m_commandList->RSSetViewports(1, &halfViewport);
                m_commandList->RSSetScissorRects(1, &halfScissor);
                RecordFrostBlur(m_commandList.Get(), frostAmt, blurRtvBase, m_rtvDescriptorSize,
                    srvTable0, m_srvDescriptorSize, m_blurTemp.Get(), m_blurTempIsShaderResource,
                    m_blurTemp2.Get(), m_blurTemp2IsShaderResource, m_blurPipeline.Get(),
                    m_blurVPipeline.Get(), m_blurH2Pipeline.Get(), true);
                m_commandList->RSSetViewports(1, &viewport);
                m_commandList->RSSetScissorRects(1, &scissor);
            } else {
                RecordFrostBlur(m_commandList.Get(), frostAmt, blurRtvBase, m_rtvDescriptorSize,
                    srvTable0, m_srvDescriptorSize, m_blurTemp.Get(), m_blurTempIsShaderResource,
                    m_blurTemp2.Get(), m_blurTemp2IsShaderResource, m_blurPipeline.Get(),
                    m_blurVPipeline.Get(), m_blurH2Pipeline.Get(), precomputedFinalV);
            }
            m_blurCache = blurKey;
        }
        m_commandList->OMSetRenderTargets(1, &renderTarget, FALSE, nullptr);
    }

    D3D12_GPU_DESCRIPTOR_HANDLE glassSrvTable = srvTable0;
    if (precomputedFinalV) {
        glassSrvTable.ptr += 4ULL * m_srvDescriptorSize;
    }
    m_commandList->SetGraphicsRootDescriptorTable(2, glassSrvTable);
    m_commandList->SetPipelineState(m_glassPipeline.Get());
    m_commandList->DrawInstanced(3, 1, 0, 0);

    m_commandList->SetPipelineState(m_iconPipeline.Get());
    const UINT iconCount = std::min(static_cast<UINT>(state.icons.size()), kMaximumIcons);
    const UINT safeIconCount = std::max(m_iconCount, 1U);
    for (UINT index = 0; index < iconCount; ++index) {
        const DockIconRenderData& icon = state.icons[index];
        IconInstanceConstants& instance = frame.mappedIcons[index];
        instance.iconRect[0] = static_cast<float>(icon.bounds.left) + icon.offsetX;
        instance.iconRect[1] = static_cast<float>(icon.bounds.top) + icon.offsetY;
        instance.iconRect[2] = static_cast<float>(icon.bounds.right - icon.bounds.left);
        instance.iconRect[3] = static_cast<float>(icon.bounds.bottom - icon.bounds.top);
        instance.iconMeta[0] = icon.running ? std::clamp(icon.runningDotAlpha, 0.0F, 1.0F) : 0.0F;
        float mode = 0.0F;
        switch (icon.kind) {
        case DockIconKind::Divider:
        case DockIconKind::TrayDivider:
            mode = 2.0F;
            break;
        case DockIconKind::Clock:
            mode = icon.pressed ? 5.0F : 4.0F;
            break;
        case DockIconKind::Badge:
            mode = 4.0F;
            break;
        default:
            mode = icon.pressed ? 1.0F : 0.0F;
            break;
        }
        instance.iconMeta[1] = mode;
        instance.iconMeta[2] = (icon.dragged ? 1.0F : 0.0F) + (icon.adaptiveInk ? 2.0F : 0.0F);
        instance.iconMeta[3] = static_cast<float>(std::min(icon.textureIndex, safeIconCount - 1));
    }
    if (iconCount > 0) {
        m_commandList->DrawInstanced(6, iconCount, 0, 0);
    }

        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        m_commandList->ResourceBarrier(1, &barrier);
        Check(m_commandList->Close(), "Close command list");
        ID3D12CommandList* lists[] = {m_commandList.Get()};
        m_queue->ExecuteCommandLists(1, lists);
        HRESULT presentResult = S_OK;
        {
            ProfileScope presentScope("Renderer::Present");
            presentResult = m_swapChain->Present(state.allowBlockingGpuWait ? 1 : 0, 0);
        }
        if (presentResult == DXGI_ERROR_WAS_STILL_DRAWING ||
            presentResult == DXGI_ERROR_MODE_CHANGE_IN_PROGRESS) {
            SignalFrame(frame);
            if (uploadedBackdrop) {
                m_backdropCopyFenceValue = frame.fenceValue;
            }
            return false;
        }
        Check(presentResult, "Present composition frame");
        SignalFrame(frame);
        if (uploadedBackdrop) {
            m_backdropCopyFenceValue = frame.fenceValue;
        }
        m_lastDockSelfPresentMs = GetTickCount64();
        return true;
    } catch (const DeviceLostException&) {
        return false;
    }
}

void Renderer::FlushInternal() {
    ProfileScope scope("Renderer::Flush");
    if (m_deviceLost.load(std::memory_order_acquire)) {
        throw DeviceLostException(DXGI_ERROR_DEVICE_REMOVED, DeviceLostReason(), "Flush GPU");
    }
    if (m_queue == nullptr || m_fence == nullptr || m_fenceEvent == nullptr) {
        return;
    }

    UINT64 completed = 0;
    if (!TryReadCompletedFence(completed)) {
        throw DeviceLostException(DXGI_ERROR_DEVICE_REMOVED, DeviceLostReason(), "Read GPU flush fence");
    }

    const UINT64 value = ++m_fenceValue;
    Check(m_queue->Signal(m_fence.Get(), value), "Signal GPU flush fence");
    if (!TryReadCompletedFence(completed)) {
        throw DeviceLostException(DXGI_ERROR_DEVICE_REMOVED, DeviceLostReason(), "Read GPU flush fence");
    }
    if (completed < value) {
        Check(m_fence->SetEventOnCompletion(value, m_fenceEvent), "Set GPU flush fence event");
        WaitForSingleObject(m_fenceEvent, INFINITE);
        if (!TryReadCompletedFence(completed)) {
            throw DeviceLostException(DXGI_ERROR_DEVICE_REMOVED, DeviceLostReason(), "Wait GPU flush fence");
        }
    }
}

void Renderer::Flush() {
    try {
        FlushInternal();
    } catch (const DeviceLostException&) {
    }
}

HANDLE Renderer::FrameLatencyWaitableObject() const noexcept {
    return m_frameLatencyWaitableObject;
}

void Renderer::CreateDevice() {
    ComPtr<IDXGIFactory2> factory;
    Check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
    Check(factory.As(&m_factory), "Query IDXGIFactory6");

    const HRESULT created = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&m_device));
    if (FAILED(created) || m_device == nullptr) {
        Check(FAILED(created) ? created : E_FAIL,
            "D3D12CreateDevice for feature levels 12_2, 12_1, or 12_0");
    }

    D3D12_FEATURE_DATA_SHADER_MODEL shaderModel{D3D_SHADER_MODEL_6_6};
    const HRESULT shaderQuery = m_device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL,
        &shaderModel, sizeof(shaderModel));
    if (FAILED(shaderQuery)) {
        Check(shaderQuery, "Check Shader Model support");
    }
    if (shaderModel.HighestShaderModel < D3D_SHADER_MODEL_6_0) {
        throw std::runtime_error("This GPU driver does not expose Shader Model 6.0.");
    }
    m_shaderModel = shaderModel.HighestShaderModel >= D3D_SHADER_MODEL_6_6
        ? D3D_SHADER_MODEL_6_6
        : D3D_SHADER_MODEL_6_0;

    D3D12_COMMAND_QUEUE_DESC queue{};
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queue.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queue.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    queue.NodeMask = 0;
    Check(m_device->CreateCommandQueue(&queue, IID_PPV_ARGS(&m_queue)), "Create direct queue");
    Check(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)), "Create fence");
    if (m_fenceEvent != nullptr) {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }
    m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (m_fenceEvent == nullptr) {
        throw std::runtime_error("CreateEventW for D3D12 fence failed.");
    }
}

void Renderer::CreateCompositionSwapChain(HWND window, UINT width, UINT height) {
    DXGI_SWAP_CHAIN_DESC1 description{};
    description.Width = width;
    description.Height = height;
    description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    description.Stereo = FALSE;
    description.SampleDesc.Count = 1;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount = kBufferCount;
    description.Scaling = DXGI_SCALING_STRETCH;
    description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    description.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    description.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    ComPtr<IDXGISwapChain1> swapChain;
    Check(m_factory->CreateSwapChainForComposition(m_queue.Get(), &description, nullptr, &swapChain),
        "Create flip-discard composition swap chain");
    Check(swapChain.As(&m_swapChain), "Query IDXGISwapChain3");

    ComPtr<IDXGISwapChain2> swapChain2;
    Check(m_swapChain.As(&swapChain2), "Query IDXGISwapChain2");
    Check(swapChain2->SetMaximumFrameLatency(1), "Set maximum frame latency");
    if (m_frameLatencyWaitableObject != nullptr) {
        CloseHandle(m_frameLatencyWaitableObject);
        m_frameLatencyWaitableObject = nullptr;
    }
    m_frameLatencyWaitableObject = swapChain2->GetFrameLatencyWaitableObject();
    if (m_frameLatencyWaitableObject == nullptr) {
        throw std::runtime_error("Composition swap chain did not provide a frame latency waitable object.");
    }

    Check(DCompositionCreateDevice(nullptr, IID_PPV_ARGS(&m_compositionDevice)),
        "DCompositionCreateDevice");
    Check(m_compositionDevice->CreateTargetForHwnd(window, TRUE, &m_compositionTarget),
        "Create DirectComposition target");
    Check(m_compositionDevice->CreateVisual(&m_compositionVisual), "Create DirectComposition visual");
    Check(m_compositionVisual->SetContent(m_swapChain.Get()), "Set composition visual swap chain");
    Check(m_compositionTarget->SetRoot(m_compositionVisual.Get()), "Set composition root");
    Check(m_compositionDevice->Commit(), "Commit DirectComposition tree");
}

void Renderer::SetContentOffsetY(float offsetY) noexcept {
    if (m_deviceLost.load(std::memory_order_acquire) ||
        m_compositionVisual == nullptr || m_compositionDevice == nullptr) {
        return;
    }
    if (m_contentOffsetValid && m_contentOffsetY == offsetY) {
        return;
    }
    const HRESULT offsetResult = m_compositionVisual->SetOffsetY(offsetY);
    if (FAILED(offsetResult)) {
        if (device_lost_policy::IsDeviceLostHresult(static_cast<uint32_t>(offsetResult))) {
            MarkDeviceLost(offsetResult);
        }
        return;
    }
    const HRESULT commitResult = m_compositionDevice->Commit();
    if (FAILED(commitResult)) {
        if (device_lost_policy::IsDeviceLostHresult(static_cast<uint32_t>(commitResult))) {
            MarkDeviceLost(commitResult);
        }
        return;
    }
    m_contentOffsetY = offsetY;
    m_contentOffsetValid = true;
}

void Renderer::CreateFrameResources() {
    static_assert(sizeof(FrameConstants) == 256, "FrameConstants must stay 256-byte aligned.");
    const D3D12_HEAP_PROPERTIES uploadHeap = HeapProperties(D3D12_HEAP_TYPE_UPLOAD);
    const D3D12_RESOURCE_DESC frameUpload =
        BufferDescription(sizeof(FrameConstants) + sizeof(IconInstanceConstants) * kMaximumIcons);
    for (FrameResource& frame : m_frames) {
        Check(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                  IID_PPV_ARGS(&frame.allocator)),
            "Create frame allocator");
        Check(m_device->CreateCommittedResource(&uploadHeap,
                  D3D12_HEAP_FLAG_NONE, &frameUpload,
                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&frame.uploadBuffer)),
            "Create unified frame upload buffer");
        uint8_t* mapped = nullptr;
        Check(frame.uploadBuffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped)),
            "Map unified frame upload buffer");
        frame.mappedConstants = reinterpret_cast<FrameConstants*>(mapped);
        frame.mappedIcons = reinterpret_cast<IconInstanceConstants*>(mapped + sizeof(FrameConstants));
    }

    Check(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_frames[0].allocator.Get(),
              nullptr, IID_PPV_ARGS(&m_commandList)),
        "Create reusable command list");
    Check(m_commandList->Close(), "Close initial command list");
}

void Renderer::CreateRootSignatureAndPipelines() {
    D3D12_DESCRIPTOR_RANGE1 range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 4;
    range.BaseShaderRegister = 1;
    range.RegisterSpace = 0;
    range.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_NONE;
    range.OffsetInDescriptorsFromTableStart = 0;

    std::array<D3D12_ROOT_PARAMETER1, 3> parameters{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[0].Descriptor.ShaderRegister = 0;
    parameters[0].Descriptor.RegisterSpace = 0;
    parameters[0].Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;

    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[1].Descriptor.ShaderRegister = 0;
    parameters[1].Descriptor.RegisterSpace = 0;
    parameters[1].Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;

    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[2].DescriptorTable.NumDescriptorRanges = 1;
    parameters[2].DescriptorTable.pDescriptorRanges = &range;

    D3D12_STATIC_SAMPLER_DESC linearSampler{};
    linearSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    linearSampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearSampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearSampler.MipLODBias = 0.0F;
    linearSampler.MaxAnisotropy = 1;
    linearSampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    linearSampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    linearSampler.MinLOD = 0.0F;
    linearSampler.MaxLOD = D3D12_FLOAT32_MAX;
    linearSampler.ShaderRegister = 0;
    linearSampler.RegisterSpace = 0;
    linearSampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC pointSampler = linearSampler;
    pointSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    pointSampler.ShaderRegister = 1;

    const std::array samplers = {linearSampler, pointSampler};

    D3D12_ROOT_SIGNATURE_DESC1 root{};
    root.NumParameters = static_cast<UINT>(parameters.size());
    root.pParameters = parameters.data();
    root.NumStaticSamplers = static_cast<UINT>(samplers.size());
    root.pStaticSamplers = samplers.data();
    root.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC versioned{};
    versioned.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    versioned.Desc_1_1 = root;

    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3DBlob> errors;
    const HRESULT serializedResult = D3D12SerializeVersionedRootSignature(&versioned, &serialized, &errors);
    if (FAILED(serializedResult)) {
        ThrowFailure(serializedResult, "Serialize D3D12 root signature");
    }
    Check(m_device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
              IID_PPV_ARGS(&m_rootSignature)),
        "Create root signature");

    D3D12_GRAPHICS_PIPELINE_STATE_DESC basePipeline{};
    basePipeline.pRootSignature = m_rootSignature.Get();
    // GlassPS always draws over a freshly-cleared (0,0,0,0) target and outputs
    // premultiplied RGBA; disabling blending eliminates destination ROP reads.
    basePipeline.BlendState = D3D12_BLEND_DESC{};
    basePipeline.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    basePipeline.SampleMask = UINT_MAX;
    basePipeline.RasterizerState = RasterizerDescription();
    basePipeline.DepthStencilState.DepthEnable = FALSE;
    basePipeline.DepthStencilState.StencilEnable = FALSE;
    basePipeline.InputLayout = {nullptr, 0};
    basePipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    basePipeline.NumRenderTargets = 1;
    basePipeline.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    basePipeline.SampleDesc.Count = 1;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC glassDesc = basePipeline;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC blurHDesc = basePipeline;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC blurVDesc = basePipeline;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC blurH2Desc = basePipeline;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC iconDesc = basePipeline;
    iconDesc.BlendState = PremultipliedBlendDescription();

    if (m_shaderModel == D3D_SHADER_MODEL_6_6) {
        glassDesc.VS = Shader(gGlassVs66, sizeof(gGlassVs66));
        glassDesc.PS = Shader(gGlassPs66, sizeof(gGlassPs66));
        blurHDesc.VS = Shader(gGlassVs66, sizeof(gGlassVs66));
        blurHDesc.PS = Shader(gBlurPs66, sizeof(gBlurPs66));
        blurVDesc.VS = Shader(gGlassVs66, sizeof(gGlassVs66));
        blurVDesc.PS = Shader(gBlurVPs66, sizeof(gBlurVPs66));
        blurH2Desc.VS = Shader(gGlassVs66, sizeof(gGlassVs66));
        blurH2Desc.PS = Shader(gBlurH2Ps66, sizeof(gBlurH2Ps66));
        iconDesc.VS = Shader(gIconVs66, sizeof(gIconVs66));
        iconDesc.PS = Shader(gIconPs66, sizeof(gIconPs66));
    } else {
        glassDesc.VS = Shader(gGlassVs60, sizeof(gGlassVs60));
        glassDesc.PS = Shader(gGlassPs60, sizeof(gGlassPs60));
        blurHDesc.VS = Shader(gGlassVs60, sizeof(gGlassVs60));
        blurHDesc.PS = Shader(gBlurPs60, sizeof(gBlurPs60));
        blurVDesc.VS = Shader(gGlassVs60, sizeof(gGlassVs60));
        blurVDesc.PS = Shader(gBlurVPs60, sizeof(gBlurVPs60));
        blurH2Desc.VS = Shader(gGlassVs60, sizeof(gGlassVs60));
        blurH2Desc.PS = Shader(gBlurH2Ps60, sizeof(gBlurH2Ps60));
        iconDesc.VS = Shader(gIconVs60, sizeof(gIconVs60));
        iconDesc.PS = Shader(gIconPs60, sizeof(gIconPs60));
    }

    uint64_t shaderHash = 14695981039346656037ULL;
    const auto shaderModelTag = static_cast<uint32_t>(m_shaderModel);
    Fnv1aUpdate(shaderHash, &shaderModelTag, sizeof(shaderModelTag));
    Fnv1aUpdate(shaderHash, serialized->GetBufferPointer(), serialized->GetBufferSize());
    Fnv1aUpdate(shaderHash, glassDesc.VS.pShaderBytecode, glassDesc.VS.BytecodeLength);
    Fnv1aUpdate(shaderHash, glassDesc.PS.pShaderBytecode, glassDesc.PS.BytecodeLength);
    Fnv1aUpdate(shaderHash, blurHDesc.PS.pShaderBytecode, blurHDesc.PS.BytecodeLength);
    Fnv1aUpdate(shaderHash, blurVDesc.PS.pShaderBytecode, blurVDesc.PS.BytecodeLength);
    Fnv1aUpdate(shaderHash, blurH2Desc.PS.pShaderBytecode, blurH2Desc.PS.BytecodeLength);
    Fnv1aUpdate(shaderHash, iconDesc.VS.pShaderBytecode, iconDesc.VS.BytecodeLength);
    Fnv1aUpdate(shaderHash, iconDesc.PS.pShaderBytecode, iconDesc.PS.BytecodeLength);

    ComPtr<ID3D12Device1> device1;
    static_cast<void>(m_device.As(&device1));
    const std::wstring cachePath = device1 != nullptr ? PsoCachePath(m_shaderModel) : std::wstring{};

    // Try loading precompiled native driver PSOs from disk so warm startups
    // bypass DXIL-to-ISA shader compilation (~1 ms vs hundreds of ms cold).
    bool cacheMiss = false;
    if (device1 != nullptr && !cachePath.empty()) {
        std::vector<uint8_t> cacheBytes;
        if (ReadPsoCacheFile(cachePath, shaderHash, cacheBytes)) {
            ComPtr<ID3D12PipelineLibrary> library;
            const SIZE_T blobSize = cacheBytes.size() - sizeof(PsoCacheHeader);
            if (SUCCEEDED(device1->CreatePipelineLibrary(
                    cacheBytes.data() + sizeof(PsoCacheHeader), blobSize,
                    IID_PPV_ARGS(&library))) && library != nullptr) {
                static_cast<void>(library->LoadGraphicsPipeline(L"Glass", &glassDesc,
                    IID_PPV_ARGS(&m_glassPipeline)));
                static_cast<void>(library->LoadGraphicsPipeline(L"BlurH", &blurHDesc,
                    IID_PPV_ARGS(&m_blurPipeline)));
                static_cast<void>(library->LoadGraphicsPipeline(L"BlurV", &blurVDesc,
                    IID_PPV_ARGS(&m_blurVPipeline)));
                static_cast<void>(library->LoadGraphicsPipeline(L"BlurH2", &blurH2Desc,
                    IID_PPV_ARGS(&m_blurH2Pipeline)));
                static_cast<void>(library->LoadGraphicsPipeline(L"Icon", &iconDesc,
                    IID_PPV_ARGS(&m_iconPipeline)));
            }
            // Release library before cacheBytes goes out of scope.
            library.Reset();
        }
    }

    const bool needGlass = m_glassPipeline == nullptr;
    const bool needAux = m_blurPipeline == nullptr || m_blurVPipeline == nullptr ||
        m_blurH2Pipeline == nullptr || m_iconPipeline == nullptr;
    cacheMiss = needGlass || needAux;

    if (cacheMiss) {
        // ID3D12Device::CreateGraphicsPipelineState is free-threaded. Overlap
        // the large GlassPS compilation with two parallel tasks for the blur
        // and icon PSOs so cold-cache starts finish faster.
        const bool needBlurPair = m_blurPipeline == nullptr || m_blurVPipeline == nullptr;
        const bool needAuxPair = m_blurH2Pipeline == nullptr || m_iconPipeline == nullptr;
        std::future<void> blurFuture;
        std::future<void> auxFuture;
        if (needBlurPair && (needGlass || needAuxPair)) {
            blurFuture = std::async(std::launch::async, [&] {
                if (m_blurPipeline == nullptr) {
                    Check(m_device->CreateGraphicsPipelineState(&blurHDesc,
                              IID_PPV_ARGS(&m_blurPipeline)),
                        "Create blur pipeline");
                }
                if (m_blurVPipeline == nullptr) {
                    Check(m_device->CreateGraphicsPipelineState(&blurVDesc,
                              IID_PPV_ARGS(&m_blurVPipeline)),
                        "Create vertical iteration blur pipeline");
                }
            });
        }
        if (needAuxPair && (needGlass || needBlurPair)) {
            auxFuture = std::async(std::launch::async, [&] {
                if (m_blurH2Pipeline == nullptr) {
                    Check(m_device->CreateGraphicsPipelineState(&blurH2Desc,
                              IID_PPV_ARGS(&m_blurH2Pipeline)),
                        "Create horizontal iteration blur pipeline");
                }
                if (m_iconPipeline == nullptr) {
                    Check(m_device->CreateGraphicsPipelineState(&iconDesc,
                              IID_PPV_ARGS(&m_iconPipeline)),
                        "Create icon pipeline");
                }
            });
        }
        if (needGlass) {
            Check(m_device->CreateGraphicsPipelineState(&glassDesc,
                      IID_PPV_ARGS(&m_glassPipeline)),
                "Create glass pipeline");
        }
        if (blurFuture.valid()) {
            blurFuture.get();
        } else if (needBlurPair) {
            if (m_blurPipeline == nullptr) {
                Check(m_device->CreateGraphicsPipelineState(&blurHDesc,
                          IID_PPV_ARGS(&m_blurPipeline)),
                    "Create blur pipeline");
            }
            if (m_blurVPipeline == nullptr) {
                Check(m_device->CreateGraphicsPipelineState(&blurVDesc,
                          IID_PPV_ARGS(&m_blurVPipeline)),
                    "Create vertical iteration blur pipeline");
            }
        }
        if (auxFuture.valid()) {
            auxFuture.get();
        } else if (needAuxPair) {
            if (m_blurH2Pipeline == nullptr) {
                Check(m_device->CreateGraphicsPipelineState(&blurH2Desc,
                          IID_PPV_ARGS(&m_blurH2Pipeline)),
                    "Create horizontal iteration blur pipeline");
            }
            if (m_iconPipeline == nullptr) {
                Check(m_device->CreateGraphicsPipelineState(&iconDesc,
                          IID_PPV_ARGS(&m_iconPipeline)),
                    "Create icon pipeline");
            }
        }

        if (device1 != nullptr && !cachePath.empty()) {
            ComPtr<ID3D12PipelineLibrary> saveLibrary;
            if (SUCCEEDED(device1->CreatePipelineLibrary(nullptr, 0,
                    IID_PPV_ARGS(&saveLibrary))) && saveLibrary != nullptr) {
                const bool stored =
                    SUCCEEDED(saveLibrary->StorePipeline(L"Glass", m_glassPipeline.Get())) &&
                    SUCCEEDED(saveLibrary->StorePipeline(L"BlurH", m_blurPipeline.Get())) &&
                    SUCCEEDED(saveLibrary->StorePipeline(L"BlurV", m_blurVPipeline.Get())) &&
                    SUCCEEDED(saveLibrary->StorePipeline(L"BlurH2", m_blurH2Pipeline.Get())) &&
                    SUCCEEDED(saveLibrary->StorePipeline(L"Icon", m_iconPipeline.Get()));
                if (stored) {
                    const SIZE_T serializedSize = saveLibrary->GetSerializedSize();
                    if (serializedSize > 0 &&
                        serializedSize <= kMaxPsoCacheBytes - sizeof(PsoCacheHeader)) {
                        std::vector<uint8_t> out(sizeof(PsoCacheHeader) + serializedSize);
                        const PsoCacheHeader header{kPsoCacheMagic, kPsoCacheVersion, shaderHash};
                        std::memcpy(out.data(), &header, sizeof(header));
                        if (SUCCEEDED(saveLibrary->Serialize(out.data() + sizeof(PsoCacheHeader),
                                serializedSize))) {
                            WritePsoCacheFileAsync(cachePath, std::move(out));
                        }
                    }
                }
            }
        }
    }

    D3D12_DESCRIPTOR_HEAP_DESC descriptors{};
    descriptors.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    descriptors.NumDescriptors = kSrvDescriptorsPerTable * kSrvTableCount;
    descriptors.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    Check(m_device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(&m_srvHeap)),
        "Create shader resource descriptor heap");
    m_srvDescriptorSize = m_device->GetDescriptorHandleIncrementSize(descriptors.Type);
    InitDualSrvTables(m_device.Get(), m_srvDescriptorSize, m_srvHeap.Get(),
        nullptr, 1U, nullptr, nullptr, nullptr);
}

void Renderer::CreateRenderTargets() {
    if (m_rtvHeap == nullptr) {
        D3D12_DESCRIPTOR_HEAP_DESC descriptors{};
        descriptors.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        descriptors.NumDescriptors = kBufferCount + 2;
        descriptors.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        Check(m_device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(&m_rtvHeap)),
            "Create render target descriptor heap");
        m_rtvDescriptorSize = m_device->GetDescriptorHandleIncrementSize(descriptors.Type);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE handle = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT index = 0; index < kBufferCount; ++index) {
        Check(m_swapChain->GetBuffer(index, IID_PPV_ARGS(&m_backBuffers[index])),
            "Get swap chain buffer");
        m_device->CreateRenderTargetView(m_backBuffers[index].Get(), nullptr, handle);
        handle.ptr += m_rtvDescriptorSize;
    }
}

void Renderer::CreateBackdropResources() {
    ReleaseBackdropResources();

    try {
        HDC screen = GetDC(nullptr);
        if (screen == nullptr) {
            throw std::runtime_error("GetDC for desktop backdrop failed.");
        }

        m_backdropDc = CreateCompatibleDC(screen);
        BITMAPV5HEADER header = CaptureDibHeader(m_width, m_height);
        void* bits = nullptr;
        m_backdropBitmap = CreateDIBSection(screen, reinterpret_cast<const BITMAPINFO*>(&header),
            DIB_RGB_COLORS, &bits, nullptr, 0);
        const int released = ReleaseDC(nullptr, screen);
        if (released == 0) {
            throw std::runtime_error("ReleaseDC for desktop backdrop failed.");
        }
        if (m_backdropDc == nullptr || m_backdropBitmap == nullptr || bits == nullptr) {
            throw std::runtime_error("Create desktop backdrop DIB failed.");
        }

        m_backdropDibPixels = static_cast<uint8_t*>(bits);
        m_backdropPreviousBitmap = SelectObject(m_backdropDc, m_backdropBitmap);
        if (m_backdropPreviousBitmap == nullptr || m_backdropPreviousBitmap == HGDI_ERROR) {
            throw std::runtime_error("Select desktop backdrop DIB failed.");
        }
        std::memset(m_backdropDibPixels, 0,
            static_cast<size_t>(m_width) * static_cast<size_t>(m_height) * 4U);

        const D3D12_RESOURCE_DESC texture = TextureDescription(m_width, m_height);
        const D3D12_HEAP_PROPERTIES defaultHeap = HeapProperties(D3D12_HEAP_TYPE_DEFAULT);
        Check(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texture,
                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_backdropTexture)),
            "Create desktop backdrop texture");

        UINT64 rowSize = 0;
        UINT64 uploadSize = 0;
        m_device->GetCopyableFootprints(&texture, 0, 1, 0, &m_backdropFootprint,
            &m_backdropRowCount, &rowSize, &uploadSize);
        const D3D12_RESOURCE_DESC upload = BufferDescription(uploadSize);
        const D3D12_HEAP_PROPERTIES uploadHeap = HeapProperties(D3D12_HEAP_TYPE_UPLOAD);
        Check(m_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upload,
                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_backdropUpload)),
            "Create desktop backdrop upload resource");
        Check(m_backdropUpload->Map(0, nullptr,
                  reinterpret_cast<void**>(&m_backdropUploadPixels)),
            "Map desktop backdrop upload resource");
        m_backdropCopyFenceValue = 0;

        // Separable-frost temp targets live in PIXEL_SHADER_RESOURCE between draws so
        // static dual descriptor tables never reference a RENDER_TARGET resource.
        D3D12_RESOURCE_DESC blurDesc = TextureDescription(m_width, m_height);
        blurDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        const D3D12_HEAP_PROPERTIES blurHeapProps = HeapProperties(D3D12_HEAP_TYPE_DEFAULT);
        Check(m_device->CreateCommittedResource(&blurHeapProps, D3D12_HEAP_FLAG_NONE, &blurDesc,
                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&m_blurTemp)),
            "Create frost blur temp texture");

        D3D12_CPU_DESCRIPTOR_HANDLE blurRtv =
            m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        blurRtv.ptr += static_cast<SIZE_T>(kBufferCount) * m_rtvDescriptorSize;
        m_device->CreateRenderTargetView(m_blurTemp.Get(), nullptr, blurRtv);

        m_blurTemp2.Reset();
        m_blurTemp2IsShaderResource = false;

        InitDualSrvTables(m_device.Get(), m_srvDescriptorSize, m_srvHeap.Get(),
            m_iconAtlas.Get(), m_iconCount, m_backdropTexture.Get(),
            m_blurTemp.Get(), nullptr);
        m_blurTempIsShaderResource = true;
        m_blurCache = {};

        static_cast<void>(UploadBackdropPixels());
    } catch (...) {
        ReleaseBackdropResources();
        throw;
    }
}

void Renderer::EnsureDockBlurTemp2() {
    if (m_blurTemp2 != nullptr || m_deviceLost.load(std::memory_order_acquire) ||
        m_device == nullptr || m_rtvHeap == nullptr || m_srvHeap == nullptr) {
        return;
    }
    D3D12_RESOURCE_DESC blurDesc = TextureDescription(m_width, m_height);
    blurDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const D3D12_HEAP_PROPERTIES blurHeapProps = HeapProperties(D3D12_HEAP_TYPE_DEFAULT);
    const HRESULT created = m_device->CreateCommittedResource(&blurHeapProps, D3D12_HEAP_FLAG_NONE,
        &blurDesc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&m_blurTemp2));
    if (FAILED(created)) {
        m_blurTemp2.Reset();
        const HRESULT reason = m_device->GetDeviceRemovedReason();
        if (device_lost_policy::IsDeviceLost(static_cast<uint32_t>(created),
                static_cast<uint32_t>(reason))) {
            MarkDeviceLost(FAILED(reason) ? reason : created);
        }
        return;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE blurRtv2 = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    blurRtv2.ptr += static_cast<SIZE_T>(kBufferCount + 1) * m_rtvDescriptorSize;
    m_device->CreateRenderTargetView(m_blurTemp2.Get(), nullptr, blurRtv2);
    InitDualSrvTables(m_device.Get(), m_srvDescriptorSize, m_srvHeap.Get(),
        m_iconAtlas.Get(), m_iconCount, m_backdropTexture.Get(),
        m_blurTemp.Get(), m_blurTemp2.Get());
    m_blurTemp2IsShaderResource = true;
}

bool Renderer::EnsurePanelPipelineResources() {
    if (m_deviceLost.load(std::memory_order_acquire) || m_device == nullptr) {
        return false;
    }
    if (m_panelAllocator != nullptr && m_panelCommandList != nullptr &&
        m_panelAllocator2 != nullptr && m_panelCommandList2 != nullptr &&
        m_panelConstants != nullptr && m_panelMappedConstants != nullptr &&
        m_panelConstants2 != nullptr && m_panelMappedConstants2 != nullptr &&
        m_panelIconInstances != nullptr) {
        return true;
    }
    try {
        ReleasePanelPipelineResources();
        Check(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                  IID_PPV_ARGS(&m_panelAllocator)),
            "Create panel glass command allocator");
        Check(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                  m_panelAllocator.Get(), nullptr,
                  IID_PPV_ARGS(&m_panelCommandList)),
            "Create panel glass command list");
        Check(m_panelCommandList->Close(), "Close initial panel glass command list");
        Check(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                  IID_PPV_ARGS(&m_panelAllocator2)),
            "Create second panel glass command allocator");
        Check(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                  m_panelAllocator2.Get(), nullptr,
                  IID_PPV_ARGS(&m_panelCommandList2)),
            "Create second panel glass command list");
        Check(m_panelCommandList2->Close(), "Close initial second panel glass command list");

        const D3D12_HEAP_PROPERTIES panelUploadHeap = HeapProperties(D3D12_HEAP_TYPE_UPLOAD);
        const D3D12_RESOURCE_DESC constantBuffer = BufferDescription(sizeof(FrameConstants));
        Check(m_device->CreateCommittedResource(&panelUploadHeap, D3D12_HEAP_FLAG_NONE, &constantBuffer,
                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_panelConstants)),
            "Create panel constant buffer");
        Check(m_panelConstants->Map(0, nullptr, reinterpret_cast<void**>(&m_panelMappedConstants)),
            "Map panel constant buffer");
        Check(m_device->CreateCommittedResource(&panelUploadHeap, D3D12_HEAP_FLAG_NONE, &constantBuffer,
                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_panelConstants2)),
            "Create second panel constant buffer");
        Check(m_panelConstants2->Map(0, nullptr, reinterpret_cast<void**>(&m_panelMappedConstants2)),
            "Map second panel constant buffer");
        const D3D12_RESOURCE_DESC instanceBuffer =
            BufferDescription(sizeof(IconInstanceConstants) * 128U);
        Check(m_device->CreateCommittedResource(&panelUploadHeap, D3D12_HEAP_FLAG_NONE, &instanceBuffer,
                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_panelIconInstances)),
            "Create panel icon instance stub");
        m_panelListFence[0] = 0;
        m_panelListFence[1] = 0;
        return true;
    } catch (...) {
        ReleasePanelPipelineResources();
        return false;
    }
}

void Renderer::ReleasePanelPipelineResources() noexcept {
    if (m_panelConstants != nullptr && m_panelMappedConstants != nullptr) {
        m_panelConstants->Unmap(0, nullptr);
    }
    m_panelMappedConstants = nullptr;
    m_panelConstants.Reset();
    if (m_panelConstants2 != nullptr && m_panelMappedConstants2 != nullptr) {
        m_panelConstants2->Unmap(0, nullptr);
    }
    m_panelMappedConstants2 = nullptr;
    m_panelConstants2.Reset();
    m_panelIconInstances.Reset();
    m_panelCommandList.Reset();
    m_panelAllocator.Reset();
    m_panelCommandList2.Reset();
    m_panelAllocator2.Reset();
    m_panelListFence[0] = 0;
    m_panelListFence[1] = 0;
}

void Renderer::TrimIdlePanelResources() noexcept {
    CancelLiveGlassPanelBake();
    ReleasePanelGlassResources();
    ReleasePanelGlassPool();
    ReleasePanelCapturePool();
    ReleasePanelPipelineResources();
    std::vector<CcShapeDesc>().swap(m_ccShapes);
    std::vector<float>().swap(m_ccFaceLuma);
    TrimSampleWorkerResources(false);
}

void Renderer::ReleaseHiddenResources() noexcept {
    TrimIdlePanelResources();
    ResetStripWatch();
    m_deferredSelfCheckDueMs = 0;
    std::vector<uint32_t>().swap(m_backdropCommittedSamples);
    TrimSampleWorkerResources(true);
}

void Renderer::ReleaseBackdropResources() noexcept {
    if (m_backdropUpload != nullptr && m_backdropUploadPixels != nullptr) {
        m_backdropUpload->Unmap(0, nullptr);
    }
    m_backdropUploadPixels = nullptr;
    m_backdropUpload.Reset();
    m_backdropUploadDirty = false;
    m_backdropCopyFenceValue = 0;
    m_backdropTexture.Reset();
    m_blurTemp.Reset();
    m_blurTempIsShaderResource = false;
    m_blurTemp2.Reset();
    m_blurTemp2IsShaderResource = false;
    m_blurCache = {};
    m_backdropFootprint = {};
    m_backdropRowCount = 0;
    m_backdropInitialized = false;
    m_backdropValid = false;
    m_backdropChangeSerial = 0;
    m_backdropDwmFrame = 0;
    m_backdropDwmFrameValid = false;
    m_backdropRefreshRequested = false;
    m_backdropDirtPending = false;
    m_deferredSelfCheckDueMs = 0;
    m_backdropCommittedSamples.clear();
    ResetStripWatch();

    if (m_backdropDc != nullptr && m_backdropPreviousBitmap != nullptr &&
        m_backdropPreviousBitmap != HGDI_ERROR) {
        SelectObject(m_backdropDc, m_backdropPreviousBitmap);
    }
    m_backdropPreviousBitmap = nullptr;
    if (m_backdropBitmap != nullptr) {
        DeleteObject(m_backdropBitmap);
    }
    m_backdropBitmap = nullptr;
    m_backdropDibPixels = nullptr;
    if (m_backdropDc != nullptr) {
        DeleteDC(m_backdropDc);
    }
    m_backdropDc = nullptr;
}

size_t Renderer::CountBackdropSampleDiffs() const noexcept {
    if (m_backdropDibPixels == nullptr || m_width == 0 || m_height == 0 ||
        m_backdropCommittedSamples.empty()) {
        return SIZE_MAX / 4U;
    }
    const uint32_t* words = reinterpret_cast<const uint32_t*>(m_backdropDibPixels);
    const size_t count =
        static_cast<size_t>(m_width) * static_cast<size_t>(m_height);
    constexpr size_t stride = 8;
    size_t sampleCount = (count + stride - 1) / stride;
    if (count > 0) {
        if ((count - 1) % stride != 0) {
            ++sampleCount;
        }
    }
    if (m_backdropCommittedSamples.size() != sampleCount) {
        return SIZE_MAX / 4U;
    }
    size_t diffs = 0;
    size_t sample = 0;
    for (size_t index = 0; index < count; index += stride) {
        if (BackdropRgbDiffers(words[index], m_backdropCommittedSamples[sample++])) {
            if (++diffs > kBackdropChangeMinSamples) {
                return diffs;
            }
        }
    }
    if (count > 0 && (count - 1) % stride != 0) {
        if (BackdropRgbDiffers(words[count - 1], m_backdropCommittedSamples[sample++])) {
            ++diffs;
        }
    }
    return diffs;
}

void Renderer::CommitBackdropSamplesFromDib() noexcept {
    m_backdropCommittedSamples.clear();
    if (m_backdropDibPixels == nullptr || m_width == 0 || m_height == 0) {
        return;
    }
    const uint32_t* words = reinterpret_cast<const uint32_t*>(m_backdropDibPixels);
    const size_t count =
        static_cast<size_t>(m_width) * static_cast<size_t>(m_height);
    constexpr size_t stride = 8;
    m_backdropCommittedSamples.reserve((count / stride) + 2U);
    for (size_t index = 0; index < count; index += stride) {
        m_backdropCommittedSamples.push_back(words[index]);
    }
    if (count > 0 && (count - 1) % stride != 0) {
        m_backdropCommittedSamples.push_back(words[count - 1]);
    }
}

bool Renderer::UploadBackdropPixels() {
    if (m_deviceLost.load(std::memory_order_acquire) ||
        m_backdropDibPixels == nullptr || m_backdropUploadPixels == nullptr) {
        return false;
    }
    static constexpr DWORD kCopyWaitMs = 50;
    try {
        if (!m_backdropUploadDirty && !WaitForBackdropCopy(kCopyWaitMs)) {
            return false;
        }
    } catch (const DeviceLostException&) {
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(m_width) * 4U;
    for (UINT row = 0; row < m_backdropRowCount; ++row) {
        std::memcpy(m_backdropUploadPixels + m_backdropFootprint.Offset +
                static_cast<size_t>(row) * m_backdropFootprint.Footprint.RowPitch,
            m_backdropDibPixels + static_cast<size_t>(row) * rowBytes, rowBytes);
    }
    m_backdropUploadDirty = true;
    ++m_backdropGpuSerial;
    m_blurCache = {};
    return true;
}

bool Renderer::WaitForBackdropCopy(DWORD timeoutMs) {
    if (m_backdropCopyFenceValue == 0) {
        return true;
    }
    UINT64 completed = 0;
    if (!TryReadCompletedFence(completed)) {
        return false;
    }
    if (completed >= m_backdropCopyFenceValue) {
        return true;
    }
    Check(m_fence->SetEventOnCompletion(m_backdropCopyFenceValue, m_fenceEvent),
        "Set backdrop copy fence event");
    if (WaitForSingleObject(m_fenceEvent, timeoutMs) != WAIT_OBJECT_0) {
        return false;
    }
    return TryReadCompletedFence(completed);
}

bool Renderer::WaitForFrame(FrameResource& frame, DWORD timeoutMs) {
    ProfileScope scope("Renderer::WaitForFrame");
    if (frame.fenceValue == 0) {
        return true;
    }
    UINT64 completed = 0;
    if (!TryReadCompletedFence(completed)) {
        return false;
    }
    if (completed >= frame.fenceValue) {
        return true;
    }

    Check(m_fence->SetEventOnCompletion(frame.fenceValue, m_fenceEvent), "Set frame fence event");
    if (WaitForSingleObject(m_fenceEvent, timeoutMs) != WAIT_OBJECT_0) {
        return false;
    }
    return TryReadCompletedFence(completed);
}

void Renderer::WaitForAllFrames() {
    ProfileScope scope("Renderer::WaitForAllFrames");
    for (FrameResource& frame : m_frames) {
        if (m_deviceLost.load(std::memory_order_acquire)) {
            return;
        }
        static_cast<void>(WaitForFrame(frame));
    }
}

void Renderer::CreateFallbackIcon(UINT textureIndex, ID3D12GraphicsCommandList* commandList) {
    const UINT displayExtent = m_iconPixelExtent;
    std::vector<uint8_t> pixels;
    if (HICON icon = LoadIconW(nullptr, IDI_APPLICATION)) {
        pixels = RasterizeIcon(icon, displayExtent);
    }
    if (pixels.empty()) {
        pixels.assign(static_cast<size_t>(displayExtent) * static_cast<size_t>(displayExtent) * 4U, 0);
        const int margin = static_cast<int>(displayExtent) / 5;
        for (int y = margin; y < static_cast<int>(displayExtent) - margin; ++y) {
            for (int x = margin; x < static_cast<int>(displayExtent) - margin; ++x) {
                const size_t offset = (static_cast<size_t>(y) * displayExtent + static_cast<UINT>(x)) * 4U;
                pixels[offset] = 180;
                pixels[offset + 1] = 188;
                pixels[offset + 2] = 204;
                pixels[offset + 3] = 255;
            }
        }
    }
    UploadIconTexture(textureIndex, pixels.data(), displayExtent, displayExtent, commandList);
}

void Renderer::UploadIconTexture(UINT textureIndex, const uint8_t* pixels, UINT width, UINT height,
    ID3D12GraphicsCommandList* commandList) {
    if (pixels == nullptr || width == 0 || height == 0 || textureIndex >= m_iconCount) {
        return;
    }
    if (width > 4096 || height > 4096) {
        return;
    }
    const D3D12_RESOURCE_DESC texture =
        TextureDescription(width, height, TextureArraySize(std::max(m_iconAtlasCapacity, m_iconCount)));

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rowCount = 0;
    UINT64 rowSize = 0;
    UINT64 uploadSize = 0;
    m_device->GetCopyableFootprints(&texture, textureIndex, 1, 0, &footprint, &rowCount, &rowSize,
        &uploadSize);

    ComPtr<ID3D12Resource> upload;
    const D3D12_RESOURCE_DESC buffer = BufferDescription(uploadSize);
    const D3D12_HEAP_PROPERTIES uploadHeap = HeapProperties(D3D12_HEAP_TYPE_UPLOAD);
    Check(m_device->CreateCommittedResource(&uploadHeap,
              D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
              IID_PPV_ARGS(&upload)),
        "Create icon upload buffer");

    uint8_t* mapped = nullptr;
    Check(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Map icon upload buffer");
    for (UINT row = 0; row < rowCount; ++row) {
        std::memcpy(mapped + footprint.Offset + static_cast<size_t>(row) * footprint.Footprint.RowPitch,
            pixels + static_cast<size_t>(row) * width * 4U, static_cast<size_t>(rowSize));
    }
    upload->Unmap(0, nullptr);

    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = upload.Get();
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = m_iconAtlas.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination.SubresourceIndex = textureIndex;
    commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    m_pendingUploads.push_back(std::move(upload));
}

void Renderer::SignalFrame(FrameResource& frame) {
    frame.fenceValue = ++m_fenceValue;
    Check(m_queue->Signal(m_fence.Get(), frame.fenceValue), "Signal frame fence");
}


void Renderer::ReleasePanelCapturePool() noexcept
{
    for (auto& entry : m_panelCapturePool) {
        if (entry.dc != nullptr && entry.previous != nullptr && entry.previous != HGDI_ERROR) {
            SelectObject(entry.dc, entry.previous);
        }
        entry.previous = nullptr;
        if (entry.bitmap != nullptr) {
            DeleteObject(entry.bitmap);
            entry.bitmap = nullptr;
        }
        entry.pixels = nullptr;
        if (entry.dc != nullptr) {
            DeleteDC(entry.dc);
            entry.dc = nullptr;
        }
        entry.width = 0;
        entry.height = 0;
        entry.contentHash = 0;
        entry.hashValid = false;
        entry.dwmAtHash = 0;
        entry.lastUsed = 0;
    }
    m_panelCapturePoolClock = 0;
    m_panelCaptureDc = nullptr;
    m_panelCaptureBitmap = nullptr;
    m_panelCapturePixels = nullptr;
    m_panelCaptureWidth = 0;
    m_panelCaptureHeight = 0;
}

void Renderer::ReleasePanelCaptureDib() noexcept
{
    ReleasePanelCapturePool();
}

uint64_t Renderer::HashPanelCapturePixels(UINT width, UINT height) const noexcept
{
    if (m_panelCapturePixels == nullptr || width == 0 || height == 0 ||
        width != m_panelCaptureWidth || height != m_panelCaptureHeight) {
        return 0;
    }
    const uint32_t* words = reinterpret_cast<const uint32_t*>(m_panelCapturePixels);
    const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
    uint64_t hash = 14695981039346656037ull;
    constexpr size_t stride = 8;
    for (size_t index = 0; index < count; index += stride) {
        hash ^= words[index] & kBackdropRgbMask;
        hash *= 1099511628211ull;
    }
    hash ^= words[count - 1] & kBackdropRgbMask;
    hash ^= static_cast<uint64_t>(width) << 32;
    hash ^= height;
    return hash;
}

void Renderer::StampDockBackdropInto(const RECT& panel, uint8_t* panelPixels) const noexcept {
    if (!m_backdropOriginValid || !m_backdropValid || m_backdropDibPixels == nullptr ||
        panelPixels == nullptr || m_width == 0 || m_height == 0) {
        return;
    }
    const RECT dock{
        m_backdropOriginX,
        m_backdropOriginY,
        m_backdropOriginX + static_cast<LONG>(m_width),
        m_backdropOriginY + static_cast<LONG>(m_height)};
    RECT overlap{};
    if (IntersectRect(&overlap, &panel, &dock) == FALSE) {
        return;
    }
    // The backdrop DIB can be larger than the dock HWND (label/popup headroom) and holds
    // unfilled black there; only the HWND itself is a dock-glass overlap to replace.
    RECT dockWindow{};
    if (m_window != nullptr && GetWindowRect(m_window, &dockWindow) != FALSE &&
        IntersectRect(&overlap, &overlap, &dockWindow) == FALSE) {
        return;
    }
    const int panelWidth = static_cast<int>(panel.right - panel.left);
    const int byteCount = static_cast<int>(overlap.right - overlap.left) * 4;
    if (panelWidth <= 0 || byteCount <= 0) {
        return;
    }
    for (LONG y = overlap.top; y < overlap.bottom; ++y) {
        const int panelRow = static_cast<int>(y - panel.top);
        const int dockRow = static_cast<int>(y - dock.top);
        const int panelCol = static_cast<int>(overlap.left - panel.left);
        const int dockCol = static_cast<int>(overlap.left - dock.left);
        if (panelRow < 0 || dockRow < 0 || panelCol < 0 || dockCol < 0 ||
            dockRow >= static_cast<int>(m_height) || dockCol + (byteCount / 4) > static_cast<int>(m_width)) {
            continue;
        }
        std::memcpy(
            panelPixels + (static_cast<size_t>(panelRow) * static_cast<size_t>(panelWidth) + panelCol) * 4U,
            m_backdropDibPixels + (static_cast<size_t>(dockRow) * m_width + static_cast<size_t>(dockCol)) * 4U,
            static_cast<size_t>(byteCount));
    }
}

bool Renderer::CapturePanelScreen(const RECT& screen, uint8_t* destBits, HDC destDc, HWND excludeA,
    HWND excludeB, HWND excludeC) noexcept {
    const int width = static_cast<int>(screen.right - screen.left);
    const int height = static_cast<int>(screen.bottom - screen.top);
    if (destBits == nullptr || destDc == nullptr || width <= 0 || height <= 0) {
        return false;
    }
    // Layered menus sample themselves if left in the blit. The dock stays at
    // WDA_NONE; any overlap is replaced from the magnifier backdrop below.
    // The blit runs off the mouse-hook thread. destDc addresses the same DIB as destBits.
    const HWND popups[] = {excludeA, excludeB, excludeC};
    if (RunScreenSample(ScreenSampleKind::BitBlt, screen, destBits, popups, 3) !=
        ScreenSampleStatus::Ok) {
        return false;
    }
    StampDockBackdropInto(screen, destBits);
    return true;
}

bool Renderer::EnsurePanelCaptureDib(UINT width, UINT height)
{
    if (width == 0 || height == 0) {
        return false;
    }

    // Exact WxH hit in the pool: rebind aliases (no CreateDIBSection).
    for (auto& entry : m_panelCapturePool) {
        if (entry.dc != nullptr && entry.bitmap != nullptr && entry.pixels != nullptr &&
            entry.width == width && entry.height == height) {
            m_panelCaptureDc = entry.dc;
            m_panelCaptureBitmap = entry.bitmap;
            m_panelCapturePixels = entry.pixels;
            m_panelCaptureWidth = entry.width;
            m_panelCaptureHeight = entry.height;
            entry.lastUsed = ++m_panelCapturePoolClock;
            return true;
        }
    }

    // Prefer an empty slot; otherwise evict LRU.
    size_t slot = kPanelCapturePoolSize;
    for (size_t i = 0; i < kPanelCapturePoolSize; ++i) {
        if (m_panelCapturePool[i].bitmap == nullptr) {
            slot = i;
            break;
        }
    }
    if (slot == kPanelCapturePoolSize) {
        slot = 0;
        for (size_t i = 1; i < kPanelCapturePoolSize; ++i) {
            if (m_panelCapturePool[i].lastUsed < m_panelCapturePool[slot].lastUsed) {
                slot = i;
            }
        }
        auto& victim = m_panelCapturePool[slot];
        if (victim.dc != nullptr && victim.previous != nullptr && victim.previous != HGDI_ERROR) {
            SelectObject(victim.dc, victim.previous);
        }
        victim.previous = nullptr;
        if (victim.bitmap != nullptr) {
            DeleteObject(victim.bitmap);
            victim.bitmap = nullptr;
        }
        victim.pixels = nullptr;
        if (victim.dc != nullptr) {
            DeleteDC(victim.dc);
            victim.dc = nullptr;
        }
        victim.width = 0;
        victim.height = 0;
        victim.contentHash = 0;
        victim.hashValid = false;
        victim.dwmAtHash = 0;
        victim.lastUsed = 0;
        // Active aliases may have pointed at the victim; clear them.
        m_panelCaptureDc = nullptr;
        m_panelCaptureBitmap = nullptr;
        m_panelCapturePixels = nullptr;
        m_panelCaptureWidth = 0;
        m_panelCaptureHeight = 0;
    }

    HDC screen = GetDC(nullptr);
    if (screen == nullptr) {
        return false;
    }
    // ICM_OFF: CreateDIBSection otherwise probes the default color profile
    // (GetFileAttributesW / IcmGetDefaultCamp) on every create - dominant when
    // the single-slot pool thrashed across menu sizes. LCS_sRGB alone was not
    // enough on this OS.
    SetICMMode(screen, ICM_OFF);
    auto& entry = m_panelCapturePool[slot];
    entry.dc = CreateCompatibleDC(screen);
    BITMAPV5HEADER header = CaptureDibHeader(width, height);
    void* bits = nullptr;
    entry.bitmap = CreateDIBSection(screen, reinterpret_cast<const BITMAPINFO*>(&header),
        DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (entry.dc == nullptr || entry.bitmap == nullptr || bits == nullptr) {
        if (entry.bitmap != nullptr) {
            DeleteObject(entry.bitmap);
            entry.bitmap = nullptr;
        }
        if (entry.dc != nullptr) {
            DeleteDC(entry.dc);
            entry.dc = nullptr;
        }
        entry.pixels = nullptr;
        return false;
    }
    entry.previous = SelectObject(entry.dc, entry.bitmap);
    if (entry.previous == nullptr || entry.previous == HGDI_ERROR) {
        DeleteObject(entry.bitmap);
        DeleteDC(entry.dc);
        entry.bitmap = nullptr;
        entry.dc = nullptr;
        entry.previous = nullptr;
        entry.pixels = nullptr;
        return false;
    }
    entry.pixels = static_cast<uint8_t*>(bits);
    entry.width = width;
    entry.height = height;
    entry.contentHash = 0;
    entry.hashValid = false;
    entry.dwmAtHash = 0;
    entry.lastUsed = ++m_panelCapturePoolClock;

    m_panelCaptureDc = entry.dc;
    m_panelCaptureBitmap = entry.bitmap;
    m_panelCapturePixels = entry.pixels;
    m_panelCaptureWidth = entry.width;
    m_panelCaptureHeight = entry.height;
    return true;
}

void Renderer::ReleasePanelGlassResources() noexcept
{
    if (m_panelBackdropUpload != nullptr && m_panelBackdropUploadPixels != nullptr) {
        m_panelBackdropUpload->Unmap(0, nullptr);
        m_panelBackdropUploadPixels = nullptr;
    }
    m_panelReadback.Reset();
    m_panelColor.Reset();
    m_panelBlurTemp2.Reset();
    m_panelBlurTemp.Reset();
    m_panelBackdropUpload.Reset();
    m_panelBackdrop.Reset();
    m_panelSrvHeap.Reset();
    m_panelRtvHeap.Reset();
    m_panelWidth = 0;
    m_panelHeight = 0;
    m_panelBackdropFootprint = {};
    m_panelBackdropRowCount = 0;
    m_panelBlurTempIsSrv = false;
    m_panelBlurTemp2IsSrv = false;
}

bool Renderer::ParkInFlightPanelBake() noexcept
{
    if (!m_panelBakePending || m_panelWidth == 0 || m_panelBackdrop == nullptr) {
        return false;
    }
    const UINT64 fence = m_panelFenceValue;
    const int tag = m_panelBakeTag;
    if (!StashActivePanelGlass()) {
        return false;
    }
    PanelGlassPoolEntry* parked = nullptr;
    for (auto& entry : m_panelPool) {
        if (entry.backdrop == nullptr) {
            continue;
        }
        if (parked == nullptr || entry.lastUsed > parked->lastUsed) {
            parked = &entry;
        }
    }
    if (parked == nullptr) {
        return false;
    }
    parked->gpuPending = true;
    parked->gpuFence = fence;
    parked->gpuTag = tag;
    m_panelBakePending = false;
    m_panelFenceValue = 0;
    m_panelBakeTag = -1;
    m_panelBakeWidth = 0;
    m_panelBakeHeight = 0;
    return true;
}

void Renderer::ReleasePanelGlassPool() noexcept
{
    for (auto& entry : m_panelPool) {
        if (entry.backdropUpload != nullptr && entry.uploadPixels != nullptr) {
            entry.backdropUpload->Unmap(0, nullptr);
            entry.uploadPixels = nullptr;
        }
        entry.readback.Reset();
        entry.color.Reset();
        entry.blurTemp2.Reset();
        entry.blurTemp.Reset();
        entry.backdropUpload.Reset();
        entry.backdrop.Reset();
        entry.srvHeap.Reset();
        entry.rtvHeap.Reset();
        entry.width = 0;
        entry.height = 0;
        entry.footprint = {};
        entry.rowCount = 0;
        entry.blurTempIsSrv = false;
        entry.blurTemp2IsSrv = false;
        entry.lastUsed = 0;
        entry.gpuPending = false;
        entry.gpuFence = 0;
        entry.gpuTag = -1;
    }
    m_panelPoolClock = 0;
}

bool Renderer::StashActivePanelGlass() noexcept
{
    if (m_panelWidth == 0 || m_panelHeight == 0 || m_panelBackdrop == nullptr) {
        ReleasePanelGlassResources();
        return true;
    }

    size_t slot = kPanelGlassPoolSize;
    for (size_t i = 0; i < kPanelGlassPoolSize; ++i) {
        if (m_panelPool[i].backdrop == nullptr) {
            slot = i;
            break;
        }
    }
    if (slot == kPanelGlassPoolSize) {
        bool found = false;
        for (size_t i = 0; i < kPanelGlassPoolSize; ++i) {
            if (m_panelPool[i].gpuPending) {
                continue;
            }
            if (!found || m_panelPool[i].lastUsed < m_panelPool[slot].lastUsed) {
                slot = i;
                found = true;
            }
        }
        if (!found) {
            return false;
        }
        auto& victim = m_panelPool[slot];
        if (victim.backdropUpload != nullptr && victim.uploadPixels != nullptr) {
            victim.backdropUpload->Unmap(0, nullptr);
            victim.uploadPixels = nullptr;
        }
        victim.readback.Reset();
        victim.color.Reset();
        victim.blurTemp2.Reset();
        victim.blurTemp.Reset();
        victim.backdropUpload.Reset();
        victim.backdrop.Reset();
        victim.srvHeap.Reset();
        victim.rtvHeap.Reset();
        victim.width = 0;
        victim.height = 0;
        victim.footprint = {};
        victim.rowCount = 0;
        victim.blurTempIsSrv = false;
        victim.blurTemp2IsSrv = false;
        victim.lastUsed = 0;
        victim.gpuPending = false;
        victim.gpuFence = 0;
        victim.gpuTag = -1;
    }

    auto& entry = m_panelPool[slot];
    entry.width = m_panelWidth;
    entry.height = m_panelHeight;
    entry.backdrop = std::move(m_panelBackdrop);
    entry.backdropUpload = std::move(m_panelBackdropUpload);
    entry.blurTemp = std::move(m_panelBlurTemp);
    entry.blurTemp2 = std::move(m_panelBlurTemp2);
    entry.color = std::move(m_panelColor);
    entry.readback = std::move(m_panelReadback);
    entry.srvHeap = std::move(m_panelSrvHeap);
    entry.rtvHeap = std::move(m_panelRtvHeap);
    entry.footprint = m_panelBackdropFootprint;
    entry.rowCount = m_panelBackdropRowCount;
    entry.uploadPixels = m_panelBackdropUploadPixels;
    entry.blurTempIsSrv = m_panelBlurTempIsSrv;
    entry.blurTemp2IsSrv = m_panelBlurTemp2IsSrv;
    entry.lastUsed = ++m_panelPoolClock;
    entry.gpuPending = false;
    entry.gpuFence = 0;
    entry.gpuTag = -1;

    m_panelBackdropUploadPixels = nullptr;
    m_panelWidth = 0;
    m_panelHeight = 0;
    m_panelBackdropFootprint = {};
    m_panelBackdropRowCount = 0;
    m_panelBlurTempIsSrv = false;
    m_panelBlurTemp2IsSrv = false;
    return true;
}

bool Renderer::CreatePanelGlassResourcesExact(UINT width, UINT height)
{
    if (m_device == nullptr || width == 0 || height == 0) {
        return false;
    }

    m_panelWidth = width;
    m_panelHeight = height;

    try {
        const D3D12_HEAP_PROPERTIES defaultHeap = HeapProperties(D3D12_HEAP_TYPE_DEFAULT);
        const D3D12_HEAP_PROPERTIES uploadHeap = HeapProperties(D3D12_HEAP_TYPE_UPLOAD);
        const D3D12_HEAP_PROPERTIES readbackHeap = HeapProperties(D3D12_HEAP_TYPE_READBACK);

        const D3D12_RESOURCE_DESC tex = TextureDescription(width, height);
        Check(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &tex,
                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_panelBackdrop)),
            "Create panel backdrop texture");

        UINT64 uploadBytes = 0;
        m_device->GetCopyableFootprints(&tex, 0, 1, 0, &m_panelBackdropFootprint,
            &m_panelBackdropRowCount, nullptr, &uploadBytes);
        const D3D12_RESOURCE_DESC uploadDesc = BufferDescription(uploadBytes);
        Check(m_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &uploadDesc,
                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_panelBackdropUpload)),
            "Create panel backdrop upload");
        Check(m_panelBackdropUpload->Map(0, nullptr,
                  reinterpret_cast<void**>(&m_panelBackdropUploadPixels)),
            "Map panel backdrop upload");

        D3D12_RESOURCE_DESC rt = TextureDescription(width, height);
        rt.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        Check(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rt,
                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear, IID_PPV_ARGS(&m_panelBlurTemp)),
            "Create panel blur temp");
        Check(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rt,
                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear, IID_PPV_ARGS(&m_panelBlurTemp2)),
            "Create panel blur temp2");
        Check(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rt,
                  D3D12_RESOURCE_STATE_RENDER_TARGET, &clear, IID_PPV_ARGS(&m_panelColor)),
            "Create panel color target");

        Check(m_device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &uploadDesc,
                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_panelReadback)),
            "Create panel readback");

        D3D12_DESCRIPTOR_HEAP_DESC srvHeap{};
        srvHeap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvHeap.NumDescriptors = kSrvDescriptorsPerTable * kSrvTableCount;
        srvHeap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        Check(m_device->CreateDescriptorHeap(&srvHeap, IID_PPV_ARGS(&m_panelSrvHeap)),
            "Create panel SRV heap");

        D3D12_DESCRIPTOR_HEAP_DESC rtvHeap{};
        rtvHeap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvHeap.NumDescriptors = 3;
        Check(m_device->CreateDescriptorHeap(&rtvHeap, IID_PPV_ARGS(&m_panelRtvHeap)),
            "Create panel RTV heap");

        InitDualSrvTables(m_device.Get(), m_srvDescriptorSize, m_panelSrvHeap.Get(),
            nullptr, 1U, m_panelBackdrop.Get(), m_panelBlurTemp.Get(), m_panelBlurTemp2.Get());

        const D3D12_CPU_DESCRIPTOR_HANDLE rtvStart =
            m_panelRtvHeap->GetCPUDescriptorHandleForHeapStart();
        m_device->CreateRenderTargetView(m_panelBlurTemp.Get(), nullptr, rtvStart);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv1 = rtvStart;
        rtv1.ptr += m_rtvDescriptorSize;
        m_device->CreateRenderTargetView(m_panelBlurTemp2.Get(), nullptr, rtv1);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv2 = rtvStart;
        rtv2.ptr += m_rtvDescriptorSize * 2ULL;
        m_device->CreateRenderTargetView(m_panelColor.Get(), nullptr, rtv2);

        m_panelBlurTempIsSrv = true;
        m_panelBlurTemp2IsSrv = true;
        return true;
    } catch (...) {
        ReleasePanelGlassResources();
        return false;
    }
}

bool Renderer::EnsurePanelGlassResources(UINT width, UINT height)
{
    if (m_deviceLost.load(std::memory_order_acquire) || m_device == nullptr ||
        width == 0 || height == 0) {
        return false;
    }
    if (m_panelWidth == width && m_panelHeight == height && m_panelColor && m_panelBackdrop &&
        m_panelBlurTemp && m_panelBlurTemp2 && m_panelReadback && m_panelSrvHeap && m_panelRtvHeap &&
        m_panelBackdropUploadPixels != nullptr) {
        return true;
    }

    // Exact-size pool hit: pull that set into active without CreateCommittedResource.
    for (size_t i = 0; i < kPanelGlassPoolSize; ++i) {
        if (m_panelPool[i].gpuPending) {
            continue;
        }
        if (m_panelPool[i].width == width && m_panelPool[i].height == height &&
            m_panelPool[i].backdrop != nullptr && m_panelPool[i].uploadPixels != nullptr) {
            if (m_panelBakePending) {
                CancelLiveGlassPanelBake();
            }
            PanelGlassPoolEntry hit{};
            hit.width = m_panelPool[i].width;
            hit.height = m_panelPool[i].height;
            hit.backdrop = std::move(m_panelPool[i].backdrop);
            hit.backdropUpload = std::move(m_panelPool[i].backdropUpload);
            hit.blurTemp = std::move(m_panelPool[i].blurTemp);
            hit.blurTemp2 = std::move(m_panelPool[i].blurTemp2);
            hit.color = std::move(m_panelPool[i].color);
            hit.readback = std::move(m_panelPool[i].readback);
            hit.srvHeap = std::move(m_panelPool[i].srvHeap);
            hit.rtvHeap = std::move(m_panelPool[i].rtvHeap);
            hit.footprint = m_panelPool[i].footprint;
            hit.rowCount = m_panelPool[i].rowCount;
            hit.uploadPixels = m_panelPool[i].uploadPixels;
            hit.blurTempIsSrv = m_panelPool[i].blurTempIsSrv;
            hit.blurTemp2IsSrv = m_panelPool[i].blurTemp2IsSrv;
            m_panelPool[i].uploadPixels = nullptr;
            m_panelPool[i].width = 0;
            m_panelPool[i].height = 0;
            m_panelPool[i].footprint = {};
            m_panelPool[i].rowCount = 0;
            m_panelPool[i].blurTempIsSrv = false;
            m_panelPool[i].blurTemp2IsSrv = false;
            m_panelPool[i].lastUsed = 0;
            m_panelPool[i].gpuPending = false;
            m_panelPool[i].gpuFence = 0;
            m_panelPool[i].gpuTag = -1;

            if (!StashActivePanelGlass()) {
                m_panelPool[i] = std::move(hit);
                return false;
            }

            m_panelWidth = hit.width;
            m_panelHeight = hit.height;
            m_panelBackdrop = std::move(hit.backdrop);
            m_panelBackdropUpload = std::move(hit.backdropUpload);
            m_panelBlurTemp = std::move(hit.blurTemp);
            m_panelBlurTemp2 = std::move(hit.blurTemp2);
            m_panelColor = std::move(hit.color);
            m_panelReadback = std::move(hit.readback);
            m_panelSrvHeap = std::move(hit.srvHeap);
            m_panelRtvHeap = std::move(hit.rtvHeap);
            m_panelBackdropFootprint = hit.footprint;
            m_panelBackdropRowCount = hit.rowCount;
            m_panelBackdropUploadPixels = hit.uploadPixels;
            m_panelBlurTempIsSrv = hit.blurTempIsSrv;
            m_panelBlurTemp2IsSrv = hit.blurTemp2IsSrv;
            return true;
        }
    }

    if (m_panelBakePending) {
        CancelLiveGlassPanelBake();
    }
    WaitForAllFrames();
    if (m_deviceLost.load(std::memory_order_acquire)) {
        return false;
    }
    if (!StashActivePanelGlass()) {
        return false;
    }
    return CreatePanelGlassResourcesExact(width, height);
}

bool Renderer::SampleBackdropLuma(const RECT& region, float& luma) const noexcept {
    if (!m_backdropValid || m_backdropDibPixels == nullptr || m_width < 2 || m_height < 2) {
        return false;
    }
    const LONG left = (std::max)(0L, region.left);
    const LONG top = (std::max)(0L, region.top);
    const LONG right = (std::min)(static_cast<LONG>(m_width), region.right);
    const LONG bottom = (std::min)(static_cast<LONG>(m_height), region.bottom);
    if (right <= left || bottom <= top) {
        return false;
    }
    // 12 x 4 grid across the region: enough to average out text/edges in a
    // window behind the dock without scanning every pixel each frame.
    constexpr int kCols = 12;
    constexpr int kRows = 4;
    float sum = 0.0F;
    for (int row = 0; row < kRows; ++row) {
        const LONG y = top + (bottom - top) * (2 * row + 1) / (2 * kRows);
        for (int col = 0; col < kCols; ++col) {
            const LONG x = left + (right - left) * (2 * col + 1) / (2 * kCols);
            const uint8_t* p = m_backdropDibPixels +
                (static_cast<size_t>(y) * m_width + static_cast<size_t>(x)) * 4U;
            // DIB is BGRA.
            sum += (0.0722F * static_cast<float>(p[0]) + 0.7152F * static_cast<float>(p[1]) +
                       0.2126F * static_cast<float>(p[2])) /
                255.0F;
        }
    }
    luma = sum / static_cast<float>(kCols * kRows);
    return true;
}

// Control Centre shapes -> panel instance buffer (two slots per shape) and the
// per-shape adaptive face (macOS 26 Regular style tables, measured).
bool Renderer::UploadCcShapes(UINT width, UINT height, float dpiScale, bool liquidGlass,
    D3D12_RECT& outHalfHScissor, D3D12_RECT& outHalfVScissor) noexcept
{
    m_ccFaceLuma.clear();
    const LONG halfW = static_cast<LONG>((width + 1U) / 2U);
    const LONG halfH = static_cast<LONG>((height + 1U) / 2U);
    outHalfHScissor = D3D12_RECT{0, 0, halfW, halfH};
    outHalfVScissor = D3D12_RECT{0, 0, halfW, halfH};
    if (m_panelMappedConstants == nullptr) {
        return false;
    }
    if (m_ccShapes.empty() || m_panelIconInstances == nullptr) {
        m_panelMappedConstants->scene1[2] = 0.0F;
        return false;
    }
    const size_t count = (std::min)(m_ccShapes.size(), static_cast<size_t>(48));
    IconInstanceConstants* slots = nullptr;
    if (FAILED(m_panelIconInstances->Map(0, nullptr, reinterpret_cast<void**>(&slots))) ||
        slots == nullptr) {
        m_panelMappedConstants->scene1[2] = 0.0F;
        return false;
    }
    const float dpi = (std::max)(dpiScale, 1.0F);
    const float x = liquidGlass ? 0.25F : 0.5F;
    const float W = liquidGlass ? 0.68F : 0.90F;
    const float B = liquidGlass ? 0.13F : 0.90F;
    const float fillA = liquidGlass ? 0.22F : 0.35F;
    const float gain = liquidGlass ? 0.0F : 0.6F;
    const bool black = liquidGlass;
    const float faceLuma = (B + (W - B) * x) * (1.0F - fillA) + (black ? 0.0F : fillA);
    float bbMinX = 1e6F;
    float bbMinY = 1e6F;
    float bbMaxX = -1e6F;
    float bbMaxY = -1e6F;
    float maxBlurPx = 4.0F;
    for (size_t i = 0; i < count; ++i) {
        const CcShapeDesc& sh = m_ccShapes[i];
        bbMinX = (std::min)(bbMinX, sh.cx - sh.hw);
        bbMinY = (std::min)(bbMinY, sh.cy - sh.hh);
        bbMaxX = (std::max)(bbMaxX, sh.cx + sh.hw);
        bbMaxY = (std::max)(bbMaxY, sh.cy + sh.hh);
        const float sPt = 2.0F * (std::min)(sh.hw, sh.hh) / dpi;
        const float amountPt = liquidGlass ? (std::min)(0.68F * sPt, 46.0F) : (std::min)(0.8F * sPt, 60.0F);
        const float heightPt = liquidGlass ? (std::min)(0.28F * sPt, 18.0F) : (std::min)(0.25F * sPt, 20.0F);
        const float blurR = liquidGlass ? std::clamp(2.5F + (sPt - 48.0F) / 64.0F, 2.5F, 4.5F)
                                        : std::clamp(2.0F + (sPt - 48.0F) / 56.0F, 2.0F, 4.0F);
        const float sigmaPx = 2.0F * blurR * dpi;
        const float blurPx = 2.0F * sigmaPx;
        maxBlurPx = (std::max)(maxBlurPx, blurPx);
        IconInstanceConstants& a = slots[2 * i];
        IconInstanceConstants& b = slots[2 * i + 1];
        a.iconRect[0] = sh.cx;
        a.iconRect[1] = sh.cy;
        a.iconRect[2] = sh.hw;
        a.iconRect[3] = sh.hh;
        a.iconMeta[0] = sh.radius;
        a.iconMeta[1] = amountPt * dpi;
        a.iconMeta[2] = heightPt * dpi;
        a.iconMeta[3] = blurPx;
        b.iconRect[0] = W;
        b.iconRect[1] = B;
        b.iconRect[2] = fillA;
        b.iconRect[3] = black ? 1.0F : 0.0F;
        b.iconMeta[0] = gain;
        b.iconMeta[1] = b.iconMeta[2] = b.iconMeta[3] = 0.0F;
        m_ccFaceLuma.push_back(faceLuma);
    }
    m_panelIconInstances->Unmap(0, nullptr);
    if (liquidGlass && count > 1U) {
        maxBlurPx = (std::max)(maxBlurPx, 4.4F * dpi);
    }
    m_panelMappedConstants->scene1[2] = 100.0F + static_cast<float>(count);
    m_panelMappedConstants->scene2[0] = 0.5F * (bbMinX + bbMaxX);
    m_panelMappedConstants->scene2[1] = 0.5F * (bbMinY + bbMaxY);
    m_panelMappedConstants->scene2[2] = 0.5F * (bbMaxX - bbMinX);
    m_panelMappedConstants->scene2[3] = 0.5F * (bbMaxY - bbMinY);

    const float activePad = (liquidGlass && count > 1U) ? (38.0F * dpi) : 2.0F;
    const LONG vLeft = std::clamp(
        static_cast<LONG>(std::floor((bbMinX - activePad) * 0.5F)) - 1L, 0L, halfW);
    const LONG vTop = std::clamp(
        static_cast<LONG>(std::floor((bbMinY - activePad) * 0.5F)) - 1L, 0L, halfH);
    const LONG vRight = std::clamp(
        static_cast<LONG>(std::ceil((bbMaxX + activePad) * 0.5F)) + 1L, vLeft, halfW);
    const LONG vBottom = std::clamp(
        static_cast<LONG>(std::ceil((bbMaxY + activePad) * 0.5F)) + 1L, vTop, halfH);
    const LONG blurPadHalf = static_cast<LONG>(std::ceil(maxBlurPx * 0.5F)) + 1L;
    outHalfVScissor = D3D12_RECT{vLeft, vTop, vRight, vBottom};
    outHalfHScissor = D3D12_RECT{
        vLeft,
        (std::max)(0L, vTop - blurPadHalf),
        vRight,
        (std::min)(halfH, vBottom + blurPadHalf),
    };
    return true;
}
bool Renderer::BakeGlassPanel(const RECT& screenRect, UINT width, UINT height, UINT fxFlags,
    float glassAlpha, float dpiScale, HWND excludeA, HWND excludeB, HWND excludeC,
    bool lightPlate, std::vector<uint8_t>& outBgra, float faceMilkBoost, float glintX,
    float glintY, float glintStrength)
{
    const float panelCornerRadius = std::exchange(m_panelCornerRadiusPx, 0.0F);
    const bool panelMacosLiquid = std::exchange(m_panelMacosLiquidGlass, false);
    outBgra.clear();
    if (m_device == nullptr || m_queue == nullptr || !EnsurePanelPipelineResources() ||
        m_panelCommandList == nullptr ||
        m_glassPipeline == nullptr || m_blurPipeline == nullptr || m_blurVPipeline == nullptr ||
        m_blurH2Pipeline == nullptr || m_rootSignature == nullptr || width == 0 || height == 0) {
        return false;
    }
    if ((screenRect.right - screenRect.left) != static_cast<LONG>(width) ||
        (screenRect.bottom - screenRect.top) != static_cast<LONG>(height)) {
        return false;
    }

    try {
        if (!EnsurePanelGlassResources(width, height)) {
            return false;
        }

        if (!EnsurePanelCaptureDib(width, height)) {
            return false;
        }
        if (!CapturePanelScreen(screenRect, m_panelCapturePixels, m_panelCaptureDc, excludeA, excludeB,
                excludeC)) {
            return false;
        }

        // Blocking bake: finish any in-flight live panel bake first so the
        // dedicated allocator/list/constants are free.
        CancelLiveGlassPanelBake();
        {
            const uint64_t captureHash = HashPanelCapturePixels(width, height);
            for (auto& entry : m_panelCapturePool) {
                if (entry.bitmap == m_panelCaptureBitmap && entry.width == width &&
                    entry.height == height) {
                    entry.contentHash = captureHash;
                    entry.hashValid = true;
                    break;
                }
            }
        }
        if (m_panelAllocator == nullptr || m_panelCommandList == nullptr ||
            m_panelMappedConstants == nullptr || m_panelConstants == nullptr ||
            m_panelIconInstances == nullptr) {
            return false;
        }

        // Single CPU copy: pooled capture DIB -> mapped upload (no staging vector).
        const size_t rowBytes = static_cast<size_t>(width) * 4U;
        for (UINT row = 0; row < height; ++row) {
            std::memcpy(
                m_panelBackdropUploadPixels + m_panelBackdropFootprint.Offset +
                    static_cast<size_t>(row) * m_panelBackdropFootprint.Footprint.RowPitch,
                m_panelCapturePixels + static_cast<size_t>(row) * rowBytes,
                rowBytes);
        }

        Check(m_panelAllocator->Reset(), "Reset panel glass allocator");
        Check(m_panelCommandList->Reset(m_panelAllocator.Get(), nullptr), "Reset panel glass list");

        m_panelMappedConstants->scene0[0] = static_cast<float>(width);
        m_panelMappedConstants->scene0[1] = static_cast<float>(height);
        m_panelMappedConstants->scene0[2] = glassAlpha;
        m_panelMappedConstants->scene0[3] = lightPlate ? 1.0F : 0.0F;
        m_panelMappedConstants->scene1[0] = static_cast<float>(fxFlags | DOCK_FX_PANEL);
        m_panelMappedConstants->scene1[1] = (std::max)(dpiScale, 1.0F);
        m_panelMappedConstants->scene1[2] = 0.0F;
        m_panelMappedConstants->scene1[3] = 1.0F;
        // scene2: pointer glint (xy/z) + label milk (w), same layout as the dock.
        m_panelMappedConstants->scene2[0] = glintX;
        m_panelMappedConstants->scene2[1] = glintY;
        m_panelMappedConstants->scene2[2] = (std::max)(0.0F, (std::min)(glintStrength, 1.0F));
        m_panelMappedConstants->scene2[3] = (std::max)(0.0F, (std::min)(faceMilkBoost, 1.0F));
        std::fill(std::begin(m_panelMappedConstants->scene3), std::end(m_panelMappedConstants->scene3), 0.0F);
        m_panelMappedConstants->scene3[1] = (std::max)(panelCornerRadius, 0.0F);
        // Sample mean Rec.709 backdrop luma for adaptive chrome ink (same 0.50 cut as the dock).
        {
            const UINT margin = static_cast<UINT>(
                std::lround(DOCK_SHADOW_MARGIN_PT * (std::max)(dpiScale, 1.0F)));
            const UINT x0 = (std::min)(margin, width > 0 ? width - 1U : 0U);
            const UINT y0 = (std::min)(margin, height > 0 ? height - 1U : 0U);
            const UINT x1 = width > margin ? width - margin : width;
            const UINT y1 = height > margin ? height - margin : height;
            const UINT stepX = (std::max)(1U, (x1 - x0) / 16U);
            const UINT stepY = (std::max)(1U, (y1 - y0) / 16U);
            double lumaSum = 0.0;
            UINT samples = 0;
            for (UINT y = y0; y < y1; y += stepY) {
                const uint8_t* row = m_panelCapturePixels + static_cast<size_t>(y) * rowBytes;
                for (UINT x = x0; x < x1; x += stepX) {
                    const uint8_t* p = row + static_cast<size_t>(x) * 4U;
                    lumaSum += (0.2126 * static_cast<double>(p[2]) +
                        0.7152 * static_cast<double>(p[1]) +
                        0.0722 * static_cast<double>(p[0])) / 255.0;
                    ++samples;
                }
            }
            const float meanLuma =
                samples > 0 ? static_cast<float>(lumaSum / static_cast<double>(samples)) : 0.25F;
            m_lastPanelDarkInk = meanLuma >= 0.50F;
        }
        bool ccActive = false;
        D3D12_RECT ccHalfHScissor{};
        D3D12_RECT ccHalfVScissor{};
        if (!panelMacosLiquid && (fxFlags & DOCK_FX_CC) != 0) {
            ccActive = UploadCcShapes(width, height, dpiScale, (fxFlags & DOCK_FX_CC_LIQUID) != 0,
                ccHalfHScissor, ccHalfVScissor);
        }
        if (panelMacosLiquid) {
            // Exact macOS 26 Tahoe Liquid Glass dock shader parameters.
            m_panelMappedConstants->scene3[0] = m_lastPanelDarkInk ? 1.0F : 0.0F;
            m_panelMappedConstants->scene3[2] = 1.0F;
            m_panelMappedConstants->scene3[3] = 1.0F;
        }

        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = m_panelBackdropUpload.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint = m_panelBackdropFootprint;
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = m_panelBackdrop.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = 0;
        m_panelCommandList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

        D3D12_RESOURCE_BARRIER toSrv{};
        toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrv.Transition.pResource = m_panelBackdrop.Get();
        toSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        toSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        m_panelCommandList->ResourceBarrier(1, &toSrv);

        D3D12_VIEWPORT viewport{0.0F, 0.0F, static_cast<float>(width), static_cast<float>(height),
            0.0F, 1.0F};
        D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        m_panelCommandList->RSSetViewports(1, &viewport);
        m_panelCommandList->RSSetScissorRects(1, &scissor);
        m_panelCommandList->SetGraphicsRootSignature(m_rootSignature.Get());
        m_panelCommandList->SetGraphicsRootConstantBufferView(0, m_panelConstants->GetGPUVirtualAddress());
        m_panelCommandList->SetGraphicsRootShaderResourceView(1, m_panelIconInstances->GetGPUVirtualAddress());
        ID3D12DescriptorHeap* heaps[] = {m_panelSrvHeap.Get()};
        m_panelCommandList->SetDescriptorHeaps(1, heaps);
        const D3D12_GPU_DESCRIPTOR_HANDLE panelSrvTable0 =
            m_panelSrvHeap->GetGPUDescriptorHandleForHeapStart();
        m_panelCommandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtvStart =
            m_panelRtvHeap->GetCPUDescriptorHandleForHeapStart();

        float panelFrostAmt =
            static_cast<float>((fxFlags >> 16) & 0xFFu) / 255.0F;
        if (!ccActive && (fxFlags & DOCK_FX_DOCK_FACE) != 0 && lightPlate) {
            panelFrostAmt = (std::max)(panelFrostAmt, DOCK_TEXT_PANEL_FROST_FLOOR);
        }
        if (panelMacosLiquid) {
            const UINT halfW = (width + 1U) / 2U;
            const UINT halfH = (height + 1U) / 2U;
            D3D12_VIEWPORT halfViewport{0.0F, 0.0F, static_cast<float>(halfW),
                static_cast<float>(halfH), 0.0F, 1.0F};
            D3D12_RECT halfScissor{0, 0, static_cast<LONG>(halfW), static_cast<LONG>(halfH)};
            m_panelCommandList->RSSetViewports(1, &halfViewport);
            m_panelCommandList->RSSetScissorRects(1, &halfScissor);
            RecordFrostBlur(m_panelCommandList.Get(), 0.875F, rtvStart, m_rtvDescriptorSize,
                panelSrvTable0, m_srvDescriptorSize, m_panelBlurTemp.Get(), m_panelBlurTempIsSrv,
                m_panelBlurTemp2.Get(), m_panelBlurTemp2IsSrv, m_blurPipeline.Get(),
                m_blurVPipeline.Get(), m_blurH2Pipeline.Get(), true);
            m_panelCommandList->RSSetViewports(1, &viewport);
            m_panelCommandList->RSSetScissorRects(1, &scissor);
        } else if (ccActive) {
            const UINT halfW = (width + 1U) / 2U;
            const UINT halfH = (height + 1U) / 2U;
            D3D12_VIEWPORT halfViewport{0.0F, 0.0F, static_cast<float>(halfW),
                static_cast<float>(halfH), 0.0F, 1.0F};
            D3D12_RECT halfScissor{0, 0, static_cast<LONG>(halfW), static_cast<LONG>(halfH)};
            m_panelCommandList->RSSetViewports(1, &halfViewport);
            m_panelCommandList->RSSetScissorRects(1, &halfScissor);
            RecordFrostBlur(m_panelCommandList.Get(), panelFrostAmt, rtvStart, m_rtvDescriptorSize,
                panelSrvTable0, m_srvDescriptorSize, m_panelBlurTemp.Get(), m_panelBlurTempIsSrv,
                m_panelBlurTemp2.Get(), m_panelBlurTemp2IsSrv, m_blurPipeline.Get(),
                m_blurVPipeline.Get(), m_blurH2Pipeline.Get(), true, &ccHalfHScissor,
                &ccHalfVScissor);
            m_panelCommandList->RSSetViewports(1, &viewport);
            m_panelCommandList->RSSetScissorRects(1, &scissor);
        } else {
            RecordFrostBlur(m_panelCommandList.Get(), panelFrostAmt, rtvStart, m_rtvDescriptorSize,
                panelSrvTable0, m_srvDescriptorSize, m_panelBlurTemp.Get(), m_panelBlurTempIsSrv,
                m_panelBlurTemp2.Get(), m_panelBlurTemp2IsSrv, m_blurPipeline.Get(),
                m_blurVPipeline.Get(), m_blurH2Pipeline.Get());
        }

        D3D12_GPU_DESCRIPTOR_HANDLE glassSrvTable = panelSrvTable0;
        if (ccActive || panelMacosLiquid) {
            glassSrvTable.ptr += 4ULL * m_srvDescriptorSize;
        }
        m_panelCommandList->SetGraphicsRootDescriptorTable(2, glassSrvTable);
        D3D12_CPU_DESCRIPTOR_HANDLE colorRtv = rtvStart;
        colorRtv.ptr += m_rtvDescriptorSize * 2ULL;
        m_panelCommandList->OMSetRenderTargets(1, &colorRtv, FALSE, nullptr);
        m_panelCommandList->SetPipelineState(m_glassPipeline.Get());
        m_panelCommandList->DrawInstanced(3, 1, 0, 0);

        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition.pResource = m_panelColor.Get();
        toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        m_panelCommandList->ResourceBarrier(1, &toCopy);

        D3D12_TEXTURE_COPY_LOCATION colorSrc{};
        colorSrc.pResource = m_panelColor.Get();
        colorSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        colorSrc.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION readDst{};
        readDst.pResource = m_panelReadback.Get();
        readDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        readDst.PlacedFootprint = m_panelBackdropFootprint;
        m_panelCommandList->CopyTextureRegion(&readDst, 0, 0, 0, &colorSrc, nullptr);

        D3D12_RESOURCE_BARRIER restore[2]{};
        restore[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        restore[0].Transition.pResource = m_panelColor.Get();
        restore[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        restore[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        restore[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        restore[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        restore[1].Transition.pResource = m_panelBackdrop.Get();
        restore[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        restore[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        restore[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        m_panelCommandList->ResourceBarrier(2, restore);

        Check(m_panelCommandList->Close(), "Close panel command list");
        ID3D12CommandList* lists[] = {m_panelCommandList.Get()};
        m_queue->ExecuteCommandLists(1, lists);
        m_panelFenceValue = ++m_fenceValue;
        Check(m_queue->Signal(m_fence.Get(), m_panelFenceValue), "Signal panel fence");
        UINT64 completed = 0;
        if (!TryReadCompletedFence(completed)) {
            return false;
        }
        if (completed < m_panelFenceValue) {
            Check(m_fence->SetEventOnCompletion(m_panelFenceValue, m_fenceEvent), "Panel fence event");
            WaitForSingleObject(m_fenceEvent, INFINITE);
            if (!TryReadCompletedFence(completed)) {
                return false;
            }
        }
        m_panelBakePending = false;
        m_panelBakeWidth = width;
        m_panelBakeHeight = height;

        uint8_t* mapped = nullptr;
        Check(m_panelReadback->Map(0, nullptr, reinterpret_cast<void**>(&mapped)),
            "Map panel readback");
        outBgra.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4U);
        for (UINT row = 0; row < height; ++row) {
            std::memcpy(outBgra.data() + static_cast<size_t>(row) * width * 4U,
                mapped + m_panelBackdropFootprint.Offset +
                    static_cast<size_t>(row) * m_panelBackdropFootprint.Footprint.RowPitch,
                static_cast<size_t>(width) * 4U);
        }
        m_panelReadback->Unmap(0, nullptr);
        return true;
    } catch (...) {
        outBgra.clear();
        return false;
    }
}

void Renderer::CancelLiveGlassPanelBake() noexcept
{
    for (auto& entry : m_panelCapturePool) {
        entry.hashValid = false;
    }
    auto waitFence = [this](UINT64 fence) {
        if (fence == 0 || m_fence == nullptr || m_fenceEvent == nullptr) {
            return;
        }
        UINT64 completed = 0;
        if (!TryReadCompletedFence(completed) || completed >= fence) {
            return;
        }
        try {
            Check(m_fence->SetEventOnCompletion(fence, m_fenceEvent), "Cancel panel fence event");
            WaitForSingleObject(m_fenceEvent, INFINITE);
        } catch (...) {
        }
    };
    waitFence(m_panelFenceValue);
    waitFence(m_panelListFence[0]);
    waitFence(m_panelListFence[1]);
    m_panelBakePending = false;
    m_panelBakeTag = -1;
    for (auto& entry : m_panelPool) {
        if (!entry.gpuPending) {
            continue;
        }
        waitFence(entry.gpuFence);
        entry.gpuPending = false;
    }
}

bool Renderer::IsLiveGlassPanelPending() const noexcept
{
    if (m_panelBakePending) {
        return true;
    }
    for (const auto& entry : m_panelPool) {
        if (entry.gpuPending) {
            return true;
        }
    }
    return false;
}

bool Renderer::TakeLiveGlassPanelResult(std::vector<uint8_t>& outBgra, int* tag)
{
    outBgra.clear();
    if (tag != nullptr) {
        *tag = -1;
    }
    if (m_fence == nullptr) {
        return false;
    }
    UINT64 completed = 0;
    if (!TryReadCompletedFence(completed)) {
        m_panelBakePending = false;
        m_panelBakeTag = -1;
        for (auto& entry : m_panelPool) {
            entry.gpuPending = false;
        }
        return false;
    }

    auto copyReadback = [&](ID3D12Resource* readback, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint,
                             UINT width, UINT height) -> bool {
        if (readback == nullptr || width == 0 || height == 0) {
            return false;
        }
        uint8_t* mapped = nullptr;
        Check(readback->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Map live panel readback");
        outBgra.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4U);
        for (UINT row = 0; row < height; ++row) {
            std::memcpy(outBgra.data() + static_cast<size_t>(row) * width * 4U,
                mapped + footprint.Offset + static_cast<size_t>(row) * footprint.Footprint.RowPitch,
                static_cast<size_t>(width) * 4U);
        }
        readback->Unmap(0, nullptr);
        return true;
    };

    try {
        if (m_panelBakePending && m_panelReadback != nullptr && completed >= m_panelFenceValue) {
            if (!copyReadback(m_panelReadback.Get(), m_panelBackdropFootprint, m_panelBakeWidth,
                    m_panelBakeHeight)) {
                return false;
            }
            if (tag != nullptr) {
                *tag = m_panelBakeTag;
            }
            m_panelBakePending = false;
            m_panelBakeTag = -1;
            return true;
        }
        for (auto& entry : m_panelPool) {
            if (!entry.gpuPending || entry.readback == nullptr ||
                completed < entry.gpuFence) {
                continue;
            }
            if (!copyReadback(entry.readback.Get(), entry.footprint, entry.width, entry.height)) {
                entry.gpuPending = false;
                return false;
            }
            if (tag != nullptr) {
                *tag = entry.gpuTag;
            }
            entry.gpuPending = false;
            return true;
        }
        return false;
    } catch (...) {
        outBgra.clear();
        return false;
    }
}


bool Renderer::ShouldSkipLivePanelBitBlt(UINT width, UINT height) noexcept
{
    if (width == 0 || height == 0) {
        return false;
    }
    DWM_TIMING_INFO timing{};
    timing.cbSize = sizeof(timing);
    if (FAILED(DwmGetCompositionTimingInfo(nullptr, &timing))) {
        return false;
    }
    for (const auto& entry : m_panelCapturePool) {
        if (entry.bitmap != nullptr && entry.width == width && entry.height == height &&
            entry.hashValid && entry.dwmAtHash == timing.cFrame) {
            return true;
        }
    }
    return false;
}

bool Renderer::BeginLiveGlassPanelBake(const RECT& screenRect, UINT width, UINT height,
    UINT fxFlags, float glassAlpha, float dpiScale, HWND excludeA, HWND excludeB, HWND excludeC,
    bool lightPlate, int tag, bool* skippedUnchanged)
{
    const float panelCornerRadius = std::exchange(m_panelCornerRadiusPx, 0.0F);
    if (skippedUnchanged != nullptr) {
        *skippedUnchanged = false;
    }
    if (m_device == nullptr || m_queue == nullptr || !EnsurePanelPipelineResources() ||
        m_panelCommandList == nullptr ||
        m_panelAllocator == nullptr || m_glassPipeline == nullptr || m_blurPipeline == nullptr ||
        m_blurVPipeline == nullptr || m_blurH2Pipeline == nullptr || m_rootSignature == nullptr ||
        m_panelMappedConstants == nullptr || m_panelConstants == nullptr ||
        m_panelIconInstances == nullptr || width == 0 || height == 0) {
        return false;
    }
    if ((screenRect.right - screenRect.left) != static_cast<LONG>(width) ||
        (screenRect.bottom - screenRect.top) != static_cast<LONG>(height)) {
        return false;
    }
    if (m_panelBakePending && (m_panelBakeTag == tag ||
            (m_panelWidth == width && m_panelHeight == height))) {
        return false;
    }
    for (const auto& entry : m_panelPool) {
        if (entry.gpuPending && (entry.gpuTag == tag ||
                (entry.width == width && entry.height == height))) {
            return false;
        }
    }

    bool swappedList = false;
    auto unswapList = [&]() {
        if (!swappedList) {
            return;
        }
        std::swap(m_panelAllocator, m_panelAllocator2);
        std::swap(m_panelCommandList, m_panelCommandList2);
        std::swap(m_panelConstants, m_panelConstants2);
        std::swap(m_panelMappedConstants, m_panelMappedConstants2);
        swappedList = false;
    };

    try {
        if (ShouldSkipLivePanelBitBlt(width, height)) {
            if (skippedUnchanged != nullptr) {
                *skippedUnchanged = true;
            }
            return false;
        }
        if (!EnsurePanelCaptureDib(width, height)) {
            return false;
        }
        if (!CapturePanelScreen(screenRect, m_panelCapturePixels, m_panelCaptureDc, excludeA, excludeB,
                excludeC)) {
            return false;
        }

        // Skip GPU rebake when the captured panel region is byte-identical to the
        // last bake for this exact WxH (DWM advanced elsewhere on screen, or forced
        // capture confirmed no change). Visual output stays identical.
        const uint64_t captureHash = HashPanelCapturePixels(width, height);
        UINT64 dwmFrame = 0;
        {
            DWM_TIMING_INFO timing{};
            timing.cbSize = sizeof(timing);
            if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &timing))) {
                dwmFrame = timing.cFrame;
            }
        }
        PanelCapturePoolEntry* hashed = nullptr;
        for (auto& entry : m_panelCapturePool) {
            if (entry.bitmap == m_panelCaptureBitmap && entry.width == width &&
                entry.height == height) {
                if (entry.hashValid && entry.contentHash == captureHash) {
                    entry.dwmAtHash = dwmFrame;
                    if (skippedUnchanged != nullptr) {
                        *skippedUnchanged = true;
                    }
                    return false;
                }
                hashed = &entry;
                break;
            }
        }

        int listSlot = -1;
        UINT64 completed = 0;
        if (!TryReadCompletedFence(completed)) {
            return false;
        }
        for (int slot = 0; slot < 2; ++slot) {
            const bool haveList = slot == 0
                ? (m_panelCommandList != nullptr && m_panelAllocator != nullptr &&
                    m_panelMappedConstants != nullptr)
                : (m_panelCommandList2 != nullptr && m_panelAllocator2 != nullptr &&
                    m_panelMappedConstants2 != nullptr);
            if (!haveList) {
                continue;
            }
            if (m_panelListFence[slot] == 0 || completed >= m_panelListFence[slot]) {
                listSlot = slot;
                break;
            }
        }
        if (listSlot < 0) {
            return false;
        }
        if (m_panelBakePending && !ParkInFlightPanelBake()) {
            return false;
        }
        if (!EnsurePanelGlassResources(width, height)) {
            return false;
        }
        if (listSlot == 1) {
            std::swap(m_panelAllocator, m_panelAllocator2);
            std::swap(m_panelCommandList, m_panelCommandList2);
            std::swap(m_panelConstants, m_panelConstants2);
            std::swap(m_panelMappedConstants, m_panelMappedConstants2);
            swappedList = true;
        }

        // Single CPU copy: pooled capture DIB -> mapped upload (no staging vector).
        const size_t rowBytes = static_cast<size_t>(width) * 4U;
        for (UINT row = 0; row < height; ++row) {
            std::memcpy(
                m_panelBackdropUploadPixels + m_panelBackdropFootprint.Offset +
                    static_cast<size_t>(row) * m_panelBackdropFootprint.Footprint.RowPitch,
                m_panelCapturePixels + static_cast<size_t>(row) * rowBytes,
                rowBytes);
        }

        Check(m_panelAllocator->Reset(), "Reset live panel allocator");
        Check(m_panelCommandList->Reset(m_panelAllocator.Get(), nullptr), "Reset live panel list");

        m_panelMappedConstants->scene0[0] = static_cast<float>(width);
        m_panelMappedConstants->scene0[1] = static_cast<float>(height);
        m_panelMappedConstants->scene0[2] = glassAlpha;
        m_panelMappedConstants->scene0[3] = lightPlate ? 1.0F : 0.0F;
        m_panelMappedConstants->scene1[0] = static_cast<float>(fxFlags | DOCK_FX_PANEL);
        m_panelMappedConstants->scene1[1] = (std::max)(dpiScale, 1.0F);
        m_panelMappedConstants->scene1[2] = 0.0F;
        m_panelMappedConstants->scene1[3] = 1.0F;
        std::fill(std::begin(m_panelMappedConstants->scene2),
            std::end(m_panelMappedConstants->scene2), 0.0F);
        std::fill(std::begin(m_panelMappedConstants->scene3), std::end(m_panelMappedConstants->scene3), 0.0F);
        m_panelMappedConstants->scene3[1] = (std::max)(panelCornerRadius, 0.0F);
        bool ccActive = false;
        D3D12_RECT ccHalfHScissor{};
        D3D12_RECT ccHalfVScissor{};
        if ((fxFlags & DOCK_FX_CC) != 0) {
            ccActive = UploadCcShapes(width, height, dpiScale, (fxFlags & DOCK_FX_CC_LIQUID) != 0,
                ccHalfHScissor, ccHalfVScissor);
        }

        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = m_panelBackdropUpload.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint = m_panelBackdropFootprint;
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = m_panelBackdrop.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = 0;
        m_panelCommandList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

        D3D12_RESOURCE_BARRIER toSrv{};
        toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toSrv.Transition.pResource = m_panelBackdrop.Get();
        toSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        toSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        m_panelCommandList->ResourceBarrier(1, &toSrv);

        D3D12_VIEWPORT viewport{0.0F, 0.0F, static_cast<float>(width), static_cast<float>(height),
            0.0F, 1.0F};
        D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        m_panelCommandList->RSSetViewports(1, &viewport);
        m_panelCommandList->RSSetScissorRects(1, &scissor);
        m_panelCommandList->SetGraphicsRootSignature(m_rootSignature.Get());
        m_panelCommandList->SetGraphicsRootConstantBufferView(0, m_panelConstants->GetGPUVirtualAddress());
        m_panelCommandList->SetGraphicsRootShaderResourceView(1, m_panelIconInstances->GetGPUVirtualAddress());
        ID3D12DescriptorHeap* heaps[] = {m_panelSrvHeap.Get()};
        m_panelCommandList->SetDescriptorHeaps(1, heaps);
        const D3D12_GPU_DESCRIPTOR_HANDLE panelSrvTable0 =
            m_panelSrvHeap->GetGPUDescriptorHandleForHeapStart();
        m_panelCommandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtvStart =
            m_panelRtvHeap->GetCPUDescriptorHandleForHeapStart();

        float panelFrostAmt =
            static_cast<float>((fxFlags >> 16) & 0xFFu) / 255.0F;
        if (!ccActive && (fxFlags & DOCK_FX_DOCK_FACE) != 0 && lightPlate) {
            panelFrostAmt = (std::max)(panelFrostAmt, DOCK_TEXT_PANEL_FROST_FLOOR);
        }
        if (ccActive) {
            const UINT halfW = (width + 1U) / 2U;
            const UINT halfH = (height + 1U) / 2U;
            D3D12_VIEWPORT halfViewport{0.0F, 0.0F, static_cast<float>(halfW),
                static_cast<float>(halfH), 0.0F, 1.0F};
            D3D12_RECT halfScissor{0, 0, static_cast<LONG>(halfW), static_cast<LONG>(halfH)};
            m_panelCommandList->RSSetViewports(1, &halfViewport);
            m_panelCommandList->RSSetScissorRects(1, &halfScissor);
            RecordFrostBlur(m_panelCommandList.Get(), panelFrostAmt, rtvStart, m_rtvDescriptorSize,
                panelSrvTable0, m_srvDescriptorSize, m_panelBlurTemp.Get(), m_panelBlurTempIsSrv,
                m_panelBlurTemp2.Get(), m_panelBlurTemp2IsSrv, m_blurPipeline.Get(),
                m_blurVPipeline.Get(), m_blurH2Pipeline.Get(), true, &ccHalfHScissor,
                &ccHalfVScissor);
            m_panelCommandList->RSSetViewports(1, &viewport);
            m_panelCommandList->RSSetScissorRects(1, &scissor);
        } else {
            RecordFrostBlur(m_panelCommandList.Get(), panelFrostAmt, rtvStart, m_rtvDescriptorSize,
                panelSrvTable0, m_srvDescriptorSize, m_panelBlurTemp.Get(), m_panelBlurTempIsSrv,
                m_panelBlurTemp2.Get(), m_panelBlurTemp2IsSrv, m_blurPipeline.Get(),
                m_blurVPipeline.Get(), m_blurH2Pipeline.Get());
        }

        D3D12_GPU_DESCRIPTOR_HANDLE glassSrvTable = panelSrvTable0;
        if (ccActive) {
            glassSrvTable.ptr += 4ULL * m_srvDescriptorSize;
        }
        m_panelCommandList->SetGraphicsRootDescriptorTable(2, glassSrvTable);
        D3D12_CPU_DESCRIPTOR_HANDLE colorRtv = rtvStart;
        colorRtv.ptr += m_rtvDescriptorSize * 2ULL;
        m_panelCommandList->OMSetRenderTargets(1, &colorRtv, FALSE, nullptr);
        m_panelCommandList->SetPipelineState(m_glassPipeline.Get());
        m_panelCommandList->DrawInstanced(3, 1, 0, 0);

        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition.pResource = m_panelColor.Get();
        toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        m_panelCommandList->ResourceBarrier(1, &toCopy);

        D3D12_TEXTURE_COPY_LOCATION colorSrc{};
        colorSrc.pResource = m_panelColor.Get();
        colorSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        colorSrc.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION readDst{};
        readDst.pResource = m_panelReadback.Get();
        readDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        readDst.PlacedFootprint = m_panelBackdropFootprint;
        m_panelCommandList->CopyTextureRegion(&readDst, 0, 0, 0, &colorSrc, nullptr);

        D3D12_RESOURCE_BARRIER restore[2]{};
        restore[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        restore[0].Transition.pResource = m_panelColor.Get();
        restore[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        restore[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        restore[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        restore[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        restore[1].Transition.pResource = m_panelBackdrop.Get();
        restore[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        restore[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        restore[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        m_panelCommandList->ResourceBarrier(2, restore);

        Check(m_panelCommandList->Close(), "Close live panel command list");
        ID3D12CommandList* lists[] = {m_panelCommandList.Get()};
        m_queue->ExecuteCommandLists(1, lists);
        m_panelFenceValue = ++m_fenceValue;
        Check(m_queue->Signal(m_fence.Get(), m_panelFenceValue), "Signal live panel fence");
        m_panelListFence[listSlot] = m_panelFenceValue;
        m_panelBakePending = true;
        m_panelBakeTag = tag;
        m_panelBakeWidth = width;
        m_panelBakeHeight = height;
        if (hashed != nullptr) {
            hashed->contentHash = captureHash;
            hashed->hashValid = true;
            hashed->dwmAtHash = dwmFrame;
        }
        unswapList();
        return true;
    } catch (...) {
        unswapList();
        return false;
    }
}

