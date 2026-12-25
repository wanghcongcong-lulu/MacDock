#pragma once
#include <windows.h>
#include <cstdint>

namespace genie_capture {

// A transient 32-bit surface must not grow with an arbitrary virtual-desktop
// rectangle. One UHD 8K bitmap still fits, including common 4K and 5K setups.
inline bool FitsScratch(int width, int height) noexcept {
    constexpr uint64_t maxPixels = 128ULL * 1024 * 1024 / 4;
    return width > 0 && height > 0 && static_cast<uint64_t>(width) * height <= maxPixels;
}

class ScreenDC final {
public:
    enum class Source { Screen, Memory };
    explicit ScreenDC(Source source = Source::Screen) noexcept
        : memoryOnly_(source == Source::Memory),
          dc_(memoryOnly_ ? CreateCompatibleDC(nullptr) : GetDC(nullptr)) {}
    ~ScreenDC() {
        if (dc_) {
            if (memoryOnly_) DeleteDC(dc_);
            else ReleaseDC(nullptr, dc_);
        }
    }
    ScreenDC(const ScreenDC&) = delete;
    ScreenDC& operator=(const ScreenDC&) = delete;
    HDC get() const noexcept { return dc_; }

private:
    bool memoryOnly_{};
    HDC dc_{};
};

enum class Format { Bgra, Compatible };

class Surface final {
public:
    Surface(HDC reference, int width, int height, Format format = Format::Bgra) noexcept {
        if (!reference || !FitsScratch(width, height)) return;
        if (format == Format::Bgra) {
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = width;
            bmi.bmiHeader.biHeight = -height;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            bitmap_ = CreateDIBSection(reference, &bmi, DIB_RGB_COLORS, &bits_, nullptr, 0);
            if (!bits_) return;
        } else {
            bitmap_ = CreateCompatibleBitmap(reference, width, height);
        }
        if (!bitmap_) return;
        dc_ = CreateCompatibleDC(reference);
        if (!dc_) return;
        const HGDIOBJ previous = SelectObject(dc_, bitmap_);
        if (previous && previous != HGDI_ERROR) old_ = previous;
    }

    ~Surface() {
        if (old_) SelectObject(dc_, old_);
        if (dc_) DeleteDC(dc_);
        if (bitmap_) DeleteObject(bitmap_);
    }

    Surface(const Surface&) = delete;
    Surface& operator=(const Surface&) = delete;
    HDC get() const noexcept { return old_ ? dc_ : nullptr; }
    const void* bits() const noexcept { return old_ ? bits_ : nullptr; }

private:
    HDC dc_{};
    HBITMAP bitmap_{};
    HGDIOBJ old_{};
    void* bits_{};
};

}  // namespace genie_capture
