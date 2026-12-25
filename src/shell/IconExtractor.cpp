#include "pch.h"

#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/AppResolver.h"
#include "shell/GameWindowLogic.h"
#include "shell/IconCache.h"
#include "shell/IconExtractor.h"

namespace {

// 将顶部向下的 32bpp HBITMAP 转换为预乘 BGRA 缓冲。
IconBitmap HBitmapToPremultipliedBgra(HBITMAP hbmp) {
    IconBitmap result;
    if (!hbmp) return result;

    BITMAP bm{};
    if (GetObjectW(hbmp, sizeof(bm), &bm) == 0 || bm.bmWidth <= 0 || bm.bmHeight <= 0) return result;

    const int w = bm.bmWidth;
    const int h = bm.bmHeight;

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    std::vector<uint8_t> raw(static_cast<size_t>(w) * h * 4, 0);
    HDC hdc = GetDC(nullptr);
    const int lines = GetDIBits(hdc, hbmp, 0, static_cast<UINT>(h), raw.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, hdc);
    if (lines == 0) return result;

    bool anyAlpha = false;
    bool anyNonZeroRgb = false;
    for (size_t i = 0; i < raw.size(); i += 4) {
        if (raw[i + 3] != 0) {
            anyAlpha = true;
            break;
        }
        if (raw[i] | raw[i + 1] | raw[i + 2]) anyNonZeroRgb = true;
    }

    if (!anyAlpha && anyNonZeroRgb) {
        // 若 GDI 位图无 Alpha 通道且四角为纯白底（如 SIIGBF_RESIZETOFIT 空白背景），
        // 仅从四边边缘做 BFS 洪水填充去除连通白底，绝不抠穿图标内部的纯白图形！
        auto isNearWhite = [&](int x, int y) -> bool {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            return raw[idx + 0] >= 250 && raw[idx + 1] >= 250 && raw[idx + 2] >= 250;
        };
        const bool whiteCorners = isNearWhite(0, 0) && isNearWhite(w - 1, 0) &&
                                  isNearWhite(0, h - 1) && isNearWhite(w - 1, h - 1);
        std::vector<uint8_t> isBg(static_cast<size_t>(w) * h, 0);
        if (whiteCorners) {
            std::vector<int> q;
            q.reserve(static_cast<size_t>(w) * h);
            auto trySeed = [&](int x, int y) {
                const size_t pos = static_cast<size_t>(y) * w + x;
                if (!isBg[pos] && isNearWhite(x, y)) {
                    isBg[pos] = 1;
                    q.push_back(static_cast<int>(pos));
                }
            };
            for (int x = 0; x < w; ++x) {
                trySeed(x, 0);
                trySeed(x, h - 1);
            }
            for (int y = 1; y + 1 < h; ++y) {
                trySeed(0, y);
                trySeed(w - 1, y);
            }
            size_t head = 0;
            while (head < q.size()) {
                const int cur = q[head++];
                const int cx = cur % w;
                const int cy = cur / w;
                if (cx > 0) trySeed(cx - 1, cy);
                if (cx + 1 < w) trySeed(cx + 1, cy);
                if (cy > 0) trySeed(cx, cy - 1);
                if (cy + 1 < h) trySeed(cx, cy + 1);
            }
        }
        for (size_t pos = 0; pos < static_cast<size_t>(w) * h; ++pos) {
            const size_t i = pos * 4;
            if (isBg[pos]) {
                raw[i + 0] = raw[i + 1] = raw[i + 2] = raw[i + 3] = 0;
            } else {
                raw[i + 3] = 255;
            }
        }
    } else {
        for (size_t i = 0; i < raw.size(); i += 4) {
            const uint32_t a = raw[i + 3];
            if (a == 0) {
                raw[i + 0] = raw[i + 1] = raw[i + 2] = 0;
            } else if (a < 255) {
                raw[i + 0] = static_cast<uint8_t>((raw[i + 0] * a + 127) / 255);
                raw[i + 1] = static_cast<uint8_t>((raw[i + 1] * a + 127) / 255);
                raw[i + 2] = static_cast<uint8_t>((raw[i + 2] * a + 127) / 255);
            }
        }
    }

    result.width = w;
    result.height = h;
    result.bgra = std::move(raw);
    return result;
}

IconBitmap ExtractHIcon(HICON hIcon, int targetSize) {
    if (!hIcon) return {};
    ICONINFO ii{};
    if (!GetIconInfo(hIcon, &ii)) return {};

    BITMAP bm{};
    int w = targetSize;
    int h = targetSize;
    int maskSrcW = w;
    int maskSrcH = h;
    if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
        w = bm.bmWidth;
        h = bm.bmHeight;
        BITMAP mbm{};
        if (ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(mbm), &mbm) && mbm.bmWidth > 0 && mbm.bmHeight > 0) {
            maskSrcW = mbm.bmWidth;
            maskSrcH = mbm.bmHeight;
        } else {
            maskSrcW = w;
            maskSrcH = h;
        }
    } else if (!ii.hbmColor && ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(bm), &bm) &&
               bm.bmWidth > 0 && bm.bmHeight >= 2) {
        // 1bpp 单色图标无 hbmColor，hbmMask 上半区为 AND 掩码、下半区为 XOR 掩码，真实高度为 bmHeight / 2
        w = bm.bmWidth;
        h = bm.bmHeight / 2;
        maskSrcW = bm.bmWidth;
        maskSrcH = bm.bmHeight / 2;
    }

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC memDc = CreateCompatibleDC(nullptr);
    HBITMAP dib = CreateDIBSection(memDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    IconBitmap out;
    if (dib && bits) {
        HGDIOBJ old = SelectObject(memDc, dib);
        DrawIconEx(memDc, 0, 0, hIcon, w, h, 0, nullptr, DI_NORMAL);
        SelectObject(memDc, old);

        const size_t bytes = static_cast<size_t>(w) * h * 4;
        std::vector<uint8_t> buf(bytes);
        std::memcpy(buf.data(), bits, bytes);

        // 修复传统非 32bpp 图标 Alpha=0 被清零成全透明隐形槽位的缺陷：
        // 若 DrawIconEx 后全图 Alpha 均为 0，通过 ii.hbmMask (1-bit AND 掩码) 恢复真实像素不透明度！
        bool anyAlpha = false;
        for (size_t i = 3; i < bytes; i += 4) {
            if (buf[i] != 0) {
                anyAlpha = true;
                break;
            }
        }
        if (!anyAlpha && ii.hbmMask) {
            void* maskBits = nullptr;
            HBITMAP maskDib = CreateDIBSection(memDc, &bi, DIB_RGB_COLORS, &maskBits, nullptr, 0);
            if (maskDib && maskBits) {
                HDC maskSrcDc = CreateCompatibleDC(nullptr);
                HGDIOBJ oldMaskDst = SelectObject(memDc, maskDib);
                HGDIOBJ oldMaskSrc = SelectObject(maskSrcDc, ii.hbmMask);
                StretchBlt(memDc, 0, 0, w, h, maskSrcDc, 0, 0, maskSrcW, maskSrcH, SRCCOPY);
                SelectObject(maskSrcDc, oldMaskSrc);
                SelectObject(memDc, oldMaskDst);
                DeleteDC(maskSrcDc);
                const auto* mb = static_cast<const uint8_t*>(maskBits);
                for (size_t i = 0; i < bytes; i += 4) {
                    const bool maskedOut = (mb[i] > 127 && mb[i + 1] > 127 && mb[i + 2] > 127);
                    buf[i + 3] = maskedOut ? 0 : 255;
                }
            }
            if (maskDib) DeleteObject(maskDib);
        }

        size_t visiblePixels = 0;
        for (size_t i = 0; i < bytes; i += 4) {
            const uint32_t a = buf[i + 3];
            if (a == 0) {
                buf[i + 0] = buf[i + 1] = buf[i + 2] = 0;
            } else {
                ++visiblePixels;
                if (a < 255) {
                    buf[i + 0] = static_cast<uint8_t>((buf[i + 0] * a + 127) / 255);
                    buf[i + 1] = static_cast<uint8_t>((buf[i + 1] * a + 127) / 255);
                    buf[i + 2] = static_cast<uint8_t>((buf[i + 2] * a + 127) / 255);
                }
            }
        }
        if (visiblePixels > 0) {
            out.width = w;
            out.height = h;
            out.bgra = std::move(buf);
        }
    }
    if (dib) DeleteObject(dib);
    DeleteDC(memDc);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    return out;
}

IconBitmap DecodeImageFileWic(const std::wstring& path) {
    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(wic.put()))) ||
        !wic) {
        return {};
    }

    winrt::com_ptr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnDemand, decoder.put())) ||
        !decoder) {
        return {};
    }

    UINT frameCount = 0;
    if (FAILED(decoder->GetFrameCount(&frameCount)) || frameCount == 0) return {};

    // 多帧图标（如 Edge/Chrome PWA 的 .ico 常含 16/32/48/128/256 多分辨率帧）：自动挑选最高分辨率帧！
    winrt::com_ptr<IWICBitmapFrameDecode> bestFrame;
    UINT bestW = 0, bestH = 0;
    uint64_t bestArea = 0;
    const UINT limit = std::min<UINT>(frameCount, 32);
    for (UINT fi = 0; fi < limit; ++fi) {
        winrt::com_ptr<IWICBitmapFrameDecode> f;
        if (FAILED(decoder->GetFrame(fi, f.put())) || !f) continue;
        UINT fw = 0, fh = 0;
        if (FAILED(f->GetSize(&fw, &fh)) || fw == 0 || fh == 0) continue;
        const uint64_t area = static_cast<uint64_t>(fw) * static_cast<uint64_t>(fh);
        if (!bestFrame || area >= bestArea) {
            bestFrame = std::move(f);
            bestW = fw;
            bestH = fh;
            bestArea = area;
        }
    }
    if (!bestFrame || bestW == 0 || bestH == 0) return {};
    UINT w = bestW;
    UINT h = bestH;

    winrt::com_ptr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(converter.put())) || !converter) return {};
    if (FAILED(converter->Initialize(bestFrame.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return {};
    }

    IconBitmap bmp;
    bmp.width = static_cast<int>(w);
    bmp.height = static_cast<int>(h);
    bmp.bgra.resize(static_cast<size_t>(w) * h * 4);
    if (FAILED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(bmp.bgra.size()), bmp.bgra.data()))) {
        return {};
    }
    return bmp;
}

int ParseNumberAfter(const std::wstring& s, const std::wstring& key) {
    const size_t pos = s.find(key);
    if (pos == std::wstring::npos) return 0;
    return _wtoi(s.c_str() + pos + key.size());
}

// 在 UWP 包的资源目录中按 MRT 命名规则挑选最高分辨率的透明未加底板 PNG（targetsize / scale）。
std::wstring FindBestMrtPng(const std::wstring& baseAssetPath) {
    const std::filesystem::path p(baseAssetPath);
    const std::filesystem::path dir = p.parent_path();
    const std::wstring stem = p.stem().wstring();
    const std::wstring ext = p.extension().wstring();
    if (dir.empty() || stem.empty()) return {};

    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) return {};

    std::wstring bestPath;
    int bestScore = -1;

    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::wstring fname = entry.path().filename().wstring();
        if (fname.size() < stem.size() + ext.size()) continue;
        if (_wcsnicmp(fname.c_str(), stem.c_str(), stem.size()) != 0) continue;
        if (_wcsicmp(entry.path().extension().c_str(), ext.c_str()) != 0) continue;

        std::wstring lower = fname;
        CharLowerBuffW(lower.data(), static_cast<DWORD>(lower.size()));
        if (lower.find(L"contrast-black") != std::wstring::npos ||
            lower.find(L"contrast-white") != std::wstring::npos) {
            continue;
        }

        int score = 0;
        if (lower.find(L"altform-unplated") != std::wstring::npos) score += 10000;
        if (lower.find(L"altform-lightunplated") != std::wstring::npos) score += 8000;

        if (const int ts = ParseNumberAfter(lower, L"targetsize-"); ts > 0) {
            score += (ts <= 256 ? ts * 20 : 256 * 20 - (ts - 256));
        } else if (const int sc = ParseNumberAfter(lower, L"scale-"); sc > 0) {
            score += sc * 5;
        } else {
            score += 100;
        }

        if (score > bestScore) {
            bestScore = score;
            bestPath = entry.path().wstring();
        }
    }
    return bestPath;
}

std::wstring ReadPropString(IPropertyStore* ps, const GUID& fmtid, DWORD pid) {
    PROPERTYKEY pk{fmtid, pid};
    PROPVARIANT pv{};
    PropVariantInit(&pv);
    std::wstring out;
    if (SUCCEEDED(ps->GetValue(pk, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
        out = pv.pwszVal;
    }
    PropVariantClear(&pv);
    return out;
}

void NormalizeExcessTransparentMargin(IconBitmap& bmp);

// 解析 "path,index" 图标资源规范并直提高清位图（支持 Edge/Chrome PWA .ico / .png 及 PE 资源索引）
IconBitmap ExtractFromIconResourceRaw(const std::wstring& iconSpec, int desiredSizePx) {
    if (iconSpec.empty()) return {};
    std::wstring s = iconSpec;
    while (!s.empty() && (iswspace(s.front()) || s.front() == L'"')) s.erase(s.begin());
    while (!s.empty() && (iswspace(s.back()) || s.back() == L'"')) s.pop_back();
    if (s.empty()) return {};

    int iconIndex = 0;
    std::wstring filePath = s;
    const size_t comma = s.rfind(L',');
    if (comma != std::wstring::npos && comma + 1 < s.size()) {
        const std::wstring idxPart = s.substr(comma + 1);
        bool allNum = true;
        for (size_t k = 0; k < idxPart.size(); ++k) {
            const wchar_t ch = idxPart[k];
            if (!(iswdigit(ch) || (k == 0 && (ch == L'-' || ch == L'+')))) {
                allNum = false;
                break;
            }
        }
        if (allNum) {
            iconIndex = _wtoi(idxPart.c_str());
            filePath = s.substr(0, comma);
            while (!filePath.empty() && (iswspace(filePath.back()) || filePath.back() == L'"')) {
                filePath.pop_back();
            }
        }
    }
    filePath = Str::ExpandEnv(filePath);
    if (filePath.empty() || AppResolver::IsBrowserProxyExe(filePath)) return {};
    if (GetFileAttributesW(filePath.c_str()) == INVALID_FILE_ATTRIBUTES) return {};

    const std::wstring lower = AppResolver::NormalizeLower(filePath);
    const auto endsWith = [&](const wchar_t* ext) {
        const size_t n = wcslen(ext);
        return lower.size() >= n && lower.compare(lower.size() - n, n, ext) == 0;
    };

    if (endsWith(L".ico") || endsWith(L".png") || endsWith(L".jpg") || endsWith(L".jpeg") ||
        endsWith(L".bmp") || endsWith(L".webp")) {
        if (IconBitmap bmp = DecodeImageFileWic(filePath); !bmp.Empty()) {
            NormalizeExcessTransparentMargin(bmp);
            return bmp;
        }
    }

    HICON hIcon = nullptr;
    UINT iconId = 0;
    const UINT cnt = PrivateExtractIconsW(filePath.c_str(), iconIndex, desiredSizePx, desiredSizePx,
                                          &hIcon, &iconId, 1, 0);
    if (cnt != UINT_MAX && cnt > 0 && hIcon) {
        IconBitmap bmp = ExtractHIcon(hIcon, desiredSizePx);
        DestroyIcon(hIcon);
        if (!bmp.Empty()) {
            NormalizeExcessTransparentMargin(bmp);
            return bmp;
        }
    }
    return {};
}

IconBitmap ExtractFromAppsFolder(const std::wstring& aumid, int desiredSizePx, bool* outTrustedExactIcon = nullptr) {
    if (outTrustedExactIcon) *outTrustedExactIcon = false;
    winrt::com_ptr<IShellItem2> item;
    if (FAILED(SHCreateItemInKnownFolder(FOLDERID_AppsFolder, 0, aumid.c_str(), IID_PPV_ARGS(item.put()))) ||
        !item) {
        return {};
    }

    winrt::com_ptr<IPropertyStore> ps;
    if (SUCCEEDED(item->GetPropertyStore(GPS_DEFAULT, IID_PPV_ARGS(ps.put()))) && ps) {
        // PKEY_AppUserModel_PackageInstallPath: {9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3}, 15
        // PKEY_Tile_SmallLogoPath: {86D40B4D-9069-443C-819A-2A54090DCCEC}, 2
        constexpr GUID kAppUserModel = {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}};
        constexpr GUID kTile = {0x86D40B4D, 0x9069, 0x443C, {0x81, 0x9A, 0x2A, 0x54, 0x09, 0x0D, 0xCC, 0xEC}};

        const std::wstring pkgDir = ReadPropString(ps.get(), kAppUserModel, 15);
        const std::wstring logoRel = ReadPropString(ps.get(), kTile, 2);
        if (!pkgDir.empty() && !logoRel.empty()) {
            const std::wstring baseAsset = pkgDir + L"\\" + logoRel;
            const std::wstring bestPng = FindBestMrtPng(baseAsset);
            if (!bestPng.empty()) {
                IconBitmap bmp = DecodeImageFileWic(bestPng);
                if (!bmp.Empty()) {
                    if (outTrustedExactIcon) *outTrustedExactIcon = true;
                    return bmp;
                }
            }
            if (GetFileAttributesW(baseAsset.c_str()) != INVALID_FILE_ATTRIBUTES) {
                IconBitmap bmp = DecodeImageFileWic(baseAsset);
                if (!bmp.Empty()) {
                    if (outTrustedExactIcon) *outTrustedExactIcon = true;
                    return bmp;
                }
            }
        }
    }

    // Edge / Chrome 等网页应用（PWA）及带自定义图标的开始菜单快捷方式：
    // 1) 优先从 BestShortcut .lnk 直接提取指向 Web Applications\_crx_...\Site.ico 的原图；
    std::wstring resolvedExe, resolvedArgs, iconSpec;
    AppResolver::ResolveAppsFolderLaunchInfo(aumid, resolvedExe, resolvedArgs, &iconSpec);
    if (!iconSpec.empty()) {
        if (IconBitmap bmp = ExtractFromIconResourceRaw(iconSpec, desiredSizePx); !bmp.Empty()) {
            if (outTrustedExactIcon) *outTrustedExactIcon = true;
            return bmp;
        }
    }

    // 2) 对 Edge/Chrome PWA 或指向 0 图标代理 exe 的 AppsFolder 项，直接调用 IShellItemImageFactory 渲染原图标！
    const bool isPwaOrProxy =
        AppResolver::IsBrowserPwaAumid(aumid, resolvedExe) || AppResolver::IsBrowserProxyExe(resolvedExe);
    if (isPwaOrProxy) {
        if (auto fac = item.try_as<IShellItemImageFactory>()) {
            HBITMAP hbmp = nullptr;
            const SIZE sz{desiredSizePx, desiredSizePx};
            HRESULT hrImg = fac->GetImage(sz, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hbmp);
            if (FAILED(hrImg) || !hbmp) {
                hrImg = fac->GetImage(sz, SIIGBF_RESIZETOFIT, &hbmp);
            }
            if (SUCCEEDED(hrImg) && hbmp) {
                IconBitmap bmp = HBitmapToPremultipliedBgra(hbmp);
                DeleteObject(hbmp);
                if (!bmp.Empty()) {
                    NormalizeExcessTransparentMargin(bmp);
                    if (outTrustedExactIcon) *outTrustedExactIcon = true;
                    return bmp;
                }
            }
        }
    }
    return {};
}

// 裁剪 IShellItemImageFactory 为小尺寸 Win32 图标生成的过宽透明画布（防止 32/48px 图标在 256px 画布内变成蚂蚁大小）
void NormalizeExcessTransparentMargin(IconBitmap& bmp) {
    if (bmp.Empty() || bmp.width < 64 || bmp.height < 64) return;

    int minX = bmp.width, minY = bmp.height, maxX = -1, maxY = -1;
    for (int y = 0; y < bmp.height; ++y) {
        const uint8_t* row = bmp.bgra.data() + static_cast<size_t>(y) * bmp.width * 4;
        for (int x = 0; x < bmp.width; ++x) {
            if (row[x * 4 + 3] > 14) {
                if (x < minX) minX = x;
                if (x > maxX) maxX = x;
                if (y < minY) minY = y;
                if (y > maxY) maxY = y;
            }
        }
    }
    if (maxX < minX || maxY < minY) return;

    const int spanW = maxX - minX + 1;
    const int spanH = maxY - minY + 1;
    const int span = std::max(spanW, spanH);
    if (span >= static_cast<int>(bmp.width * 0.58f) || span < 12) return;

    const int pad = std::max(2, static_cast<int>(std::lround(span * 0.06f)));
    const int side = std::min(bmp.width, span + pad * 2);
    const int cx = (minX + maxX) / 2;
    const int cy = (minY + maxY) / 2;
    const int sx = std::clamp(cx - side / 2, 0, bmp.width - side);
    const int sy = std::clamp(cy - side / 2, 0, bmp.height - side);

    IconBitmap cropped;
    cropped.width = side;
    cropped.height = side;
    cropped.bgra.resize(static_cast<size_t>(side) * side * 4);
    for (int y = 0; y < side; ++y) {
        const uint8_t* srcRow = bmp.bgra.data() + (static_cast<size_t>(sy + y) * bmp.width + sx) * 4;
        uint8_t* dstRow = cropped.bgra.data() + static_cast<size_t>(y) * side * 4;
        std::memcpy(dstRow, srcRow, static_cast<size_t>(side) * 4);
    }
    bmp = std::move(cropped);
}

IconBitmap ExtractViaPrivateExe(const std::wstring& exePath, int desiredSize) {
    HICON hIcon = nullptr;
    UINT iconId = 0;
    const UINT count = PrivateExtractIconsW(exePath.c_str(), 0, desiredSize, desiredSize, &hIcon, &iconId, 1, 0);
    if (count != UINT_MAX && count > 0 && hIcon) {
        IconBitmap bmp = ExtractHIcon(hIcon, desiredSize);
        DestroyIcon(hIcon);
        if (!bmp.Empty()) {
            NormalizeExcessTransparentMargin(bmp);
            return bmp;
        }
    }
    return {};
}

IconBitmap ExtractViaShellItem(const std::wstring& pathOrShellUri, int size) {
    winrt::com_ptr<IShellItemImageFactory> factory;
    HRESULT hr = SHCreateItemFromParsingName(pathOrShellUri.c_str(), nullptr, IID_PPV_ARGS(factory.put()));
    if (FAILED(hr) || !factory) return {};

    HBITMAP hbmp = nullptr;
    const SIZE sz{size, size};
    hr = factory->GetImage(sz, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hbmp);
    if (FAILED(hr) || !hbmp) {
        hr = factory->GetImage(sz, SIIGBF_RESIZETOFIT, &hbmp);
    }
    if (FAILED(hr) || !hbmp) return {};

    IconBitmap bmp = HBitmapToPremultipliedBgra(hbmp);
    DeleteObject(hbmp);
    NormalizeExcessTransparentMargin(bmp);
    return bmp;
}

IconBitmap ExtractViaJumboList(const std::wstring& path, int desiredSize) {
    SHFILEINFOW sfi{};
    if (!SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX)) return {};

    winrt::com_ptr<IImageList> imageList;
    if (FAILED(SHGetImageList(SHIL_JUMBO, IID_PPV_ARGS(imageList.put()))) || !imageList) return {};

    HICON hIcon = nullptr;
    if (FAILED(imageList->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &hIcon)) || !hIcon) return {};
    IconBitmap bmp = ExtractHIcon(hIcon, desiredSize);
    DestroyIcon(hIcon);
    return bmp;
}

IconBitmap FallbackAppIcon(int size) {
    SHSTOCKICONINFO sii{};
    sii.cbSize = sizeof(sii);
    if (SUCCEEDED(SHGetStockIconInfo(SIID_APPLICATION, SHGSI_ICON | SHGSI_LARGEICON, &sii)) && sii.hIcon) {
        IconBitmap bmp = ExtractHIcon(sii.hIcon, size);
        DestroyIcon(sii.hIcon);
        if (!bmp.Empty()) return bmp;
    }

    IconBitmap bmp;
    bmp.width = size;
    bmp.height = size;
    bmp.bgra.resize(static_cast<size_t>(size) * size * 4, 0);
    const float half = size * 0.5f;
    const float radius = size * 0.22f;
    const float extent = half - size * 0.08f;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const float dx = std::fabs(x + 0.5f - half) - (extent - radius);
            const float dy = std::fabs(y + 0.5f - half) - (extent - radius);
            const float sdf = std::sqrt(std::max(dx, 0.0f) * std::max(dx, 0.0f) +
                                        std::max(dy, 0.0f) * std::max(dy, 0.0f)) +
                              std::min(std::max(dx, dy), 0.0f) - radius;
            const float alpha = std::clamp(0.5f - sdf, 0.0f, 1.0f);
            const size_t idx = (static_cast<size_t>(y) * size + x) * 4;
            const auto a = static_cast<uint8_t>(std::lround(alpha * 220.0f));
            bmp.bgra[idx + 0] = static_cast<uint8_t>(a * 210 / 255);
            bmp.bgra[idx + 1] = static_cast<uint8_t>(a * 145 / 255);
            bmp.bgra[idx + 2] = static_cast<uint8_t>(a * 90 / 255);
            bmp.bgra[idx + 3] = a;
        }
    }
    return bmp;
}

}  // namespace

bool IconExtractor::IsSuspiciousBlankWhiteIcon(const IconBitmap& bmp) {
    if (bmp.Empty() || bmp.width < 8 || bmp.height < 8) return true;
    const size_t total = static_cast<size_t>(bmp.width) * bmp.height;
    size_t visible = 0;
    size_t nearWhite = 0;
    size_t colorful = 0;

    for (size_t i = 0; i < total; ++i) {
        const uint8_t b = bmp.bgra[i * 4 + 0];
        const uint8_t g = bmp.bgra[i * 4 + 1];
        const uint8_t r = bmp.bgra[i * 4 + 2];
        const uint8_t a = bmp.bgra[i * 4 + 3];
        if (a < 48) continue;
        ++visible;

        // 还原非预乘 RGB 评估饱和度与明度
        const int ur = std::min(255, (static_cast<int>(r) * 255) / a);
        const int ug = std::min(255, (static_cast<int>(g) * 255) / a);
        const int ub = std::min(255, (static_cast<int>(b) * 255) / a);
        const int maxC = std::max({ur, ug, ub});
        const int minC = std::min({ur, ug, ub});
        if (maxC - minC >= 28) {
            ++colorful;
        }
        if (ur >= 224 && ug >= 224 && ub >= 224 && (maxC - minC) <= 14) {
            ++nearWhite;
        }
    }
    if (visible == 0) return true;
    // Windows 11 SIID_APPLICATION / 未关联白纸图标：几乎无彩色像素且绝大部分可见区为灰白/纯白块
    const float whiteRatio = static_cast<float>(nearWhite) / static_cast<float>(visible);
    const float colorRatio = static_cast<float>(colorful) / static_cast<float>(visible);
    return (colorRatio < 0.025f && whiteRatio > 0.72f);
}

bool IconExtractor::IsDefaultStockApplicationIcon(const IconBitmap& bmp) {
    if (bmp.Empty() || bmp.width < 16 || bmp.height < 16) return false;
    static std::mutex s_stockMtx;
    static IconBitmap s_stockRefRaw;
    static IconBitmap s_stockRefNorm;
    static bool s_stockReady = false;
    {
        std::lock_guard<std::mutex> lk(s_stockMtx);
        if (!s_stockReady) {
            s_stockReady = true;
            SHSTOCKICONINFO sii{};
            sii.cbSize = sizeof(sii);
            if (SUCCEEDED(SHGetStockIconInfo(SIID_APPLICATION, SHGSI_ICON | SHGSI_LARGEICON, &sii)) && sii.hIcon) {
                s_stockRefRaw = ExtractHIcon(sii.hIcon, 64);
                DestroyIcon(sii.hIcon);
                if (!s_stockRefRaw.Empty()) {
                    s_stockRefNorm = s_stockRefRaw;
                    IconExtractor::NormalizeOpticalSize(s_stockRefNorm, 64);
                }
            }
        }
    }

    auto matchesTemplate = [&](const IconBitmap& tmpl) -> bool {
        if (tmpl.Empty() || tmpl.width <= 0 || tmpl.height <= 0) return false;
        const int tw = tmpl.width;
        const int th = tmpl.height;
        uint64_t diffSum = 0;
        size_t compared = 0;
        size_t alphaMatch = 0;
        constexpr int kGrid = 32;
        for (int gy = 0; gy < kGrid; ++gy) {
            const int sy = (gy * bmp.height) / kGrid;
            const int ty = (gy * th) / kGrid;
            for (int gx = 0; gx < kGrid; ++gx) {
                const int sx = (gx * bmp.width) / kGrid;
                const int tx = (gx * tw) / kGrid;
                const size_t si = (static_cast<size_t>(sy) * bmp.width + sx) * 4;
                const size_t ti = (static_cast<size_t>(ty) * tw + tx) * 4;
                const int sa = bmp.bgra[si + 3];
                const int ta = tmpl.bgra[ti + 3];
                if ((sa > 40) == (ta > 40)) ++alphaMatch;
                if (sa <= 40 && ta <= 40) continue;
                diffSum += static_cast<uint64_t>(std::abs(static_cast<int>(bmp.bgra[si + 0]) - static_cast<int>(tmpl.bgra[ti + 0])) +
                                                 std::abs(static_cast<int>(bmp.bgra[si + 1]) - static_cast<int>(tmpl.bgra[ti + 1])) +
                                                 std::abs(static_cast<int>(bmp.bgra[si + 2]) - static_cast<int>(tmpl.bgra[ti + 2])) +
                                                 std::abs(sa - ta));
                ++compared;
            }
        }
        if (compared < 64) return false;
        const float alphaRatio = static_cast<float>(alphaMatch) / static_cast<float>(kGrid * kGrid);
        const float avgChannelDiff = static_cast<float>(diffSum) / static_cast<float>(compared * 4);
        return alphaRatio >= 0.88f && avgChannelDiff <= 18.0f;
    };

    return matchesTemplate(s_stockRefNorm) || matchesTemplate(s_stockRefRaw);
}

void IconExtractor::NormalizeOpticalSize(IconBitmap& bmp, int targetPx) {
    if (bmp.Empty() || bmp.width < 8 || bmp.height < 8) return;
    const int srcW = bmp.width;
    const int srcH = bmp.height;
    if (bmp.bgra.size() < static_cast<size_t>(srcW) * srcH * 4) return;

    auto scanBBox = [&](uint8_t alphaThresh, int& minX, int& minY, int& maxX, int& maxY, size_t& count) {
        minX = srcW;
        minY = srcH;
        maxX = -1;
        maxY = -1;
        count = 0;
        for (int y = 0; y < srcH; ++y) {
            const uint8_t* row = bmp.bgra.data() + static_cast<size_t>(y) * srcW * 4;
            for (int x = 0; x < srcW; ++x) {
                if (row[static_cast<size_t>(x) * 4 + 3] >= alphaThresh) {
                    if (x < minX) minX = x;
                    if (x > maxX) maxX = x;
                    if (y < minY) minY = y;
                    if (y > maxY) maxY = y;
                    ++count;
                }
            }
        }
    };

    // 用 alpha >= 48 精确锁定核心实体外形（忽略极淡外围投影），极细/半透明图标自动回退到 alpha >= 12
    int minX = 0, minY = 0, maxX = -1, maxY = -1;
    size_t bodyPixels = 0;
    scanBBox(48, minX, minY, maxX, maxY, bodyPixels);
    if (bodyPixels < 8 || maxX <= minX || maxY <= minY) {
        scanBBox(12, minX, minY, maxX, maxY, bodyPixels);
    }
    if (bodyPixels < 4 || maxX < minX || maxY < minY) return;

    const int bodyW = maxX - minX + 1;
    const int bodyH = maxY - minY + 1;
    const int bodySpan = std::max(bodyW, bodyH);
    if (bodySpan < 4) return;

    // 形状光学等重补偿（遵循 macOS HIG 视觉网格标准）：
    // 方圆角 / 满画布方标 (fillRatio >= 0.84) -> 85.0%
    // 圆形图标 (fillRatio ~0.72..0.84)       -> 88.5%..85.0% 渐进补偿，避免圆形显小或显大
    // 异形 / 星形 / 轮廓剪影 (fillRatio <= 0.50) -> 91.0%
    const float fillRatio =
        static_cast<float>(bodyPixels) / static_cast<float>(std::max(1, bodyW * bodyH));
    float targetFill = 0.85f;
    if (fillRatio < 0.84f) {
        if (fillRatio >= 0.72f) {
            const float t = (fillRatio - 0.72f) / (0.84f - 0.72f);
            targetFill = 0.885f - t * (0.885f - 0.850f);
        } else {
            const float t = std::clamp((fillRatio - 0.50f) / (0.72f - 0.50f), 0.0f, 1.0f);
            targetFill = 0.910f - t * (0.910f - 0.885f);
        }
    }

    const int outSz = std::clamp(targetPx > 0 ? targetPx : std::max(srcW, srcH), 48, 256);
    const float scale = (static_cast<float>(outSz) * targetFill) / static_cast<float>(bodySpan);
    const float srcCx = (static_cast<float>(minX + maxX) + 1.0f) * 0.5f;
    const float srcCy = (static_cast<float>(minY + maxY) + 1.0f) * 0.5f;
    const float dstCenter = static_cast<float>(outSz) * 0.5f;

    if (srcW == outSz && srcH == outSz && std::fabs(scale - 1.0f) < 0.012f &&
        std::fabs(srcCx - dstCenter) < 1.0f && std::fabs(srcCy - dstCenter) < 1.0f) {
        return;
    }

    auto mitchell = [](float x) -> float {
        x = std::fabs(x);
        if (x >= 2.0f) return 0.0f;
        const float x2 = x * x;
        const float x3 = x2 * x;
        if (x < 1.0f) {
            return (7.0f * x3 - 12.0f * x2 + (16.0f / 3.0f)) / 6.0f;
        }
        return ((-7.0f / 3.0f) * x3 + 12.0f * x2 - 20.0f * x + (32.0f / 3.0f)) / 6.0f;
    };

    const float filterScale = std::max(1.0f, 1.0f / scale);
    const float invFilterScale = 1.0f / filterScale;
    const float radius = 2.0f * filterScale;

    // Pass 1：水平分离 Mitchell-Netravali 立方滤波 (srcW x srcH -> outSz x srcH)
    std::vector<float> tmp(static_cast<size_t>(srcH) * outSz * 4, 0.0f);
    for (int dx = 0; dx < outSz; ++dx) {
        const float sx = srcCx + ((static_cast<float>(dx) + 0.5f) - dstCenter) / scale - 0.5f;
        const int x0 = static_cast<int>(std::floor(sx - radius));
        const int x1 = static_cast<int>(std::ceil(sx + radius));

        float wSum = 0.0f;
        for (int ix = x0; ix <= x1; ++ix) {
            wSum += mitchell((static_cast<float>(ix) - sx) * invFilterScale);
        }
        if (std::fabs(wSum) < 1e-6f) continue;
        const float invW = 1.0f / wSum;

        const int cx0 = std::max(0, x0);
        const int cx1 = std::min(srcW - 1, x1);
        if (cx0 > cx1) continue;

        for (int ix = cx0; ix <= cx1; ++ix) {
            const float w = mitchell((static_cast<float>(ix) - sx) * invFilterScale) * invW;
            if (w == 0.0f) continue;
            for (int sy = 0; sy < srcH; ++sy) {
                const uint8_t* sp = bmp.bgra.data() + (static_cast<size_t>(sy) * srcW + ix) * 4;
                float* dp = tmp.data() + (static_cast<size_t>(sy) * outSz + dx) * 4;
                dp[0] += static_cast<float>(sp[0]) * w;
                dp[1] += static_cast<float>(sp[1]) * w;
                dp[2] += static_cast<float>(sp[2]) * w;
                dp[3] += static_cast<float>(sp[3]) * w;
            }
        }
    }

    // Pass 2：垂直分离 Mitchell-Netravali 立方滤波 (outSz x srcH -> outSz x outSz)
    IconBitmap out;
    out.width = outSz;
    out.height = outSz;
    out.bgra.assign(static_cast<size_t>(outSz) * outSz * 4, 0);

    std::vector<float> rowAcc(static_cast<size_t>(outSz) * 4, 0.0f);
    for (int dy = 0; dy < outSz; ++dy) {
        const float sy = srcCy + ((static_cast<float>(dy) + 0.5f) - dstCenter) / scale - 0.5f;
        const int y0 = static_cast<int>(std::floor(sy - radius));
        const int y1 = static_cast<int>(std::ceil(sy + radius));

        float wSum = 0.0f;
        for (int iy = y0; iy <= y1; ++iy) {
            wSum += mitchell((static_cast<float>(iy) - sy) * invFilterScale);
        }
        if (std::fabs(wSum) < 1e-6f) continue;
        const float invW = 1.0f / wSum;

        const int cy0 = std::max(0, y0);
        const int cy1 = std::min(srcH - 1, y1);
        if (cy0 > cy1) continue;

        std::fill(rowAcc.begin(), rowAcc.end(), 0.0f);
        for (int iy = cy0; iy <= cy1; ++iy) {
            const float w = mitchell((static_cast<float>(iy) - sy) * invFilterScale) * invW;
            if (w == 0.0f) continue;
            const float* srcRow = tmp.data() + static_cast<size_t>(iy) * outSz * 4;
            for (size_t k = 0; k < rowAcc.size(); ++k) {
                rowAcc[k] += srcRow[k] * w;
            }
        }

        uint8_t* dstRow = out.bgra.data() + static_cast<size_t>(dy) * outSz * 4;
        for (int dx = 0; dx < outSz; ++dx) {
            const float* p = rowAcc.data() + static_cast<size_t>(dx) * 4;
            const int a = std::clamp(static_cast<int>(std::lround(p[3])), 0, 255);
            if (a == 0) {
                dstRow[dx * 4 + 0] = 0;
                dstRow[dx * 4 + 1] = 0;
                dstRow[dx * 4 + 2] = 0;
                dstRow[dx * 4 + 3] = 0;
            } else {
                // 严格维持预乘 Alpha 不变量 (B,G,R <= A)，杜绝立方滤波轻微过冲产生发光白边
                dstRow[dx * 4 + 0] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(p[0])), 0, a));
                dstRow[dx * 4 + 1] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(p[1])), 0, a));
                dstRow[dx * 4 + 2] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(p[2])), 0, a));
                dstRow[dx * 4 + 3] = static_cast<uint8_t>(a);
            }
        }
    }

    bmp = std::move(out);
}

namespace {

IconBitmap FinalizeAndCache(const std::wstring& cacheKey, IconBitmap bmp, int desiredSizePx, bool saveCache) {
    if (!bmp.Empty()) {
        IconExtractor::NormalizeOpticalSize(bmp, desiredSizePx);
        if (saveCache && !cacheKey.empty()) {
            IconCache::Save(cacheKey, bmp);
        }
    }
    return bmp;
}

IconBitmap ExtractCore(const std::wstring& target, int desiredSizePx, bool allowFallback) {
    const std::wstring cacheKey = IconCache::MakeKey(target, desiredSizePx);
    if (IconBitmap cached = IconCache::Load(cacheKey); !cached.Empty()) {
        if (!IconExtractor::IsSuspiciousBlankWhiteIcon(cached)) {
            return cached;
        }
    }

    const std::wstring expanded = Str::ExpandEnv(target);

    // 1. 解析内置协议与 shell:AppsFolder\... UWP 应用
    std::wstring aumid;
    if (_wcsnicmp(expanded.c_str(), L"ms-settings:", 12) == 0) {
        aumid = L"windows.immersivecontrolpanel_cw5n1h2txyewy!microsoft.windows.immersivecontrolpanel";
    } else if (_wcsnicmp(expanded.c_str(), L"shell:AppsFolder\\", 17) == 0) {
        aumid = expanded.substr(17);
    }

    // 2. 处理 WindowsApps App Execution Alias（如 wt.exe / mspaint.exe）
    std::wstring realExe;
    if (aumid.empty() && AppResolver::ResolveAppExecAlias(expanded, aumid, realExe)) {
        if (!realExe.empty()) {
            if (IconBitmap bmp = ExtractViaPrivateExe(realExe, desiredSizePx);
                !bmp.Empty() && !IconExtractor::IsSuspiciousBlankWhiteIcon(bmp)) {
                return FinalizeAndCache(cacheKey, std::move(bmp), desiredSizePx, true);
            }
        }
    }

    // 3. 对 UWP / Edge & Chrome PWA 优先从包资源、BestShortcut .ico 或 AppsFolder ImageFactory 直接解码高清图标；
    //    严禁用 0 内嵌图标的 msedge_proxy.exe / chrome_proxy.exe 覆写 realExe 导致图标退化为白纸！
    if (!aumid.empty()) {
        bool trustedExact = false;
        if (IconBitmap bmp = ExtractFromAppsFolder(aumid, desiredSizePx, &trustedExact);
            !bmp.Empty() && (trustedExact || !IconExtractor::IsSuspiciousBlankWhiteIcon(bmp))) {
            return FinalizeAndCache(cacheKey, std::move(bmp), desiredSizePx, true);
        }
        const std::wstring appsExe = AppResolver::ResolveAppsFolderExePath(aumid);
        const bool isProxyOrPwa =
            AppResolver::IsBrowserProxyExe(appsExe) || AppResolver::IsBrowserPwaAumid(aumid, appsExe);
        if (!appsExe.empty() && !isProxyOrPwa) {
            realExe = appsExe;
            if (IconBitmap bmp = ExtractViaPrivateExe(appsExe, desiredSizePx);
                !bmp.Empty() && !IconExtractor::IsSuspiciousBlankWhiteIcon(bmp)) {
                return FinalizeAndCache(cacheKey, std::move(bmp), desiredSizePx, true);
            }
            if (IconBitmap bmp = ExtractViaJumboList(appsExe, desiredSizePx);
                !bmp.Empty() && !IconExtractor::IsSuspiciousBlankWhiteIcon(bmp)) {
                NormalizeExcessTransparentMargin(bmp);
                return FinalizeAndCache(cacheKey, std::move(bmp), desiredSizePx, true);
            }
        }
    }

    // 3.5 对桌面/开始菜单 .lnk（含 Edge/Chrome PWA .lnk）优先直提其 IconLocation 指向的高清 .ico 文件
    if (realExe.empty() && expanded.size() > 4 &&
        _wcsicmp(expanded.c_str() + expanded.size() - 4, L".lnk") == 0 &&
        GetFileAttributesW(expanded.c_str()) != INVALID_FILE_ATTRIBUTES) {
        winrt::com_ptr<IShellLinkW> sl;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(sl.put()))) &&
            sl) {
            auto pf = sl.try_as<IPersistFile>();
            if (pf && SUCCEEDED(pf->Load(expanded.c_str(), STGM_READ))) {
                wchar_t iBuf[MAX_PATH * 2]{};
                int iIdx = 0;
                if (SUCCEEDED(sl->GetIconLocation(iBuf, ARRAYSIZE(iBuf), &iIdx)) && iBuf[0] != L'\0') {
                    if (IconBitmap bmp = ExtractFromIconResourceRaw(
                            std::wstring(iBuf) + L"," + std::to_wstring(iIdx), desiredSizePx);
                        !bmp.Empty()) {
                        return FinalizeAndCache(cacheKey, std::move(bmp), desiredSizePx, true);
                    }
                }
            }
        }
    }

    // 4. 常规 Win32 .exe / .lnk / 文件夹：
    // 对于 .exe 直接优先走零 COM 套间依赖的 PE 资源直提 ExtractViaPrivateExe，彻底杜绝后台线程 Shell 返回白纸默认图标！
    const std::wstring& queryPath = realExe.empty() ? expanded : realExe;
    const bool isExePath = queryPath.size() >= 4 &&
                           _wcsicmp(queryPath.c_str() + queryPath.size() - 4, L".exe") == 0;
    if (isExePath) {
        if (IconBitmap bmp = ExtractViaPrivateExe(queryPath, desiredSizePx);
            !bmp.Empty() && !IconExtractor::IsSuspiciousBlankWhiteIcon(bmp)) {
            return FinalizeAndCache(cacheKey, std::move(bmp), desiredSizePx, true);
        }
    }

    IconBitmap candidate;
    if (IconBitmap bmp = ExtractViaShellItem(queryPath, desiredSizePx); !bmp.Empty()) {
        if (!IconExtractor::IsSuspiciousBlankWhiteIcon(bmp) &&
            !IconExtractor::IsDefaultStockApplicationIcon(bmp)) {
            return FinalizeAndCache(cacheKey, std::move(bmp), desiredSizePx, true);
        }
        candidate = std::move(bmp);
    }
    if (!isExePath) {
        if (IconBitmap bmp = ExtractViaPrivateExe(queryPath, desiredSizePx); !bmp.Empty()) {
            if (!IconExtractor::IsSuspiciousBlankWhiteIcon(bmp) &&
                !IconExtractor::IsDefaultStockApplicationIcon(bmp)) {
                return FinalizeAndCache(cacheKey, std::move(bmp), desiredSizePx, true);
            }
            if (candidate.Empty()) candidate = std::move(bmp);
        }
    }
    if (IconBitmap bmp = ExtractViaJumboList(queryPath, desiredSizePx); !bmp.Empty()) {
        if (!IconExtractor::IsSuspiciousBlankWhiteIcon(bmp) &&
            !IconExtractor::IsDefaultStockApplicationIcon(bmp)) {
            return FinalizeAndCache(cacheKey, std::move(bmp), desiredSizePx, true);
        }
        if (candidate.Empty()) candidate = std::move(bmp);
    }

    if (!candidate.Empty()) {
        if (!allowFallback && IconExtractor::IsDefaultStockApplicationIcon(candidate)) {
            return {};
        }
        // 对于自身原本就是黑白单色设计的极少数应用（如 ChatGPT），同样做光学尺寸统一但不写入永久磁盘缓存
        return FinalizeAndCache(L"", std::move(candidate), desiredSizePx, false);
    }

    if (!allowFallback) return {};
    LOG(L"IconExtractor: using fallback icon");
    return FinalizeAndCache(L"", FallbackAppIcon(desiredSizePx), desiredSizePx, false);
}

}  // namespace

IconBitmap IconExtractor::Extract(const std::wstring& target, int desiredSizePx) {
    return ExtractCore(target, desiredSizePx, true);
}

IconBitmap IconExtractor::FromHIcon(HICON hIcon, int targetSize) {
    return ExtractHIcon(hIcon, targetSize);
}

IconBitmap IconExtractor::ExtractStock(SHSTOCKICONID siid, int desiredSizePx) {
    wchar_t stockKey[64]{};
    swprintf_s(stockKey, L"stock://v34/%d|%d", static_cast<int>(siid), desiredSizePx);
    if (IconBitmap cached = IconCache::Load(stockKey); !cached.Empty()) return cached;

    SHSTOCKICONINFO sii{};
    sii.cbSize = sizeof(sii);
    if (SUCCEEDED(SHGetStockIconInfo(siid, SHGSI_SYSICONINDEX, &sii))) {
        winrt::com_ptr<IImageList> imageList;
        if (SUCCEEDED(SHGetImageList(SHIL_JUMBO, IID_PPV_ARGS(imageList.put()))) && imageList) {
            HICON hIcon = nullptr;
            if (SUCCEEDED(imageList->GetIcon(sii.iSysImageIndex, ILD_TRANSPARENT, &hIcon)) && hIcon) {
                IconBitmap bmp = ExtractHIcon(hIcon, desiredSizePx);
                DestroyIcon(hIcon);
                if (!bmp.Empty()) {
                    return FinalizeAndCache(stockKey, std::move(bmp), desiredSizePx, true);
                }
            }
        }
    }

    sii = {};
    sii.cbSize = sizeof(sii);
    if (SUCCEEDED(SHGetStockIconInfo(siid, SHGSI_ICON | SHGSI_LARGEICON, &sii)) && sii.hIcon) {
        IconBitmap bmp = ExtractHIcon(sii.hIcon, desiredSizePx);
        DestroyIcon(sii.hIcon);
        if (!bmp.Empty()) {
            return FinalizeAndCache(stockKey, std::move(bmp), desiredSizePx, true);
        }
    }
    return FinalizeAndCache(L"", FallbackAppIcon(desiredSizePx), desiredSizePx, false);
}

IconBitmap IconExtractor::ExtractFromIconResource(const std::wstring& iconSpec, int desiredSizePx) {
    IconBitmap bmp = ExtractFromIconResourceRaw(iconSpec, desiredSizePx);
    if (!bmp.Empty()) {
        IconExtractor::NormalizeOpticalSize(bmp, desiredSizePx);
    }
    return bmp;
}

IconBitmap IconExtractor::ExtractForWindow(HWND hwnd, const std::wstring& exePath,
                                           const std::wstring& aumid, int desiredSizePx,
                                           bool allowStockFallback) {
    bool isBrowserPwaWin = AppResolver::IsBrowserPwaAumid(aumid, exePath) || AppResolver::IsBrowserProxyExe(exePath);
    if (hwnd && IsWindow(hwnd)) {
        // 对 Edge/Chrome 独立网页应用（PWA），优先直读窗口 PKEY_AppUserModel_RelaunchIconResource
        // 直接解码 ...\Web Applications\_crx_...\Site.ico 的 256px 原生站点图标！
        winrt::com_ptr<IPropertyStore> store;
        if (SUCCEEDED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(store.put()))) && store) {
            constexpr GUID kFmtAppUserModel = {
                0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}};
            const std::wstring relaunchCmd = ReadPropString(store.get(), kFmtAppUserModel, 2);
            if (!isBrowserPwaWin && AppResolver::IsBrowserPwaCommandLine(relaunchCmd)) {
                isBrowserPwaWin = true;
            }
            if (isBrowserPwaWin) {
                const std::wstring relaunchIcon = ReadPropString(store.get(), kFmtAppUserModel, 3);
                if (!relaunchIcon.empty()) {
                    if (IconBitmap bmp = ExtractFromIconResourceRaw(relaunchIcon, desiredSizePx); !bmp.Empty()) {
                        const std::wstring cacheKey =
                            !aumid.empty() ? IconCache::MakeKey(L"shell:AppsFolder\\" + aumid, desiredSizePx) : L"";
                        return FinalizeAndCache(cacheKey, std::move(bmp), desiredSizePx, !cacheKey.empty());
                    }
                }
            }
        }
    }
    if (!aumid.empty()) {
        if (IconBitmap bmp = ExtractCore(L"shell:AppsFolder\\" + aumid, desiredSizePx, false);
            !bmp.Empty() && (allowStockFallback || !IsDefaultStockApplicationIcon(bmp))) {
            return bmp;
        }
    }
    auto tryClassHIcon = [&]() -> IconBitmap {
        if (!hwnd || !IsWindow(hwnd)) return {};
        // 严禁跨进程调用 SendMessageTimeoutW(WM_GETICON)（当微信 Qt6 / 网易云 CEF 切换后台或忙时会重入其 UI 线程锁）！
        // 仅读取 win32k 内核窗口类图标句柄，零跨进程消息、零死锁风险。
        HICON hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICON));
        if (!hIcon) hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICONSM));
        if (hIcon) {
            if (IconBitmap bmp = ExtractHIcon(hIcon, desiredSizePx); !bmp.Empty()) {
                IconExtractor::NormalizeOpticalSize(bmp, desiredSizePx);
                if (allowStockFallback || !IsDefaultStockApplicationIcon(bmp)) {
                    return bmp;
                }
            }
        }
        return {};
    };
    if (isBrowserPwaWin) {
        if (IconBitmap bmp = tryClassHIcon(); !bmp.Empty()) return bmp;
    }
    if (!exePath.empty() && !AppResolver::IsBrowserProxyExe(exePath)) {
        if (IconBitmap bmp = ExtractCore(exePath, desiredSizePx, false);
            !bmp.Empty() && !IsSuspiciousBlankWhiteIcon(bmp) &&
            (allowStockFallback || !IsDefaultStockApplicationIcon(bmp))) {
            return bmp;
        }
        // 兼容英雄联盟大厅 (LeagueClientUx.exe 自身可能无高清内嵌图标)：自动回退提取同目录 LeagueClient.exe 图标
        if (game_logic::IsLolClientExecutable(exePath)) {
            for (const auto& sib : game_logic::BuildSiblingLolClientIconCandidates(exePath)) {
                if (GetFileAttributesW(sib.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
                if (IconBitmap bmp = ExtractCore(sib, desiredSizePx, false);
                    !bmp.Empty() && !IsSuspiciousBlankWhiteIcon(bmp) &&
                    (allowStockFallback || !IsDefaultStockApplicationIcon(bmp))) {
                    return bmp;
                }
            }
        }
    }
    if (!isBrowserPwaWin) {
        if (IconBitmap bmp = tryClassHIcon(); !bmp.Empty()) return bmp;
    }
    if (!allowStockFallback) {
        return {};
    }
    return FinalizeAndCache(L"", FallbackAppIcon(desiredSizePx), desiredSizePx, false);
}

IconBitmap IconExtractor::ExtractFileImage(const std::wstring& imagePath, int desiredSizePx) {
    if (imagePath.empty()) return {};
    const std::wstring expanded = Str::ExpandEnv(imagePath);
    const std::wstring cacheKey = IconCache::MakeKey(L"custom://" + expanded, desiredSizePx);

    // Item 9 修复：若用户历史配置的原始外部图片已被移动/清理，优先尝试从本地 IconCache 抢救，绝不直接回落默认图标
    if (GetFileAttributesW(expanded.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return IconCache::Load(cacheKey);
    }

    if (IconBitmap cached = IconCache::Load(cacheKey); !cached.Empty()) return cached;

    IconBitmap bmp = DecodeImageFileWic(expanded);
    if (bmp.Empty()) bmp = ExtractViaPrivateExe(expanded, desiredSizePx);
    if (bmp.Empty()) bmp = ExtractViaShellItem(expanded, desiredSizePx);
    if (!bmp.Empty()) {
        return FinalizeAndCache(cacheKey, std::move(bmp), desiredSizePx, true);
    }
    return bmp;
}

std::wstring IconExtractor::PersistCustomIconCopy(const std::wstring& srcPath) {
    if (srcPath.empty()) return {};
    const std::wstring expanded = Str::ExpandEnv(srcPath);
    if (GetFileAttributesW(expanded.c_str()) == INVALID_FILE_ATTRIBUTES) return srcPath;

    const std::wstring managedDir = Str::RoamingDataDir() + L"\\custom_icons";
    const std::wstring managedLow = Str::ToLower(managedDir);
    const std::wstring srcLow = Str::ToLower(expanded);
    if (srcLow.rfind(managedLow, 0) == 0) {
        return expanded;
    }

    // 读取字节并计算稳定 64-bit FNV-1a 内容哈希（去重存储 + 校验非空可读）
    std::ifstream ifs(std::filesystem::path(expanded), std::ios::binary);
    if (!ifs.is_open()) return expanded;
    std::string bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    ifs.close();
    if (bytes.empty() || bytes.size() > 32 * 1024 * 1024) return expanded;

    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : bytes) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    std::wstring ext = std::filesystem::path(expanded).extension().wstring();
    if (ext.empty() || ext.size() > 10) ext = L".png";
    wchar_t hexBuf[32]{};
    swprintf_s(hexBuf, L"ico_%016llx", static_cast<unsigned long long>(h));

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(managedDir), ec);
    const std::wstring dstPath = managedDir + L"\\" + hexBuf + ext;
    if (GetFileAttributesW(dstPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return dstPath;
    }
    const std::wstring tmpPath = dstPath + L".tmp";
    {
        std::ofstream ofs(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return expanded;
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!ofs.good()) {
            ofs.close();
            DeleteFileW(tmpPath.c_str());
            return expanded;
        }
    }
    if (!MoveFileExW(tmpPath.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        return expanded;
    }
    return dstPath;
}
