#include "pch.h"
#include "ui/PanelFit.h"
#include "ui/SearchSymbols.h"
#include "core/VeyrellCommands.h"
#include "shell/IslandIpc.h"
#include "ui/ResultRow.h"
#include "ui/QueryIme.h"
#include "core/MathEvalLogic.h"
#include "shell/ClipboardIO.h"

#include "core/MathUtil.h"
#include "core/StringUtil.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "shell/AppResolver.h"
#include "shell/Launcher.h"
#include "shell/SystemAudio.h"
#include "shell/SystemControl.h"
#include "ui/LaunchpadWindow.h"
#include "ui/MacAppIcons.h"
#include "ui/MacIcons.h"
#include "ui/SearchMatchLogic.h"
#include "ui/SpotlightWindow.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kSpotlightClass[] = L"MacDockSpotlightWindow";
constexpr float kSpotW = 604.0f;
constexpr float kShadowPad = 18.0f;
constexpr UINT_PTR kTimerSpotCaret = 941;
constexpr UINT kMsgSpotIndexReady = WM_APP + 151;

std::wstring UrlEncodeUtf8(const std::wstring& input) {
    const std::string utf8 = Str::ToUtf8(input);
    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    std::wstring out;
    out.reserve(utf8.size() * 3);
    for (unsigned char c : utf8) {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                                c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            out.push_back(static_cast<wchar_t>(c));
        } else {
            out.push_back(L'%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

void PopLastUtf16CodePoint(std::wstring& s) {
    if (s.empty()) return;
    if (s.size() >= 2 && s.back() >= 0xDC00 && s.back() <= 0xDFFF) {
        const wchar_t prev = s[s.size() - 2];
        if (prev >= 0xD800 && prev <= 0xDBFF) {
            s.pop_back();
        }
    }
    s.pop_back();
}

}  // namespace

int SpotlightWindow::ScoreAppMatch(const std::wstring& appName, const std::wstring& target,
                                   const std::wstring& queryLower) {
    return search_match::ScoreAppMatch(appName, target, queryLower);
}

bool SpotlightWindow::TryEvaluateMath(const std::wstring& expr, double& outValue) {
    const auto result = math_eval::EvaluateExpression(expr);
    outValue = result.value;
    return result.valid;
}

SpotlightWindow::~SpotlightWindow() {
    if (m_asyncState) m_asyncState->shuttingDown.store(true, std::memory_order_release);
    m_gpuIconCache.clear();
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerSpotCaret);
        DestroyWindow(m_hwnd);
    }
}

void SpotlightWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                 Callbacks callbacks) {
    m_host = &host;
    m_gfx = &gfx;
    m_callbacks = std::move(callbacks);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &SpotlightWindow::WndProc;
    wc.lpszClassName = kSpotlightClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kSpotlightClass,
                             L"MacDockSpotlight", WS_POPUP, 0, 0, 620, 120, nullptr, nullptr, hInst, this);
    if (!m_hwnd) return;

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    m_glass.Attach(m_hwnd, host, gfx, true);
}

void SpotlightWindow::RefreshCatalog() {
    m_appIndex=spotlight_catalog::Build(m_customSnapshot,m_pinnedSnapshot,m_scannedSnapshot,
        [](const auto& target){return AppResolver::FriendlyNameForPath(target);});
}

void SpotlightWindow::EnsureAppsIndexed(const std::vector<DockItemConfig>& pinned,
                                        const std::vector<DockItemConfig>& customApps) {
    m_pinnedSnapshot = pinned;
    m_customSnapshot = customApps;
    RefreshCatalog();

    const ULONGLONG now = GetTickCount64();
    const bool needFullScan = !m_indexed || (now - m_lastFullIndexMs >= 60000ULL);
    if (!needFullScan || !m_asyncState) return;
    if (m_asyncState->scanning.exchange(true, std::memory_order_acq_rel)) return;

    // 后台 STA 线程异步遍历 UWP AppsFolder 与开始菜单 .lnk，0ms 阻塞主 UI 线程
    const auto state = m_asyncState;
    const HWND notifyHwnd = m_hwnd;
    try {
        std::thread([state, notifyHwnd]() noexcept {
            const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            try {
                std::vector<DockItemConfig> scanned;
                scanned.reserve(320);
                std::unordered_set<std::wstring> seen;
                auto pushUnique = [&](const std::wstring& name, const std::wstring& target) {
                    if (name.empty() || target.empty()) return;
                    const std::wstring lower = AppResolver::NormalizeLower(name);
                    if (lower.find(L"uninstall") != std::wstring::npos || lower.find(L"卸载") != std::wstring::npos) return;
                    if (seen.insert(spotlight_catalog::Key({name,target,L"",L""})).second) {
                        scanned.push_back({name, target, L"", L""});
                    }
                };

                if (!state->shuttingDown.load(std::memory_order_acquire)) {
                    winrt::com_ptr<IShellItem> appsFolder;
                    if (SUCCEEDED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr,
                                                       IID_PPV_ARGS(appsFolder.put()))) &&
                        appsFolder) {
                        winrt::com_ptr<IEnumShellItems> enumerator;
                        if (SUCCEEDED(appsFolder->BindToHandler(nullptr, BHID_EnumItems,
                                                                IID_PPV_ARGS(enumerator.put()))) &&
                            enumerator) {
                            PROPERTYKEY pkAumid{};
                            pkAumid.fmtid = {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}};
                            pkAumid.pid = 5;
                            winrt::com_ptr<IShellItem> child;
                            ULONG fetched = 0;
                            while (!state->shuttingDown.load(std::memory_order_acquire) &&
                                   enumerator->Next(1, child.put(), &fetched) == S_OK && fetched == 1) {
                                PWSTR dispName = nullptr;
                                std::wstring name;
                                if (SUCCEEDED(child->GetDisplayName(SIGDN_NORMALDISPLAY, &dispName)) && dispName) {
                                    name = dispName;
                                    CoTaskMemFree(dispName);
                                }
                                std::wstring target;
                                winrt::com_ptr<IShellItem2> item2;
                                if (SUCCEEDED(child->QueryInterface(IID_PPV_ARGS(item2.put()))) && item2) {
                                    PWSTR aumid = nullptr;
                                    if (SUCCEEDED(item2->GetString(pkAumid, &aumid)) && aumid) {
                                        if (*aumid) target = std::wstring(L"shell:AppsFolder\\") + aumid;
                                        CoTaskMemFree(aumid);
                                    }
                                }
                                pushUnique(name, target);
                                child = nullptr;
                                if (scanned.size() >= 340) break;
                            }
                        }
                    }
                }

                for (REFKNOWNFOLDERID fid : {FOLDERID_CommonPrograms, FOLDERID_Programs}) {
                    if (state->shuttingDown.load(std::memory_order_acquire)) break;
                    const std::wstring dir = Str::KnownFolder(fid);
                    if (dir.empty()) continue;
                    try {
                        std::error_code ec;
                        auto it = std::filesystem::recursive_directory_iterator(
                            std::filesystem::path(dir), std::filesystem::directory_options::skip_permission_denied, ec);
                        const std::filesystem::recursive_directory_iterator end;
                        for (; !ec && it != end && !state->shuttingDown.load(std::memory_order_acquire); it.increment(ec)) {
                            std::error_code entryEc;
                            if (!it->is_regular_file(entryEc) || entryEc) continue;
                            if (AppResolver::NormalizeLower(it->path().extension().wstring()) != L".lnk") continue;
                            pushUnique(it->path().stem().wstring(), it->path().wstring());
                            if (scanned.size() >= 460) break;
                        }
                    } catch (...) {
                    }
                }

                if (!state->shuttingDown.load(std::memory_order_acquire)) {
                    {
                        std::lock_guard<std::mutex> lock(state->mutex);
                        state->scannedApps = std::move(scanned);
                    }
                    if (notifyHwnd && IsWindow(notifyHwnd)) {
                        PostMessageW(notifyHwnd, kMsgSpotIndexReady, 0, 0);
                    }
                }
            } catch (...) {
                // A failed shell provider must not terminate Dock or poison the last good catalog.
            }
            if (SUCCEEDED(coHr)) CoUninitialize();
            state->scanning.store(false, std::memory_order_release);
        }).detach();
    } catch (const std::system_error&) {
        state->scanning.store(false,std::memory_order_release);
    }
}

void SpotlightWindow::Toggle(const std::vector<DockItemConfig>& pinned, HMONITOR monitor, float dpiScale,
                             const Theme& theme, bool useMacIcons,
                             const std::vector<DockItemConfig>& customApps) {
    if (m_visible) {
        Hide();
        return;
    }
    if (!m_hwnd) return;

    m_monitor = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    m_dpiScale = panel_fit::Scale(panel_fit::Monitor(m_monitor).rcWork,panel_fit::Dpi(m_monitor,dpiScale),
                                  {kSpotW,70.f+6*48.f,kShadowPad});
    m_theme = theme;
    m_useMacIcons = useMacIcons;
    m_query.clear();
    m_editState.ResetToEnd(0);
    m_selectingQuery = false;
    m_selectedIndex = 0;
    m_caretBlinkOn = true;

    EnsureAppsIndexed(pinned, customApps);
    RebuildResults();
    ReconfigureCardHeight();
    Redraw();

    SetForegroundWindow(m_hwnd);
    SetFocus(m_hwnd);
    SetTimer(m_hwnd, kTimerSpotCaret, 520, nullptr);
    m_visible = true;
}

void SpotlightWindow::Hide() {
    m_pressedResult=-1;
    if(m_hwnd && GetCapture()==m_hwnd) ReleaseCapture();
    if (!m_visible) return;
    m_visible = false;
    m_selectingQuery = false;
    m_editState.imeComp.clear();
    if (m_hwnd && GetCapture() == m_hwnd) ReleaseCapture();
    KillTimer(m_hwnd, kTimerSpotCaret);
    ShowWindow(m_hwnd, SW_HIDE);
    m_gpuIconCache.clear();
    m_glass.ReleaseSurfaces();
}

void SpotlightWindow::RebuildResults() {
    m_pressedResult = -1;
    m_results.clear();
    const std::wstring q = AppResolver::NormalizeLower(veyrell::FoldWidth(m_query));

    // 1. 数学表达式实时计算结果
    double mathVal = 0.0;
    if (const auto converted = veyrell::Convert(m_query)) {
        m_results.push_back({1,L"= " + converted->result,converted->source + L" · 单位换算",
                             converted->result,L"",0,{}});
    } else if (const auto cmd = veyrell::Quick(m_query)) {
        const bool timer = cmd->type == veyrell::Action::Timer;
        const auto value = std::to_wstring(cmd->value);
        m_results.push_back({2, timer ? L"专注 " + value + L" 分钟" : L"设置主音量为 " + value + L"%",
                             timer ? L"在灵动岛开始倒计时，已有计时会保留" : L"调整当前输出设备的音量",
                             m_query,L"",9,{}});
    } else if (!m_query.empty() && TryEvaluateMath(m_query, mathVal)) {
        const auto valBuf = math_eval::FormatCopyValue(mathVal);
        ResultItem r;
        r.kind = 1;
        r.title = std::wstring(L"= ") + valBuf;
        r.subtitle = L"计算结果";
        r.payload = valBuf;
        m_results.push_back(std::move(r));
    }

    // 2. 内置快捷桌面命令
    struct SysCmd {
        int id;
        const wchar_t* title;
        const wchar_t* keywords;
        const wchar_t* sub;
    };
    static const SysCmd kCmds[] = {
        {1, L"显示或隐藏桌面图标", L"桌面图标 desktop icons clean 纯净", L"桌面文件会保留在原处"},
        {2, L"切换台前调度", L"台前调度 stage manager 窗口", L"从屏幕边缘切换最近使用的窗口"},
        {3, L"切换深浅外观", L"深色 浅色 dark light theme 夜间", L"在浅色与深色之间切换"},
        {4, L"切换夜览", L"夜览 护眼 色温 night shift", L"切换屏幕的暖色调"},
        {5, L"打开启动台", L"启动台 launchpad 应用", L"浏览、搜索和整理应用"},
        {6, L"打开 MacDock 设置", L"设置 偏好 preferences macdock", L"调整 Dock、菜单栏与快捷键"},
        {7, L"立即锁定屏幕", L"锁屏 lock screen", L"锁定当前 Windows 工作站"},
        {8, L"清倒废纸篓", L"清空回收站 废纸篓 trash recycle", L"永久删除回收站中的项目"},
    };

    if (q.empty()) {
        for (const auto& c : kCmds) {
            if (m_results.size() < 4) {
                m_results.push_back({2, c.title, c.sub, L"", L"", c.id, {}});
            }
        }
    } else {
        // UX-15：搜索态优先展示按相关度精准排序的应用程序（支持拼音首字母/全拼/前缀置顶，不匹配完整磁盘路径），
        // 再补充命中的系统指令，彻底消除搜“微信/网易云”被系统命令或路径噪音挤掉的问题！
        struct ScoredApp {
            size_t idx = 0;
            int score = 0;
            size_t nameLen = 0;
        };
        std::vector<ScoredApp> matchedApps;
        matchedApps.reserve(16);
        for (size_t i = 0; i < m_appIndex.size(); ++i) {
            const int sc = ScoreAppMatch(m_appIndex[i].app.name, m_appIndex[i].app.target, q);
            if (sc > 0) {
                matchedApps.push_back({i, sc, m_appIndex[i].app.name.size()});
            }
        }
        std::stable_sort(matchedApps.begin(), matchedApps.end(), [](const ScoredApp& a, const ScoredApp& b) {
            if (a.score != b.score) return a.score > b.score;
            return a.nameLen < b.nameLen;
        });

        const int icoPx = std::clamp(static_cast<int>(std::lround(36.0f * m_dpiScale)), 36, 96);
        for (const auto& ma : matchedApps) {
            if (m_results.size() >= 5) break;
            const auto& app = m_appIndex[ma.idx].app;
            ResultItem r;
            r.kind = 0;
            r.title = app.name;
            r.subtitle = m_appIndex[ma.idx].detail;
            r.payload = app.target;
            r.args = app.args;
            const std::wstring cacheKey = AppResolver::NormalizeLower(app.target) + L"|" +
                                          std::to_wstring(icoPx) + L"|" + (m_useMacIcons ? L"1" : L"0");
            auto itIco = m_iconCache.find(cacheKey);
            if (itIco != m_iconCache.end()) {
                r.icon = itIco->second;
            } else {
                IconBitmap extracted;
                if (m_useMacIcons) {
                    extracted = MacAppIcons::TryRenderForTarget(app.target, app.name, icoPx);
                }
                if (extracted.Empty()) {
                    extracted = IconExtractor::Extract(app.target, icoPx);
                }
                if (!extracted.Empty()) {
                    if (m_iconCache.size() > 160) m_iconCache.clear();
                    m_iconCache.emplace(cacheKey, extracted);
                    r.icon = std::move(extracted);
                }
            }
            m_results.push_back(std::move(r));
        }

        for (const auto& c : kCmds) {
            if (m_results.size() >= 6) break;
            if (AppResolver::NormalizeLower(c.title).find(q) != std::wstring::npos ||
                AppResolver::NormalizeLower(c.keywords).find(q) != std::wstring::npos) {
                m_results.push_back({2, c.title, c.sub, L"", L"", c.id, {}});
            }
        }

        // 4. 网页搜索兜底项
        if (m_results.size() < 6) {
            ResultItem web;
            web.kind = 3;
            web.title = L"在网页中搜索「" + m_query + L"」";
            web.subtitle = L"使用默认浏览器打开必应搜索";
            web.payload = m_query;
            m_results.push_back(std::move(web));
        }
    }

    m_selectedIndex = std::clamp(m_selectedIndex, 0, std::max(0, static_cast<int>(m_results.size()) - 1));
}

void SpotlightWindow::ReconfigureCardHeight() {
    const float hDip = 60.0f + (m_results.empty() ? 0.0f : (10.0f + m_results.size() * 48.0f));
    m_glass.ConfigureCard(kSpotW, hDip, kShadowPad, 17.0f, m_dpiScale, m_theme, 32.0f,
                          m_theme.dark ? 0.44f : 0.62f, true);
    if (!m_inputFmt || std::fabs(m_formatsDpi - m_dpiScale) > 0.01f) {
        m_formatsDpi = m_dpiScale;
        m_inputFmt = m_glass.CreateTextFormat(17.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        m_inputEditFmt = m_glass.CreateTextFormat(17.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, false);
        m_titleFmt = m_glass.CreateTextFormat(13.6f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        m_subFmt = m_glass.CreateTextFormat(11.8f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        m_badgeFmt = m_glass.CreateTextFormat(10.2f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    }

    const auto area=panel_fit::Monitor(m_monitor).rcWork;
    const int w=m_glass.WindowWidthPx(),h=m_glass.WindowHeightPx();
    const auto pos=panel_fit::Place(area,w,h,area.left+(area.right-area.left-w)/2,
                                    area.top+static_cast<int>((area.bottom-area.top)*0.18f));
    SetWindowPos(m_hwnd,HWND_TOPMOST,pos.x,pos.y,w,h,IsWindowVisible(m_hwnd) ? SWP_NOACTIVATE : SWP_SHOWWINDOW);
}

void SpotlightWindow::SyncImePos() {
    if (!m_hwnd) return;
    if (HIMC himc = ImmGetContext(m_hwnd)) {
        const float padPx = m_glass.ShadowPadPx();
        const LONG cx = static_cast<LONG>(std::lround(padPx + 52.0f * m_dpiScale + m_caretRes.caretRelX));
        const LONG cy = static_cast<LONG>(std::lround(padPx + 48.0f * m_dpiScale));
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos = {cx, cy};
        ImmSetCompositionWindow(himc, &cf);
        CANDIDATEFORM cand{};
        cand.dwIndex = 0;
        cand.dwStyle = CFS_CANDIDATEPOS;
        cand.ptCurrentPos = {cx, cy};
        ImmSetCandidateWindow(himc, &cand);
        ImmReleaseContext(m_hwnd, himc);
    }
}

void SpotlightWindow::Redraw() {
    const float s = m_dpiScale;
    const float wPx = m_glass.CardWidthPx();
    const float hPx = m_glass.CardHeightPx();
    const float rPx = std::round(17.0f * s);
    const float line = std::max(1.0f, std::round(1.0f * s));

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        LiquidGlass::DrawWindowGlass(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, m_theme.dark, s);

        winrt::com_ptr<ID2D1SolidColorBrush> textB, subB, sepB, accentB, whiteB, clearBgB;
        ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
        D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
        sc.a *= 0.74f;
        ctx->CreateSolidColorBrush(sc, subB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.09f), sepB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), accentB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.99f), whiteB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.20f) : D2D1::ColorF(0, 0, 0, 0.14f), clearBgB.put());

        // 搜索放大镜与输入文本（全功能矢量闪烁光标 + 选区 + IME 组合态 + 清空圆钮 + ESC 键帽）
        MacIcons::DrawSearch(ctx, 29.0f * s, 30.0f * s, 20.0f * s,
                             m_query.empty() ? subB.get() : accentB.get());
        IDWriteTextFormat* editFmt = m_inputEditFmt ? m_inputEditFmt.get() : m_inputFmt.get();
        if (editFmt && m_gfx && m_gfx->DWriteFactory()) {
            const D2D1_RECT_F inpRc = D2D1::RectF(52.0f * s, 8.0f * s, (kSpotW - 92.0f) * s, 52.0f * s);
            m_caretRes = text_edit::DrawEditableText(
                ctx, m_gfx->DWriteFactory(), editFmt, inpRc, m_query,
                L"搜索应用、计算或输入“专注 25 分钟”", m_editState, true, m_caretBlinkOn,
                false, m_theme.dark, s, textB.get(), subB.get());
        }
        if (!m_query.empty()) {
            const float cx = (kSpotW - 68.0f) * s;
            const float cy = 30.0f * s;
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 8.2f * s, 8.2f * s), clearBgB.get());
            const float d = 3.0f * s;
            ctx->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), textB.get(), 1.35f * s);
            ctx->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), textB.get(), 1.35f * s);
        }
        LiquidGlass::DrawKeycapBadge(
            ctx, D2D1::RectF((kSpotW - 50.0f) * s, 19.0f * s, (kSpotW - 16.0f) * s, 41.0f * s), L"ESC",
            m_badgeFmt.get(), m_theme.dark, false, s);

        if (m_results.empty()) return;

        ctx->DrawLine(D2D1::Point2F(16.0f * s, 59.0f * s), D2D1::Point2F((kSpotW - 16.0f) * s, 59.0f * s),
                      sepB.get(), line);

        const auto bmpProps = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

        for (size_t i = 0; i < m_results.size(); ++i) {
            const auto& r = m_results[i];
            const bool sel = (static_cast<int>(i) == m_selectedIndex);
            const float ry = (64.0f + i * 48.0f) * s;
            const D2D1_RECT_F rowRc = D2D1::RectF(10.0f * s, ry, (kSpotW - 10.0f) * s, ry + 44.0f * s);
            if (sel) {
                LiquidGlass::DrawVibrantSelectionRow(ctx, rowRc, 11.0f * s, false, s);
            }

            const float icoX = 20.0f * s;
            const float icoY = ry + 6.0f * s;
            const float icoSz = 32.0f * s;
            if (!r.icon.Empty()) {
                const std::wstring gpuKey = AppResolver::NormalizeLower(r.payload) + L"|" +
                                            std::to_wstring(r.icon.width) + L"|" + (m_useMacIcons ? L"1" : L"0");
                auto& gpuBmp = m_gpuIconCache[gpuKey];
                if (!gpuBmp) {
                    if (m_gpuIconCache.size() > 64) m_gpuIconCache.clear();
                    auto& slot = m_gpuIconCache[gpuKey];
                    ctx->CreateBitmap(
                        D2D1::SizeU(static_cast<UINT32>(r.icon.width), static_cast<UINT32>(r.icon.height)),
                        r.icon.bgra.data(), static_cast<UINT32>(r.icon.width) * 4, bmpProps, slot.put());
                }
                if (auto itBmp = m_gpuIconCache.find(gpuKey); itBmp != m_gpuIconCache.end() && itBmp->second) {
                    const D2D1_RECT_F dst = D2D1::RectF(icoX, icoY, icoX + icoSz, icoY + icoSz);
                    ctx->DrawBitmap(itBmp->second.get(), &dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                }
            } else {
                using search_symbols::Symbol;
                static constexpr Symbol commands[]={Symbol::Search,Symbol::Display,Symbol::Stage,Symbol::Dark,
                    Symbol::Night,Symbol::Launch,Symbol::Settings,Symbol::Lock,Symbol::Trash};
                auto symbol=Symbol::Search;
                if (r.kind==1) symbol=r.subtitle.find(L"单位换算")!=std::wstring::npos ? Symbol::Convert : Symbol::Equals;
                else if (r.kind==3) symbol=Symbol::Web;
                else if (r.kind==2 && r.cmdId==9) {
                    const auto command=veyrell::Quick(r.payload);
                    symbol=command && command->type==veyrell::Action::Timer ? Symbol::Clock : Symbol::Speaker;
                } else if (r.kind==2 && r.cmdId>0 && static_cast<size_t>(r.cmdId)<std::size(commands))
                    symbol=commands[r.cmdId];
                search_symbols::Paint(ctx,symbol,icoX,icoY,icoSz,whiteB.get());
            }

            if (m_titleFmt) {
                ctx->DrawTextW(r.title.c_str(), static_cast<UINT32>(r.title.size()), m_titleFmt.get(),
                               D2D1::RectF(62.0f * s, ry + 4.0f * s, (kSpotW - 86.0f) * s, ry + 24.0f * s),
                               sel ? whiteB.get() : textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            if (m_subFmt) {
                D2D1_COLOR_F selSubCol = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f);
                winrt::com_ptr<ID2D1SolidColorBrush> selSubB;
                if (sel) ctx->CreateSolidColorBrush(selSubCol, selSubB.put());
                ctx->DrawTextW(r.subtitle.c_str(), static_cast<UINT32>(r.subtitle.size()), m_subFmt.get(),
                               D2D1::RectF(62.0f * s, ry + 23.0f * s, (kSpotW - 86.0f) * s, ry + 41.0f * s),
                               sel ? selSubB.get() : subB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            const wchar_t* tagLbl = (r.kind == 1) ? L"↵ 复制" : (r.kind == 2 ? L"↵ 执行" : L"↵ 打开");
            const wchar_t* idleKind =
                (r.kind == 0) ? L"应用" : (r.kind == 1 ? L"计算" : (r.kind == 2 ? L"指令" : L"网页"));
            LiquidGlass::DrawKeycapBadge(
                ctx, D2D1::RectF((kSpotW - 72.0f) * s, ry + 11.0f * s, (kSpotW - 18.0f) * s, ry + 33.0f * s),
                sel ? tagLbl : idleKind, m_badgeFmt.get(), m_theme.dark, sel, s);
        }
    });
}

void SpotlightWindow::ExecuteSelected(int index) {
    if (index < 0 || static_cast<size_t>(index) >= m_results.size()) return;
    const ResultItem item = m_results[index];
    if (item.kind == 2 && item.cmdId == 9) {
        const auto cmd = veyrell::Quick(item.payload);
        if (!cmd) return;
        std::wstring error;
        if (cmd->type == veyrell::Action::Volume) {
            if (!SystemAudio::SetVolume(cmd->value / 100.0f)) error = L"无法设置音量，请检查输出设备";
        } else {
            const HWND island = island_ipc::FindIslandWindow();
            const auto peer = island_ipc::MatchPeerWindow(island, island_ipc::WindowPid(island), island_ipc::Image::Island);
            DWORD_PTR status = 0;
            if (!peer) error = L"请先在 MacDock 中开启灵动岛，再按回车";
            else if (!SendMessageTimeoutW(island,island_ipc::kStartFocus,cmd->value,0,
                                         SMTO_ABORTIFHUNG | SMTO_BLOCK,350,&status) || !status)
                error = L"未收到确认，请查看灵动岛计时状态";
            else if (status == 2) error = L"已有计时，请先在灵动岛重置或继续";
        }
        if (!error.empty()) {
            m_results[index].subtitle = error;
            Redraw();
            return;
        }
        Hide();
        return;
    }
    if (item.kind == 1 && !clipboard_io::WriteText(m_hwnd, item.payload)) {
        MessageBeep(MB_ICONWARNING);
        return;
    }
    Hide();

    if (item.kind == 0) {
        Launcher::Launch(item.payload, item.args);
    } else if (item.kind == 2) {
        switch (item.cmdId) {
            case 1:
                if (m_callbacks.onToggleDesktopIcons) m_callbacks.onToggleDesktopIcons();
                else SystemControl::ToggleDesktopIcons();
                break;
            case 2:
                if (m_callbacks.onToggleStageManager) m_callbacks.onToggleStageManager();
                break;
            case 3:
                if (m_callbacks.onToggleDarkTheme) m_callbacks.onToggleDarkTheme();
                break;
            case 4:
                SystemControl::SetNightShiftEnabled(!SystemControl::IsNightShiftEnabled());
                break;
            case 5:
                if (m_callbacks.onOpenLaunchpad) m_callbacks.onOpenLaunchpad();
                break;
            case 6:
                if (m_callbacks.onOpenPreferences) m_callbacks.onOpenPreferences();
                break;
            case 7:
                SystemAudio::LockScreen();
                break;
            case 8:
                Launcher::EmptyRecycleBin(nullptr);
                break;
        }
    } else if (item.kind == 3) {
        Launcher::Launch(L"https://www.bing.com/search?q=" + UrlEncodeUtf8(item.payload));
    }
}

LRESULT CALLBACK SpotlightWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SpotlightWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<SpotlightWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<SpotlightWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT SpotlightWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    constexpr int clearQuery=-2, closePanel=-3;
    auto hitAction = [&](float x, float y) {
        if (y>=16 && y<=44) {
            if (!m_query.empty() && x>=kSpotW-80 && x<=kSpotW-54) return clearQuery;
            if (x>=kSpotW-52 && x<=kSpotW-14) return closePanel;
        }
        return result_row::Grid{10, kSpotW - 10, 64, 48, 44, static_cast<int>(m_results.size())}.Hit(x,y);
    };
    switch (msg) {
        case kMsgSpotIndexReady: {
            if (m_asyncState) {
                std::vector<DockItemConfig> fresh;
                {
                    std::lock_guard<std::mutex> lock(m_asyncState->mutex);
                    fresh = std::move(m_asyncState->scannedApps);
                }
                m_scannedSnapshot=std::move(fresh);
                RefreshCatalog();
                m_indexed = true;
                m_lastFullIndexMs = GetTickCount64();
                if (m_visible) {
                    RebuildResults();
                    ReconfigureCardHeight();
                    Redraw();
                }
            }
            return 0;
        }

        case WM_CANCELMODE:
        case WM_CAPTURECHANGED:
            m_pressedResult = -1;
            m_selectingQuery = false;
            return 0;

        case WM_SETTINGCHANGE:
            if (wParam!=SPI_SETWORKAREA) break;
            [[fallthrough]];
        case WM_DPICHANGED:
        case WM_DISPLAYCHANGE:
            if (m_visible && IsWindowVisible(m_hwnd)) {
                m_monitor=(msg==WM_DPICHANGED && lParam)
                    ? MonitorFromRect(reinterpret_cast<const RECT*>(lParam),MONITOR_DEFAULTTONEAREST)
                    : MonitorFromWindow(m_hwnd,MONITOR_DEFAULTTONEAREST);
                m_dpiScale=panel_fit::Scale(panel_fit::Monitor(m_monitor).rcWork,panel_fit::Dpi(m_monitor,m_dpiScale),
                                           {kSpotW,70.f+6*48.f,kShadowPad});
                ReconfigureCardHeight();
                Redraw();
                SyncImePos();
            }
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) Hide();
            return 0;

        case WM_IME_SETCONTEXT:
            return DefWindowProcW(hwnd,msg,wParam,query_ime::InlineContext(lParam));

        case WM_IME_STARTCOMPOSITION: {
            SyncImePos();
            return 0;
        }

        case WM_IME_COMPOSITION: {
            const auto change = query_ime::Process(hwnd, m_query, m_editState, 64, lParam, query_ime::Mode::DefaultChars);
            if (change.committed) {
                m_selectedIndex = 0;
                SetTimer(hwnd, kTimerSpotCaret, 520, nullptr);
                RebuildResults();
                ReconfigureCardHeight();
            }
            if (change.redraw) {
                m_caretBlinkOn = true;
                Redraw();
                SyncImePos();
            }
            if (change.handled) return 0;
            break;
        }

        case WM_IME_ENDCOMPOSITION: {
            if (!m_editState.imeComp.empty()) {
                m_editState.imeComp.clear();
                Redraw();
            }
            break;
        }

        case WM_TIMER:
            if (wParam == kTimerSpotCaret && m_visible) {
                m_caretBlinkOn = !m_caretBlinkOn;
                Redraw();
            }
            return 0;

        case WM_KEYDOWN: {
            if (query_ime::OwnsKey(m_editState, wParam)) break;
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            auto resetBlink = [&]() {
                m_caretBlinkOn = true;
                SetTimer(hwnd, kTimerSpotCaret, 520, nullptr);
            };
            auto applyQueryChange = [&]() {
                m_selectedIndex = 0;
                resetBlink();
                RebuildResults();
                ReconfigureCardHeight();
                Redraw();
                SyncImePos();
            };

            if (wParam == VK_ESCAPE) {
                if (!m_query.empty()) {
                    m_query.clear();
                    m_editState.ResetToEnd(0);
                    applyQueryChange();
                } else {
                    Hide();
                }
                return 0;
            }
            if (ctrl && wParam == 'A') {
                text_edit::SelectAll(m_query, m_editState);
                resetBlink();
                Redraw();
                return 0;
            }
            if (ctrl && (wParam == 'C' || wParam == 'X') && m_editState.HasSelection()) {
                const std::wstring sel = text_edit::GetSelectedText(m_query, m_editState);
                if (sel.empty() || !clipboard_io::WriteText(hwnd, sel)) {
                    MessageBeep(MB_ICONWARNING);
                    return 0;
                }
                if (wParam == 'X' && text_edit::DeleteSelection(m_query, m_editState)) {
                    applyQueryChange();
                }
                return 0;
            }
            if (wParam == 'V' && ctrl) {
                {
                    const auto piece = clipboard_io::ReadText(hwnd, 64);
                    if (!piece.empty() && text_edit::InsertText(m_query, m_editState, piece, 64)) {
                        applyQueryChange();
                    }
                }
                return 0;
            }
            if (wParam == VK_LEFT) {
                text_edit::MoveLeft(m_query, m_editState, shift);
                resetBlink();
                Redraw();
                SyncImePos();
                return 0;
            }
            if (wParam == VK_RIGHT) {
                text_edit::MoveRight(m_query, m_editState, shift);
                resetBlink();
                Redraw();
                SyncImePos();
                return 0;
            }
            if (wParam == VK_HOME) {
                text_edit::MoveHome(m_query, m_editState, shift, false);
                resetBlink();
                Redraw();
                SyncImePos();
                return 0;
            }
            if (wParam == VK_END) {
                text_edit::MoveEnd(m_query, m_editState, shift, false);
                resetBlink();
                Redraw();
                SyncImePos();
                return 0;
            }
            if (wParam == VK_DELETE) {
                if (text_edit::DeleteForward(m_query, m_editState)) {
                    applyQueryChange();
                }
                return 0;
            }
            if (wParam == VK_DOWN && !m_results.empty()) {
                m_selectedIndex = (m_selectedIndex + 1) % static_cast<int>(m_results.size());
                Redraw();
                return 0;
            }
            if (wParam == VK_UP && !m_results.empty()) {
                m_selectedIndex =
                    (m_selectedIndex - 1 + static_cast<int>(m_results.size())) % static_cast<int>(m_results.size());
                Redraw();
                return 0;
            }
            if (wParam == VK_RETURN) {
                ExecuteSelected(m_selectedIndex);
                return 0;
            }
            if (wParam == VK_BACK && !m_query.empty()) {
                if (text_edit::Backspace(m_query, m_editState)) {
                    applyQueryChange();
                }
                return 0;
            }
            break;
        }

        case WM_CHAR: {
            const wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch >= 32 && ch != 127) {
                m_editState.imeComp.clear();
                if (text_edit::InsertChar(m_query, m_editState, ch, 64)) {
                    m_selectedIndex = 0;
                    m_caretBlinkOn = true;
                    SetTimer(hwnd, kTimerSpotCaret, 520, nullptr);
                    RebuildResults();
                    ReconfigureCardHeight();
                    Redraw();
                    SyncImePos();
                }
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            m_pressedResult = hitAction(lx, ly);
            if(m_pressedResult!=-1) SetCapture(hwnd);
            if (ly >= 8.0f && ly <= 52.0f && lx >= 48.0f && lx <= kSpotW - 84.0f) {
                IDWriteTextFormat* editFmt = m_inputEditFmt ? m_inputEditFmt.get() : m_inputFmt.get();
                if (editFmt && m_gfx && m_gfx->DWriteFactory()) {
                    const float relX = std::max(0.0f, (lx - 52.0f) * m_dpiScale + m_editState.scrollX);
                    const size_t idx = text_edit::HitTestCaretIndex(
                        m_gfx->DWriteFactory(), editFmt, m_query,
                        (kSpotW - 144.0f) * m_dpiScale, 44.0f * m_dpiScale, relX, 22.0f * m_dpiScale, false);
                    m_editState.caret = idx;
                    if ((GetKeyState(VK_SHIFT) & 0x8000) == 0) m_editState.anchor = idx;
                    m_selectingQuery = true;
                    m_caretBlinkOn = true;
                    SetTimer(hwnd, kTimerSpotCaret, 520, nullptr);
                    SetCapture(hwnd);
                    Redraw();
                    SyncImePos();
                }
                return 0;
            }
            break;
        }

        case WM_MOUSEMOVE: {
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            if (m_selectingQuery) {
                IDWriteTextFormat* editFmt = m_inputEditFmt ? m_inputEditFmt.get() : m_inputFmt.get();
                if (editFmt && m_gfx && m_gfx->DWriteFactory()) {
                    const float relX = std::max(0.0f, (lx - 52.0f) * m_dpiScale + m_editState.scrollX);
                    m_editState.caret = text_edit::HitTestCaretIndex(
                        m_gfx->DWriteFactory(), editFmt, m_query,
                        (kSpotW - 144.0f) * m_dpiScale, 44.0f * m_dpiScale, relX, 22.0f * m_dpiScale, false);
                    m_caretBlinkOn = true;
                    Redraw();
                }
                return 0;
            }
            if (ly >= 8.0f && ly <= 52.0f && lx >= 48.0f && lx <= kSpotW - 84.0f) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
            } else {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            }
            {
                const int idx = hitAction(lx, ly);
                if (idx >= 0 && static_cast<size_t>(idx) < m_results.size() && idx != m_selectedIndex) {
                    m_selectedIndex = idx;
                    Redraw();
                }
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            const int pressed = std::exchange(m_pressedResult,-1);
            if (m_selectingQuery) {
                m_selectingQuery = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                return 0;
            }
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            if (GetCapture()==hwnd) ReleaseCapture();
            if (pressed==-1 || pressed!=hitAction(lx,ly)) return 0;
            if (pressed==clearQuery) {
                m_query.clear();
                m_editState.ResetToEnd(0);
                m_selectedIndex = 0;
                m_caretBlinkOn = true;
                RebuildResults();
                ReconfigureCardHeight();
                Redraw();
                return 0;
            }
            if (pressed==closePanel) {
                Hide();
                return 0;
            }
            if (pressed >= 0 && static_cast<size_t>(pressed) < m_results.size())
                ExecuteSelected(pressed);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
