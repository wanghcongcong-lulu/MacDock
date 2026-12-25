"""Regression checks for the offline release verifier. No files are changed."""
from pathlib import Path
import json, sys
HOME=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(HOME/'tools'))
import verify_release as v

MUTATIONS={
    'candidate-about':('src/ui/MenuBarWindow.cpp','L" 内部测试候选 — 原生 C++20'),
    'candidate-setup':('installer/FlagshipInstallerUI.h','内部测试候选（未签名），请勿覆盖日用版'),
    'candidate-setup-title':('installer/FlagshipInstallerUI.h','m_cfg.version + L" 内部候选安装程序"'),
    'candidate-size-hint':('installer/FlagshipInstallerUI.h','请核对本地目录，升级时需额外临时空间'),
    'disk-unknown':('installer/setup_main.cpp','可用空间未知，请核对本地目录及临时空间'),
    'disk-units':('installer/setup_main.cpp','可用 %.1f GiB · 升级需额外临时空间'),
    'disk-low':('installer/setup_main.cpp','空间偏少，请先释放空间'),
    'guide-version':('README.md',f'# MacDock {v.RELEASE}｜Windows x64 内部测试候选'),
    'guide-setup':('README.md',v.SETUP),
    'guide-portable':('README.md',v.PORTABLE),
    'guide-file-version':('README.md',v.PE_VERSION),
    'cmake':('CMakeLists.txt',f'project(MacDock VERSION {v.RELEASE} '),
    'source-version':('src/app/Config.h',f'kMacDockVersionStr[] = L"{v.RELEASE}"'),
    'source-alias':('src/app/Config.h','kMacDockVersionW = kMacDockVersionStr;'),
    'about-caption':('src/ui/MenuBarWindow.cpp','L"关于 MacDock v") + kMacDockVersionW'),
    'settings-caption':('src/ui/SettingsWindow.cpp','kMacDockVersionW + L" 偏好设置"'),
    'settings-version':('src/ui/SettingsWindow.cpp','std::wstring(L"v") + kMacDockVersionW'),
    'wizard':('src/ui/OnboardingWindow.cpp','kMacDockVersionStr + L" 新功能"'),
    'feedback-version':('src/shell/BugReportService.cpp','payload.Insert(L"version", JsonValue::CreateStringValue(kMacDockVersionStr))'),
    'feedback-UA':('src/shell/BugReportService.cpp','L"MacDock-Client/") + kMacDockVersionW'),
    'online-client':('src/shell/UpdateChecker.cpp','CompareSemver(kMacDockVersionStr, manifest.version)'),
    'online-status':('src/shell/UpdateChecker.cpp','currentVersion = kMacDockVersionStr'),
    'online-header':('src/shell/UpdateChecker.cpp','L"MacDock-Updater/") + kMacDockVersionStr'),
    'setup-version':('installer/setup_main.cpp',f'kVersion[] = L"{v.RELEASE}"'),
    'setup-panel':('installer/setup_main.cpp','uiCfg.version = kVersion;'),
    'uninstall-entry':('installer/setup_main.cpp','L"DisplayVersion", kVersion'),
    'read-registration':('installer/setup_main.cpp','ReadRegStr(HKEY_CURRENT_USER,chosenKey,L"DisplayVersion")!=kVersion'),
    'manifest':('installer/setup.manifest',f'version="{v.PE_VERSION}"'),
    'uninstall-manifest':('installer/uninstall.manifest',f'version="{v.PE_VERSION}"'),
    'profile-schema':('src/app/Config.cpp','root.Insert(L"configVersion", JsonValue::CreateNumberValue(12))'),
    'preset-origin':('src/app/Config.cpp','L"exportedByAppVersion", JsonValue::CreateStringValue(kMacDockVersionStr)'),
    'bundle':('installer/BundledFiles.inc',v.CHANGELOG),
    'package-version':('package_release.ps1',f"$Version = '{v.RELEASE}'"),
    'package-filename':('package_release.ps1','$expectedSetupName = "MacDock-Setup-$Version-x64.exe"'),
    'packaged-notes':(v.CHANGELOG,f'# MacDock {v.RELEASE}'),
}
MUTATIONS['resource-filename']=('installer/setup.rc',v.SETUP)
numbers=v.PE_VERSION.replace('.',',')
for file in ('res/MacDock.rc','tools/DynamicIsland/island.rc','installer/setup.rc','installer/uninstall.rc'):
    for needle in (f'MacDock v{v.RELEASE} 内部测试候选 ', f'FILEVERSION {numbers}',f'PRODUCTVERSION {numbers}',f'VALUE "FileVersion", "{v.PE_VERSION}"',f'VALUE "ProductVersion", "{v.PE_VERSION}"'):
        MUTATIONS[file+':'+needle]=(file,needle)

class View:
    def __init__(self,rel,needle):self.rel,self.needle=rel,needle
    def __truediv__(self,rel):
        if rel==self.rel:return self
        return HOME/rel
    def read_text(self,encoding='utf-8'):
        actual=(HOME/self.rel).read_text(encoding=encoding)
        if self.needle not in actual:raise RuntimeError('No such field: '+self.needle)
        return actual.replace(self.needle,'[invalid-version]')

def run():
    # Windows PowerShell 5.1 decodes scripts without a BOM using the
    # current ANSI code page. A Chinese smart quote can break parsing.
    for script in ("package_release.ps1","build.ps1"):
        data=(HOME/script).read_bytes()
        if not data.isascii() and not data.startswith(b"\xef\xbb\xbf"):
            raise RuntimeError(f"{script}: add a UTF-8 BOM for Windows PowerShell 5.1")
        data.decode("utf-8-sig")
    result=v.check_source(HOME)
    if len(MUTATIONS)!=result["checks"]:raise RuntimeError("Add tests for every new source field")
    missed=[]
    for name,(f,needle) in MUTATIONS.items():
        try:v.check_source(View(f,needle))
        except ValueError:continue
        missed.append(name)
    print(json.dumps(dict(positive=1,mutations=len(MUTATIONS),missed=missed),ensure_ascii=False))
    return not missed

def check_stage(stage):
    files={p.relative_to(stage).as_posix():p.read_bytes() for p in stage.rglob('*') if p.is_file()}
    v.check_layout(files)
    for name in v.PROGRAMS:v.check_exe(name,files[name])
    count=0
    def refused(method,*args):
        nonlocal count
        try:method(*args)
        except ValueError:count+=1;return
        raise RuntimeError("Unexpected package accepted")
    guide=files["README.md"]
    for changed in [b"",guide.replace(v.RELEASE.encode(),b"0.0.0"),guide+b" MacDock-Setup-4.1.4-x64.exe",
                    guide+b" build.ps1 -Clean",guide+b" ![](https://example.invalid/local)"]:
        refused(v.check_layout,{**files,"README.md":changed})
    for name in v.VENDOR:
        bad=files.copy();bad[name]=bad[name]+b'wrong-version'
        refused(v.check_layout,bad)
    bad=files.copy();bad.pop(v.CHANGELOG);refused(v.check_layout,bad)
    refused(v.check_layout,{**files,'tests/Probe.exe':b'not-shipped'})
    for name in v.PROGRAMS:
        refused(v.check_exe,name,files[name]+b'MacDock.Offline.Seal/1')
        refused(v.check_exe,name,files[name]+('MD421_'.encode('utf-16le')))
        other=next(n for n in v.PROGRAMS if n!=name)
        refused(v.check_exe,name,files[other])
        tag=f'MacDock v{v.RELEASE} 内部测试候选 '.encode('utf-16le')
        assert tag in files[name]
        refused(v.check_exe,name,files[name].replace(tag,b'x'*len(tag)))
    tag=' 内部测试候选 — 原生 C++20'.encode('utf-16le')
    assert tag in files['MacDock.exe']
    refused(v.check_exe,'MacDock.exe',files['MacDock.exe'].replace(tag,b'x'*len(tag)))
    print(json.dumps(dict(valid_vendor=len(v.VENDOR),valid_core=len(v.PROGRAMS),refused=count)))

if __name__=='__main__':
    if not run():sys.exit(1)
    if len(sys.argv)==2:check_stage(Path(sys.argv[1]))
