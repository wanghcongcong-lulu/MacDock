#include "pch.h"
#include "ui/QueryIme.h"
#include <utility>
#include "shell/ClipboardIO.h"

#include <unordered_set>

#include "core/Log.h"
#include "core/MathUtil.h"
#include "core/PerfState.h"
#include "core/StringUtil.h"
#include "render/CompositionHost.h"
#include "render/FontManager.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "shell/Launcher.h"
#include "shell/TrayWakeLogic.h"
#include "ui/ContextMenuWindow.h"
#include "ui/DesktopBoxesWindow.h"
#include "ui/DesktopFileOps.h"
#include "ui/DesktopZOrder.h"
#include "ui/LaunchpadLogic.h"
#include "ui/MacAppIcons.h"
#include "ui/DesktopLabelContrast.h"
#include "ui/WallpaperContrastHelper.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

std::unordered_map<HWND, bool> g_renameHadForeground;

constexpr wchar_t kDesktopBoxClass[] = L"MacDockDesktopOrganizerBox";
constexpr auto& kBoxMarkerFile = basket::kMarker;
constexpr wchar_t kDissolveClass[] = L"MacDockBoxDissolveCompletion";
constexpr UINT_PTR kTimerDissolve = 403;
constexpr int kCancelledItemPress = -2; // Consume the pending mouse-up without retargeting.

// Do not retire a window while a nested OLE/menu pump is still using its BoxInstance.
struct BoxDispatch {
    unsigned& depth;
    explicit BoxDispatch(unsigned& value) : depth(value) { ++depth; }
    ~BoxDispatch() { --depth; }
};

// Large imports use a native file worker. Keep the exclusion token valid across
// window rebuilds without giving either worker access to the UI owner.
struct BoxFileOp {
    std::weak_ptr<std::atomic_uint> count;
    explicit BoxFileOp(const std::shared_ptr<std::atomic_uint>& value) : count(value) { if (value) ++*value; }
    ~BoxFileOp() { if (auto live = count.lock()) --*live; }
    bool Stopping() const { return count.expired(); }
};
constexpr float kShadowPadDip = 12.0f;
constexpr float kHeaderHeightDip = 40.0f;
constexpr float kCellHeightDip = 88.0f;
constexpr UINT_PTR kTimerBoxSync = 401;
constexpr UINT_PTR kTimerBoxCaret = 402;
constexpr UINT kMsgBoxRenameFailed = WM_APP + 191;
constexpr UINT kMsgBoxDropCompleted = WM_APP + 192;
constexpr UINT kMsgBoxReturnCompleted = WM_APP + 193;

constexpr int kCmdItemOpen = 1;
constexpr int kCmdItemReveal = 2;
constexpr int kCmdItemMoveDesktop = 3;
constexpr int kCmdItemTrash = 4;

constexpr int kCmdBoxOpenFolder = 10;
constexpr int kCmdBoxAddFiles = 11;
constexpr int kCmdBoxAutoOrganize = 12;
constexpr int kCmdBoxNewBox = 13;
constexpr int kCmdBoxToggleCollapse = 14;
constexpr int kCmdBoxRename = 15;
constexpr int kCmdBoxAccentBlue = 20;
constexpr int kCmdBoxAccentAmber = 21;
constexpr int kCmdBoxAccentEmerald = 22;
constexpr int kCmdBoxAccentPurple = 23;
constexpr int kCmdBoxAccentGraphite = 24;
constexpr int kCmdBoxDissolve = 30;
constexpr int kCmdBoxSettings = 31;
constexpr int kCmdBoxDissolveAll = 32;
constexpr int kCmdBoxSortSmart = 40;
constexpr int kCmdBoxSortName = 41;
constexpr int kCmdBoxSortTime = 42;
constexpr int kCmdBoxSortType = 43;

D2D1_COLOR_F AccentColorForName(const std::wstring& accent, float alpha = 0.95f) {
    if (accent == L"amber") return D2D1::ColorF(1.0f, 0.64f, 0.16f, alpha);
    if (accent == L"emerald") return D2D1::ColorF(0.20f, 0.80f, 0.50f, alpha);
    if (accent == L"purple") return D2D1::ColorF(0.68f, 0.44f, 0.98f, alpha);
    if (accent == L"graphite") return D2D1::ColorF(0.62f, 0.66f, 0.74f, alpha);
    return D2D1::ColorF(0.18f, 0.58f, 1.0f, alpha);  // default macOS Sequoia Blue
}

LPCWSTR CursorForResizeEdge(desktop_box_logic::BoxResizeEdge edge) {
    using desktop_box_logic::BoxResizeEdge;
    switch (edge) {
        case BoxResizeEdge::TopLeft:
        case BoxResizeEdge::BottomRight:
            return IDC_SIZENWSE;
        case BoxResizeEdge::TopRight:
        case BoxResizeEdge::BottomLeft:
            return IDC_SIZENESW;
        case BoxResizeEdge::Left:
        case BoxResizeEdge::Right:
            return IDC_SIZEWE;
        case BoxResizeEdge::Top:
        case BoxResizeEdge::Bottom:
            return IDC_SIZENS;
        default:
            return IDC_ARROW;
    }
}

uint64_t FileTimeKey(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

template <typename OnItem>
std::optional<uint64_t> ScanBoxDirectory(const std::wstring& folderPath, const OnItem& onItem) {
    if (folderPath.empty()) return std::nullopt;
    const auto pattern = desktop_file_ops::ToExtendedWin32Path(desktop_file_ops::JoinPathSafe(folderPath, L"*"));
    WIN32_FIND_DATAW fd{};
    const basket::detail::Find scan{FindFirstFileW(pattern.c_str(), &fd)};
    uint64_t hash = 14695981039346656037ull;
    if (scan.value == INVALID_HANDLE_VALUE) {
        // No matches is a complete, empty listing; other errors must be retried.
        return GetLastError() == ERROR_FILE_NOT_FOUND ? std::optional{hash} : std::nullopt;
    }
    auto mix = [&](uint64_t v) {
        hash ^= v;
        hash *= 1099511628211ull;
    };
    do {
        if (desktop_file_ops::ShouldSkipBoxEntryName(fd.cFileName, fd.dwFileAttributes, kBoxMarkerFile)) continue;
        const std::wstring_view name(fd.cFileName);
        const uint64_t written = FileTimeKey(fd.ftLastWriteTime);
        for (const wchar_t ch : name) mix(static_cast<uint64_t>(ch));
        mix(written);
        mix(fd.dwFileAttributes);
        onItem(name, written, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    } while (FindNextFileW(scan.value, &fd));
    if (GetLastError() != ERROR_NO_MORE_FILES) return std::nullopt;
    return hash;
}

using desktop_file_ops::IsSameOrSubPath;
using desktop_file_ops::MovePathSafe;
using desktop_file_ops::NormalizePathForCompare;
using desktop_file_ops::PathExistsAny;

// Explicit isolated test mode: require both an isolated instance and prepared fixture
// directories. Missing/redirected fixture paths must never fall back to the real desktop.
std::wstring TestBoxDirectory(const wchar_t* leaf) {
    namespace fs = std::filesystem;
    const auto base = Str::EnvVar(L"MACDOCK_DATA_DIR");
    if (base.empty() || Str::EnvVar(L"MACDOCK_INSTANCE_TAG").empty()) return {};
    const fs::path path = fs::path(base) / leaf;
    if (!path.is_absolute() || path.lexically_normal() != path) return {};
    for (auto dir = path; dir != dir.root_path(); dir = dir.parent_path()) {
        if (!basket::detail::Directory(dir.wstring())) return {};
    }
    return path.wstring();
}

std::wstring NewBoxId() {
    GUID id{};
    wchar_t text[40]{};
    if (SUCCEEDED(CoCreateGuid(&id)) && StringFromGUID2(id, text, ARRAYSIZE(text))) {
        return std::wstring(L"box_") + text;
    }
    return L"box_" + std::to_wstring(GetTickCount64()) + L"_" + std::to_wstring(GetCurrentProcessId());
}

void DrawMacFolderBadge(ID2D1DeviceContext* ctx, float x, float y, float sz, const D2D1_COLOR_F& col) {
    winrt::com_ptr<ID2D1SolidColorBrush> backB, frontB, tabB;
    D2D1_COLOR_F backCol = col;
    backCol.r *= 0.80f;
    backCol.g *= 0.80f;
    backCol.b *= 0.84f;
    ctx->CreateSolidColorBrush(backCol, backB.put());
    ctx->CreateSolidColorBrush(col, frontB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.28f), tabB.put());

    ctx->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x, y + sz * 0.10f, x + sz * 0.46f, y + sz * 0.44f), sz * 0.12f, sz * 0.12f),
        backB.get());
    ctx->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x, y + sz * 0.22f, x + sz, y + sz * 0.90f), sz * 0.18f, sz * 0.18f),
        backB.get());
    ctx->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x, y + sz * 0.32f, x + sz, y + sz * 0.92f), sz * 0.18f, sz * 0.18f),
        frontB.get());
    ctx->DrawLine(D2D1::Point2F(x + sz * 0.12f, y + sz * 0.36f),
                  D2D1::Point2F(x + sz * 0.88f, y + sz * 0.36f), tabB.get(), std::max(1.0f, sz * 0.06f));
}

// 绘制收起态 1:1 macOS Sequoia / iOS 26 液态玻璃文件夹小图标（含内部 2×2 微缩文件预览 + 顶部棱镜折光 + 悬浮阴影）
void DrawCollapsedMacIosFolderIcon(ID2D1DeviceContext* ctx, float cx, float topY, float iconW, float iconH,
                                   const D2D1_COLOR_F& accentCol, bool hovered, bool dropHighlight,
                                   float s) {
    const float lift = hovered ? -2.0f * s : 0.0f;
    const float x = cx - iconW * 0.5f;
    const float y = topY + lift;

    // 1. 柔和多层悬浮阴影（无矩形外框）
    for (int sh = 0; sh < 3; ++sh) {
        const float exp = (1.5f + sh * 2.2f) * s;
        const float shA = 0.14f - sh * 0.038f;
        winrt::com_ptr<ID2D1SolidColorBrush> shB;
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.02f, 0.04f, 0.10f, shA), shB.put());
        if (shB) {
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(x - exp * 0.4f, y + iconH * 0.20f + exp * 0.7f,
                                              x + iconW + exp * 0.4f, y + iconH + exp),
                                  iconW * 0.24f, iconW * 0.24f),
                shB.get());
        }
    }

    // 2. macOS 经典圆润文件夹后背页耳（Back Tab）
    {
        const D2D1_COLOR_F backTop = D2D1::ColorF(accentCol.r * 0.78f, accentCol.g * 0.80f,
                                                  std::min(1.0f, accentCol.b * 0.90f), 0.96f);
        const D2D1_COLOR_F backBot = D2D1::ColorF(accentCol.r * 0.62f, accentCol.g * 0.64f,
                                                  accentCol.b * 0.76f, 0.98f);
        const D2D1_GRADIENT_STOP stops[2] = {{0.0f, backTop}, {1.0f, backBot}};
        winrt::com_ptr<ID2D1GradientStopCollection> col;
        winrt::com_ptr<ID2D1LinearGradientBrush> backGrad;
        if (SUCCEEDED(ctx->CreateGradientStopCollection(stops, 2, col.put())) &&
            SUCCEEDED(ctx->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(x, y), D2D1::Point2F(x, y + iconH)),
                col.get(), backGrad.put()))) {
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(x + iconW * 0.02f, y + iconH * 0.04f, x + iconW * 0.46f,
                                              y + iconH * 0.44f),
                                  iconW * 0.13f, iconW * 0.13f),
                backGrad.get());
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(x, y + iconH * 0.15f, x + iconW, y + iconH * 0.96f),
                                  iconW * 0.22f, iconW * 0.22f),
                backGrad.get());
        }
    }

    // 3. 内部洁白微透纸张衬页（增强真实 macOS 文件夹立体层次）
    {
        winrt::com_ptr<ID2D1SolidColorBrush> paperB;
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.86f), paperB.put());
        if (paperB) {
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(x + iconW * 0.09f, y + iconH * 0.19f, x + iconW * 0.91f,
                                              y + iconH * 0.56f),
                                  iconW * 0.10f, iconW * 0.10f),
                paperB.get());
        }
    }

    // 4. iOS 26 液态玻璃感前袋盖（Front Liquid Glass Pocket）
    const D2D1_RECT_F frontRc = D2D1::RectF(x, y + iconH * 0.27f, x + iconW, y + iconH);
    const float frontRad = iconW * 0.22f;
    {
        const D2D1_COLOR_F fTop = D2D1::ColorF(std::min(1.0f, accentCol.r * 1.16f + 0.14f),
                                               std::min(1.0f, accentCol.g * 1.14f + 0.14f),
                                               std::min(1.0f, accentCol.b * 1.08f + 0.10f), 0.95f);
        const D2D1_COLOR_F fBot = D2D1::ColorF(accentCol.r * 0.88f, accentCol.g * 0.90f,
                                               std::min(1.0f, accentCol.b * 0.98f), 0.98f);
        const D2D1_GRADIENT_STOP fStops[2] = {{0.0f, fTop}, {1.0f, fBot}};
        winrt::com_ptr<ID2D1GradientStopCollection> fCol;
        winrt::com_ptr<ID2D1LinearGradientBrush> fGrad;
        if (SUCCEEDED(ctx->CreateGradientStopCollection(fStops, 2, fCol.put())) &&
            SUCCEEDED(ctx->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(frontRc.left, frontRc.top),
                                                    D2D1::Point2F(frontRc.left, frontRc.bottom)),
                fCol.get(), fGrad.put()))) {
            ctx->FillRoundedRectangle(D2D1::RoundedRect(frontRc, frontRad, frontRad), fGrad.get());
        }
    }

    // 5. 液态玻璃高光唇边与拖放激活光环
    LiquidGlass::DrawGlassShell(ctx, frontRc, frontRad, false, s, dropHighlight || hovered);
}

// UX-05：标准 OLE IDropSource + Shell32 IDataObject（完整支持拖进微信/浏览器/资源管理器/另一收纳盒）
class BoxOleDropSource final : public IDropSource {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropSource) {
            *ppv = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return static_cast<ULONG>(r);
    }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL fEscapePressed, DWORD grfKeyState) override {
        if (fEscapePressed) return DRAGDROP_S_CANCEL;
        if (grfKeyState & MK_LBUTTON) return S_OK;
        if (!(grfKeyState & MK_CONTROL) && GetCursorPos(&m_releasePoint))
            m_desktop = DesktopUnder(m_releasePoint);
        return DRAGDROP_S_DROP;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }

    bool StillOnDesktop() const {
        return m_desktop && DesktopUnder(m_releasePoint) == m_desktop;
    }

private:
    // A plain SysListView32 also exists in ordinary applications. Require a real
    // desktop root at button release AND after the target's nested Drop callback.
    static HWND DesktopUnder(POINT pt) {
        HWND hit = WindowFromPoint(pt);
        HWND root = hit ? GetAncestor(hit, GA_ROOT) : nullptr;
        if (!desktop_zorder::IsDesktopLayerWindow(hit) || !desktop_zorder::IsDesktopLayerWindow(root))
            return nullptr;
        wchar_t cls[64]{};
        if (!GetClassNameW(root, cls, ARRAYSIZE(cls)) || !wcscmp(cls, L"SysListView32")) return nullptr;
        return root;
    }
    HWND m_desktop = nullptr;
    POINT m_releasePoint{};
    LONG m_ref = 1;
};

winrt::com_ptr<IDataObject> CreateShellDataObjectForPath(HWND ownerHwnd, const std::wstring& fullPath) {
    winrt::com_ptr<IDataObject> out;
    PIDLIST_ABSOLUTE absPidl = nullptr;
    if (FAILED(SHParseDisplayName(fullPath.c_str(), nullptr, &absPidl, 0, nullptr)) || !absPidl) {
        return out;
    }
    winrt::com_ptr<IShellFolder> parentFolder;
    PCUITEMID_CHILD childPidl = nullptr;
    if (SUCCEEDED(SHBindToParent(absPidl, IID_PPV_ARGS(parentFolder.put()), &childPidl)) && parentFolder &&
        childPidl) {
        parentFolder->GetUIObjectOf(ownerHwnd, 1, &childPidl, IID_IDataObject, nullptr,
                                    reinterpret_cast<void**>(out.put()));
    }
    CoTaskMemFree(absPidl);
    return out;
}

}  // namespace

void DesktopBoxesWindow::EnsureAboveDesktopLayer() {
    BoxDispatch dispatch(m_dispatchDepth);
    if (!m_enabled) return;
    for (auto& b : m_boxes) {
        if (b && b->hwnd && !b->renaming) {
            desktop_zorder::EnsureWindowAnchoredAboveDesktop(b->hwnd);
        }
    }
}

void DesktopBoxesWindow::ReleaseSurfaces() {
    BoxDispatch dispatch(m_dispatchDepth);
    for (auto& b : m_boxes) {
        if (b) b->glass.ReleaseSurfaces();
    }
}

DesktopBoxesWindow::~DesktopBoxesWindow() {
    ShutdownDissolve();
    DestroyAllBoxes();
}

std::wstring DesktopBoxesWindow::DesktopRootDir() {
    if (Str::EnvVar(L"MACDOCK_TEST_BOXES") == L"1") return TestBoxDirectory(L"boxes_desktop");
    PWSTR raw = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &raw);
    const std::wstring known = SUCCEEDED(hr) && raw ? raw : L"";
    if (raw) CoTaskMemFree(raw);
    if (!known.empty()) return known;
    wchar_t buf[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, buf)) && *buf) return buf;
    // LOCAL-096: the default profile path is not a fallback for a redirected
    // desktop. A refused/unavailable destination must retain the source.
    return {};
}

std::wstring DesktopBoxesWindow::BoxesStorageRootDir() {
    if (Str::EnvVar(L"MACDOCK_TEST_BOXES") == L"1") return TestBoxDirectory(L"boxes_storage");
    if (const std::wstring overrideDir = Str::EnvVar(L"MACDOCK_DATA_DIR"); !overrideDir.empty()) {
        return overrideDir + L"\\boxes_storage";
    }
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &raw)) && raw) {
        std::wstring res = std::wstring(raw) + L"\\MacDock 桌面收纳";
        CoTaskMemFree(raw);
        return res;
    }
    return Str::ExpandEnv(L"%USERPROFILE%\\MacDock 桌面收纳");
}

DesktopBoxesWindow::BoxInstance* DesktopBoxesWindow::FindBoxById(const std::wstring& boxId) {
    if (boxId.empty()) return nullptr;
    BoxInstance* live = nullptr;
    for (auto& b : m_boxes) {
        if (!b || b->cfg.id != boxId) continue;
        if (live) return nullptr; // Never guess between ambiguous targets.
        live = b.get();
    }
    return live;
}

std::wstring DesktopBoxesWindow::AllocateUniqueBoxFolderName(const std::wstring& rawTitle,
                                                             const std::wstring& excludeBoxId) const {
    const std::wstring baseName = desktop_box_logic::SanitizeBoxFolderName(rawTitle);
    const std::wstring storageRoot = BoxesStorageRootDir();
    if (storageRoot.empty()) return {};

    auto isConflict = [&](const std::wstring& candName) -> bool {
        const std::wstring fullCand = desktop_file_ops::JoinPathSafe(storageRoot, candName);
        const std::wstring candPath = NormalizePathForCompare(fullCand);
        for (const auto& b : m_boxes) {
            if (!b || b->cfg.id == excludeBoxId) continue;
            if (m_dissolve.Contains(b->cfg.id) && !_wcsicmp(b->cfg.title.c_str(), candName.c_str())) return true;
            if (NormalizePathForCompare(b->folderPath) == candPath) return true;
        }
        if (PathExistsAny(fullCand)) {
            // A new or renamed box must never merge with an unrelated existing directory.
            if (excludeBoxId.empty()) return true;
            for (const auto& b : m_boxes) {
                if (b && b->cfg.id == excludeBoxId) return NormalizePathForCompare(b->folderPath) != candPath;
            }
            std::wstring owner;
            // When loading an existing config, preserve the original title even if temporarily
            // unreadable. Resolution will fail closed rather than silently point at a new directory.
            if (!basket::ReadMarker(fullCand, owner)) return false;
            return !owner.empty() && owner != excludeBoxId;
        }
        return false;
    };

    if (!isConflict(baseName)) return baseName;
    for (int idx = 2; idx < 1000; ++idx) {
        const std::wstring cand = baseName + L" (" + std::to_wstring(idx) + L")";
        if (!isConflict(cand)) return cand;
    }
    return baseName + L"_" + std::to_wstring(GetTickCount64() & 0xFFFFu);
}

std::wstring DesktopBoxesWindow::ResolveAndMigrateBoxStorageFolder(const std::wstring& title, const std::wstring& id) {
    if (title.empty() || id.empty()) return {};
    const std::wstring cleanName = desktop_box_logic::SanitizeBoxFolderName(title);
    const std::wstring storageRoot = BoxesStorageRootDir();
    if (storageRoot.empty()) return {};
    SHCreateDirectoryExW(nullptr, storageRoot.c_str(), nullptr);
    if (!basket::detail::Directory(storageRoot)) return {};

    const std::wstring targetDir = storageRoot + L"\\" + cleanName;
    SHCreateDirectoryExW(nullptr, targetDir.c_str(), nullptr);
    if (!basket::EnsureMarker(targetDir, id)) return {};

    // BUG-P0-10 安全红线：严禁劫持或隐藏用户桌面已有原生同名文件夹！
    // 仅当桌面同名目录内显式存在 MacDock 专属标记文件 (.macdock_box) 时，才视为旧版收纳框执行安全迁移。
    const std::wstring deskRoot = DesktopRootDir();
    if (deskRoot.empty()) return targetDir;
    std::wstring legacyOwner;
    const std::wstring legacyDeskDir = deskRoot + L"\\" + cleanName;
    const DWORD legacyAttr = GetFileAttributesW(legacyDeskDir.c_str());
    if (legacyAttr != INVALID_FILE_ATTRIBUTES && (legacyAttr & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
        _wcsicmp(legacyDeskDir.c_str(), targetDir.c_str()) != 0 &&
        basket::ReadMarker(legacyDeskDir, legacyOwner) && (legacyOwner.empty() || legacyOwner == id)) {
        bool allMoved = true;
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW((legacyDeskDir + L"\\*").c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                if (_wcsicmp(fd.cFileName, kBoxMarkerFile) == 0) continue;
                const std::wstring srcFile = legacyDeskDir + L"\\" + fd.cFileName;
                const std::wstring dstFile =
                    desktop_box_logic::ResolveUniqueDestPath(targetDir, fd.cFileName, PathExistsAny);
                if (!MovePathSafe(srcFile, dstFile)) {
                    allMoved = false;
                }
            } while (FindNextFileW(hFind, &fd));
            if (GetLastError() != ERROR_NO_MORE_FILES) allMoved = false;
            FindClose(hFind);
        } else {
            allMoved = GetLastError() == ERROR_FILE_NOT_FOUND;
        }
        if (allMoved) {
            if (!basket::RemoveMarker(legacyDeskDir, id)) return targetDir;
            if (RemoveDirectoryW(legacyDeskDir.c_str())) {
                SHChangeNotify(SHCNE_RMDIR, SHCNF_PATHW, legacyDeskDir.c_str(), nullptr);
                SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, deskRoot.c_str(), nullptr);
            } else {
                basket::EnsureMarker(legacyDeskDir, id, basket::MarkerMode::RestoreVerified);
            }
        }
    }
    return targetDir;
}

std::vector<DesktopBoxConfig> DesktopBoxesWindow::DefaultBoxes(float monWidthDip) {
    constexpr float kStdW = 280.0f;
    const float rightX = std::max(320.0f, monWidthDip - kStdW - 20.0f);

    DesktopBoxConfig workBox;
    workBox.id = L"box_work";
    workBox.title = L"工作收纳框";
    workBox.x = rightX;
    workBox.y = 56.0f;
    workBox.width = kStdW;
    workBox.height = 244.0f;
    workBox.accent = L"blue";

    DesktopBoxConfig docBox;
    docBox.id = L"box_docs";
    docBox.title = L"常用文档";
    docBox.x = rightX;
    docBox.y = 316.0f;
    docBox.width = kStdW;
    docBox.height = 228.0f;
    docBox.accent = L"amber";

    return {workBox, docBox};
}

void DesktopBoxesWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                    ContextMenuWindow& contextMenu, Callbacks callbacks) {
    m_hInst = hInst;
    m_host = &host;
    m_gfx = &gfx;
    m_contextMenu = &contextMenu;
    m_callbacks = std::move(callbacks);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &DesktopBoxesWindow::WndProc;
    wc.lpszClassName = kDesktopBoxClass;
    RegisterClassExW(&wc);
}

void DesktopBoxesWindow::DetachBox(BoxInstance& box) {
    const HWND hwnd = box.hwnd;
    if (box.dropTarget) box.dropTarget->Detach();
    box.owner = nullptr;
    if (hwnd) {
        g_renameHadForeground.erase(hwnd);
        KillTimer(hwnd, kTimerBoxSync);
        KillTimer(hwnd, kTimerBoxCaret);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    }
}

void DesktopBoxesWindow::DestroyBox(BoxInstance& box) {
    if (box.owner) DetachBox(box);
    const HWND hwnd = std::exchange(box.hwnd, nullptr);
    if (box.dropTarget) {
        if (hwnd) RevokeDragDrop(hwnd);
        box.dropTarget->Release();
        box.dropTarget = nullptr;
    }
    if (hwnd) DestroyWindow(hwnd);
}

void DesktopBoxesWindow::DestroyAllBoxes() {
    auto retired = std::exchange(m_boxes, {});
    for (auto& box : retired) if (box) DestroyBox(*box);
}

void DesktopBoxesWindow::SyncDockGlassStyle(const DockConfig& config, const Theme& sysTheme) {
    m_sysThemeDark = sysTheme.dark;
    // 与桌面文件夹映射/剪贴板小组件采用完全一致的 macOS 毛玻璃参数与底色保底，统一桌面组件视觉
    m_resolvedTheme = sysTheme.ResolveDockStyle(config.dockTheme, config.dockTintStyle,
                                                std::max(config.glassOpacity, 0.22f));
    m_glassEnabled = config.dockGlassEnabled;
    // 严格保留系统透明/节能状态：Win11 节能模式下必须关闭 HostBackdrop 避免变纯黑，同时保持半透明玻璃着底
    m_resolvedTheme.transparency = m_glassEnabled && sysTheme.transparency;
    m_auroraStyle = (config.dockTheme == L"aurora_neon");
    m_pureLiquidStyle = (config.dockTheme == L"lume_liquid");
    m_cornerRadiusDip = 24.0f;
    if (m_pureLiquidStyle && m_glassEnabled) {
        m_blurSigmaDip = 9.5f;
        RgbaColor activeTint = m_resolvedTheme.tint;
        if (!m_resolvedTheme.transparency) {
            activeTint.a = static_cast<uint8_t>(std::clamp<int>(activeTint.a, 44, 128));
        }
        m_resolvedTheme.tint = activeTint;
        m_tintAlpha = m_resolvedTheme.transparency
                          ? std::clamp(config.glassOpacity * 0.16f, 0.038f, 0.14f)
                          : 0.20f;
        return;
    }
    m_blurSigmaDip = m_glassEnabled ? 26.0f : 0.0f;
    RgbaColor activeTint = m_glassEnabled ? m_resolvedTheme.tint : m_resolvedTheme.solidTint;
    if (m_glassEnabled && !m_resolvedTheme.transparency) {
        activeTint.a = static_cast<uint8_t>(std::clamp<int>(activeTint.a, 62, 184));
    }
    m_resolvedTheme.tint = activeTint;
    m_tintAlpha = std::clamp(static_cast<float>(activeTint.a) / 255.0f,
                             m_resolvedTheme.transparency ? 0.16f : 0.24f, 0.72f);
}

namespace {

HMONITOR ResolveMonitorByDeviceIdOrPointForBox(const std::wstring& monitorId, int probeX, int probeY,
                                               HMONITOR fallbackMon) {
    if (!monitorId.empty()) {
        struct FindCtx {
            std::wstring targetId;
            HMONITOR found = nullptr;
        } ctx{monitorId, nullptr};
        EnumDisplayMonitors(
            nullptr, nullptr,
            [](HMONITOR hMon, HDC, LPRECT, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<FindCtx*>(lp);
                MONITORINFOEXW mi{};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(hMon, &mi) && _wcsicmp(mi.szDevice, c->targetId.c_str()) == 0) {
                    c->found = hMon;
                    return FALSE;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx));
        if (ctx.found) return ctx.found;
    }
    if (HMONITOR byPt = MonitorFromPoint(POINT{probeX, probeY}, MONITOR_DEFAULTTONULL)) {
        return byPt;
    }
    return fallbackMon ? fallbackMon : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
}

std::wstring QueryMonitorDeviceIdForBox(HMONITOR mon) {
    if (!mon) return L"";
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    return GetMonitorInfoW(mon, &mi) ? std::wstring(mi.szDevice) : L"";
}

float QueryMonitorDpiScaleForBox(HMONITOR mon, float fallbackScale) {
    if (!mon) return std::max(1.0f, fallbackScale);
    UINT dx = 96, dy = 96;
    if (SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
        return static_cast<float>(dx) / 96.0f;
    }
    return std::max(1.0f, fallbackScale);
}

}  // namespace

bool DesktopBoxesWindow::RefreshBoxAdaptiveContrast(BoxInstance& box, bool allowRedraw) {
    if (!box.hwnd || !IsWindow(box.hwnd)) return false;

    // GlassSurfaceWindow uses the tint override even when blur is off.
    const bool nextDark = wallpaper_contrast::ShouldUseLightTextOnDesktopCard(
        box.hwnd, box.instMonitor ? box.instMonitor : m_monitor, m_resolvedTheme.tint, m_tintAlpha,
        box.sampledLightText, m_resolvedTheme.dark, box.glass.ShadowPadPx());
    if (nextDark == box.effectiveDark) return false;

    box.effectiveDark = nextDark;
    Theme boxTheme = m_resolvedTheme;
    boxTheme.dark = box.effectiveDark;
    box.glass.ApplyTheme(boxTheme, m_tintAlpha);
    if (allowRedraw) {
        RedrawBox(box);
    }
    return true;
}

void DesktopBoxesWindow::Configure(bool enabled, DockConfig& config, HMONITOR monitor, float dpiScale,
                                   const Theme& sysTheme) {
    if (m_stopping) return;
    // A Shell provider or a modal callback may pump display/settings messages.
    // Do not destroy a box still in use. The host supplies live values later.
    if (m_dispatchDepth) {
        m_configurationPending = true;
        return;
    }
    m_configurationPending = false;
    BoxDispatch dispatch(m_dispatchDepth);
    if (enabled && Str::EnvVar(L"MACDOCK_TEST_BOXES") == L"1" &&
        (BoxesStorageRootDir().empty() || DesktopRootDir().empty())) enabled = false;
    m_enabled = enabled;
    m_useAppleFont = config.useAppleFont;
    m_useCounts = config.launchpadUseCounts;
    m_monitor = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    m_dpiScale = std::max(1.0f, dpiScale);

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(m_monitor, &mi);
    m_monLeftPx = mi.rcMonitor.left;
    m_monTopPx = mi.rcMonitor.top;
    m_monWidthDip = std::max(640.0f, static_cast<float>(mi.rcMonitor.right - mi.rcMonitor.left) / m_dpiScale);
    m_monHeightDip = std::max(480.0f, static_cast<float>(mi.rcMonitor.bottom - mi.rcMonitor.top) / m_dpiScale);

    SyncDockGlassStyle(config, sysTheme);

    struct Binding {
        std::wstring id, title;
        StorageIdentity identity;
        bool ownerVerified;
    };
    std::vector<Binding> previous;
    if (enabled) {
        for (const auto& box : m_boxes) {
            if (box && box->storageIdentity) {
                previous.push_back({box->cfg.id, box->cfg.title, *box->storageIdentity, box->storageOwnerVerified});
            }
        }
    }
    DestroyAllBoxes();
    if (!m_enabled) return;

    bool changed = config.desktopBoxes.empty();
    if (changed) config.desktopBoxes = DefaultBoxes(m_monWidthDip);
    for (auto& bc : config.desktopBoxes) {
        if (bc.title.empty()) bc.title = L"工作收纳框";
        bc.width = std::clamp(bc.width, 196.0f, 1120.0f);
        bc.height = std::clamp(bc.height, 132.0f, 920.0f);
        const auto previousCount = m_boxes.size();
        const auto sameBox = [&](const Binding& binding) {
            return binding.id == bc.id && binding.title == bc.title;
        };
        const auto old = std::find_if(previous.begin(), previous.end(), sameBox);
        const bool sameBinding = old != previous.end() && std::none_of(std::next(old), previous.end(), sameBox);
        CreateBoxInstance(bc, sameBinding ? std::optional{old->identity} : std::nullopt,
                          sameBinding && old->ownerVerified);
        if (m_boxes.size() > previousCount && (bc.title != m_boxes.back()->cfg.title || !bc.pendingStorageRename.empty())) {
            // 保存实际使用的名称，删除同名的另一个收纳筐后仍能重新定位原来的目录。
            bc.title = m_boxes.back()->cfg.title;
            bc.pendingStorageRename.clear();
            changed = true;
        }
    }
    if (changed && m_callbacks.onBoxesChanged) m_callbacks.onBoxesChanged(config.desktopBoxes, {});
}

void DesktopBoxesWindow::RebuildBoxFonts(BoxInstance& box) {
    IDWriteFactory* dw = m_gfx ? m_gfx->DWriteFactory() : nullptr;
    if (!dw) return;
    const float effDpi = (box.instDpiScale >= 0.5f) ? box.instDpiScale : m_dpiScale;
    auto makeFmt = [&](float dipSize, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT hAlign, bool wrap,
                       bool ellipsis) {
        winrt::com_ptr<IDWriteTextFormat> fmt =
            m_useAppleFont ? FontManager::CreateAppleTextFormat(dw, dipSize * effDpi, weight, hAlign, ellipsis)
                           : FontManager::CreateTextFormat(dw, dipSize * effDpi, weight);
        if (fmt) {
            fmt->SetTextAlignment(hAlign);
            fmt->SetParagraphAlignment(wrap ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fmt->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
            if (ellipsis) {
                winrt::com_ptr<IDWriteInlineObject> sign;
                if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(fmt.get(), sign.put()))) {
                    DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                    fmt->SetTrimming(&trim, sign.get());
                }
            }
        }
        return fmt;
    };

    box.titleFmt = makeFmt(12.8f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, false, true);
    box.titleEditFmt = makeFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, false, false);
    box.badgeFmt = makeFmt(11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false, false);
    box.itemFmt = makeFmt(11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true, true);
    box.hintFmt = makeFmt(11.8f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true, false);
    if (box.hintFmt) {
        box.hintFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
}

void DesktopBoxesWindow::ApplyTheme(const DockConfig& config, const Theme& sysTheme) {
    BoxDispatch dispatch(m_dispatchDepth);
    m_useAppleFont = config.useAppleFont;
    SyncDockGlassStyle(config, sysTheme);

    for (auto& b : m_boxes) {
        if (!b || !b->hwnd) continue;
        RebuildBoxFonts(*b);
        ApplyBoxWindowGeometry(*b, true);
    }
}

void DesktopBoxesWindow::CreateBoxInstance(const DesktopBoxConfig& cfg,
                                            std::optional<StorageIdentity> previousStorage,
                                            bool previousOwnerVerified) {
    BoxDispatch dispatch(m_dispatchDepth);
    if (!m_hInst || !m_host || !m_gfx || m_stopping) return;
    // BUG-P0-10 修复：确保物理存储目录唯一不与其他收纳框冲突，并只迁移带 .macdock_box 标记的旧版目录
    // Reconfiguration while processing must not recreate a just-removed directory.
    auto requested = cfg.title;
    if (!cfg.pendingStorageRename.empty()) {
        const auto recovered = basket::RecoverRename(BoxesStorageRootDir(), cfg.id, cfg.title, cfg.pendingStorageRename);
        // No matching marker + volume/file identity: keep the original record
        // untouched. Creating a default directory here would hide the real data.
        if (!recovered || (previousStorage && *previousStorage != recovered->identity)) return;
        requested = recovered->title;
        previousStorage = recovered->identity;
        previousOwnerVerified = true;
    }
    const bool reattach = m_dissolve.Contains(cfg.id) || previousStorage.has_value();
    const auto uniqueFolderName = reattach ? requested : AllocateUniqueBoxFolderName(requested, cfg.id);
    if (uniqueFolderName.empty()) return;
    const auto folderPath = reattach ? L"" : ResolveAndMigrateBoxStorageFolder(uniqueFolderName, cfg.id);

    auto inst = std::make_unique<BoxInstance>();
    inst->dropGeneration = ++m_nextDropGeneration;
    inst->owner = this;
    inst->cfg = cfg;
    inst->cfg.title = uniqueFolderName;
    inst->cfg.pendingStorageRename.clear();
    inst->cfg.sortMode = std::clamp(cfg.sortMode, 0, 3);
    inst->sortMode = inst->cfg.sortMode;
    inst->folderPath = folderPath;
    inst->storageIdentity = previousStorage;
    inst->storageOwnerVerified = previousOwnerVerified;
    inst->effectiveDark = m_resolvedTheme.dark;
    const int probeX = m_monLeftPx + static_cast<int>(std::lround(cfg.x * m_dpiScale));
    const int probeY = m_monTopPx + static_cast<int>(std::lround(cfg.y * m_dpiScale));
    inst->instMonitor = ResolveMonitorByDeviceIdOrPointForBox(cfg.monitorId, probeX, probeY, m_monitor);
    inst->instDpiScale = QueryMonitorDpiScaleForBox(inst->instMonitor, m_dpiScale);

    inst->hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kDesktopBoxClass,
        (L"MacDockBox_" + cfg.id).c_str(), WS_POPUP, 100, 100, 340, 250, nullptr, nullptr, m_hInst,
        inst.get());
    if (!inst->hwnd) return;

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(inst->hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    inst->glass.Attach(inst->hwnd, *m_host, *m_gfx, true);
    RebuildBoxFonts(*inst);

    // 注册 OLE 拖放接收器：按 boxId 安全查找实例，杜绝悬垂指针风险
    const std::wstring dropBoxId = cfg.id;
    const auto generation = inst->dropGeneration;
    DropCallbacks dcbs;
    dcbs.onDragOver = [this, dropBoxId, generation](POINT, const std::vector<std::wstring>& paths) -> DWORD {
        BoxDispatch dispatch(m_dispatchDepth);
        if (paths.empty() || m_stopping || m_configurationPending || m_dissolve.Contains(dropBoxId)) return DROPEFFECT_NONE;
        BoxInstance* b = FindBoxById(dropBoxId);
        if (!b || b->dropGeneration != generation || b->folderPath.empty() || b->renaming ||
            !b->storageOwnerVerified || !b->storageIdentity) return DROPEFFECT_NONE;
        if (!b->dropHighlight) {
            b->dropStorageIdentity = b->storageIdentity;
            b->dropTitle = b->cfg.title;
            b->dropHighlight = true;
            RedrawBox(*b);
        }
        if (b->dropStorageIdentity != b->storageIdentity || b->dropTitle != b->cfg.title ||
            m_stopping || m_configurationPending) return DROPEFFECT_NONE;
        return DROPEFFECT_MOVE | DROPEFFECT_COPY;
    };
    dcbs.onDragLeave = [this, dropBoxId, generation]() {
        BoxDispatch dispatch(m_dispatchDepth);
        if (BoxInstance* b = FindBoxById(dropBoxId); b && b->dropGeneration == generation) {
            b->dropStorageIdentity.reset();
            b->dropTitle.clear();
            if (b->dropHighlight) {
                b->dropHighlight = false;
                RedrawBox(*b);
            }
        }
    };
    const auto accept = [this, dropBoxId, generation](const std::vector<std::wstring>& paths, bool copy) {
        BoxDispatch dispatch(m_dispatchDepth);
        BoxInstance* b = FindBoxById(dropBoxId);
        if (!b || b->dropGeneration != generation) return false;
        const bool same = b->dropHighlight && b->storageOwnerVerified && b->storageIdentity &&
                          b->dropStorageIdentity == b->storageIdentity && b->dropTitle == b->cfg.title;
        b->dropHighlight = false;
        b->dropStorageIdentity.reset();
        b->dropTitle.clear();
        if (!same || b->renaming || m_stopping || m_configurationPending || m_dissolve.Contains(dropBoxId)) return false;
        return ImportFilesIntoBox(*b, paths, copy);
    };
    dcbs.onCopy = [accept](POINT, const auto& paths) { return accept(paths, true); };
    dcbs.onMove = [accept](POINT, const auto& paths) { return accept(paths, false); };
    inst->dropTarget = new DockDropTarget(std::move(dcbs));
    if (FAILED(RegisterDragDrop(inst->hwnd, inst->dropTarget))) {
        inst->dropTarget->Release();
        inst->dropTarget = nullptr;
    }

    RefreshBoxDirectory(*inst, true);
    ApplyBoxWindowGeometry(*inst, true);
    SetTimer(inst->hwnd, kTimerBoxSync, 2200, nullptr);
    m_boxes.push_back(std::move(inst));
}

void DesktopBoxesWindow::ApplyBoxWindowGeometry(BoxInstance& box, bool redraw) {
    if (!box.hwnd) return;
    const float effW = EffectiveWidthDip(box.cfg);
    const float effH = EffectiveHeightDip(box.cfg);
    if (!box.instMonitor) {
        const int probeX = m_monLeftPx + static_cast<int>(std::lround(box.cfg.x * m_dpiScale));
        const int probeY = m_monTopPx + static_cast<int>(std::lround(box.cfg.y * m_dpiScale));
        box.instMonitor = ResolveMonitorByDeviceIdOrPointForBox(box.cfg.monitorId, probeX, probeY, m_monitor);
    }
    const float prevScale = box.instDpiScale;
    box.instDpiScale = QueryMonitorDpiScaleForBox(box.instMonitor, m_dpiScale);
    if (std::fabs(box.instDpiScale - prevScale) > 0.01f) {
        RebuildBoxFonts(box);
    }
    const float s = box.instDpiScale;

    MONITORINFO mi{sizeof(mi)};
    if (!box.instMonitor || !GetMonitorInfoW(box.instMonitor, &mi)) {
        box.instMonitor = m_monitor;
        GetMonitorInfoW(m_monitor, &mi);
    }
    const float monL = static_cast<float>(mi.rcWork.left - m_monLeftPx) / s;
    const float monT = static_cast<float>(mi.rcWork.top - m_monTopPx) / s;
    const float monR = static_cast<float>(mi.rcWork.right - m_monLeftPx) / s;
    const float monB = static_cast<float>(mi.rcWork.bottom - m_monTopPx) / s;
    box.cfg.x = std::clamp(box.cfg.x, monL, std::max(monL, monR - effW));
    box.cfg.y = std::clamp(box.cfg.y, monT, std::max(monT, monB - effH));
    const float cardRadius = box.cfg.collapsed ? 15.0f : m_cornerRadiusDip;
    Theme boxTheme = m_resolvedTheme;
    boxTheme.dark = box.effectiveDark;
    box.glass.ConfigureCard(effW, effH, kShadowPadDip, cardRadius, s, boxTheme,
                            m_blurSigmaDip, m_tintAlpha, true);
    const int padPx = static_cast<int>(box.glass.ShadowPadPx());
    const int winX = m_monLeftPx + static_cast<int>(std::lround(box.cfg.x * s)) - padPx;
    const int winY = m_monTopPx + static_cast<int>(std::lround(box.cfg.y * s)) - padPx;
    SetWindowPos(box.hwnd, desktop_zorder::ComputeDesktopAnchorInsertAfter(box.hwnd), winX, winY,
                 box.glass.WindowWidthPx(), box.glass.WindowHeightPx(),
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (!box.resizing) {
        RefreshBoxAdaptiveContrast(box, false);
    }
    if (redraw) {
        RedrawBox(box);
    }
}

void DesktopBoxesWindow::BeginBoxRename(BoxInstance& box) {
    if (!box.hwnd || m_stopping || m_fileOps->load() || m_dissolve.Contains(box.cfg.id) || box.folderPath.empty()) return;
    const std::wstring targetId = box.cfg.id;
    // 先收集其他处于重命名态的收纳筐 ID，避免在遍历 m_boxes 期间发生重建导致悬空引用
    std::vector<std::wstring> otherRenamingIds;
    for (const auto& other : m_boxes) {
        if (other && other->cfg.id != targetId && other->renaming) {
            otherRenamingIds.push_back(other->cfg.id);
        }
    }
    for (const auto& oid : otherRenamingIds) {
        if (BoxInstance* other = FindBoxById(oid)) {
            CommitBoxRename(*other, true);
        }
    }
    BoxInstance* liveBox = FindBoxById(targetId);
    if (!liveBox || !liveBox->hwnd) return;
    BoxInstance& target = *liveBox;

    target.renaming = true;
    target.selectingRename = false;
    target.renameCaretOn = true;
    target.renameDraft = target.cfg.title;
    target.renameImeComp.clear();
    target.renameEdit = {};
    text_edit::SelectAll(target.renameDraft, target.renameEdit);
    if (!target.titleEditFmt) {
        RebuildBoxFonts(target);
    }
    target.hoverHeaderBtn = 0;
    target.draggingMove = false;
    target.resizing = false;
    if (GetCapture() == target.hwnd) ReleaseCapture();

    // 彻底解决 WS_EX_NOACTIVATE + 前台锁导致的无法打字与卡死：
    // 1. 解除 WS_EX_NOACTIVATE 并立即 SWP_FRAMECHANGED 提至前景层；
    // 2. 临时 AttachThreadInput 到当前前台线程突破 Windows 前台锁，确保 SetForegroundWindow + SetFocus 100% 成功；
    // 3. 绑定默认中文 IME 上下文！
    target.enteringRename = true;
    LONG_PTR ex = GetWindowLongPtrW(target.hwnd, GWL_EXSTYLE);
    SetWindowLongPtrW(target.hwnd, GWL_EXSTYLE, ex & ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
    SetWindowPos(target.hwnd, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);

    HWND curFg = GetForegroundWindow();
    const DWORD fgTid = curFg ? GetWindowThreadProcessId(curFg, nullptr) : 0;
    const DWORD myTid = GetCurrentThreadId();
    bool canAttach = false;
    if (curFg && IsWindow(curFg) && !IsHungAppWindow(curFg) && fgTid != 0 && fgTid != myTid) {
        wchar_t fgCls[96]{};
        if (GetClassNameW(curFg, fgCls, ARRAYSIZE(fgCls)) > 0) {
            canAttach = !tray_wake::IsUnsafeForCrossProcessAttachInputClass(fgCls);
        }
    }
    bool attached = false;
    if (canAttach) {
        attached = (AttachThreadInput(fgTid, myTid, TRUE) != FALSE);
    } else if (fgTid != 0 && fgTid != myTid) {
        // BUG-2：使用未分配保留键码 0xE8 替代 VK_F24，严禁触发 Win+F24 系统全屏截图污染剪贴板
        constexpr WORD kHarmlessUnassignedVk = 0xE8;
        INPUT dummy[2]{};
        dummy[0].type = INPUT_KEYBOARD;
        dummy[0].ki.wVk = kHarmlessUnassignedVk;
        dummy[1].type = INPUT_KEYBOARD;
        dummy[1].ki.wVk = kHarmlessUnassignedVk;
        dummy[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, dummy, sizeof(INPUT));
    }
    AllowSetForegroundWindow(ASFW_ANY);
    SetForegroundWindow(target.hwnd);
    SetActiveWindow(target.hwnd);
    SetFocus(target.hwnd);
    if (attached) {
        AttachThreadInput(fgTid, myTid, FALSE);
    }
    target.enteringRename = false;
    g_renameHadForeground[target.hwnd] = (GetForegroundWindow() == target.hwnd);
    ImmAssociateContextEx(target.hwnd, nullptr, IACE_DEFAULT);

    SetTimer(target.hwnd, kTimerBoxCaret, 500, nullptr);
    RedrawBox(target);
}

void DesktopBoxesWindow::CommitBoxRename(BoxInstance& box, bool apply) {
    if (!box.renaming) return;
    BoxFileOp fileOp(m_fileOps);
    box.renaming = false;
    box.selectingRename = false;
    box.renameImeComp.clear();
    box.hoverHeaderBtn = 0;
    if (box.hwnd) {
        if (GetCapture() == box.hwnd) ReleaseCapture();
        KillTimer(box.hwnd, kTimerBoxCaret);
        // 退出重命名态时取消残留中文 IME 预编辑与候选框，防止候选窗卡留在屏幕上
        if (HIMC himc = ImmGetContext(box.hwnd)) {
            ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ImmReleaseContext(box.hwnd, himc);
        }
        LONG_PTR ex = GetWindowLongPtrW(box.hwnd, GWL_EXSTYLE);
        SetWindowLongPtrW(box.hwnd, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE);
        SetWindowPos(box.hwnd, desktop_zorder::ComputeDesktopAnchorInsertAfter(box.hwnd), 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }

    if (apply && !m_stopping && !m_dissolve.Contains(box.cfg.id) && !box.folderPath.empty()) {
        const std::wstring clean = desktop_box_logic::SanitizeBoxFolderName(box.renameDraft);
        if (!clean.empty() && clean != box.cfg.title) {
            const auto storage = BoxesStorageRootDir();
            const auto name = AllocateUniqueBoxFolderName(clean, box.cfg.id);
            const auto current = desktop_file_ops::JoinPathSafe(storage, box.cfg.title);
            auto outcome = basket::RenameOutcome::Kept;
            if (!storage.empty() && !name.empty() && box.storageOwnerVerified && box.storageIdentity &&
                NormalizePathForCompare(current) == NormalizePathForCompare(box.folderPath) &&
                m_callbacks.onRenameBox && !m_configurationPending && !m_dissolve.Busy()) {
                outcome = basket::RenameOwned(storage, box.cfg.title, name, box.cfg.id, *box.storageIdentity,
                    [&](const auto& ticket) { return m_callbacks.onRenameBox(box.cfg, box.cfg.title, ticket); },
                    [&] { return m_callbacks.onRenameBox(box.cfg, name, {}); });
            }
            if (outcome != basket::RenameOutcome::Kept) {
                box.cfg.title = name;
                box.folderPath = desktop_file_ops::JoinPathSafe(storage, name);
                PersistAllBoxes();
            }
            RefreshBoxDirectory(box, true);
            if (outcome != basket::RenameOutcome::Saved)
                PostMessageW(box.hwnd, kMsgBoxRenameFailed, outcome == basket::RenameOutcome::SavePending, 0);
        }
    }
    RedrawBox(box);
}

void DesktopBoxesWindow::ToggleBoxCollapsed(BoxInstance& box) {
    const std::wstring boxId = box.cfg.id;
    if (box.renaming) {
        CommitBoxRename(box, true);
    }
    BoxInstance* liveBox = FindBoxById(boxId);
    if (!liveBox) return;
    // Pecofence 经典原地标题栏卷起/展开：固定当前左上角 (x, y) 与宽度，仅将高度在完整收纳盒与毛玻璃标题胶囊条间切换！
    liveBox->cfg.collapsed = !liveBox->cfg.collapsed;
    liveBox->hoverHeaderBtn = 0;
    liveBox->hoverItemIdx = -1;
    liveBox->hoverCollapsed = false;
    ApplyBoxWindowGeometry(*liveBox, true);
    PersistAllBoxes();
}

std::optional<basket::StorageIdentity> DesktopBoxesWindow::ItemIdentityAt(const std::wstring& path) {
    if (path.empty()) return std::nullopt;
    const basket::detail::File file(CreateFileW(desktop_file_ops::ToExtendedWin32Path(path).c_str(),
        FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if (file.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file.value, &info)) return std::nullopt;
    return basket::IdentityOf(info);
}

std::optional<DesktopBoxesWindow::ItemBinding> DesktopBoxesWindow::BindItem(BoxInstance& box, int slot) {
    if (slot < 0 || static_cast<size_t>(slot) >= box.items.size() ||
        !box.storageOwnerVerified || !box.storageIdentity || box.folderPath.empty() ||
        m_stopping || m_configurationPending || m_dissolve.Contains(box.cfg.id)) return std::nullopt;
    const auto& path = box.items[slot].fullPath;
    const auto id = ItemIdentityAt(path);
    if (!id) return std::nullopt;
    return ItemBinding{slot, path, *id, *box.storageIdentity, box.dropGeneration, box.itemEpoch};
}

bool DesktopBoxesWindow::MatchesItem(BoxInstance& box, const ItemBinding& bound, int slot) {
    if (m_stopping || m_configurationPending || m_dissolve.Contains(box.cfg.id) ||
        !box.hwnd || box.cfg.collapsed || box.renaming || !box.storageOwnerVerified ||
        !box.storageIdentity || *box.storageIdentity != bound.storage || box.folderPath.empty() ||
        box.dropGeneration != bound.generation || box.itemEpoch != bound.epoch ||
        FindBoxById(box.cfg.id) != &box) return false;
    if (slot >= 0) {
        if (slot != bound.slot || static_cast<size_t>(slot) >= box.items.size() ||
            box.items[slot].fullPath != bound.path) return false;
    } else if (std::none_of(box.items.begin(), box.items.end(),
                            [&](const auto& item) { return item.fullPath == bound.path; })) {
        return false;
    }
    return ItemIdentityAt(bound.path) == bound.item;
}

void DesktopBoxesWindow::ResortVisibleItems(BoxInstance& box) {
    const auto pathAt = [&](int i) -> std::wstring {
        return i >= 0 && static_cast<size_t>(i) < box.items.size() ? box.items[i].fullPath : L"";
    };
    const auto selected = pathAt(box.selectedItemIdx);
    const auto hovered = pathAt(box.hoverItemIdx);
    const auto pressed = pathAt(box.pressedItemIdx);
    SortBoxItems(box);
    if (hovered != pathAt(box.hoverItemIdx)) box.hoverItemIdx = -1;
    if (pressed != pathAt(box.pressedItemIdx)) {
        box.pressedItemIdx = kCancelledItemPress;
        box.itemPress.reset();
    }
    if (box.itemClick && pathAt(box.itemClick->slot) != box.itemClick->path) box.itemClick.reset();
    const auto it = std::find_if(box.items.begin(), box.items.end(),
                                 [&](const auto& row) { return row.fullPath == selected; });
    box.selectedItemIdx = it == box.items.end() ? -1 : static_cast<int>(it - box.items.begin());
}

int DesktopBoxesWindow::LookupItemUseCount(const FileItem& item) const {
    int best = 0;
    if (!item.resolvedTargetLower.empty()) {
        if (auto it = m_useCounts.find(item.resolvedTargetLower); it != m_useCounts.end()) {
            best = std::max(best, it->second);
        }
    }
    if (!item.usageKeyLower.empty()) {
        if (auto it = m_useCounts.find(item.usageKeyLower); it != m_useCounts.end()) {
            best = std::max(best, it->second);
        }
    }
    return best;
}

void DesktopBoxesWindow::RecordItemLaunch(BoxInstance& box, size_t itemIdx) {
    if (itemIdx >= box.items.size()) return;
    const auto& it = box.items[itemIdx];
    const std::wstring key = !it.resolvedTargetLower.empty() ? it.resolvedTargetLower : it.usageKeyLower;
    if (key.empty()) return;
    m_useCounts[key] += 1;
    if (box.sortMode == static_cast<int>(desktop_box_logic::BoxSortMode::SmartFrequent)) {
        ResortVisibleItems(box);
        RedrawBox(box);
    }
    if (m_callbacks.onItemLaunched) m_callbacks.onItemLaunched(key);
}

void DesktopBoxesWindow::SortBoxItems(BoxInstance& box) {
    const int mode = std::clamp(box.sortMode, 0, 3);
    std::sort(box.items.begin(), box.items.end(), [this, mode](const FileItem& a, const FileItem& b) {
        desktop_box_logic::BoxSortEntry ea{a.name, a.extLower, a.isDirectory, LookupItemUseCount(a),
                                           a.writeTimeKey};
        desktop_box_logic::BoxSortEntry eb{b.name, b.extLower, b.isDirectory, LookupItemUseCount(b),
                                           b.writeTimeKey};
        return desktop_box_logic::CompareBoxSortEntries(ea, eb, mode);
    });
}

void DesktopBoxesWindow::PersistAllBoxes(const std::wstring& addedId) {
    if (!m_callbacks.onBoxesChanged) return;
    std::vector<DesktopBoxConfig> list;
    list.reserve(m_boxes.size());
    for (const auto& b : m_boxes) {
        if (b) list.push_back(b->cfg);
    }
    m_callbacks.onBoxesChanged(list, addedId);
}

void DesktopBoxesWindow::RefreshBoxDirectory(BoxInstance& box, bool forceReloadIcons) {
    if (m_stopping || m_dissolve.Contains(box.cfg.id)) return;
    const auto unavailable = [&] {
        box.folderPath.clear();
        box.items.clear();
        box.dirSignature = 0;
        box.selectedItemIdx = box.hoverItemIdx = -1;
        if (box.pressedItemIdx >= 0) box.pressedItemIdx = kCancelledItemPress;
    };
    // A periodic refresh only reopens the exact configured folder. It must not
    // allocate a sibling, create/upgrade a marker, or run desktop migration.
    const auto root = BoxesStorageRootDir();
    if (box.cfg.id.empty() || box.cfg.title.empty() ||
        desktop_box_logic::SanitizeBoxFolderName(box.cfg.title) != box.cfg.title ||
        !basket::detail::Directory(root)) {
        unavailable();
        return;
    }
    const auto path = desktop_file_ops::JoinPathSafe(root, box.cfg.title);
    const auto key = NormalizePathForCompare(path);
    if (!box.folderPath.empty()) {
        if (NormalizePathForCompare(box.folderPath) != key) {
            unavailable();
            return;
        }
    } else if (std::any_of(m_boxes.begin(), m_boxes.end(), [&](const auto& other) {
        return other && other.get() != &box &&
               (other->cfg.id == box.cfg.id || !_wcsicmp(other->cfg.title.c_str(), box.cfg.title.c_str()) ||
                NormalizePathForCompare(other->folderPath) == key);
    })) {
        unavailable();
        return;
    }
    const auto openDirectory = [](const std::wstring& path) {
        return basket::detail::File(CreateFileW(desktop_file_ops::ToExtendedWin32Path(path).c_str(),
            FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    };
    const auto realDirectory = [](HANDLE h, BY_HANDLE_FILE_INFORMATION& info) {
        return h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &info) &&
               (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
               !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
    };
    // Keep compact metadata in one name buffer: no per-item string or icon work
    // unless the single complete enumeration reports a changed view.
    struct Entry {
        size_t offset, length;
        uint64_t written;
        bool directory;
    };
    std::vector<Entry> entries;
    std::wstring names;
    {
        const auto parent = openDirectory(root);
        BY_HANDLE_FILE_INFORMATION info{};
        if (!realDirectory(parent.value, info)) {
            unavailable();
            return;
        }
        const auto folder = openDirectory(path);
        if (!realDirectory(folder.value, info)) {
            unavailable();
            return;
        }
        const auto identity = basket::IdentityOf(info);
        if (box.storageIdentity && *box.storageIdentity != identity) {
            unavailable();
            return;
        }
        const basket::detail::File marker(CreateFileW(basket::detail::MarkerPath(path).c_str(),
            GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        const DWORD markerError = marker.value == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
        std::wstring owner;
        if (!basket::detail::ReadOwner(marker.value, owner) || owner != box.cfg.id) {
            if (!box.storageIdentity && (markerError == ERROR_SHARING_VIOLATION || markerError == ERROR_LOCK_VIOLATION)) {
                // Remember the observed directory without treating its unreadable marker
                // as a proof of ownership. A replacement must not win the next retry.
                box.storageIdentity = identity;
                box.storageOwnerVerified = false;
            }
            unavailable();
            return;
        }
        const bool bound = box.storageOwnerVerified && !box.folderPath.empty();
        box.storageIdentity = identity;
        box.storageOwnerVerified = true;
        entries.reserve(box.items.size());
        const auto complete = ScanBoxDirectory(path, [&](std::wstring_view leaf, uint64_t written, bool directory) {
            entries.push_back({names.size(), leaf.size(), written, directory});
            names.append(leaf);
        });
        if (!complete) {
            unavailable();
            return;
        }
        if (box.folderPath.empty()) box.folderPath = path;
        if (!forceReloadIcons && bound && *complete == box.dirSignature) return;
        box.dirSignature = *complete;
    } // Directory/marker verification and enumeration are complete; release all handles.

    // Shell icon/shortcut providers may be slow or reenter the UI. Neither the scan
    // nor any of its storage handles can overlap those callbacks.
    const float boxScale = (box.instDpiScale >= 0.5f) ? box.instDpiScale : m_dpiScale;
    const int iconPx = std::clamp(static_cast<int>(std::ceil(44.0f * boxScale)), 64, 128);

    struct ItemKey {
        std::wstring path;
        uint64_t written;
        bool directory;
        bool Matches(const FileItem& item) const {
            return path == item.fullPath && written == item.writeTimeKey && directory == item.isDirectory;
        }
    };
    const auto oldItem = [&](int idx) -> std::optional<ItemKey> {
        if (idx < 0 || static_cast<size_t>(idx) >= box.items.size()) return std::nullopt;
        const auto& item = box.items[idx];
        return ItemKey{item.fullPath, item.writeTimeKey, item.isDirectory};
    };
    const auto selected = oldItem(box.selectedItemIdx);
    const auto hovered = oldItem(box.hoverItemIdx);
    const auto pressed = oldItem(box.pressedItemIdx);

    std::unordered_map<std::wstring, FileItem> prevByPath;
    for (auto& old : box.items) {
        prevByPath.emplace(Str::ToLower(old.fullPath), std::move(old));
    }

    std::vector<FileItem> fresh;
    fresh.reserve(entries.size());
    const std::wstring_view allNames(names);
    for (const auto& entry : entries) {
        const auto leaf = allNames.substr(entry.offset, entry.length);
        FileItem item;
        item.name = leaf;
        const auto dot = leaf.find_last_of(L'.');
        if (dot != std::wstring_view::npos) item.extLower = Str::ToLower(std::wstring(leaf.substr(dot)));
        // 隐藏 .lnk 后缀使展示如同真实桌面图标般清爽
        if (item.name.size() > 4 && item.extLower == L".lnk") item.name.resize(item.name.size() - 4);
        item.fullPath = box.folderPath + L"\\";
        item.fullPath.append(leaf);
        item.usageKeyLower = Str::ToLower(item.fullPath);
        item.isDirectory = entry.directory;
        item.writeTimeKey = entry.written;

        auto itOld = prevByPath.find(item.usageKeyLower);
        if (!forceReloadIcons && itOld != prevByPath.end() &&
            itOld->second.writeTimeKey == item.writeTimeKey && !itOld->second.icon.Empty()) {
            item.resolvedTargetLower = std::move(itOld->second.resolvedTargetLower);
            item.icon = std::move(itOld->second.icon);
            item.gpuBmp = std::move(itOld->second.gpuBmp);
        } else {
            if (!item.isDirectory && item.extLower == L".lnk") {
                const std::wstring resolved = Launcher::ResolveShortcutTarget(item.fullPath);
                if (!resolved.empty()) {
                    item.resolvedTargetLower = Str::ToLower(resolved);
                }
            }
            if (item.isDirectory) {
                item.icon = MacAppIcons::TryRenderForTarget(item.fullPath, item.name, iconPx, true);
            }
            if (item.icon.Empty()) {
                item.icon = IconExtractor::Extract(item.fullPath, iconPx);
            }
        }
        fresh.push_back(std::move(item));
    }

    box.items = std::move(fresh);
    SortBoxItems(box);
    box.selectedItemIdx = -1;
    if (selected) {
        const auto it = std::find_if(box.items.begin(), box.items.end(),
                                     [&](const auto& item) { return selected->Matches(item); });
        if (it != box.items.end()) box.selectedItemIdx = static_cast<int>(it - box.items.begin());
    }
    const auto stillAt = [&](int idx, const std::optional<ItemKey>& key) {
        return key && idx >= 0 && static_cast<size_t>(idx) < box.items.size() && key->Matches(box.items[idx]);
    };
    if (!stillAt(box.hoverItemIdx, hovered)) box.hoverItemIdx = -1;
    if (box.pressedItemIdx >= 0 && !stillAt(box.pressedItemIdx, pressed))
        box.pressedItemIdx = kCancelledItemPress;
}

int DesktopBoxesWindow::HitTestHeaderButton(const BoxInstance& box, float localX, float localY) const {
    if (localY < 5.0f || localY > kHeaderHeightDip - 3.0f) return 0;
    const float w = EffectiveWidthDip(box.cfg);
    // macOS Tahoe 极简标题栏：常态仅保留 2 枚微按钮 [⋯ 更多菜单 1] [▴/▾ 卷起展开 3]，释放 +100 DIP 完整展示收纳筐名称！
    // 重命名态原地复用 2 枚操作微按钮：[✓ 确认 7] [× 取消 8]，永不锁死！
    if (box.renaming) {
        if (localX >= w - 32.0f && localX <= w - 9.0f) return 8;
        if (localX >= w - 58.0f && localX <= w - 35.0f) return 7;
        return 0;
    }
    if (localX >= w - 32.0f && localX <= w - 9.0f) return 3;
    if (localX >= w - 58.0f && localX <= w - 35.0f) return 1;
    return 0;
}

int DesktopBoxesWindow::HitTestFileItem(const BoxInstance& box, float localX, float localY) const {
    if (box.cfg.collapsed) return -1;
    const float bodyTop = kHeaderHeightDip + 4.0f;
    const float bodyBottom = box.cfg.height - 8.0f;
    if (localX < 8.0f || localX > box.cfg.width - 8.0f || localY < bodyTop || localY > bodyBottom) {
        return -1;
    }

    const int cols = desktop_box_logic::ComputeGridColumns(box.cfg.width);
    const float gridW = box.cfg.width - 20.0f;
    const float cellW = gridW / static_cast<float>(cols);
    const float contentY = (localY - bodyTop) + box.scrollDip;
    if (contentY < 0.0f) return -1;

    const int col = std::clamp(static_cast<int>( (localX - 10.0f) / cellW ), 0, cols - 1);
    const int row = static_cast<int>(contentY / kCellHeightDip);
    const int idx = row * cols + col;
    if (idx < 0 || static_cast<size_t>(idx) >= box.items.size()) return -1;
    return idx;
}

void DesktopBoxesWindow::RedrawBox(BoxInstance& box) {
    const float s = (box.instDpiScale >= 0.5f) ? box.instDpiScale : m_dpiScale;
    const float wDip = EffectiveWidthDip(box.cfg);
    const float hDip = EffectiveHeightDip(box.cfg);
    const float wPx = box.glass.CardWidthPx();
    const float hPx = box.glass.CardHeightPx();
    const float rPx = std::round((box.cfg.collapsed ? 15.0f : m_cornerRadiusDip) * s);
    const D2D1_COLOR_F accentCol = AccentColorForName(box.cfg.accent, 0.96f);
    const auto bmpProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

    const int cols = desktop_box_logic::ComputeGridColumns(wDip);
    const int totalRows = static_cast<int>((box.items.size() + cols - 1) / cols);
    const float bodyH = box.cfg.collapsed ? 0.0f : std::max(0.0f, hDip - kHeaderHeightDip - 12.0f);
    box.maxScrollDip = box.cfg.collapsed ? 0.0f : std::max(0.0f, totalRows * kCellHeightDip - bodyH);
    box.scrollDip = mathx::Clamp(box.scrollDip, 0.0f, box.maxScrollDip);

    box.glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        const bool darkFg = box.effectiveDark;

        if (m_pureLiquidStyle && m_glassEnabled && !box.renaming && !box.dropHighlight) {
            LiquidGlass::DrawLumeLiquidGlassFrame(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, darkFg, s);
        } else {
            // 统一使用与文件夹映射、剪贴板小组件一致的经典 macOS 柔雾毛玻璃外壳（DrawGlassShell）
            LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, darkFg, s,
                                        box.renaming || box.dropHighlight);
        }

        winrt::com_ptr<ID2D1SolidColorBrush> textB, textShadowB, subB, sepB, accentB, accentSoftB, hoverB,
            btnHoverB, delHoverB, gripB;
        IDWriteFactory* factory = m_gfx ? m_gfx->DWriteFactory() : nullptr;
        const D2D1_COLOR_F fgCol = darkFg ? D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.98f)
                                          : D2D1::ColorF(0.08f, 0.10f, 0.14f, 0.96f);
        ctx->CreateSolidColorBrush(fgCol, textB.put());
        ctx->CreateSolidColorBrush(
            darkFg ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.54f)
                   : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.42f),
            textShadowB.put());
        const D2D1_COLOR_F subCol = darkFg ? D2D1::ColorF(0.90f, 0.93f, 0.98f, 0.82f)
                                           : D2D1::ColorF(0.18f, 0.22f, 0.30f, 0.78f);
        ctx->CreateSolidColorBrush(subCol, subB.put());
        ctx->CreateSolidColorBrush(
            darkFg ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(0, 0, 0, 0.08f), sepB.put());
        ctx->CreateSolidColorBrush(accentCol, accentB.put());
        ctx->CreateSolidColorBrush(AccentColorForName(box.cfg.accent, 0.22f), accentSoftB.put());
        ctx->CreateSolidColorBrush(
            darkFg ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.08f), hoverB.put());
        ctx->CreateSolidColorBrush(
            darkFg ? D2D1::ColorF(1, 1, 1, 0.22f) : D2D1::ColorF(0, 0, 0, 0.12f),
            btnHoverB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.27f, 0.23f, 0.88f), delHoverB.put());
        ctx->CreateSolidColorBrush(
            darkFg ? D2D1::ColorF(1, 1, 1, 0.30f) : D2D1::ColorF(0, 0, 0, 0.22f), gripB.put());

        auto drawCrispText = [&](const std::wstring& txt, IDWriteTextFormat* fmt, const D2D1_RECT_F& rawRc,
                                 ID2D1Brush* fgB, D2D1_DRAW_TEXT_OPTIONS opts = D2D1_DRAW_TEXT_OPTIONS_CLIP) {
            if (!fmt || txt.empty()) return;
            const D2D1_RECT_F rc =
                D2D1::RectF(std::round(rawRc.left), std::round(rawRc.top), std::round(rawRc.right),
                            std::round(rawRc.bottom));
            if (textShadowB) {
                const D2D1_RECT_F shRc =
                    D2D1::RectF(rc.left, rc.top + std::max(0.7f, 0.75f * s), rc.right,
                                rc.bottom + std::max(0.7f, 0.75f * s));
                ctx->DrawText(txt.c_str(), static_cast<UINT32>(txt.size()), fmt, shRc, textShadowB.get(), opts);
            }
            ctx->DrawText(txt.c_str(), static_cast<UINT32>(txt.size()), fmt, rc, fgB, opts);
        };

        if (box.dropHighlight || box.magnetSnapped) {
            ctx->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(1.5f * s, 1.5f * s, wPx - 1.5f * s, hPx - 1.5f * s), rPx, rPx),
                accentB.get(), (box.dropHighlight ? 2.2f : 1.7f) * s);
        }

        DrawMacFolderBadge(ctx, 14.0f * s, 11.0f * s, 18.5f * s, accentCol);

        if (box.renaming) {
            const float rightLimitDip = std::max(96.0f, wDip - 64.0f);
            const D2D1_RECT_F editRc = D2D1::RectF(38.0f * s, 7.5f * s, rightLimitDip * s, 32.5f * s);
            ctx->FillRoundedRectangle(D2D1::RoundedRect(editRc, 7.5f * s, 7.5f * s), hoverB.get());
            ctx->DrawRoundedRectangle(D2D1::RoundedRect(editRc, 7.5f * s, 7.5f * s), accentB.get(), 1.4f * s);
            IDWriteTextFormat* editFmt = box.titleEditFmt ? box.titleEditFmt.get() : box.titleFmt.get();
            if (editFmt && m_gfx && m_gfx->DWriteFactory()) {
                const D2D1_RECT_F tr = D2D1::RectF(44.0f * s, 7.5f * s, (rightLimitDip - 4.0f) * s, 32.5f * s);
                box.renameEdit.imeComp = box.renameImeComp;
                box.renameCaretRes = text_edit::DrawEditableText(
                    ctx, m_gfx->DWriteFactory(), editFmt, tr, box.renameDraft, L"输入收纳筐名称…",
                    box.renameEdit, true, box.renameCaretOn, false, box.effectiveDark, s, textB.get(), subB.get());
            }
        } else {
            const std::wstring countStr = std::to_wstring(box.items.size());
            const std::wstring headerTitle = m_dissolve.Contains(box.cfg.id)
                ? L"正在移回桌面…"
                : (box.folderPath.empty() ? L"请检查收纳目录" : box.cfg.title + L" (" + countStr + L")");
            if (box.titleFmt) {
                const float rightLimitDip = std::max(96.0f, wDip - 64.0f);
                D2D1_RECT_F tr = D2D1::RectF(39.0f * s, 6.0f * s, rightLimitDip * s, 35.0f * s);
                desktop_label::Draw(ctx, factory, headerTitle, box.titleFmt.get(), tr, textB.get(), darkFg, s,
                                    D2D1_DRAW_TEXT_OPTIONS_CLIP, false);
            }
        }

        auto drawHdrBtn = [&](int btnId, float rightOffDip, const wchar_t* glyph, bool active = false,
                              bool danger = false, bool confirm = false) {
            const D2D1_RECT_F br = D2D1::RectF(std::round((wDip - rightOffDip) * s), std::round(9.5f * s),
                                               std::round((wDip - rightOffDip + 21.0f) * s),
                                               std::round(31.5f * s));
            const bool isHov = (box.hoverHeaderBtn == btnId);
            // macOS Tahoe 轻盈玻璃微按钮：常态无厚重底块，悬停/激活时柔和亮起，视觉高度纯净
            if (isHov || active || confirm) {
                ID2D1Brush* bg = btnHoverB.get();
                if (isHov && danger && delHoverB) bg = delHoverB.get();
                else if (confirm) bg = accentB.get();
                else if (active && !isHov) bg = accentSoftB.get();
                ctx->FillRoundedRectangle(D2D1::RoundedRect(br, 7.0f * s, 7.0f * s), bg);
            }
            if (box.badgeFmt) {
                ctx->DrawText(glyph, static_cast<UINT32>(wcslen(glyph)), box.badgeFmt.get(), br,
                              (isHov || confirm || active) ? textB.get() : subB.get());
            }
        };
        if (box.renaming) {
            drawHdrBtn(7, 57.0f, L"✓", false, false, true);
            drawHdrBtn(8, 32.0f, L"×", false, true, false);
        } else {
            drawHdrBtn(1, 57.0f, L"⋯");
            drawHdrBtn(3, 32.0f, box.cfg.collapsed ? L"▾" : L"▴", box.cfg.collapsed);
        }

        if (box.cfg.collapsed) {
            return;
        }

        // 极轻柔和发丝分隔线，避免厚重暗色隔断感
        ctx->DrawLine(D2D1::Point2F(14.0f * s, kHeaderHeightDip * s),
                      D2D1::Point2F((wDip - 14.0f) * s, kHeaderHeightDip * s), sepB.get(), std::max(0.8f, 0.75f * s));

        // 2. 文件图标自适应网格区（带严格裁剪）
        const D2D1_RECT_F clipRc =
            D2D1::RectF(8.0f * s, (kHeaderHeightDip + 3.0f) * s, (wDip - 8.0f) * s, (hDip - 8.0f) * s);
        ctx->PushAxisAlignedClip(clipRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        if (box.items.empty()) {
            const std::wstring hint = L"拖入桌面文件归档 · 双击标题栏卷起 · 点击「⋯」管理与整理";
            if (box.hintFmt) {
                D2D1_RECT_F hr = D2D1::RectF(18.0f * s, (kHeaderHeightDip + 16.0f) * s, (wDip - 18.0f) * s,
                                             (hDip - 16.0f) * s);
                drawCrispText(hint, box.hintFmt.get(), hr, subB.get());
            }
        } else {
            const float gridW = wDip - 20.0f;
            const float cellW = gridW / static_cast<float>(cols);

            for (size_t i = 0; i < box.items.size(); ++i) {
                const int col = static_cast<int>(i % cols);
                const int row = static_cast<int>(i / cols);
                const float cellX = 10.0f + col * cellW;
                const float cellY = (kHeaderHeightDip + 4.0f) + row * kCellHeightDip - box.scrollDip;
                if (cellY + kCellHeightDip < kHeaderHeightDip || cellY > hDip) continue;

                const bool isHov = (static_cast<int>(i) == box.hoverItemIdx);
                const bool isSel = (static_cast<int>(i) == box.selectedItemIdx);
                const float iconDip = 40.0f;
                constexpr float kNameGapDip = 4.0f;
                constexpr float kNameHeightDip = 28.0f;
                constexpr float kContentHDip = 40.0f + kNameGapDip + kNameHeightDip;
                const float symPadYDip = std::max(4.0f, (kCellHeightDip - kContentHDip) * 0.5f);

                const float liftDip = isHov ? -1.8f : 0.0f;
                const float ix = std::round((cellX + (cellW - iconDip) * 0.5f) * s);
                const float iy = std::round((cellY + symPadYDip + liftDip) * s);
                const float nameTop = std::round((cellY + symPadYDip + iconDip + kNameGapDip) * s);
                const float nameBot = std::round(nameTop + kNameHeightDip * s);

                if (isHov || isSel) {
                    const float pillPadY = 4.0f * s;
                    const D2D1_RECT_F cellRc = D2D1::RectF((cellX + 4.0f) * s, (cellY + symPadYDip) * s - pillPadY,
                                                           (cellX + cellW - 4.0f) * s, nameBot + pillPadY);
                    ctx->FillRoundedRectangle(D2D1::RoundedRect(cellRc, 10.0f * s, 10.0f * s), hoverB.get());
                    if (isSel) {
                        ctx->DrawRoundedRectangle(D2D1::RoundedRect(cellRc, 10.0f * s, 10.0f * s), accentB.get(),
                                                  1.4f * s);
                    }
                }

                auto& item = box.items[i];
                if (!item.gpuBmp && !item.icon.Empty()) {
                    ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(item.icon.width),
                                                  static_cast<UINT32>(item.icon.height)),
                                      item.icon.bgra.data(), static_cast<UINT32>(item.icon.width) * 4,
                                      bmpProps, item.gpuBmp.put());
                }

                if (item.gpuBmp) {
                    ctx->DrawBitmap(item.gpuBmp.get(),
                                    D2D1::RectF(ix, iy, ix + std::round(iconDip * s), iy + std::round(iconDip * s)),
                                    1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                } else {
                    DrawMacFolderBadge(ctx, ix, iy, iconDip * s, accentCol);
                }

                if (box.itemFmt) {
                    const D2D1_RECT_F nameRc =
                        D2D1::RectF(std::round((cellX + 3.0f) * s), nameTop,
                                    std::round((cellX + cellW - 3.0f) * s), nameBot);
                    desktop_label::Draw(ctx, factory, item.name, box.itemFmt.get(), nameRc, textB.get(), darkFg, s,
                                        D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT, false);
                }
            }
        }

        ctx->PopAxisAlignedClip();

        // 3. 滚动条与右下角可自由拖拽缩放斜纹指示器
        if (box.maxScrollDip > 1.0f) {
            const float trackTop = (kHeaderHeightDip + 8.0f) * s;
            const float trackBot = (hDip - 16.0f) * s;
            const float trackLen = std::max(20.0f, trackBot - trackTop);
            const float thumbLen =
                std::max(18.0f * s, trackLen * (bodyH / (bodyH + box.maxScrollDip)));
            const float thumbY =
                trackTop + (trackLen - thumbLen) * (box.scrollDip / box.maxScrollDip);
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF((wDip - 6.5f) * s, thumbY, (wDip - 3.5f) * s, thumbY + thumbLen),
                                  1.5f * s, 1.5f * s),
                gripB.get());
        }

        // 右下角精致双斜线缩放手柄，直观提示可自由拖拽调整大小
        ctx->DrawLine(D2D1::Point2F((wDip - 13.0f) * s, (hDip - 5.5f) * s),
                      D2D1::Point2F((wDip - 5.5f) * s, (hDip - 13.0f) * s), gripB.get(), 1.3f * s);
        ctx->DrawLine(D2D1::Point2F((wDip - 9.0f) * s, (hDip - 5.5f) * s),
                      D2D1::Point2F((wDip - 5.5f) * s, (hDip - 9.0f) * s), gripB.get(), 1.3f * s);
    });
}

bool DesktopBoxesWindow::CommitMoveTargets(const BoxInstance* selected) {
    // A renamed/new destination must remain findable after restart, including
    // when a previous asynchronous write failed. Never move on a failed save.
    const auto ready = [this] { return !m_stopping && !m_configurationPending && !m_dissolve.Busy(); };
    if (!ready() || !m_callbacks.onCommitMoveTargets) return false;
    std::vector<DesktopBoxConfig> targets;
    for (const auto& box : m_boxes) {
        if (box && (!selected || box.get() == selected)) targets.push_back(box->cfg);
    }
    if (targets.empty() || !m_callbacks.onCommitMoveTargets(targets) || !ready()) return false;
    size_t i = 0;
    for (const auto& box : m_boxes) {
        if (!box || (selected && box.get() != selected)) continue;
        if (i >= targets.size() || box->cfg.id != targets[i].id || box->cfg.title != targets[i].title) return false;
        ++i;
    }
    return i == targets.size();
}

bool DesktopBoxesWindow::ImportFilesIntoBox(BoxInstance& box, const std::vector<std::wstring>& paths, bool copy) {
    if (paths.empty() || box.folderPath.empty() || box.renaming || m_stopping || m_dissolve.Contains(box.cfg.id) ||
        !box.storageOwnerVerified || !box.storageIdentity) return false;
    if (!copy && !CommitMoveTargets(&box)) return false;

    // Only a completed synchronous import may be acknowledged to the drag source.
    // Keep directory walks, large copies, remote paths and long lists off the UI thread.
    const auto& folder = box.folderPath;
    bool async = paths.size() > 16 || folder.size() < 3 || folder[1] != L':';
    ULONGLONG bytes = 0;
    for (const auto& src : paths) {
        if (async) break;
        if (src.size() < 3 || src[1] != L':' || towupper(src[0]) != towupper(folder[0])) {
            async = true;
            break;
        }
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(desktop_file_ops::ToExtendedWin32Path(src).c_str(), GetFileExInfoStandard, &data))
            continue;
        if (copy) bytes += (static_cast<ULONGLONG>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        if ((data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE |
                                     FILE_ATTRIBUTE_REPARSE_POINT)) || bytes > 1024 * 1024) async = true;
    }

    const auto fileOp = std::make_shared<BoxFileOp>(m_fileOps);
    const auto notify = [hwnd = box.hwnd, generation = box.dropGeneration, fileOp](size_t failed) {
        if (!fileOp->Stopping() && hwnd && IsWindow(hwnd))
            PostMessageW(hwnd, kMsgBoxDropCompleted, failed, static_cast<LPARAM>(generation));
    };
    auto runImport = [folder, id = box.cfg.id, storage = *box.storageIdentity, paths, copy, fileOp, notify]() {
        size_t imported = 0;
        const auto stopping = [&] { return fileOp->Stopping(); };
        try {
            // The pending destination may have been renamed. Only the normal setup path
            // creates/claims a directory; a stale job must never recreate it.
            imported = basket::Import(paths, folder, id, storage, copy, stopping);
            if (imported && !copy && !stopping() && Str::EnvVar(L"MACDOCK_TEST_BOXES") != L"1") {
                const auto desktop = DesktopRootDir();
                if (!desktop.empty()) SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, desktop.c_str(), nullptr);
            }
        } catch (...) {
            notify(paths.size());
            return false;
        }
        notify(paths.size() - imported);
        return imported == paths.size();
    };
    if (!async || !box.hwnd) return runImport();
    using Job = decltype(runImport);
    auto* job = new Job(std::move(runImport));
    if (!TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE instance, void* context) {
            std::unique_ptr<Job> task(static_cast<Job*>(context));
            CallbackMayRunLong(instance);
            (*task)();
        }, job, nullptr)) {
        delete job;
        notify(paths.size());
    }
    return false; // queued or failed, never ask the source to delete its originals
}

void DesktopBoxesWindow::MoveItemBackToDesktopByPath(BoxInstance& box, const std::wstring& srcPath,
                                                      basket::StorageIdentity expectedItem) {
    if (m_stopping || m_configurationPending || m_dissolve.Contains(box.cfg.id) || srcPath.empty() ||
        !box.hwnd || box.renaming || !box.storageOwnerVerified || !box.storageIdentity || box.folderPath.empty())
        return;
    const auto notify = [hwnd = box.hwnd, generation = box.dropGeneration](WPARAM outcome) {
        DWORD pid = 0;
        return GetWindowThreadProcessId(hwnd, &pid) && pid == GetCurrentProcessId() &&
               PostMessageW(hwnd, kMsgBoxReturnCompleted, outcome, static_cast<LPARAM>(generation));
    };
    // Count imports and active OLE drags as well as returns. A busy desktop
    // must not produce an unbounded queue of pending file operations.
    if (m_fileOps->load() >= 4) {
        if (!box.returnBusyNotified) box.returnBusyNotified = notify(2);
        return;
    }
    box.returnBusyNotified = false;
    const auto op = std::make_shared<BoxFileOp>(m_fileOps);
    auto run = [op, notify, srcPath, folder = box.folderPath, id = box.cfg.id,
                storage = *box.storageIdentity, expectedItem] {
        if (op->Stopping()) return;
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool done = false;
        try {
            const auto desk = DesktopRootDir();
            const auto moved = basket::ReturnToDesktop(srcPath, folder, id, storage, expectedItem, desk,
                                                        [&] { return op->Stopping(); });
            done = !moved.empty();
            if (done && !op->Stopping() && Str::EnvVar(L"MACDOCK_TEST_BOXES") != L"1") {
                const DWORD attr = GetFileAttributesW(desktop_file_ops::ToExtendedWin32Path(moved).c_str());
                const LONG event = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)
                                       ? SHCNE_MKDIR : SHCNE_CREATE;
                SHChangeNotify(event, SHCNF_PATHW, moved.c_str(), nullptr);
                SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, desk.c_str(), nullptr);
            }
        } catch (...) {
            LOG(L"Return item: operation or desktop refresh failed, moved=%d", done ? 1 : 0);
        }
        if (SUCCEEDED(com)) CoUninitialize();
        if (!op->Stopping()) notify(done ? 0 : 1);
    };
    using Job = decltype(run);
    auto* job = new Job(std::move(run));
    if (!TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE instance, void* context) {
            std::unique_ptr<Job> task(static_cast<Job*>(context));
            CallbackMayRunLong(instance);
            (*task)();
        }, job, nullptr)) {
        delete job;
        notify(1);
    }
}

void DesktopBoxesWindow::MoveItemBackToDesktop(BoxInstance& box, size_t itemIdx) {
    if (itemIdx >= box.items.size()) return;
    const std::wstring src = box.items[itemIdx].fullPath;
    if (const auto item = ItemIdentityAt(src)) MoveItemBackToDesktopByPath(box, src, *item);
}

void DesktopBoxesWindow::CreateNewBox(DockConfig& config) {
    if (m_stopping || (Str::EnvVar(L"MACDOCK_TEST_BOXES") == L"1" &&
        (DesktopRootDir().empty() || BoxesStorageRootDir().empty()))) return;
    const int nextNum = static_cast<int>(config.desktopBoxes.size()) + 1;
    std::wstring title = (nextNum == 3) ? L"图片与素材" : (L"桌面收纳框 " + std::to_wstring(nextNum));
    static const wchar_t* kAccents[] = {L"blue", L"amber", L"emerald", L"purple", L"graphite"};

    DesktopBoxConfig nb;
    nb.id = NewBoxId();
    nb.title = title;
    nb.width = 280.0f;
    nb.height = 236.0f;
    nb.x = std::max(80.0f, m_monWidthDip - 300.0f - static_cast<float>((nextNum - 1) % 3) * 296.0f);
    nb.y = 64.0f + static_cast<float>((nextNum - 1) / 3) * 256.0f;
    nb.accent = kAccents[(nextNum - 1) % ARRAYSIZE(kAccents)];

    config.desktopBoxesEnabled = true;
    nb.title = AllocateUniqueBoxFolderName(nb.title, L"");
    config.desktopBoxes.push_back(nb);

    if (m_enabled) {
        CreateBoxInstance(nb);
    }
}

size_t DesktopBoxesWindow::AutoOrganizeDesktopFiles(DockConfig& config, size_t& failed) {
    BoxDispatch dispatch(m_dispatchDepth);
    failed = 0;
    if (!CommitMoveTargets()) { ++failed; return 0; }
    BoxFileOp fileOp(m_fileOps);
    const std::wstring desk = DesktopRootDir();
    if (desk.empty()) { ++failed; return 0; }

    if (config.desktopBoxes.empty()) {
        config.desktopBoxes = DefaultBoxes(m_monWidthDip);
    }

    // 搜集所有收纳框文件夹名（防止误把收纳框目录本身移入其他收纳框）
    std::unordered_set<std::wstring> boxNamesLower;
    BoxInstance* workBox = nullptr;
    BoxInstance* docsBox = nullptr;
    BoxInstance* mediaBox = nullptr;
    for (auto& b : m_boxes) {
        if (!b) continue;
        boxNamesLower.insert(Str::ToLower(std::filesystem::path(b->folderPath).filename().wstring()));
        boxNamesLower.insert(Str::ToLower(desktop_box_logic::SanitizeBoxFolderName(b->cfg.title)));
        if (b->cfg.title.find(L"文档") != std::wstring::npos || b->cfg.id == L"box_docs") docsBox = b.get();
        else if (b->cfg.title.find(L"图") != std::wstring::npos ||
                 b->cfg.title.find(L"素材") != std::wstring::npos)
            mediaBox = b.get();
        else if (!workBox) workBox = b.get();
    }
    if (!workBox && !m_boxes.empty()) workBox = m_boxes.front().get();
    if (!workBox) { ++failed; return 0; }

    size_t totalMoved = 0;
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((desk + L"\\*").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            if ((fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) continue;
            const std::wstring fname = fd.cFileName;
            if (desktop_box_logic::ShouldSkipDesktopAutoOrganize(fname, boxNamesLower)) continue;

            // 保留桌面上的应用程序快捷方式 (.lnk / .url) 在原位，仅自动归类散落文档、图片、压缩包、源码等工作文件！
            const std::wstring lower = Str::ToLower(fname);
            if ((lower.size() > 4 && lower.substr(lower.size() - 4) == L".lnk") ||
                (lower.size() > 4 && lower.substr(lower.size() - 4) == L".url")) {
                continue;
            }

            const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const std::wstring cat = desktop_box_logic::ClassifyDesktopFileCategory(fname, isDir);
            BoxInstance* targetBox = workBox;
            if (cat == L"docs" && docsBox) targetBox = docsBox;
            else if (cat == L"media" && mediaBox) targetBox = mediaBox;

            // Organizing files is not an ownership-granting operation. Use the same
            // pinned directory and exact marker as drag/drop; never create a marker here.
            const std::wstring src = desk + L"\\" + fname;
            if (targetBox->storageOwnerVerified && targetBox->storageIdentity &&
                basket::Import({src}, targetBox->folderPath, targetBox->cfg.id, *targetBox->storageIdentity,
                               false, [&] { return fileOp.Stopping(); }) == 1) {
                ++totalMoved;
            } else {
                ++failed;
            }
        } while (FindNextFileW(hFind, &fd));
        if (GetLastError() != ERROR_NO_MORE_FILES) ++failed;
        FindClose(hFind);
    } else if (GetLastError() != ERROR_FILE_NOT_FOUND) {
        ++failed;
    }

    for (auto& b : m_boxes) {
        if (b) {
            RefreshBoxDirectory(*b, true);
            RedrawBox(*b);
        }
    }
    return totalMoved;
}

void DesktopBoxesWindow::DissolveBoxToDesktop(const std::wstring& boxId) {
    if (const auto* box = FindBoxById(boxId)) StartDissolve({{box->cfg.id, box->cfg.title}});
}

void DesktopBoxesWindow::DissolveAllBoxesToDesktop() {
    std::vector<basket::Request> targets;
    for (const auto& box : m_boxes) if (box) targets.push_back({box->cfg.id, box->cfg.title});
    StartDissolve(std::move(targets));
}

void DesktopBoxesWindow::DissolveAllBoxesToDesktop(const DockConfig& config) {
    // Settings can dissolve while the module is disabled. Never temporarily create
    // real windows or copy the whole live config to a background thread.
    std::vector<basket::Request> targets;
    for (const auto& box : config.desktopBoxes)
        targets.push_back({box.id, box.title, std::nullopt, !box.pendingStorageRename.empty()});
    StartDissolve(std::move(targets));
}

LRESULT CALLBACK DesktopBoxesWindow::DissolveWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    if (msg == WM_TIMER && wp == kTimerDissolve) {
        auto* self = reinterpret_cast<DesktopBoxesWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && !self->m_dispatchDepth && !self->m_stopping) self->FinishDissolve();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void DesktopBoxesWindow::StartDissolve(std::vector<basket::Request> targets) {
    if (m_stopping || m_dissolve.Busy() || targets.empty() || !m_callbacks.onBoxesDissolved) return;
    BoxDispatch dispatch(m_dispatchDepth);
    const auto count = targets.size();
    const bool editing = std::any_of(targets.begin(), targets.end(), [&](const auto& request) {
        if (std::count_if(m_boxes.begin(), m_boxes.end(), [&](const auto& item) {
                return item && item->cfg.id == request.id;
            }) > 1) return true; // ambiguous legacy ID: never act on the wrong window
        const auto* box = FindBoxById(request.id);
        return box && (box->renaming || box->resizing || box->draggingMove || box->draggingItem ||
                       box->pressedItemIdx >= 0 || box->cfg.title != request.title);
    });
    if (editing || m_fileOps->load()) {
        m_callbacks.onBoxesDissolved({}, count);
        return;
    }
    for (auto& target : targets) {
        if (const auto* box = FindBoxById(target.id)) {
            if (box->storageOwnerVerified) target.expectedStorage = box->storageIdentity;
            target.requireBoundMarker = true;
        }
    }
    if (!m_dissolveWindow) {
        WNDCLASSW wc{};
        wc.hInstance = m_hInst;
        wc.lpfnWndProc = &DesktopBoxesWindow::DissolveWndProc;
        wc.lpszClassName = kDissolveClass;
        RegisterClassW(&wc);
        m_dissolveWindow = CreateWindowExW(0, kDissolveClass, L"", 0, 0, 0, 0, 0,
                                           HWND_MESSAGE, nullptr, m_hInst, this);
    }
    if (!m_dissolveWindow || !SetTimer(m_dissolveWindow, kTimerDissolve, 100, nullptr)) {
        m_callbacks.onBoxesDissolved({}, count);
        return;
    }

    const auto resolve = [] { return basket::Roots{BoxesStorageRootDir(), DesktopRootDir()}; };
    const auto notify = [](const std::wstring& desktop) {
        if (Str::EnvVar(L"MACDOCK_TEST_BOXES") != L"1")
            SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, desktop.c_str(), nullptr);
    };
    if (!m_dissolve.Start(std::move(targets), resolve, notify)) {
        KillTimer(m_dissolveWindow, kTimerDissolve);
        m_callbacks.onBoxesDissolved({}, count);
        return;
    }
    std::vector<std::wstring> redraw;
    for (const auto& box : m_boxes) if (box && m_dissolve.Contains(box->cfg.id)) redraw.push_back(box->cfg.id);
    for (const auto& id : redraw) if (auto* box = FindBoxById(id)) RedrawBox(*box);
}

void DesktopBoxesWindow::FinishDissolve() {
    const auto batch = m_dissolve.Take();
    if (!batch) return;
    BoxDispatch dispatch(m_dispatchDepth);
    KillTimer(m_dissolveWindow, kTimerDissolve);
    std::vector<basket::Request> removed;
    std::vector<std::unique_ptr<BoxInstance>> retired;
    std::vector<std::wstring> failed;
    for (size_t i = 0; i < batch->targets.size(); ++i) {
        const auto& request = batch->targets[i];
        const auto& result = batch->results[i];
        if (!result.removed) {
            failed.push_back(request.id);
            LOG(L"Dissolve: retained box index=%zu moved=%zu failed=%zu err=%lu",
                i, result.moved, result.failed, result.error);
            continue;
        }
        removed.push_back(request);
        const auto it = std::find_if(m_boxes.begin(), m_boxes.end(), [&](const auto& box) {
            return box && box->cfg.id == request.id && box->cfg.title == request.title;
        });
        if (it == m_boxes.end()) continue;
        retired.push_back(std::move(*it));
        m_boxes.erase(it);
    }
    if (m_boxes.empty() && failed.empty()) m_enabled = false;

    // Never retain a reference/iterator into m_boxes over any reentrant call. The callback
    // merges successful identities into the *current* config and queues one asynchronous save.
    // A nested timer must not recreate a directory between config publication and destruction.
    for (auto& box : retired) DetachBox(*box);
    m_callbacks.onBoxesDissolved(removed, m_stopping ? 0 : failed.size());
    for (auto& box : retired) DestroyBox(*box);
    if (!m_stopping) {
        // Leave enumeration and icon refresh to the existing change-detecting timer.
        for (const auto& id : failed) if (auto* box = FindBoxById(id)) RedrawBox(*box);
    }
}

void DesktopBoxesWindow::ShutdownDissolve() {
    if (std::exchange(m_stopping, true)) return;
    m_fileOps.reset(); // Stop detached imports between files; do not pump a blocking join on UI.
    if (!m_dispatchDepth && m_dissolve.Ready()) FinishDissolve();
    m_dissolve.Cancel();
    if (m_dissolveWindow) {
        KillTimer(m_dissolveWindow, kTimerDissolve);
        SetWindowLongPtrW(m_dissolveWindow, GWLP_USERDATA, 0);
        DestroyWindow(std::exchange(m_dissolveWindow, nullptr));
    }
}

void DesktopBoxesWindow::ShowBoxContextMenu(BoxInstance& box, int itemIdx, int screenX, int screenY) {
    if (!m_contextMenu || m_stopping || m_dissolve.Contains(box.cfg.id)) return;

    std::vector<ContextMenuItem> menu;
    if (itemIdx >= 0 && static_cast<size_t>(itemIdx) < box.items.size()) {
        const auto& it = box.items[itemIdx];
        menu = {
            {kCmdItemOpen, L"打开「" + it.name + L"」", true, false, false, false},
            {kCmdItemReveal, L"在资源管理器中显示", true, false, false, false},
            {kCmdItemMoveDesktop, L"移回桌面原处", true, false, false, false},
            ContextMenuItem::Separator(),
            {kCmdItemTrash, L"移到废纸篓", true, false, true, false},
        };
    } else {
        menu = {
            {kCmdBoxRename, L"✏️ 自定义重命名收纳筐…", true, false, false, false},
            {kCmdBoxToggleCollapse,
             box.cfg.collapsed ? L"▾ 原地展开文件夹收纳筐" : L"▴ 原地卷起为毛玻璃标题栏胶囊 (Pecofence)", true,
             box.cfg.collapsed, false, false},
            {kCmdBoxOpenFolder, L"在资源管理器打开「" + box.cfg.title + L"」", true, false, false, false},
            {kCmdBoxAddFiles, L"选择文件放入此收纳筐…", true, false, false, false},
            {kCmdBoxAutoOrganize, L"✦ 一键归类桌面散落文件", true, false, false, false},
            {kCmdBoxNewBox, L"➕ 新建桌面文件收纳筐", true, false, false, false},
            ContextMenuItem::Separator(),
            {kCmdBoxSortSmart, L"✦ 排序：智能排序（常用软件优先）", true, box.sortMode == 0, false, false},
            {kCmdBoxSortName, L"⇅ 排序：按名称（自然序）", true, box.sortMode == 1, false, false},
            {kCmdBoxSortTime, L"⇅ 排序：按修改时间（最新优先）", true, box.sortMode == 2, false, false},
            {kCmdBoxSortType, L"⇅ 排序：按文件类型归类", true, box.sortMode == 3, false, false},
            ContextMenuItem::Separator(),
            {kCmdBoxAccentBlue, L"配色：Sequoia 海湾蓝", true, box.cfg.accent == L"blue", false, false},
            {kCmdBoxAccentAmber, L"配色：Sonoma 琥珀金", true, box.cfg.accent == L"amber", false, false},
            {kCmdBoxAccentEmerald, L"配色：翡翠森林绿", true, box.cfg.accent == L"emerald", false, false},
            {kCmdBoxAccentPurple, L"配色：极光星云紫", true, box.cfg.accent == L"purple", false, false},
            {kCmdBoxAccentGraphite, L"配色：深空石墨灰", true, box.cfg.accent == L"graphite", false, false},
            ContextMenuItem::Separator(),
            {kCmdBoxSettings, L"桌面收纳筐与小组件设置…", true, false, false, false},
            // 支持随时删除单个或最后一个桌面文件收纳筐，所有文件 100% 无损移回桌面！
            {kCmdBoxDissolve, L"🗑 删除此收纳筐（文件无损放回桌面）", true, false, true, false},
        };
        if (m_boxes.size() > 1) {
            menu.push_back(
                {kCmdBoxDissolveAll, L"🗑 删除全部桌面收纳筐（关闭收纳筐）", true, false, true, false});
        }
    }

    const std::wstring boxId = box.cfg.id;
    const std::wstring itemPath =
        (itemIdx >= 0 && static_cast<size_t>(itemIdx) < box.items.size()) ? box.items[itemIdx].fullPath : L"";
    const auto itemIdentity = ItemIdentityAt(itemPath);
    const auto generation = box.dropGeneration;
    const auto menuTitle = box.cfg.title;
    const auto menuStorage = box.storageIdentity;
    const Theme menuTheme = box.effectiveDark ? Theme::Dark(true) : Theme::Light(true);
    const float menuDpi = (box.instDpiScale >= 0.5f) ? box.instDpiScale : m_dpiScale;
    m_contextMenu->Show(screenX, screenY, menu, menuTheme, menuDpi,
                        [this, boxId, itemPath, itemIdentity, generation, menuTitle, menuStorage](int cmd) {
                            BoxDispatch dispatch(m_dispatchDepth);
                            BoxInstance* boxPtr = FindBoxById(boxId);
                            if (!boxPtr || m_stopping || m_configurationPending || m_dissolve.Contains(boxId) ||
                                boxPtr->dropGeneration != generation || boxPtr->cfg.title != menuTitle ||
                                boxPtr->storageIdentity != menuStorage) return;
                            if (cmd >= kCmdItemOpen && cmd <= kCmdItemTrash) {
                                if (boxPtr->folderPath.empty() || !itemIdentity ||
                                    std::none_of(boxPtr->items.begin(), boxPtr->items.end(),
                                                 [&](const auto& item) { return item.fullPath == itemPath; }) ||
                                    ItemIdentityAt(itemPath) != itemIdentity) return;
                            }

                            switch (cmd) {
                                case kCmdItemOpen:
                                    if (!itemPath.empty() && PathExistsAny(itemPath)) {
                                        for (size_t idx = 0; idx < boxPtr->items.size(); ++idx) {
                                            if (_wcsicmp(boxPtr->items[idx].fullPath.c_str(), itemPath.c_str()) == 0) {
                                                RecordItemLaunch(*boxPtr, idx);
                                                break;
                                            }
                                        }
                                        if (!m_stopping && !m_configurationPending && !m_dissolve.Contains(boxId) &&
                                            FindBoxById(boxId) == boxPtr && boxPtr->dropGeneration == generation &&
                                            boxPtr->storageIdentity == menuStorage && boxPtr->cfg.title == menuTitle &&
                                            ItemIdentityAt(itemPath) == itemIdentity) {
                                            Launcher::Launch(itemPath);
                                        }
                                    }
                                    break;
                                case kCmdItemReveal:
                                    if (!itemPath.empty() && PathExistsAny(itemPath)) {
                                        Launcher::OpenFileLocation(itemPath);
                                    }
                                    break;
                                case kCmdItemMoveDesktop:
                                    if (!itemPath.empty()) {
                                        MoveItemBackToDesktopByPath(*boxPtr, itemPath, *itemIdentity);
                                    }
                                    break;
                                case kCmdItemTrash:
                                    if (!itemPath.empty() && PathExistsAny(itemPath)) {
                                        BoxFileOp fileOp(m_fileOps);
                                        const HWND ownerHwnd = boxPtr->hwnd;
                                        Launcher::MoveFilesToRecycleBin({itemPath}, ownerHwnd);
                                        // BUG-P0-13：SHFileOperationW 模态返回后必须重新按 boxId 校验存活，绝不解引用旧指针！
                                        if (BoxInstance* live = FindBoxById(boxId)) {
                                            RefreshBoxDirectory(*live, true);
                                            RedrawBox(*live);
                                        }
                                    }
                                    break;
                                case kCmdBoxOpenFolder:
                                    if (!boxPtr->folderPath.empty()) Launcher::Launch(boxPtr->folderPath);
                                    break;
                                case kCmdBoxAddFiles: {
                                    if (!boxPtr->storageOwnerVerified || !menuStorage || boxPtr->renaming) return;
                                    std::vector<wchar_t> buf(16384, L'\0');
                                    OPENFILENAMEW ofn{};
                                    ofn.lStructSize = sizeof(ofn);
                                    ofn.hwndOwner = boxPtr->hwnd;
                                    ofn.lpstrFilter = L"所有文件 (*.*)\0*.*\0";
                                    ofn.lpstrFile = buf.data();
                                    ofn.nMaxFile = static_cast<DWORD>(buf.size());
                                    ofn.lpstrTitle = L"选择要移入此收纳框的文件（可多选）";
                                    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_ALLOWMULTISELECT |
                                                OFN_EXPLORER | OFN_NOCHANGEDIR;
                                    if (GetOpenFileNameW(&ofn)) {
                                        std::vector<std::wstring> sel;
                                        const wchar_t* p = buf.data();
                                        std::wstring first = p;
                                        p += first.size() + 1;
                                        if (*p == L'\0') {
                                            sel.push_back(first);
                                        } else {
                                            while (*p != L'\0') {
                                                std::wstring leaf = p;
                                                // 驱动器根目录（如 C:\）使用 JoinPathSafe 避免拼出 C:\\file 双反斜杠
                                                sel.push_back(desktop_file_ops::JoinPathSafe(first, leaf));
                                                p += leaf.size() + 1;
                                            }
                                        }
                                        // BUG-P0-13：GetOpenFileNameW 模态返回后必须重新按 boxId 查找存活实例！
                                        if (BoxInstance* live = FindBoxById(boxId);
                                            live && live->dropGeneration == generation && live->cfg.title == menuTitle &&
                                            live->storageOwnerVerified && live->storageIdentity == menuStorage && !live->renaming &&
                                            !m_stopping && !m_configurationPending && !m_dissolve.Contains(boxId)) {
                                            ImportFilesIntoBox(*live, sel, false);
                                        }
                                    }
                                    break;
                                }
                                case kCmdBoxAutoOrganize: {
                                    DockConfig dummy;
                                    for (const auto& b : m_boxes) {
                                        if (b) dummy.desktopBoxes.push_back(b->cfg);
                                    }
                                    size_t failed = 0;
                                    AutoOrganizeDesktopFiles(dummy, failed);
                                    if (failed) {
                                        MessageBoxW(nullptr, L"部分项目未能归类，请检查桌面和收纳筐中的文件。",
                                                    L"MacDock 桌面收纳筐", MB_OK | MB_ICONWARNING);
                                    }
                                    break;
                                }
                                case kCmdBoxNewBox: {
                                    const int nextNum = static_cast<int>(m_boxes.size()) + 1;
                                    static const wchar_t* kAccs[] = {L"blue", L"amber", L"emerald", L"purple", L"graphite"};
                                    DesktopBoxConfig nb;
                                    nb.id = NewBoxId();
                                    nb.title = L"桌面收纳筐 " + std::to_wstring(nextNum);
                                    nb.width = 280.0f;
                                    nb.height = 236.0f;
                                    nb.x = std::max(80.0f, m_monWidthDip - 300.0f - static_cast<float>((nextNum - 1) % 3) * 296.0f);
                                    nb.y = 64.0f + static_cast<float>((nextNum - 1) / 3) * 256.0f;
                                    nb.accent = kAccs[(nextNum - 1) % ARRAYSIZE(kAccs)];
                                    CreateBoxInstance(nb);
                                    PersistAllBoxes(nb.id);
                                    break;
                                }
                                case kCmdBoxRename:
                                    BeginBoxRename(*boxPtr);
                                    break;
                                case kCmdBoxToggleCollapse:
                                    ToggleBoxCollapsed(*boxPtr);
                                    break;
                                case kCmdBoxSortSmart:
                                case kCmdBoxSortName:
                                case kCmdBoxSortTime:
                                case kCmdBoxSortType:
                                    boxPtr->sortMode = cmd - kCmdBoxSortSmart;
                                    boxPtr->cfg.sortMode = boxPtr->sortMode;
                                    ResortVisibleItems(*boxPtr);
                                    RedrawBox(*boxPtr);
                                    PersistAllBoxes();
                                    break;
                                case kCmdBoxAccentBlue:
                                case kCmdBoxAccentAmber:
                                case kCmdBoxAccentEmerald:
                                case kCmdBoxAccentPurple:
                                case kCmdBoxAccentGraphite: {
                                    static const wchar_t* kNames[] = {L"blue", L"amber", L"emerald", L"purple",
                                                                      L"graphite"};
                                    boxPtr->cfg.accent = kNames[cmd - kCmdBoxAccentBlue];
                                    RedrawBox(*boxPtr);
                                    PersistAllBoxes();
                                    break;
                                }
                                case kCmdBoxDissolve:
                                    DissolveBoxToDesktop(boxId);
                                    break;
                                case kCmdBoxDissolveAll:
                                    DissolveAllBoxesToDesktop();
                                    break;
                                case kCmdBoxSettings:
                                    if (m_callbacks.onOpenBoxSettings) m_callbacks.onOpenBoxSettings();
                                    break;
                            }
                        }, ContextMenuSource::DesktopBox);
}

LRESULT CALLBACK DesktopBoxesWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    BoxInstance* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<BoxInstance*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<BoxInstance*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        g_renameHadForeground.erase(hwnd);
        if (self) self->hwnd = nullptr;
    }
    if (!self || !self->owner) return DefWindowProcW(hwnd, msg, wParam, lParam);
    BoxDispatch dispatch(self->owner->m_dispatchDepth);
    return self->owner->HandleMessage(hwnd, *self, msg, wParam, lParam);
}

LRESULT DesktopBoxesWindow::HandleMessage(HWND hwnd, BoxInstance& box, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (m_stopping) return DefWindowProcW(hwnd, msg, wParam, lParam);
    if (m_dissolve.Contains(box.cfg.id) && (msg == WM_TIMER || (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
        (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) || msg == kMsgBoxDropCompleted ||
        msg == kMsgBoxReturnCompleted)) return 0;
    const float instScale = (box.instDpiScale >= 0.5f) ? box.instDpiScale : m_dpiScale;
    const float padDip = box.glass.ShadowPadPx() / instScale;
    switch (msg) {
        case WM_DPICHANGED: {
            box.itemClick.reset();
            ++box.itemEpoch;
            const float newScale = static_cast<float>(HIWORD(wParam)) / 96.0f;
            if (newScale >= 0.5f && std::fabs(newScale - box.instDpiScale) > 0.01f) {
                box.instDpiScale = newScale;
                box.instMonitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                box.cfg.monitorId = QueryMonitorDeviceIdForBox(box.instMonitor);
                if (const auto* suggested = reinterpret_cast<const RECT*>(lParam)) {
                    const int padPx = static_cast<int>(std::lround(kShadowPadDip * newScale));
                    box.cfg.x = static_cast<float>(suggested->left + padPx - m_monLeftPx) / newScale;
                    box.cfg.y = static_cast<float>(suggested->top + padPx - m_monTopPx) / newScale;
                }
                RebuildBoxFonts(box);
                ApplyBoxWindowGeometry(box, true);
            }
            return 0;
        }
        case kMsgBoxReturnCompleted:
            if (static_cast<UINT_PTR>(lParam) != box.dropGeneration) return 0;
            if (wParam != 2) {
                RefreshBoxDirectory(box, true);
                RedrawBox(box);
            }
            if (wParam && box.returnNotice.expired()) {
                // Modal dispatch may retire/rebind the box. No reference is used after the call.
                const auto notice = std::make_shared<int>(0);
                box.returnNotice = notice;
                MessageBoxW(hwnd, wParam == 2 ? L"正在处理其他文件，请稍后再试。"
                                              : L"未能完整移回桌面。请核对收纳筐和桌面文件后再试。",
                            L"MacDock 桌面收纳筐", MB_OK | MB_ICONWARNING);
            }
            return 0;
        case kMsgBoxDropCompleted:
            if (static_cast<UINT_PTR>(lParam) != box.dropGeneration) return 0;
            RefreshBoxDirectory(box, true);
            RedrawBox(box);
            if (wParam) {
                MessageBoxW(hwnd, L"部分项目未能完整导入。请检查原目录和收纳筐，确认文件位置后再重试。",
                            L"MacDock 桌面收纳筐", MB_OK | MB_ICONWARNING);
            }
            return 0;
        case kMsgBoxRenameFailed:
            MessageBoxW(hwnd,
                        wParam ? L"目录已改名，但配置尚未保存，原位置也已被占用。请保留两处目录并检查存储空间和写入权限。"
                               : L"收纳筐未改名。请检查文件占用、目录归属和配置写入权限，稍后重试。",
                        L"MacDock 桌面收纳筐", MB_OK | MB_ICONWARNING);
            return 0;

        case WM_APP + 20: {
            if (wParam == 1 && !box.renaming) {
                BeginBoxRename(box);
            }
            const int padInt = static_cast<int>(std::lround(box.glass.ShadowPadPx())) & 0xFF;
            const int s0 = static_cast<int>(box.renameEdit.SelStart()) & 0xFF;
            const int s1 = static_cast<int>(box.renameEdit.SelEnd()) & 0xFF;
            return static_cast<LRESULT>((box.renaming ? 1 : 0) | (s0 << 8) | (s1 << 16) | (padInt << 24));
        }

        case WM_MOUSEACTIVATE:
            return box.renaming ? MA_ACTIVATE : MA_NOACTIVATE;

        case WM_KILLFOCUS:
            box.itemClick.reset();
            if (box.pressedItemIdx >= 0) ++box.itemEpoch;
            return 0;

        case WM_ACTIVATE:
            if (LOWORD(wParam) != WA_INACTIVE && box.renaming) {
                if (GetForegroundWindow() == hwnd) {
                    g_renameHadForeground[hwnd] = true;
                }
            } else if (LOWORD(wParam) == WA_INACTIVE && box.renaming && !box.enteringRename) {
                const HWND nextActive = reinterpret_cast<HWND>(lParam);
                const bool switchedToSameThreadWnd = (nextActive != nullptr && nextActive != hwnd);
                const auto itFg = g_renameHadForeground.find(hwnd);
                const bool hadRealFg = (itFg != g_renameHadForeground.end() && itFg->second);
                if (switchedToSameThreadWnd || (hadRealFg && GetForegroundWindow() != hwnd)) {
                    CommitBoxRename(box, true);
                }
            }
            return 0;

        case WM_CANCELMODE:
            ++box.itemEpoch;
            box.itemPress.reset();
            box.itemClick.reset();
            if (box.pressedItemIdx >= 0) box.pressedItemIdx = kCancelledItemPress;
            return DefWindowProcW(hwnd, msg, wParam, lParam);

        case WM_CAPTURECHANGED:
            if (box.pressedItemIdx >= 0) ++box.itemEpoch;
            box.itemPress.reset();
            box.selectingRename = false;
            box.draggingMove = false;
            box.movedDuringDrag = false;
            box.resizing = false;
            box.resizeEdge = desktop_box_logic::BoxResizeEdge::None;
            box.pressedItemIdx = -1;
            box.draggingItem = false;
            if (box.magnetSnapped) {
                box.magnetSnapped = false;
                RedrawBox(box);
            }
            return 0;

        case WM_WINDOWPOSCHANGING: {
            // Item 2 & Item 19：仅在涉及 Z-Order 变更时精确钳制在桌面层正上方、所有普通应用窗口下方（重命名焦点态除外）
            auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
            if (wp && !box.renaming && (wp->flags & SWP_NOZORDER) == 0) {
                wp->hwndInsertAfter = desktop_zorder::ComputeDesktopAnchorInsertAfter(hwnd);
            }
            return 0;
        }

        case WM_TIMER:
            if (wParam == kTimerBoxSync) {
                if (perf_state::ShouldSkipBackgroundTick()) return 0;
                const uint64_t prevSig = box.dirSignature;
                RefreshBoxDirectory(box, false);
                const bool contrastChanged = RefreshBoxAdaptiveContrast(box, false);
                if (box.dirSignature != prevSig || contrastChanged) {
                    RedrawBox(box);
                }
            } else if (wParam == kTimerBoxCaret && box.renaming) {
                box.renameCaretOn = !box.renameCaretOn;
                RedrawBox(box);
            }
            return 0;

        case WM_IME_SETCONTEXT:
            return DefWindowProcW(hwnd,msg,wParam,query_ime::InlineContext(lParam));

        case WM_IME_STARTCOMPOSITION:
            if (box.renaming) {
                if (HIMC himc = ImmGetContext(hwnd)) {
                    const float padPx = box.glass.ShadowPadPx();
                    const LONG cx = static_cast<LONG>(std::lround(padPx + 44.0f * instScale + box.renameCaretRes.caretRelX));
                    const LONG cy = static_cast<LONG>(std::lround(padPx + 34.0f * instScale));
                    COMPOSITIONFORM cf{};
                    cf.dwStyle = CFS_POINT;
                    cf.ptCurrentPos = {cx, cy};
                    ImmSetCompositionWindow(himc, &cf);
                    CANDIDATEFORM cand{};
                    cand.dwIndex = 0;
                    cand.dwStyle = CFS_CANDIDATEPOS;
                    cand.ptCurrentPos = {cx, cy};
                    ImmSetCandidateWindow(himc, &cand);
                    ImmReleaseContext(hwnd, himc);
                }
            }
            if (box.renaming) return 0;
            break;

        case WM_IME_COMPOSITION:
            if (box.renaming) {
                if (HIMC himc = ImmGetContext(hwnd)) {
                    if (lParam & GCS_COMPSTR) {
                        const LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
                        if (bytes > 0) {
                            std::wstring comp(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
                            ImmGetCompositionStringW(himc, GCS_COMPSTR, comp.data(), static_cast<DWORD>(bytes));
                            while (!comp.empty() && comp.back() == L'\0') comp.pop_back();
                            box.renameImeComp = std::move(comp);
                        } else {
                            box.renameImeComp.clear();
                        }
                        box.renameCaretOn = true;
                        RedrawBox(box);
                    }
                    if (lParam & GCS_RESULTSTR) {
                        box.renameImeComp.clear();
                    }
                    ImmReleaseContext(hwnd, himc);
                }
            }
            break;

        case WM_IME_ENDCOMPOSITION:
            if (box.renaming && !box.renameImeComp.empty()) {
                box.renameImeComp.clear();
                RedrawBox(box);
            }
            break;

        case WM_KEYDOWN:
            if (box.renaming) {
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                auto resetBoxCaret = [&]() {
                    box.renameCaretOn = true;
                    SetTimer(hwnd, kTimerBoxCaret, 520, nullptr);
                };
                if (wParam == VK_RETURN) {
                    CommitBoxRename(box, true);
                } else if (wParam == VK_ESCAPE) {
                    CommitBoxRename(box, false);
                } else if (ctrl && wParam == 'A') {
                    text_edit::SelectAll(box.renameDraft, box.renameEdit);
                    resetBoxCaret();
                    RedrawBox(box);
                } else if (ctrl && (wParam == 'C' || wParam == 'X') && box.renameEdit.HasSelection()) {
                    const std::wstring sel = text_edit::GetSelectedText(box.renameDraft, box.renameEdit);
                    if (sel.empty() || !clipboard_io::WriteText(hwnd, sel)) {
                        MessageBeep(MB_ICONWARNING);
                        return 0;
                    }
                    if (wParam == 'X' && text_edit::DeleteSelection(box.renameDraft, box.renameEdit)) {
                        resetBoxCaret();
                        RedrawBox(box);
                    }
                } else if (wParam == VK_LEFT) {
                    text_edit::MoveLeft(box.renameDraft, box.renameEdit, shift);
                    resetBoxCaret();
                    RedrawBox(box);
                } else if (wParam == VK_RIGHT) {
                    text_edit::MoveRight(box.renameDraft, box.renameEdit, shift);
                    resetBoxCaret();
                    RedrawBox(box);
                } else if (wParam == VK_HOME) {
                    text_edit::MoveHome(box.renameDraft, box.renameEdit, shift, false);
                    resetBoxCaret();
                    RedrawBox(box);
                } else if (wParam == VK_END) {
                    text_edit::MoveEnd(box.renameDraft, box.renameEdit, shift, false);
                    resetBoxCaret();
                    RedrawBox(box);
                } else if (wParam == VK_DELETE) {
                    if (text_edit::DeleteForward(box.renameDraft, box.renameEdit)) {
                        resetBoxCaret();
                        RedrawBox(box);
                    }
                } else if (wParam == VK_BACK) {
                    if (text_edit::Backspace(box.renameDraft, box.renameEdit)) {
                        resetBoxCaret();
                        RedrawBox(box);
                    }
                } else if (wParam == 'V' && ctrl) {
                    {
                        const auto piece = clipboard_io::ReadText(hwnd, 28);
                        if (!piece.empty() && text_edit::InsertText(box.renameDraft, box.renameEdit, piece, 28)) {
                            resetBoxCaret();
                            RedrawBox(box);
                        }
                    }
                }
                return 0;
            }
            break;

        case WM_CHAR:
            if (box.renaming) {
                const wchar_t ch = static_cast<wchar_t>(wParam);
                if (ch >= 32 && ch != 127) {
                    box.renameImeComp.clear();
                    if (text_edit::InsertChar(box.renameDraft, box.renameEdit, ch, 28)) {
                        box.renameCaretOn = true;
                        SetTimer(hwnd, kTimerBoxCaret, 520, nullptr);
                        RedrawBox(box);
                    }
                }
                return 0;
            }
            break;

        case WM_MOUSEWHEEL: {
            box.itemClick.reset();
            if (!box.cfg.collapsed && box.maxScrollDip > 0.5f) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                box.scrollDip =
                    mathx::Clamp(box.scrollDip - static_cast<float>(delta) * 0.42f, 0.0f, box.maxScrollDip);
                RedrawBox(box);
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (box.pressedItemIdx == kCancelledItemPress) return 0;
            if (box.selectingRename && box.renaming) {
                const float localX = static_cast<float>(GET_X_LPARAM(lParam)) / instScale - padDip;
                const float localY = static_cast<float>(GET_Y_LPARAM(lParam)) / instScale - padDip;
                const float effW = EffectiveWidthDip(box.cfg);
                const float rightLimitDip = std::max(96.0f, effW - 64.0f);
                IDWriteTextFormat* editFmt = box.titleEditFmt ? box.titleEditFmt.get() : box.titleFmt.get();
                if (m_gfx && m_gfx->DWriteFactory() && editFmt) {
                    const float relX = std::max(0.0f, (localX - 44.0f) * instScale + box.renameEdit.scrollX);
                    const float relY = std::max(0.0f, (localY - 7.5f) * instScale);
                    const float layW = std::max(32.0f, (rightLimitDip - 48.0f) * instScale);
                    const size_t hitPos = text_edit::HitTestCaretIndex(
                        m_gfx->DWriteFactory(), editFmt, box.renameDraft, layW, 25.0f * instScale, relX, relY, false);
                    if (box.renameEdit.caret != hitPos) {
                        box.renameEdit.caret = hitPos;
                        box.renameCaretOn = true;
                        SetTimer(hwnd, kTimerBoxCaret, 520, nullptr);
                        RedrawBox(box);
                    }
                }
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return 0;
            }
            if (box.resizing) {
                POINT pt{};
                GetCursorPos(&pt);
                const float dxDip = static_cast<float>(pt.x - box.dragStartScreen.x) / instScale;
                const float dyDip = static_cast<float>(pt.y - box.dragStartScreen.y) / instScale;
                auto nextRc = desktop_box_logic::ApplyBoxResizeDelta(
                    box.resizeStartDip, dxDip, dyDip, box.resizeEdge);
                // 模块6 #1：按收纳盒自身所在屏幕 rcWork + instScale 钳制，彻底根治负坐标/右侧副屏拉伸 1px 弹回主屏！
                MONITORINFO rmi{sizeof(rmi)};
                HMONITOR curMon = box.instMonitor ? box.instMonitor : m_monitor;
                if (!GetMonitorInfoW(curMon, &rmi)) {
                    GetMonitorInfoW(m_monitor, &rmi);
                }
                const float wkL = static_cast<float>(rmi.rcWork.left - m_monLeftPx) / instScale;
                const float wkT = static_cast<float>(rmi.rcWork.top - m_monTopPx) / instScale;
                const float wkR = static_cast<float>(rmi.rcWork.right - m_monLeftPx) / instScale;
                const float wkB = static_cast<float>(rmi.rcWork.bottom - m_monTopPx) / instScale;
                const float monWDip = std::max(320.0f, wkR - wkL);
                const float monHDip = std::max(240.0f, wkB - wkT);
                nextRc.w = std::min(nextRc.w, std::max(200.0f, monWDip - 12.0f));
                nextRc.h = std::min(nextRc.h, std::max(140.0f, monHDip - 16.0f));
                nextRc.x = mathx::Clamp(nextRc.x, wkL + 6.0f, std::max(wkL + 6.0f, wkR - nextRc.w - 6.0f));
                nextRc.y = mathx::Clamp(nextRc.y, wkT + 8.0f, std::max(wkT + 8.0f, wkB - nextRc.h - 8.0f));
                if (std::fabs(nextRc.w - box.cfg.width) > 0.5f ||
                    std::fabs(nextRc.h - box.cfg.height) > 0.5f ||
                    std::fabs(nextRc.x - box.cfg.x) > 0.5f ||
                    std::fabs(nextRc.y - box.cfg.y) > 0.5f) {
                    box.cfg.x = nextRc.x;
                    box.cfg.y = nextRc.y;
                    box.cfg.width = nextRc.w;
                    if (!box.cfg.collapsed) box.cfg.height = nextRc.h;
                    ApplyBoxWindowGeometry(box, true);
                }
                SetCursor(LoadCursorW(nullptr, CursorForResizeEdge(box.resizeEdge)));
                return 0;
            }

            if (box.pressedItemIdx >= 0) {
                POINT pt{};
                if (!(wParam & MK_LBUTTON) || GetCapture() != hwnd || !GetCursorPos(&pt)) {
                    box.itemPress.reset();
                    box.pressedItemIdx = kCancelledItemPress;
                    if (GetCapture() == hwnd) ReleaseCapture();
                    return 0;
                }
                if (!box.draggingItem &&
                    (std::abs(pt.x - box.dragStartScreen.x) >= 7 ||
                     std::abs(pt.y - box.dragStartScreen.y) >= 7)) {
                    const int dragIdx = box.pressedItemIdx;
                    const auto bound = std::exchange(box.itemPress, std::nullopt);
                    box.pressedItemIdx = -1;
                    box.draggingItem = false;
                    if (ReleaseCapture() && bound && MatchesItem(box, *bound, dragIdx)) {
                        BoxFileOp fileOp(m_fileOps);
                        const std::wstring dragPath = bound->path;
                        const std::wstring selfBoxId = box.cfg.id;
                        // UX-05：走标准 OLE DoDragDrop(CF_HDROP)，完整支持拖进微信/浏览器/资源管理器/另一收纳盒！
                        winrt::com_ptr<IDataObject> dataObj = CreateShellDataObjectForPath(hwnd, dragPath);
                        if (dataObj && MatchesItem(box, *bound, dragIdx)) {
                            auto* dropSrc = new BoxOleDropSource();
                            DWORD effect = DROPEFFECT_NONE;
                            const auto before = DockDropTarget::HandledSequence();
                            const HRESULT dragHr = DoDragDrop(dataObj.get(), dropSrc,
                                                              DROPEFFECT_COPY | DROPEFFECT_MOVE, &effect);
                            // NONE is also the safe physical result of a target-managed move.
                            // Do not re-move an accepted, pending, or declined internal drop.
                            const bool backToDesktop = dragHr == DRAGDROP_S_DROP && effect == DROPEFFECT_NONE &&
                                DockDropTarget::HandledSequence() == before && dropSrc->StillOnDesktop();
                            dropSrc->Release();

                            if (BoxInstance* liveSelf = FindBoxById(selfBoxId);
                                liveSelf == &box && !m_stopping && !m_configurationPending) {
                                if (backToDesktop && MatchesItem(*liveSelf, *bound, -1))
                                    MoveItemBackToDesktopByPath(*liveSelf, dragPath, bound->item);
                                RefreshBoxDirectory(*liveSelf, true);
                                RedrawBox(*liveSelf);
                            }
                        }
                    }
                }
                return 0;
            }

            if (box.draggingMove) {
                POINT pt{};
                GetCursorPos(&pt);
                if (std::abs(pt.x - box.dragStartScreen.x) >= 5 ||
                    std::abs(pt.y - box.dragStartScreen.y) >= 5) {
                    box.movedDuringDrag = true;
                }
                if (box.movedDuringDrag) {
                    HMONITOR targetMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
                    const float newScale = QueryMonitorDpiScaleForBox(targetMon, box.instDpiScale);
                    if (targetMon != box.instMonitor || std::fabs(newScale - box.instDpiScale) > 0.01f) {
                        box.instMonitor = targetMon;
                        box.instDpiScale = newScale;
                        box.cfg.monitorId = QueryMonitorDeviceIdForBox(targetMon);
                        RebuildBoxFonts(box);
                        Theme boxTheme = m_resolvedTheme;
                        boxTheme.dark = box.effectiveDark;
                        box.glass.ConfigureCard(EffectiveWidthDip(box.cfg), EffectiveHeightDip(box.cfg),
                                                kShadowPadDip, box.cfg.collapsed ? 15.0f : m_cornerRadiusDip,
                                                box.instDpiScale, boxTheme, m_blurSigmaDip, m_tintAlpha, true);
                        RefreshBoxDirectory(box, true);
                        RedrawBox(box);
                    }
                    const float s = box.instDpiScale;
                    const int padPx = static_cast<int>(box.glass.ShadowPadPx());
                    int newWinX = pt.x - box.moveWindowOffset.x;
                    int newWinY = pt.y - box.moveWindowOffset.y;
                    MONITORINFO tmi{sizeof(tmi)};
                    GetMonitorInfoW(box.instMonitor ? box.instMonitor : m_monitor, &tmi);
                    const float effW = EffectiveWidthDip(box.cfg);
                    const float effH = EffectiveHeightDip(box.cfg);
                    const float wkL = static_cast<float>(tmi.rcWork.left - m_monLeftPx) / s;
                    const float wkT = static_cast<float>(tmi.rcWork.top - m_monTopPx) / s;
                    const float wkR = static_cast<float>(tmi.rcWork.right - m_monLeftPx) / s;
                    const float wkB = static_cast<float>(tmi.rcWork.bottom - m_monTopPx) / s;
                    float candX = static_cast<float>(newWinX + padPx - m_monLeftPx) / s;
                    float candY = static_cast<float>(newWinY + padPx - m_monTopPx) / s;

                    // BUG-3 修复：重新接入屏幕边缘（0px 紧贴 + 16 DIP 安全区）及相邻收纳筐磁吸对齐（按住 Alt 键可临时跳过磁吸自由微调）
                    std::vector<desktop_box_logic::BoxRectDip> otherBoxes;
                    otherBoxes.reserve(m_boxes.size());
                    const HMONITOR curMon = box.instMonitor ? box.instMonitor : m_monitor;
                    for (const auto& other : m_boxes) {
                        if (!other || other.get() == &box || !other->hwnd || !IsWindowVisible(other->hwnd)) continue;
                        const HMONITOR otherMon = other->instMonitor ? other->instMonitor : m_monitor;
                        if (otherMon != curMon) continue;
                        otherBoxes.push_back({other->cfg.x, other->cfg.y,
                                              EffectiveWidthDip(other->cfg), EffectiveHeightDip(other->cfg)});
                    }

                    bool snapped = false;
                    if ((GetKeyState(VK_MENU) & 0x8000) == 0) {
                        snapped = desktop_box_logic::SnapBoxMovePositionInWorkArea(
                            candX, candY, effW, effH, wkL, wkT, wkR, wkB, otherBoxes, 16.0f);
                    } else {
                        candX = std::clamp(candX, wkL, std::max(wkL, wkR - effW));
                        candY = std::clamp(candY, wkT, std::max(wkT, wkB - effH));
                    }
                    if (snapped != box.magnetSnapped) {
                        box.magnetSnapped = snapped;
                        RedrawBox(box);
                    }
                    box.cfg.x = candX;
                    box.cfg.y = candY;
                    box.cfg.monitorId = QueryMonitorDeviceIdForBox(box.instMonitor);
                    newWinX = m_monLeftPx + static_cast<int>(std::lround(candX * s)) - padPx;
                    newWinY = m_monTopPx + static_cast<int>(std::lround(candY * s)) - padPx;
                    // 拖动期传 SWP_NOZORDER | SWP_NOSENDCHANGING，杜绝 240Hz Z-Order 全桌面扫描风暴
                    SetWindowPos(hwnd, nullptr, newWinX, newWinY, 0, 0,
                                 SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSENDCHANGING);
                }
                return 0;
            }

            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);

            const float localX = static_cast<float>(GET_X_LPARAM(lParam)) / instScale - padDip;
            const float localY = static_cast<float>(GET_Y_LPARAM(lParam)) / instScale - padDip;

            const float effW = EffectiveWidthDip(box.cfg);
            const float effH = EffectiveHeightDip(box.cfg);
            if (box.renaming) {
                const float rightLimitDip = std::max(96.0f, effW - 64.0f);
                const int hitHdrRen = HitTestHeaderButton(box, localX, localY);
                if (hitHdrRen != box.hoverHeaderBtn) {
                    box.hoverHeaderBtn = hitHdrRen;
                    RedrawBox(box);
                }
                if (hitHdrRen > 0) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                } else if (localX >= 36.0f && localX <= rightLimitDip && localY >= 5.0f && localY <= 35.0f) {
                    SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                } else {
                    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                }
                return 0;
            }
            const auto edge =
                desktop_box_logic::HitTestResizeEdge(localX, localY, effW, effH, box.cfg.collapsed);

            if (edge != desktop_box_logic::BoxResizeEdge::None) {
                SetCursor(LoadCursorW(nullptr, CursorForResizeEdge(edge)));
                if (box.hoverItemIdx != -1 || box.hoverHeaderBtn != 0) {
                    box.hoverItemIdx = -1;
                    box.hoverHeaderBtn = 0;
                    RedrawBox(box);
                }
                return 0;
            }

            const int hitHdr = HitTestHeaderButton(box, localX, localY);
            const int hitItem = (hitHdr == 0 && !box.cfg.collapsed) ? HitTestFileItem(box, localX, localY) : -1;
            SetCursor(LoadCursorW(nullptr, (hitHdr > 0 || hitItem >= 0 || box.cfg.collapsed) ? IDC_HAND : IDC_ARROW));
            if (hitHdr != box.hoverHeaderBtn || hitItem != box.hoverItemIdx) {
                box.hoverHeaderBtn = hitHdr;
                box.hoverItemIdx = hitItem;
                RedrawBox(box);
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            if (box.hoverItemIdx != -1 || box.hoverHeaderBtn != 0 || box.hoverCollapsed) {
                box.hoverItemIdx = -1;
                box.hoverHeaderBtn = 0;
                box.hoverCollapsed = false;
                RedrawBox(box);
            }
            return 0;

        case WM_LBUTTONDBLCLK: {
            const float localX = static_cast<float>(GET_X_LPARAM(lParam)) / instScale - padDip;
            const float localY = static_cast<float>(GET_Y_LPARAM(lParam)) / instScale - padDip;
            if (box.renaming) {
                const float effW = EffectiveWidthDip(box.cfg);
                const float rightLimitDip = std::max(96.0f, effW - 64.0f);
                if (localX >= 36.0f && localX <= rightLimitDip && localY >= 5.0f && localY <= 35.0f) {
                    text_edit::SelectAll(box.renameDraft, box.renameEdit);
                    box.renameCaretOn = true;
                    SetTimer(hwnd, kTimerBoxCaret, 520, nullptr);
                    SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                    RedrawBox(box);
                }
                return 0;
            }
            if (box.cfg.collapsed) {
                ToggleBoxCollapsed(box);
                return 0;
            }
            if (localY >= 0.0f && localY <= kHeaderHeightDip && HitTestHeaderButton(box, localX, localY) == 0) {
                ToggleBoxCollapsed(box);
                return 0;
            }
            // UX-05：桌面直觉——单击选中高亮，双击打开文件（避免单击误触连开或拖放手抖）
            const int hitItem = HitTestFileItem(box, localX, localY);
            const auto first = std::exchange(box.itemClick, std::nullopt);
            if (first && hitItem >= 0 && MatchesItem(box, *first, hitItem)) {
                box.selectedItemIdx = hitItem;
                RecordItemLaunch(box, static_cast<size_t>(hitItem));
                // A use-count callback or smart sort can replace the item
                // after hit testing. Permit a new slot, never a new file.
                if (MatchesItem(box, *first, -1)) Launcher::Launch(first->path);
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            ++box.itemEpoch;
            box.itemClick.reset();
            box.itemPress.reset();
            box.pressedItemIdx = -1;
            const float localX = static_cast<float>(GET_X_LPARAM(lParam)) / instScale - padDip;
            const float localY = static_cast<float>(GET_Y_LPARAM(lParam)) / instScale - padDip;
            const float effW = EffectiveWidthDip(box.cfg);
            const float effH = EffectiveHeightDip(box.cfg);

            // 重命名态防死锁：点击 ✓/× 按钮直接放行，点击输入框内精准定位/拖拽光标选区，点击框外立即保存退出！
            if (box.renaming) {
                const int hitHdrRen = HitTestHeaderButton(box, localX, localY);
                if (hitHdrRen == 7 || hitHdrRen == 8) return 0;
                const float rightLimitDip = std::max(96.0f, effW - 64.0f);
                if (localX >= 36.0f && localX <= rightLimitDip && localY >= 5.0f && localY <= 35.0f) {
                    box.enteringRename = true;
                    SetForegroundWindow(hwnd);
                    SetFocus(hwnd);
                    box.enteringRename = false;
                    if (GetForegroundWindow() == hwnd) {
                        g_renameHadForeground[hwnd] = true;
                    }
                    IDWriteTextFormat* editFmt = box.titleEditFmt ? box.titleEditFmt.get() : box.titleFmt.get();
                    if (m_gfx && m_gfx->DWriteFactory() && editFmt) {
                        const float relX = std::max(0.0f, (localX - 44.0f) * instScale + box.renameEdit.scrollX);
                        const float relY = std::max(0.0f, (localY - 7.5f) * instScale);
                        const float layW = std::max(32.0f, (rightLimitDip - 48.0f) * instScale);
                        const size_t hitPos = text_edit::HitTestCaretIndex(
                            m_gfx->DWriteFactory(), editFmt, box.renameDraft, layW, 25.0f * instScale, relX, relY,
                            false);
                        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                        box.renameEdit.caret = hitPos;
                        if (!shift) {
                            box.renameEdit.anchor = hitPos;
                        }
                        box.selectingRename = true;
                        box.renameCaretOn = true;
                        SetTimer(hwnd, kTimerBoxCaret, 520, nullptr);
                        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                            SetCapture(hwnd);
                        }
                        SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                        RedrawBox(box);
                    }
                    return 0;
                }
                CommitBoxRename(box, true);
                return 0;
            }

            const auto edge =
                desktop_box_logic::HitTestResizeEdge(localX, localY, effW, effH, box.cfg.collapsed);

            if (edge != desktop_box_logic::BoxResizeEdge::None) {
                box.resizing = true;
                box.resizeEdge = edge;
                GetCursorPos(&box.dragStartScreen);
                box.resizeStartDip = {box.cfg.x, box.cfg.y, box.cfg.width, box.cfg.height};
                SetCapture(hwnd);
                SetCursor(LoadCursorW(nullptr, CursorForResizeEdge(edge)));
                return 0;
            }

            const int hitHdr = HitTestHeaderButton(box, localX, localY);
            if (hitHdr > 0) return 0;

            if (!box.cfg.collapsed) {
                const int hitItem = HitTestFileItem(box, localX, localY);
                if (hitItem >= 0 && static_cast<size_t>(hitItem) < box.items.size()) {
                    box.itemPress = BindItem(box, hitItem);
                    box.draggingItem = false;
                    if (!box.itemPress || !GetCursorPos(&box.dragStartScreen)) {
                        box.itemPress.reset();
                        box.pressedItemIdx = kCancelledItemPress;
                        return 0;
                    }
                    box.pressedItemIdx = hitItem;
                    const auto epoch = box.itemEpoch;
                    SetCapture(hwnd);
                    if (box.itemEpoch == epoch && GetCapture() != hwnd) {
                        box.itemPress.reset();
                        box.pressedItemIdx = kCancelledItemPress;
                    }
                    return 0;
                }
            }

            // 按住标题栏或空白处即可平滑拖动收纳盒位置（带 Pecofence 磁吸对齐）
            box.draggingMove = true;
            box.movedDuringDrag = false;
            SetCapture(hwnd);
            GetCursorPos(&box.dragStartScreen);
            RECT wr{};
            GetWindowRect(hwnd, &wr);
            box.moveWindowOffset = {box.dragStartScreen.x - wr.left, box.dragStartScreen.y - wr.top};
            return 0;
        }

        case WM_LBUTTONUP: {
            if (box.pressedItemIdx == kCancelledItemPress) {
                box.itemPress.reset();
                box.pressedItemIdx = -1;
                if (GetCapture() == hwnd) ReleaseCapture();
                return 0;
            }
            if (box.selectingRename) {
                box.selectingRename = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                return 0;
            }
            if (box.resizing) {
                box.resizing = false;
                box.resizeEdge = desktop_box_logic::BoxResizeEdge::None;
                if (GetCapture() == hwnd) ReleaseCapture();
                RefreshBoxAdaptiveContrast(box, true);
                PersistAllBoxes();
                return 0;
            }
            if (box.pressedItemIdx >= 0) {
                const int idx = box.pressedItemIdx;
                auto bound = std::exchange(box.itemPress, std::nullopt);
                box.pressedItemIdx = -1;
                box.draggingItem = false;
                const bool released = GetCapture() == hwnd && ReleaseCapture();
                const float x = static_cast<float>(GET_X_LPARAM(lParam)) / instScale - padDip;
                const float y = static_cast<float>(GET_Y_LPARAM(lParam)) / instScale - padDip;
                if (released && bound && HitTestFileItem(box, x, y) == idx && MatchesItem(box, *bound, idx)) {
                    box.itemClick = std::move(bound);
                    // UX-05：单击选中高亮（双击打开，拖动走标准 OLE DoDragDrop）
                    if (box.selectedItemIdx != idx) {
                        box.selectedItemIdx = idx;
                        RedrawBox(box);
                    }
                }
                return 0;
            }
            if (box.draggingMove) {
                const bool didMove = box.movedDuringDrag;
                box.draggingMove = false;
                box.movedDuringDrag = false;
                if (box.magnetSnapped) {
                    box.magnetSnapped = false;
                    RedrawBox(box);
                }
                if (GetCapture() == hwnd) ReleaseCapture();
                if (didMove) {
                    desktop_zorder::EnsureWindowAnchoredAboveDesktop(hwnd);
                    RefreshBoxAdaptiveContrast(box, true);
                    PersistAllBoxes();
                }
                return 0;
            }

            const float localX = static_cast<float>(GET_X_LPARAM(lParam)) / instScale - padDip;
            const float localY = static_cast<float>(GET_Y_LPARAM(lParam)) / instScale - padDip;
            const int hitHdr = HitTestHeaderButton(box, localX, localY);
            if (hitHdr == 7) {
                CommitBoxRename(box, true);
                return 0;
            }
            if (hitHdr == 8) {
                CommitBoxRename(box, false);
                return 0;
            }
            if (hitHdr == 3) {
                ToggleBoxCollapsed(box);
                return 0;
            }
            if (hitHdr == 1) {
                POINT spt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                ClientToScreen(hwnd, &spt);
                ShowBoxContextMenu(box, -1, spt.x, spt.y);
                return 0;
            }
            return 0;
        }

        case WM_RBUTTONUP: {
            if (box.renaming) return 0;
            box.itemClick.reset();
            const float localX = static_cast<float>(GET_X_LPARAM(lParam)) / instScale - padDip;
            const float localY = static_cast<float>(GET_Y_LPARAM(lParam)) / instScale - padDip;
            const int hitItem = HitTestFileItem(box, localX, localY);
            POINT spt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(hwnd, &spt);
            ShowBoxContextMenu(box, hitItem, spt.x, spt.y);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
