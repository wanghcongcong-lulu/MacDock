#include "pch.h"

#include "core/Log.h"
#include "shell/DoubleCtrlMonitor.h"
#include "shell/WorkAreaLogic.h"

namespace {

constexpr wchar_t kDoubleCtrlClass[] = L"MacDockDoubleCtrlRawSink";

bool IsWin32EditClass(const std::wstring& clsLower) {
    if (clsLower == L"edit" || clsLower == L"scintilla" || clsLower == L"tedit" || clsLower == L"tmemo") {
        return true;
    }
    if (clsLower.find(L"richedit") != std::wstring::npos) return true;
    return false;
}

bool IsFileOpenSaveDialog(HWND hwnd, const std::wstring& clsLower) {
    if (clsLower != L"#32770") return false;
    // 典型系统打开/保存文件对话框包含 SHELLDLL_DefView 或 DirectUIHWND 或 ComboBoxEx32 + ToolbarWindow32
    if (FindWindowExW(hwnd, nullptr, L"DUIViewWndClassName", nullptr) != nullptr) return true;
    if (FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr) return true;
    if (FindWindowExW(hwnd, nullptr, L"ComboBoxEx32", nullptr) != nullptr &&
        FindWindowExW(hwnd, nullptr, L"ToolbarWindow32", nullptr) != nullptr) {
        return true;
    }
    return false;
}

}  // namespace

DoubleCtrlMonitor::~DoubleCtrlMonitor() {
    Shutdown();
}

void DoubleCtrlMonitor::Initialize(HINSTANCE hInst, TriggerCallback onTriggered, std::function<void(DWORD)> onEscape) {
    m_onEscape=std::move(onEscape);
    m_onTriggered = std::move(onTriggered);
    m_detector.Reset();
    if (m_hwnd) return;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.lpfnWndProc = &DoubleCtrlMonitor::WndProc;
    wc.lpszClassName = kDoubleCtrlClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(0, kDoubleCtrlClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, this);

    SyncRawInputRegistration();
}

void DoubleCtrlMonitor::Shutdown() {
    m_enabled = false;
    SyncRawInputRegistration();

    if (m_hwnd) {
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }

    m_detector.Reset();
    m_gameModeSuspended = false;
    m_onTriggered = nullptr;
    m_onEscape = nullptr;
}

void DoubleCtrlMonitor::SetEnabled(bool enabled) {
    if (m_enabled == enabled) return;
    m_enabled = enabled;
    m_detector.Reset();
    SyncRawInputRegistration();
}

void DoubleCtrlMonitor::SetGameModeSuspended(bool suspended) {
    if (m_gameModeSuspended == suspended) return;
    m_gameModeSuspended = suspended;
    m_detector.Reset();
    SyncRawInputRegistration();
}

void DoubleCtrlMonitor::ResetState() {
    m_detector.Reset();
}

void DoubleCtrlMonitor::SyncRawInputRegistration() {
    if (!m_hwnd) return;
    const bool want = m_enabled && !m_gameModeSuspended;
    if (want == m_registered) return;

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01;  // HID_USAGE_PAGE_GENERIC
    rid.usUsage = 0x06;      // HID_USAGE_GENERIC_KEYBOARD
    if (want) {
        rid.dwFlags = RIDEV_INPUTSINK;
        rid.hwndTarget = m_hwnd;
        if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
            m_registered = true;
        } else {
            LOG(L"DoubleCtrlMonitor: RegisterRawInputDevices(INPUTSINK) failed err=%lu", GetLastError());
        }
    } else {
        rid.dwFlags = RIDEV_REMOVE;
        rid.hwndTarget = nullptr;
        RegisterRawInputDevices(&rid, 1, sizeof(rid));
        m_registered = false;
    }
}

LRESULT CALLBACK DoubleCtrlMonitor::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DoubleCtrlMonitor* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DoubleCtrlMonitor*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<DoubleCtrlMonitor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT DoubleCtrlMonitor::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_INPUT && m_enabled && !m_gameModeSuspended) {
        RAWINPUT raw{};
        UINT size = sizeof(raw);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) !=
                static_cast<UINT>(-1) &&
            raw.header.dwType == RIM_TYPEKEYBOARD) {
            const USHORT vk = raw.data.keyboard.VKey;
            // 忽略扩展键前缀 0xFF（如 PrintScreen/Pause 附加包）
            if (vk == 0xFF || vk == 0) return DefWindowProcW(hwnd,msg,wParam,lParam);

            const bool isUp = (raw.data.keyboard.Flags & RI_KEY_BREAK) != 0;
            const uint64_t nowMs = GetTickCount64();

            using Ev = file_search_logic::DoubleCtrlDetector::Event;
            if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL) {
                const bool anyMouseBtn =
                    ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) &
                     0x8000) != 0;
                const bool anyOtherMod =
                    ((GetAsyncKeyState(VK_SHIFT) | GetAsyncKeyState(VK_MENU) | GetAsyncKeyState(VK_LWIN) |
                      GetAsyncKeyState(VK_RWIN)) &
                     0x8000) != 0;
                if (anyMouseBtn || anyOtherMod) {
                    m_detector.Process(Ev::MouseClick, nowMs);
                    // Suppress this chord, but finish a held Ctrl on its actual release.
                    if (isUp) m_detector.Process(Ev::CtrlUp, nowMs);
                } else {
                    if (m_detector.Process(isUp ? Ev::CtrlUp : Ev::CtrlDown, nowMs)) {
                        if (m_onTriggered) m_onTriggered();
                    }
                }
            } else if (!isUp) {
                // 任意其他键按下均立即标记脏状态，彻底杜绝 Ctrl+C/V/A/Shift 等误触发
                m_detector.Process(Ev::OtherKey, nowMs);
                if (vk==VK_ESCAPE && m_onEscape) m_onEscape(static_cast<DWORD>(GetMessageTime()));
            }
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

DoubleCtrlMonitor::UiaProbeOutcome DoubleCtrlMonitor::ReadUiaFocus() {
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return {};
    struct Apartment {
        ~Apartment() { CoUninitialize(); }
    } apartment;
    winrt::com_ptr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.put()))))
        return {};
    UiaProbeOutcome outcome{};
    if (uia) {
        winrt::com_ptr<IUIAutomationElement> focused;
        if (SUCCEEDED(uia->GetFocusedElement(focused.put())) && focused) {
            CONTROLTYPEID ctrlType = 0;
            focused->get_CurrentControlType(&ctrlType);

            BOOL enabled = TRUE;
            focused->get_CurrentIsEnabled(&enabled);

            VARIANT vReadOnly{};
            VariantInit(&vReadOnly);
            bool hasValuePattern = false;
            bool valueReadOnly = false;
            if (SUCCEEDED(focused->GetCurrentPropertyValue(UIA_IsValuePatternAvailablePropertyId, &vReadOnly)) &&
                vReadOnly.vt == VT_BOOL && vReadOnly.boolVal == VARIANT_TRUE) {
                hasValuePattern = true;
                VariantClear(&vReadOnly);
                if (SUCCEEDED(focused->GetCurrentPropertyValue(UIA_ValueIsReadOnlyPropertyId, &vReadOnly)) &&
                    vReadOnly.vt == VT_BOOL) {
                    valueReadOnly = (vReadOnly.boolVal == VARIANT_TRUE);
                }
            }
            VariantClear(&vReadOnly);

            VARIANT vTextEdit{};
            VariantInit(&vTextEdit);
            bool hasTextEditPattern = false;
            if (SUCCEEDED(focused->GetCurrentPropertyValue(UIA_IsTextEditPatternAvailablePropertyId, &vTextEdit)) &&
                vTextEdit.vt == VT_BOOL && vTextEdit.boolVal == VARIANT_TRUE) {
                hasTextEditPattern = true;
            }
            VariantClear(&vTextEdit);

            outcome.completed = true;
            if (enabled) {
                if (ctrlType == UIA_EditControlTypeId) {
                    outcome.editable = !valueReadOnly;
                    outcome.knownNonEditable = valueReadOnly;
                } else if (ctrlType == UIA_DocumentControlTypeId) {
                    // 浏览器普通网页 Document 为只读，而富文本编辑区/textarea/Word/WPS/IDE 具备 TextEditPattern 或可写 ValuePattern
                    if (hasTextEditPattern || (hasValuePattern && !valueReadOnly)) {
                        outcome.editable = true;
                    } else {
                        outcome.knownNonEditable = true;
                    }
                } else if (ctrlType == UIA_ComboBoxControlTypeId && hasValuePattern && !valueReadOnly) {
                    outcome.editable = true;
                } else if (ctrlType == UIA_ListItemControlTypeId || ctrlType == UIA_ListControlTypeId ||
                           ctrlType == UIA_ButtonControlTypeId || ctrlType == UIA_HyperlinkControlTypeId ||
                           ctrlType == UIA_ImageControlTypeId || ctrlType == UIA_TabItemControlTypeId ||
                           ctrlType == UIA_TreeItemControlTypeId || ctrlType == UIA_MenuItemControlTypeId ||
                           ctrlType == UIA_PaneControlTypeId || ctrlType == UIA_GroupControlTypeId ||
                           ctrlType == UIA_WindowControlTypeId) {
                    outcome.knownNonEditable = true;
                }
            }
        }
    }
    return outcome;
}

DoubleCtrlMonitor::UiaProbeOutcome DoubleCtrlMonitor::ProbeUiaFocusWithTimeout(DWORD timeoutMs) {
    if (!m_hwnd) return {};
    return double_ctrl_focus::Probe::Try(&DoubleCtrlMonitor::ReadUiaFocus, timeoutMs);
}

DetectedContextResult DoubleCtrlMonitor::DetectForegroundContext(HWND fgHwnd) {
    using namespace file_search_logic;

    DetectedContextResult res{};
    res.foregroundHwnd = fgHwnd;
    if (!fgHwnd || !IsWindow(fgHwnd)) {
        res.mode = QuickSearchMode::Files;
        res.reasonLabel = L"桌面 · 全盘文件";
        return res;
    }

    ForegroundContext ctx{};
    wchar_t clsBuf[128]{};
    if (GetClassNameW(fgHwnd, clsBuf, ARRAYSIZE(clsBuf)) > 0) {
        ctx.classNameLower = WideLowerCopy(clsBuf);
    }

    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(fgHwnd, &pid);
    if (pid != 0) {
        ctx.exeNameLower = WideLowerCopy(workarea_logic::QueryProcessExeNameSafe(pid));
    }

    ctx.isDesktopOrShell = (ctx.classNameLower == L"progman" || ctx.classNameLower == L"workerw" ||
                            ctx.classNameLower == L"shelldll_defview" || ctx.classNameLower == L"shell_traywnd");
    ctx.isExplorerWindow =
        (ctx.classNameLower == L"cabinetwclass" || ctx.classNameLower == L"explorewclass");
    ctx.isFileDialog = IsFileOpenSaveDialog(fgHwnd, ctx.classNameLower);

    // 快速 Win32 文本光标检测（< 0.05ms）
    if (!ctx.isDesktopOrShell && !ctx.isFileDialog && tid != 0) {
        GUITHREADINFO gti{};
        gti.cbSize = sizeof(gti);
        if (GetGUIThreadInfo(tid, &gti)) {
            if (gti.hwndCaret &&
                (gti.rcCaret.right > gti.rcCaret.left || gti.rcCaret.bottom > gti.rcCaret.top)) {
                ctx.hasWin32Caret = true;
            } else if (gti.hwndFocus) {
                wchar_t fCls[128]{};
                if (GetClassNameW(gti.hwndFocus, fCls, ARRAYSIZE(fCls)) > 0) {
                    const std::wstring fLow = WideLowerCopy(fCls);
                    if (IsWin32EditClass(fLow)) {
                        const LONG_PTR style = GetWindowLongPtrW(gti.hwndFocus, GWL_STYLE);
                        if ((style & ES_READONLY) == 0) {
                            ctx.hasWin32Caret = true;
                        }
                    }
                }
            }
        }
    }

    // Item 15 + 豆包防卡死防线：
    // 1) Microsoft Office (Word/Excel/PowerPoint) 主窗口跨进程 UIA 易与 Office STA 队列互锁；
    // 2) 豆包 (Doubao.exe / DoubaoWork.exe) 基于 Chromium 147 多进程壳，跨进程 UIA GetFocusedElement 会触发
    //    WM_GETOBJECT 强制激活全量 Chromium Accessibility Tree，在部分电脑上直接诱发主线程与渲染线程死锁卡死！
    //    二者本身均为文档/AI 对话编辑上下文，跳过跨进程 UIA 探测即可安全识别且零卡死！
    const bool isOfficeApp =
        (ctx.classNameLower == L"opusapp" || ctx.classNameLower == L"xlmain" ||
         ctx.classNameLower == L"pptframeclass" || ctx.classNameLower == L"fullpageuihost" ||
         ctx.classNameLower == L"netuihwnd" || ctx.exeNameLower == L"winword.exe" ||
         ctx.exeNameLower == L"excel.exe" || ctx.exeNameLower == L"powerpnt.exe");
    const bool isUiaSensitiveChatApp =
        (ctx.exeNameLower == L"doubao.exe" || ctx.exeNameLower == L"doubaowork.exe");
    if ((isOfficeApp || isUiaSensitiveChatApp) && !ctx.hasWin32Caret) {
        ctx.uiaEditableFocus = true;
    }

    // 仅在尚未明确判断出桌面/文件对话框/Win32 光标/Office/高敏 Chromium 应用上下文时发起带 40ms 硬超时的 UIA 精准焦点探测
    if (!ctx.isDesktopOrShell && !ctx.isFileDialog && !ctx.hasWin32Caret && !isOfficeApp && !isUiaSensitiveChatApp) {
        const UiaProbeOutcome uia = ProbeUiaFocusWithTimeout(40);
        if (uia.completed) {
            ctx.uiaEditableFocus = uia.editable;
            ctx.uiaKnownNonEditable = uia.knownNonEditable;
        }
    }

    res.mode = DecideInitialSearchMode(ctx);
    if (res.mode == QuickSearchMode::Clipboard) {
        if (ctx.hasWin32Caret || ctx.uiaEditableFocus) {
            res.reasonLabel = L"智能识别 · 输入框";
        } else {
            res.reasonLabel = L"智能识别 · 聊天/编辑";
        }
    } else {
        if (ctx.isDesktopOrShell) {
            res.reasonLabel = L"智能识别 · 桌面";
        } else if (ctx.isExplorerWindow || ctx.isFileDialog) {
            res.reasonLabel = L"智能识别 · 资源管理器";
        } else {
            res.reasonLabel = L"智能识别 · 全盘文件";
        }
    }
    return res;
}
