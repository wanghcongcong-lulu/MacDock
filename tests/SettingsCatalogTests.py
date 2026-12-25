"""Keep keyboard search destinations on the correct tab of the native UI."""
import re
from pathlib import Path

text=(Path(__file__).resolve().parents[1]/'src/ui/SettingsWindow.cpp').read_text(encoding='utf-8-sig')
catalog=text.split('static const CatalogItem kCatalog[] = {',1)[1].split('};',1)[0]
items=re.findall(r'\{(\d+),\s*L"([^"]+)",\s*L"([^"]+)",\s*L"([^"]+)",\s*L"([^"]*)"\}',catalog)
layout=text.split('void SettingsWindow::BuildLayout() {',1)[1].split('\n}\n',1)[0]
tabs={}
tab=None
for line in layout.splitlines():
    group=re.match(r'    (?:} else )?if \(m_activeTab == (\d+)\) \{',line)
    if group: tab=int(group.group(1))
    elif line.startswith('    } else {') and tab==8: tab=9
    section=re.search(r'addSection\(L"([^"]+)"',line)
    if tab is not None and section: tabs.setdefault(tab,[]).append(section.group(1))
assert len(items)==catalog.count('{') and len(items)>=29 and set(tabs)==set(range(10)),(len(items),tabs.keys())
assert len(set(item[1] for item in items))==len(items)
errors=[]
for idx,title,desc,keys,anchor in items:
    targets=[section for section in tabs[int(idx)] if anchor and anchor in section]
    if len(targets)!=1: errors.append((idx,title,anchor,targets))
    if len(title)>34 or len(desc)>52: errors.append(('long label',title,desc))
for tag in ('恢复原生任务栏','多邮箱 IMAP 提醒','通知横幅与角标','自定义全局快捷键','开发者更新日志','鸿蒙 HarmonyOS 镜像','iPhone (iOS) 屏幕镜像'):
    if not any(tag in anchor for *_,anchor in items):errors.append(('no direct link',tag))
for action,control in [('配置预设','kCtrlExportPreset'),('恢复原生任务栏','kCtrlOpenOnboarding'),
                       ('任务栏','kCtrlTaskbarMode'),('双击 ctrl','kCtrlResetQuickSearchDoubleCtrl')]:
    current=None
    for line in layout.splitlines():
        match=re.search(r'addSection\(L"([^"]+)"',line)
        if match: current=match.group(1)
        if control in line and current is not None: break
    else: raise AssertionError(control)
    if not any((action in title or action in keys) and anchor in current for _,title,_,keys,anchor in items):
        errors.append(('mismatched control',action,current))
for error in errors: print('FAIL',error)
assert not errors,len(errors)
print('PASS tabs=%d results=%d unique_destinations=%d' % (len(tabs),len(items),len(set((i[0],i[-1]) for i in items))))
