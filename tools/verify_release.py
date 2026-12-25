"""仅静态读取 PE 资源和 ZIP，不加载、安装或启动可执行文件。
用法: python -I -B tools/verify_release.py --source . --stage Windows-x64
      --portable MacDock-4.3.1-Windows-x64.zip --setup MacDock-Setup-4.3.1-x64.exe
"""
from __future__ import annotations
import argparse, hashlib, io, json, re, struct, zipfile
from pathlib import Path, PurePosixPath
import xml.etree.ElementTree as ET

RELEASE = "4.3.1"
PE_VERSION = RELEASE + ".0"
SETUP = f"MacDock-Setup-{RELEASE}-x64.exe"
PORTABLE = f"MacDock-{RELEASE}-Windows-x64.zip"
PROGRAMS = ("MacDock.exe", "tools/DynamicIsland/MacDockIsland.exe", "MacDock-Uninstall.exe")
CHANGELOG = f"changelogs/CHANGELOG-v{RELEASE}.md"


# Original bundled dependencies have independent PE versions and architectures.
# Keep the exact x86 adb stack and unversioned vendor files rather than relabeling them.
VENDOR = {
    "tools/AndroidMirror/AdbWinApi.dll": "c1d653030b4bde65d3e07e4d0b0979e17be56df1436cdd15528630f27808050d",
    "tools/AndroidMirror/AdbWinUsbApi.dll": "0710e894d9b40f71a670c13c694079d564c92c1279da382cfe4850983aaebe1b",
    "tools/AndroidMirror/SDL3.dll": "288aaf5b4f246bd84c276351867e3132cfcd9b0a9d25fb679c8d94b30cdf333e",
    "tools/AndroidMirror/adb.exe": "b4a6b455702684652cccf7b46258b29e653538904359a58fd4931cf3ef286b3f",
    "tools/AndroidMirror/avcodec-63.dll": "159928e3bbe7beaca046ccf831fdf44f1e5559c0e63417f007889a6bb2c5de88",
    "tools/AndroidMirror/avformat-63.dll": "4dbb0c1c8262f7ae45e7edc4866e26f53b358bf4fc7a0b971f15d1f2d7baf22f",
    "tools/AndroidMirror/avutil-61.dll": "52eb504ced0ea6d9e936d348df51c8aaeec1cae8fa4a7dba339fea87d7cce725",
    "tools/AndroidMirror/libusb-1.0.dll": "0c82e969c046d816507a2fe1e57253a334cb203bd6ea223194ad17c007154f32",
    "tools/AndroidMirror/scrcpy.exe": "64bcee493d9243dab1e84093928014348738e31f3225e67558210e6b6cfb9cd6",
    "tools/AndroidMirror/swresample-7.dll": "7b57e891bf09c43422d79f98cf9d1830c4b1d48a251423ce5fb8c2048eb8fc1e",
    "tools/MirrorDock/mirror_dock.exe": "85962d6c1397e6a2603d8b00916fa2fa15d4890af123c6d58de87975546f5e2f"
}
LAYOUT_DIGEST = "10f885c4ee10c2eb6c37f5d67bf1026e889f2f4c69181372e8e7d387c61fcd31"

def require(ok, message):
    if not ok:
        raise ValueError(message)


def digest(bs):
    return hashlib.sha256(bs).hexdigest()


def unpack(fmt, data, offset):
    return struct.unpack_from("<" + fmt, data, offset)


def read_pe(data):
    """解析本项目构建产物；不调用 LoadLibrary、版本查询器或签名服务。"""
    require(data[:2] == b"MZ", "不是 Windows 程序")
    pe, = unpack("I", data, 60)
    require(data[pe:pe+4] == b"PE\x00\x00", "PE 文件头不匹配")
    machine, count = unpack("HH", data, pe+4)
    optional_size, = unpack("H", data, pe+20)
    optional = pe + 24
    magic, = unpack("H", data, optional)
    require(magic in (0x20b, 0x10b), "PE 可选头不匹配")
    directory = optional + (112 if magic == 0x20b else 96)
    checksum, = unpack("I", data, optional+64)
    flags, = unpack("H", data, optional+70)
    sections = []
    for n in range(count):
        pos = optional+optional_size+40*n
        addr, raw, disk = unpack("III", data, pos+12)
        sections.append((addr, raw, disk))

    def mapped(addr, size):
        for origin, raw, disk in sections:
            start = addr-origin
            if 0 <= start and start+size <= raw and disk+start+size <= len(data):
                return disk+start
        raise ValueError("资源地址超出 PE 片段")

    resources = {}
    rva, length = unpack("II", data, directory+16)
    if rva and length:
        base = mapped(rva, length)

        def walk(offset, keys):
            require(len(keys) <= 2 and offset+16 <= length, "资源树深度或偏移不正确")
            names, numbers = unpack("HH", data, base+offset+12)
            require(offset+16+8*(names+numbers) <= length, "资源目录截断")
            for idx in range(names, names+numbers):
                key, link = unpack("II", data, base+offset+16+8*idx)
                if link & 0x80000000:
                    walk(link & 0x7fffffff, keys+(key,))
                else:
                    require(link+16 <= length, "资源内容目录截断")
                    addr, size = unpack("II", data, base+link)
                    start = mapped(addr, size)
                    resources[keys+(key,)] = data[start:start+size]
        walk(0, ())
    cert_offset, cert_len = unpack("II", data, directory+32)
    report = dict(sha256=digest(data), bytes=len(data), machine=hex(machine),
                  magic=hex(magic), guard_cf=bool(flags & 0x4000), checksum=hex(checksum),
                  embedded_certificate_table=bool(cert_offset and cert_len))
    versions = [version_block(v) for k, v in resources.items() if k[0]==16]
    report["versions"] = versions
    report["manifest_versions"] = []
    for keys, blob in resources.items():
        if keys[0] == 24:
            for element in ET.fromstring(blob).findall("./{*}assemblyIdentity"):
                report["manifest_versions"].append(element.attrib.get("version"))
    return report, resources


def version_block(blob):
    def align(n): return (n+3) & ~3
    def node(at, stop, depth):
        size, n, kind = unpack("HHH",blob,at)
        end = at+size
        require(depth<=5 and size>=8 and end<=stop, "版本资源截断")
        cur=at+6
        while cur+2<=end and blob[cur:cur+2]!=b"\0\0":
            cur+=2
        require(cur+2<=end, "版本键缺失")
        name=blob[at+6:cur].decode("utf-16le")
        cur=align(cur+2)
        span=n*(2 if kind==1 else 1)
        require(not n or cur+span<=end, "版本值缺失")
        value=blob[cur:cur+span]
        cur=align(cur+span)
        children={}
        while cur+8<=end:
            key, child, cur=node(cur,end,depth+1)
            require(key not in children, "重复版本字段")
            children[key]=child
        if children:
            children["_fixed"]=value
            return name, children, align(end)
        return name, value.decode("utf-16le").rstrip("\0") if kind else value, align(end)

    key, root, _ = node(0,len(blob),0)
    require(key=="VS_VERSION_INFO" and isinstance(root,dict), "未找到版本资源")
    signature, _, fm, fl, pm, pl = unpack("6I",root["_fixed"],0)
    require(signature==0xfeef04bd, "固定版本头不正确")

    def dotted(major,minor):
        return ".".join(str(q) for q in (major>>16, major&65535, minor>>16, minor&65535))

    names=["OriginalFilename","FileVersion","ProductVersion","FileDescription"]
    tables={table:{k:v.get(k) for k in names} for table,v in root.get("StringFileInfo",{}).items() if table!="_fixed"}
    return {"file":dotted(fm,fl),"product":dotted(pm,pl),"strings":tables}


def check_exe(name, blob):
    meta, res = read_pe(blob)
    require(meta["machine"]=="0x8664" and meta["magic"]=="0x20b", f"{name}: 架构不是 x64")
    require(meta["versions"], f"{name}: 缺少版本")
    require(meta["guard_cf"] and int(meta["checksum"],16)!=0, f"{name}: 普通发布构建标记不完整")
    for token in ("MacDock.Offline.Seal/1","MacDock.Isolated.Client/3","MacDock.Offline.Binary/1","MacDock.Isolated.Island/","MD421_"):
        require(token.encode() not in blob and token.encode("utf-16le") not in blob,
                f"{name}: 混入内部验证组件")
    for pair in meta["versions"]:
        require(pair["file"]==pair["product"]==PE_VERSION, f"{name}: 固定版本不符")
        require(pair["strings"], f"{name}: 缺少字符串版本")
        for fields in pair["strings"].values():
            require(fields["FileVersion"]==fields["ProductVersion"]==PE_VERSION, f"{name}: 字符串版本不符")
            require(fields["OriginalFilename"]==PurePosixPath(name).name, f"{name}: 原始文件名不符")
            require(fields["FileDescription"].startswith(f"MacDock v{RELEASE} 内部测试候选 "), f"{name}: 描述或候选渠道不符")
    if name == "MacDock.exe":
        require(" 内部测试候选 — 原生 C++20".encode("utf-16le") in blob and
                " 正式版 — 原生 C++20".encode("utf-16le") not in blob, "主程序关于页面未标为候选")
    if name == SETUP:
        require("内部测试候选（未签名），请勿覆盖日用版".encode("utf-16le") in blob,
                "安装器缺少候选及覆盖提示")
    if name in (SETUP,"MacDock-Uninstall.exe"):
        require(meta["manifest_versions"]==[PE_VERSION], f"{name}: 安装清单版本不一致")
    return meta, res


def zip_files(blob):
    """返回内容而不是解压到磁盘；禁止重复路径和未约定的目录名。"""
    with zipfile.ZipFile(io.BytesIO(blob)) as z:
        seen=set()
        files={}
        size=0
        for i in z.infolist():
            name=i.filename
            parts=name.replace("\\","/").split("/")
            require(not i.is_dir() and not (i.flag_bits&1) and ":" not in name and
                    all(p and p not in (".","..") and p==p.rstrip(" .") for p in parts), f"包内路径异常: {name}")
            name="/".join(parts)
            require(name.casefold() not in seen, f"重复项: {name}")
            seen.add(name.casefold())
            size+=i.file_size
            require(size<512*1024**2,"包内数据超出预期")
            files[name]=z.read(i)
    return files


def check_source(home):
    targets={
        "CMakeLists.txt":[f"project(MacDock VERSION {RELEASE} "],
        "src/app/Config.h":[f'kMacDockVersionStr[] = L"{RELEASE}"', "kMacDockVersionW = kMacDockVersionStr;"],
        "src/app/Config.cpp":['root.Insert(L"configVersion", JsonValue::CreateNumberValue(12))'],
        "installer/setup_main.cpp":[f'kVersion[] = L"{RELEASE}"','L"DisplayVersion", kVersion'],
        "installer/setup.manifest":[f'version="{PE_VERSION}"'],
        "installer/uninstall.manifest":[f'version="{PE_VERSION}"'],
        "package_release.ps1":[f"$Version = '{RELEASE}'"],
        "src/shell/BugReportService.cpp":['payload.Insert(L"version", JsonValue::CreateStringValue(kMacDockVersionStr))'],
        "src/shell/UpdateChecker.cpp":["CompareSemver(kMacDockVersionStr, manifest.version)", "currentVersion = kMacDockVersionStr"],
    }
    targets.update({
        "src/ui/MenuBarWindow.cpp": ['L"关于 MacDock v") + kMacDockVersionW'],
        "src/ui/SettingsWindow.cpp": ['kMacDockVersionW + L" 偏好设置"', 'std::wstring(L"v") + kMacDockVersionW'],
        "src/ui/OnboardingWindow.cpp": ['kMacDockVersionStr + L" 新功能"'],
        "installer/BundledFiles.inc": [CHANGELOG],
        CHANGELOG: [f"# MacDock {RELEASE}"],
        "README.md": [f"# MacDock {RELEASE}｜Windows x64 内部测试候选", SETUP, PORTABLE, PE_VERSION],
    })
    targets["src/shell/BugReportService.cpp"].append('L"MacDock-Client/") + kMacDockVersionW')
    targets["src/shell/UpdateChecker.cpp"].append('L"MacDock-Updater/") + kMacDockVersionStr')
    targets["src/app/Config.cpp"].append('L"exportedByAppVersion", JsonValue::CreateStringValue(kMacDockVersionStr)')
    targets["installer/setup_main.cpp"].extend([
        'uiCfg.version = kVersion;',
        'ReadRegStr(HKEY_CURRENT_USER,chosenKey,L"DisplayVersion")!=kVersion',
    ])
    targets["package_release.ps1"].append('$expectedSetupName = "MacDock-Setup-$Version-x64.exe"')
    for name in ("res/MacDock.rc","tools/DynamicIsland/island.rc","installer/setup.rc","installer/uninstall.rc"):
        targets[name]=[f'VALUE "FileVersion", "{PE_VERSION}"',f'VALUE "ProductVersion", "{PE_VERSION}"',
                       f"FILEVERSION {PE_VERSION.replace('.',',')}",f"PRODUCTVERSION {PE_VERSION.replace('.',',')}",f"MacDock v{RELEASE} 内部测试候选 "]
    targets["installer/setup.rc"].append(SETUP)
    targets["src/ui/MenuBarWindow.cpp"].append('L" 内部测试候选 — 原生 C++20')
    targets["installer/FlagshipInstallerUI.h"]=['内部测试候选（未签名），请勿覆盖日用版',
                                                'm_cfg.version + L" 内部候选安装程序"',
                                                '请核对本地目录，升级时需额外临时空间']
    targets["installer/setup_main.cpp"].extend(['可用空间未知，请核对本地目录及临时空间',
                                                '可用 %.1f GiB · 升级需额外临时空间',
                                                '空间偏少，请先释放空间'])
    errors=[]
    for name,items in targets.items():
        content=(home/name).read_text(encoding="utf-8-sig")
        for expected in items:
            if expected not in content:
                errors.append(name+": "+expected)
    require(not errors, "源码版本检查失败:\n"+"\n".join(errors))
    return {"version": RELEASE,"files":len(targets),"checks":sum(map(len,targets.values()))}


def check_layout(files):
    require(digest("\n".join(sorted(files)).encode())==LAYOUT_DIGEST, "内部候选包文件名清单不符")
    guide=files["README.md"].decode("utf-8-sig")
    require(guide.startswith(f"# MacDock {RELEASE}｜Windows x64 内部测试候选") and
            all(item in guide for item in (PE_VERSION, SETUP, PORTABLE, "未签名")),
            "候选版说明缺失、版本号或包名错误")
    packages=re.findall(r"MacDock[-\w.]+?\.(?:exe|zip)\b",guide,re.IGNORECASE)
    require(all(x in (SETUP,PORTABLE,"MacDock.exe") for x in packages) and
            not re.search(r"https?://|(?:build|package_release)\.ps1\b",guide,re.IGNORECASE),
            "候选指南混入其他版本下载或非本次构建入口")
    vendor={}
    for name,want in VENDOR.items():
        data=files[name]
        require(digest(data)==want, f"{name}: 随附第三方组件与基线不同")
        meta,_=read_pe(data)
        vendor[name]=dict(machine=meta["machine"],file_versions=[x["file"] for x in meta["versions"]],
                          sha256=meta["sha256"])
    return vendor


def check_dist(stage, portable, setup):
    require(portable.name==PORTABLE and setup.name==SETUP, "外部包名与目标版本不符")
    files={p.relative_to(stage).as_posix():p.read_bytes() for p in stage.rglob("*") if p.is_file()}
    vendor=check_layout(files)
    require(CHANGELOG in files and files.get("CHANGELOG.md")==files[CHANGELOG] and
            b"4.3.1" in files[CHANGELOG], "更新日志缺失或与本版不符")
    results={}
    for name in PROGRAMS:
        results[name],_=check_exe(name,files[name])
    results[SETUP],res=check_exe(SETUP,setup.read_bytes())
    payloads=[v for k,v in res.items() if k[:2]==(10,201)]
    require(len(payloads)==1,"缺少唯一的安装载荷")
    payload=payloads[0]
    require(zip_files(payload)==files, "安装载荷文件或哈希不符")
    flat=portable.read_bytes()
    require(zip_files(flat)==files,"便携包内容与发布目录不一致")
    require(flat==payload,"便携包和安装包载荷不是同一份 ZIP")
    return dict(pe=results,vendor=vendor,portable_sha256=digest(flat),payload_sha256=digest(payload),
                stage_sha256={k:digest(v) for k,v in sorted(files.items())},count=len(files))


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source",type=Path)
    parser.add_argument("--stage",type=Path)
    parser.add_argument("--portable",type=Path)
    parser.add_argument("--setup",type=Path)
    args=parser.parse_args()
    require(args.source or args.stage,"请至少指定源码目录或完整包组")
    report={}
    if args.source: report["source"]=check_source(args.source)
    if args.stage or args.portable or args.setup:
        require(args.stage and args.portable and args.setup,"须同时指定发布目录、便携包和安装包")
        report["release"]=check_dist(args.stage,args.portable,args.setup)
    print(json.dumps(report,indent=2,ensure_ascii=False))
