"""Build-only source selection for the offline tray regression. No product binaries are launched.
Outputs must point into a new, private test build directory, not a checkout."""
from pathlib import Path
import hashlib, json, sys

def extract(tree, out):
    src, tests = tree/'src', Path(__file__).resolve().parent
    records = []
    def read(path):
        records.append(dict(source=path.name, sha256=hashlib.sha256(path.read_bytes()).hexdigest()))
        return path.read_text('utf-8-sig')
    def part(text, start, end):
        i = text.index(start)
        j = text.index(end, i + len(start))
        return text[i:j]
    def emit(name, payload):
        with (out/('Tray421'+name+'.inl')).open('x',encoding='utf-8') as f:
            f.write(payload)
    t = read(src/'shell'/'TrayBridge.cpp')
    h = read(src/'shell'/'TrayBridge.h')
    l = read(src/'shell'/'Launcher.cpp')
    m = read(src/'ui'/'MenuBarWindow.cpp')
    d = read(src/'dock'/'DockTrayPopupWindow.cpp')
    mh = read(src/'ui'/'MenuBarWindow.h')
    dh = read(src/'dock'/'DockTrayPopupWindow.h')
    read(src/'shell'/'Launcher.h')
    read(src/'shell'/'ActivationTray.h')
    read(src/'shell'/'TrayWakeLogic.h')
    # Omit the expensive composition-only declaration and include the actual tray data model.
    emit('Model',h[h.index('struct TrayIconEntry'):])
    emit('BarData',part(mh,'    enum class BarItemId','    BarBinding BindBar('))
    emit('PanelData',part(dh,'    struct RectF','    static LRESULT CALLBACK WndProc('))
    # Preserve whole function bodies; the few WndProc cuts select only the tested message cases.
    selectors=[
      part(t,'enum class TrayProcess','HWND FindBestAppMainWindow('),
      part(t,'// Resolve a single existing accessibility object.', '}  // namespace'),
      part(t, ('bool TrayBridge::HasUniqueTrayMain(' if 'bool TrayBridge::HasUniqueTrayMain(' in t else 'namespace {\nbool RequestTrayExit('), 'std::unordered_set<DWORD> CollectAppFamilyPids('),
      part(t, 'namespace {\n// Limit slow COM providers', 'std::vector<TrayIconEntry> TrayBridge::EnumerateTrayIcons()'),
      'namespace {\n'+part(t,'struct TrayRightClickTarget {','std::vector<ContextMenuItem> TrayBridge::CaptureNativeTrayMenu('),
      part(t,'std::function<void()> TrayBridge::RefreshSignal(', 'bool TrayBridge::SetSystemProxyEnabled(')
    ]
    if 'bool Launcher::CloseIfCurrent(' in l:
        emit('Close', part(l, 'namespace {\nbool RequestWindowClose(', 'void Launcher::CloseWindowsGracefully('))
        emit('ExitBody', selectors[0]+'\n'+selectors[2])
    emit('Bridge','\n'.join(selectors))
    intent=part(l,'activation_policy::Intent Launcher::BeginIntent(', 'bool Launcher::StageIntentCurrent(')
    if 'bool Launcher::TrayIntentCurrent(' in l and 'bool Launcher::TrayIntentCurrent(' not in intent:
        i=l.index('bool Launcher::TrayIntentCurrent(')
        intent+=l[i:l.index('\n}',i)+3]
    emit('Intent',intent)
    mb=part(m,'MenuBarWindow::BarBinding MenuBarWindow::BindBar(', 'void MenuBarWindow::ShowLogoMenu(')
    mb+=part(m,'void MenuBarWindow::CancelTrayMenuRequest()', 'void MenuBarWindow::RefreshTrayAsync(')
    click=m[m.index('void MenuBarWindow::HandleItemClick('):]
    mb+=part(click,'void MenuBarWindow::HandleItemClick(', '        case BarItemId::Logo:')
    mb+=part(click,'        case BarItemId::BgApp:', '        case BarItemId::BgCollapse:')+'        default: break; }\n}\n'
    event=m[m.index('LRESULT MenuBarWindow::HandleMessage('):]
    mb+=part(event,'LRESULT MenuBarWindow::HandleMessage(', '        case WM_MOUSEACTIVATE:')
    mb+='        case WM_TIMER:\n'+part(event,'            if (wParam == kTimerNativeTrayMenu)', '            if (wParam == kTimerAfterTrayMenu)')+'            return 0;\n'
    mb+=part(event, '        case WM_CANCELMODE:', '            } else if (msg == WM_RBUTTONUP && m_contextMenu)')
    mb+='            } return 0;\n        }\n    }\n    return 0;\n}\n'
    emit('Bar',mb)
    dd=part(d,'void DockTrayPopupWindow::CancelTrayMenuRequest()', 'void DockTrayPopupWindow::ShowTrayFallback(')
    dd+=part(d,'int DockTrayPopupWindow::HitTrayPart(', '        case WM_ACTIVATE:')
    event=d[d.index('LRESULT DockTrayPopupWindow::HandleMessage('):]
    dd+=part(event,'        case WM_TIMER:', '            if (wParam == kTimerTrayAnim)')+'            return 0;\n'
    dd+=part(event,'        case WM_LBUTTONDOWN:', '            for (const auto& t : m_tiles)')+'            return 0;\n        }\n    }\n    return 0;\n}\n'
    emit('Panel',dd)
    with (out/'extraction.json').open('x', encoding='utf-8') as f:
        json.dump(dict(sources=records,slices={p.name:hashlib.sha256(p.read_bytes()).hexdigest() for p in out.glob('Tray421*.inl')}),f,indent=2)

if __name__=='__main__':
    extract(Path(sys.argv[1]).resolve(),Path(sys.argv[2]).resolve())
