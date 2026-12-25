"""Emit unmodified implementation spans for Win32-free x64 wake regression hosts.
Arguments: source root, empty test-build directory, Intent/Launch/Queue/Bridge. Never run a product here.
Use with Wake421Intent.cpp and Wake421Launch.cpp. Spans are also hashed for the test record.
"""
from pathlib import Path
import sys,hashlib
source,dest=map(Path,sys.argv[1:3])
kind=sys.argv[3]
assert source.is_dir() and dest.is_dir() and not dest.is_relative_to(source)
launcher=(source/'src/shell/Launcher.cpp').read_text('utf-8-sig')
def span(text,start,end):
    assert text.count(start)==1,start
    first=text.index(start)
    last=text.index(end,first+len(start))
    result=text[first:last]
    print(first,last,hashlib.sha256(result.encode()).hexdigest(),start[:64])
    return result
def launch(start,end):return span(launcher,start,end)
def emit(name,*parts):
    with (dest/(name+'.inc')).open('x',encoding='utf8',newline='\n') as output:
        output.write('\n'.join(parts))
assert kind in ('Intent','Launch','Queue','Bridge')
emit('Wake421Core',
     '#define WAKE421_ORIGINAL '+str(int('bool Launcher::TrayIntentCurrent(' not in launcher)),
     launch('namespace {\nusing activation_policy::Intent;','bool TryShellExecute('),
     '} // anonymous namespace',
     launch('void Launcher::ReportTrayActionDenied()', 'void CALLBACK ResumeUwpFrame('),
     'void CALLBACK ResumeUwpFrame(PTP_CALLBACK_INSTANCE, void*) {}',
     launch('bool RegisterReceipt(', 'bool Launcher::IsWindowFullscreenOnMonitor('),
     launch('namespace {\nbool RequestWindowClose(' if 'bool RequestWindowClose(' in launcher
            else 'bool Launcher::CloseWindowGracefully(', 'void Launcher::CloseWindowsGracefully('))

if kind=='Bridge':
    tray=(source/'src/shell/TrayBridge.cpp').read_text('utf-8-sig')
    emit('Wake421Exit',
         span(tray,'bool TrayBridge::HasUniqueTrayMain(' if 'bool TrayBridge::HasUniqueTrayMain(' in tray
                   else 'namespace {\nbool RequestTrayExit(', 'std::unordered_set<DWORD> CollectAppFamilyPids('))
    emit('Wake421Bridge',
         'namespace {',
         span(tray,'bool IsBogusHelperWindow(', 'std::wstring ResolveLaunchableMainExe('),
         span(tray,'bool TrayCanProxy(', 'bool InvokeKnownTrayObject(') if 'bool TrayCanProxy(' in tray else '',
         '} // anonymous namespace',
         span(tray,'std::unordered_set<DWORD> CollectAppFamilyPids(const std::wstring& exePath, DWORD hintPid,\n                                              const std::vector<DWORD>& knownPids) {',
              'bool TrayBridge::ToggleBackgroundApp('))
if kind=='Queue':
    emit('Wake421Queue',launch('template<class Action>\nbool QueueShellAction(', 'WindowKey FindExistingVisibleAppWindowForIdentity('))
if kind in ('Launch','Queue','Bridge'):
    emit('Wake421Submit',launch('bool TryShellExecute(', 'DWORD QueryTokenIntegrityLevel('))
    emit('Wake421DesktopSubmit',launch('DWORD LaunchDesktopItem(', 'DWORD LaunchUwpAumid('))
    resolver=(source/'src/shell/AppResolver.cpp').read_text('utf-8-sig')
    bridge=(source/'src/shell/TrayBridge.h').read_text('utf-8-sig')
    tracker=(source/'src/shell/WindowTracker.cpp').read_text('utf-8-sig')
    emit('Wake421Metadata',
         span(tracker,'struct PidMeta {', 'struct WindowAppModelProps {'),
         span(tracker,'bool QueryPidMetaCached(', 'bool IsIgnoredWindowClass('))
    emit('Wake421Collect',span(tracker,'    auto& app = ctx->apps[idx];\n    TrackedWindow win;', '    return TRUE;\n}'))
    emit('Wake421Row',span(bridge,'struct BackgroundTrayApp {','namespace TrayBridge {'))
    emit('Wake421Resolver',
         'namespace {',
         span(resolver,'std::wstring FileNameLower(', 'std::wstring AppResolver::ResolveShortcutTarget('),
         span(resolver,'bool AppResolver::IsBrowserProxyExe(', 'std::wstring AppResolver::ExtractBrowserPwaAppId('),
         span(resolver,'ResolvedAppIdentity AppResolver::ResolveConfigTarget(', 'bool AppResolver::MatchesNotificationApp('))
    emit('Wake421LaunchPath',
         'namespace {',
         launch('bool IsRegularDataFile(', 'DWORD LaunchAppsFolderItem('),
         launch('WindowKey FindExistingVisibleAppWindowForIdentity(', 'bool Launcher::MoveWindowToMonitorWorkArea('),
         launch('bool Launcher::Launch(const std::wstring& target,', 'bool Launcher::OpenFilesWithApp('))
