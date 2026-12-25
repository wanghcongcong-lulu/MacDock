// 4.2.1: synthetic deployment and process/registration fixtures. Never start
// a product executable, installer, desktop service, real registry or shortcut.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include "InstallTransaction.h"
#ifndef DEPLOY_ONLY
#include "UpgradeGuard.h"
#include "LocalCachePolicy.h"
#include "core/PackageVersion.h"
#endif

namespace {
namespace fs=std::filesystem;
int checks{}, failures{};
void Check(bool ok,int line,const char* text) {
    ++checks;
    if (!ok && ++failures<=18) std::printf("FAIL %d: %s\n",line,text);
}
#define EXPECT(q) Check(!!(q),__LINE__,#q)

void Write(const fs::path& file,const std::string& text) {
    fs::create_directories(file.parent_path());
    auto out=std::ofstream(file,std::ios::binary|std::ios::trunc);
    out<<text;
    out.close();
    if (!out) throw std::runtime_error("synthetic write");
}
std::string Read(const fs::path& file) {
    std::ifstream in(file,std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),{});
}
void TestDeploy(const fs::path& base) {
    // No files exist before this test except the dedicated work directory.
    const std::array<fs::path,3> artifacts{L"MacDock.exe",L"tools/DynamicIsland/MacDockIsland.exe",L"MacDock-Uninstall.exe"};
    auto before=checks, failed=failures;
    unsigned succeeded=0, failedExpectedly=0;
    for(int mode=0;mode<11;++mode){
        const fs::path root=base/(L"升级 临时 "+std::to_wstring(mode));
        auto staged=root/L"_fixture", backup=root/L"_rollback_421";
        if (!fs::create_directory(root) || !fs::create_directory(staged)) throw std::runtime_error("root");
        for(auto& item:artifacts) {
            if(mode!=0) Write(root/item,"version 4.2.0/"+item.filename().string());
            Write(staged/item,"version 4.2.1/"+item.filename().string());
        }
        Write(root/L"user/私人文件.txt","dummy: not part of release");
        Write(root/L"config.json",R"({"configVersion":12,"hideOnMaximized":false})");
        Write(root/L"tools/DynamicIsland/private-note.json","non-release");
        const auto oldConfig=Read(root/L"config.json");
        if (mode==6) Write(backup/L"MacDock.exe","4.2.0 pending interrupted transaction");
        if (mode==7) {
            fs::remove(root/artifacts[1]);
            fs::create_directories(root/artifacts[1]);
        }
        HANDLE file=INVALID_HANDLE_VALUE;
        if (mode==8) {
            file=CreateFileW((root/artifacts[1]).c_str(),GENERIC_READ,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
            if(file==INVALID_HANDLE_VALUE) throw std::runtime_error("lock");
        }
        if(mode==9 || mode==10) Write(staged/L"z-new-item.txt","new item");
        size_t moved=0;
        std::wstring error;
        bool changed=false;
        auto deploy=[&]() {
            return install_tx::Deploy(staged,root,backup,error,[&]() {
                for(auto& item:artifacts)
                    if(Read(root/item)!="version 4.2.1/"+item.filename().string()) return false;
                if(mode==3) throw std::runtime_error("post-copy verify");
                if(mode==5){
                    // A foreign edit during post-copy verification is neither the
                    // candidate nor the old version. Retain it AND the old bytes.
                    Write(root/artifacts[0],"new external content not owned by setup");
                    changed=true;
                }
                return mode!=2 && mode!=5 && mode!=9;
            },[&](size_t n,size_t total){
                EXPECT(n<=total && n==++moved);
                if(mode==4 && n==2) throw std::runtime_error("mid-copy interruption");
                if(mode==10 && n==1) Write(root/L"z-new-item.txt","other writer won the race");
            });
        };
        const bool ok=deploy();
        if(file!=INVALID_HANDLE_VALUE) CloseHandle(file);
        const bool want=mode==0||mode==1;
        EXPECT(ok==want);
        if (ok && want) ++succeeded;
        if (!ok && !want) ++failedExpectedly;
        EXPECT(ok==error.empty());
        EXPECT(Read(root/L"config.json")==oldConfig);
        EXPECT(Read(root/L"user/私人文件.txt")=="dummy: not part of release");
        EXPECT(Read(root/L"tools/DynamicIsland/private-note.json")=="non-release");
        for(auto& item:artifacts){
            if(mode==7 && item==artifacts[1]) {EXPECT(fs::is_directory(root/item));continue;}
            if(mode==5 && item==artifacts[0] && changed) {
                EXPECT(Read(root/item)=="new external content not owned by setup");
                EXPECT(Read(backup/item)=="version 4.2.0/MacDock.exe");
                continue;
            }
            EXPECT(Read(root/item)==std::string(want?"version 4.2.1/":"version 4.2.0/")+item.filename().string());
        }
        if(mode==6) EXPECT(Read(backup/L"MacDock.exe")=="4.2.0 pending interrupted transaction");
        if(mode==9) EXPECT(!fs::exists(root/L"z-new-item.txt"));
        if(mode==10) EXPECT(Read(root/L"z-new-item.txt")=="other writer won the race");
        if(mode!=5&&mode!=6) EXPECT(!fs::exists(backup));
    }
    std::printf("deploy normal=%u/2 faults_refused=%u/9 checks=%d failures=%d\n",
                succeeded,failedExpectedly,checks-before,failures-failed);
}

void TestPreservedTime(const fs::path& home) {
    const auto before=checks,prior=failures;
    unsigned edits=0,retained=0;
    for (int mode=0; mode<6; ++mode) {
        const fs::path dir=home/(L"相同长度和时间 "+std::to_wstring(mode));
        const auto stage=dir/L"_stage", backup=dir/L"_rollback";
        const auto a=dir/L"a.txt",b=dir/L"b.txt",old=backup/L"a.txt",next=stage/L"b.txt";
        Write(a,"old1"); Write(b,"old2"); Write(stage/L"a.txt","new1"); Write(next,"new2");
        auto change=[&](const fs::path& file) {
            const auto t=fs::last_write_time(file);
            Write(file,"edit");
            fs::last_write_time(file,t);
            EXPECT(fs::last_write_time(file)==t && Read(file)=="edit");
            ++edits;
        };
        std::wstring status;
        const bool installed=install_tx::Deploy(stage,dir,backup,status,[&](){
            if (mode<2) change(a);
            if (mode==2||mode==3) change(old);
            return mode!=1 && mode!=3;
        },[&](size_t n,size_t){
            if(n==1 && mode>=4) change(mode==4?b:next);
        });
        EXPECT(!status.empty());
        if (mode<2) {
            EXPECT(!installed && Read(a)=="edit" && Read(old)=="old1" && Read(b)=="old2");
        } else if (mode<4) {
            EXPECT(Read(old)=="edit" && (mode==2?installed:!installed));
            EXPECT(mode==2?(Read(a)=="new1" && Read(b)=="new2"):Read(b)=="old2");
        } else {
            EXPECT(!installed && Read(a)=="old1" && Read(b)==(mode==4?"edit":"old2"));
        }
        for(auto file:{a,b,old,next}) if(Read(file)=="edit") ++retained;
    }
    EXPECT(retained==edits && edits==6);
    std::printf("preserve_stamp edits=%u retained=%u checks=%d failures=%d\n",edits,retained,checks-before,failures-prior);
}

void TestReceipts(const fs::path& home) {
    const auto before=checks,prior=failures;
    for(int mode=0;mode<7;++mode) {
        const auto target=home/(L"暂存清理 "+std::to_wstring(mode));
        const auto stage=target/L"_stage",backup=target/L"_backup";
        const auto a=stage/L"a.txt",b=stage/L"nested/b.txt",extra=stage/L"nested/extra.txt";
        Write(a,"new1");Write(b,"new2");Write(target/L"a.txt","old1");
        install_tx::StageReceipts receipts(stage);
        EXPECT(receipts.Capture(a) && receipts.Capture(b) && !receipts.Capture(b));
        EXPECT(!receipts.Capture(target/L"a.txt") && receipts.size()==2);
        auto save=[&](){
            auto t=fs::last_write_time(b);
            Write(b,"edit");
            fs::last_write_time(b,t);
        };
        if(mode==1) Write(extra,"independent");
        if(mode==2) save();
        if(mode==3) EXPECT(fs::remove(b));
        std::wstring status;
        const bool accepted=install_tx::Deploy(stage,target,backup,status,[&](){return mode!=6;},
            [&](size_t n,size_t){
                if(n==1 && mode==4) save();
                if(n==1 && mode==5) Write(extra,"independent");
            },&receipts);
        const bool ok=mode==0 || mode==5;
        EXPECT(accepted==ok && status.empty()==ok);
        EXPECT(Read(target/L"a.txt")==std::string(ok?"new1":"old1"));
        EXPECT(!fs::exists(target/L"nested/extra.txt"));
        const bool clean=mode==0 || mode==3 || mode==6;
        EXPECT(receipts.Cleanup()==clean);
        EXPECT(fs::exists(stage)!=clean && !fs::exists(backup));
        if(mode==2 || mode==4) EXPECT(Read(b)=="edit");
        if(mode==1 || mode==5) EXPECT(Read(extra)=="independent");
    }
    for(int mode=0;mode<3;++mode) {
        const auto target=home/(L"封装复核 "+std::to_wstring(mode));
        auto stage=target/L"stage",f=stage/L"new.txt";
        Write(f,"test");
        auto h=CreateFileW(f.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        if(h==INVALID_HANDLE_VALUE) throw std::runtime_error("open marker");
        install_tx::StageReceipts items(stage);
        EXPECT(items.CaptureWritten(f,h));
        CloseHandle(h);
        if(mode==1) Write(f,"edit");
        if(mode==2){fs::rename(f,stage/L"first.txt");Write(f,"test");}
        EXPECT(items.CaptureWritten(f,INVALID_HANDLE_VALUE)==(mode==0));
        EXPECT(items.Cleanup()==(mode==0));
        if(mode==1) EXPECT(Read(f)=="edit");
        if(mode==2) EXPECT(Read(f)=="test" && Read(stage/L"first.txt")=="test");
    }
    {
        const auto target=home/L"回滚位置";
        const auto stage=target/L"stage",backup=target/L"backup",first=target/L"saved";
        Write(stage/L"a.txt","candidate");Write(target/L"a.txt","original");
        std::wstring message;
        EXPECT(install_tx::Deploy(stage,target,backup,message,[&](){
            fs::rename(backup,first);Write(backup,"other");return true;
        }));
        EXPECT(!message.empty() && Read(backup)=="other" && Read(first/L"a.txt")=="original");
        EXPECT(Read(target/L"a.txt")=="candidate");
    }
    std::printf("receipts paths=11 checks=%d failures=%d\n",checks-before,failures-prior);
}

#ifndef DEPLOY_ONLY
struct Model {
    using C=upgrade_guard::Candidate;
    using E=upgrade_guard::ExitState;
    std::wstring root=LR"(X:\fixture\selected)", other=LR"(X:\fixture\other)";
    std::wstring island=LR"(\tools\DynamicIsland\MacDockIsland.exe)";
    std::wstring app=L"\\MacDock.exe";
    int scenario{};
    DWORD calls[10]{};
    ULONGLONG ticks{};
    std::vector<C> windows;
    bool Collect(std::vector<C>& out) {
        // foreign process, a duplicate window, a standalone Island, and a
        // recycled parent pid. The target must receive one request at most.
        out={{(HWND)1,1,false},{(HWND)2,2,false},{(HWND)3,3,false},
             {(HWND)4,4,true},{(HWND)5,5,true},{(HWND)7,1,false},{(HWND)6,6,false}};
        if(scenario==4||scenario==9) out.clear();
        if(scenario==11) out={{(HWND)1,1,true},{(HWND)4,4,false}};
        if(scenario==12) out={{(HWND)4,4,true}};
        return scenario!=7;
    }
    bool StartedBeforeSetup(DWORD) const { return true; }
    bool IsSelf(DWORD pid) const{return pid==999;}
    DWORD Open(DWORD pid) const {return scenario==5&&pid==1?0:pid;}
    bool Gone() const{return false;}
    std::wstring Image(DWORD pid) const{
        switch(pid){
            case 1:return root+app;
            case 2:return other+app;
            case 3:return root+L"\\NotMacDock.exe";
            case 4:return root+island;
            case 5:return other+island;
            case 6:return other+L"\\adb.exe";
            default:return {};
        }
    }
    E Wait(DWORD pid,DWORD ms){
        if(pid==1 && scenario==6) return E::Exited;
        if(pid==1 && scenario==10) return E::Unknown;
        if(pid==4 && scenario==8 && calls[1]) return E::Exited;
        if(ms) {
            if (scenario==1||scenario==9) {ticks+=ms;return E::Running;}
            ticks+=30;
            if(calls[pid]==1) return E::Exited;
        }
        return E::Running;
    }
    bool Matches(const C& c)const {return !(scenario==2&&c.pid==1);}
    bool Request(const C& c){++calls[c.pid];return !(scenario==3&&c.pid==1);}
    ULONGLONG Now()const{return ticks;}
};

struct UpgradeInitiatorModel : Model {
    // Initiator 1, another same-directory host 8, unrelated directory 2.
    bool Collect(std::vector<C>& out) {
        out={{(HWND)2,2,false}};
        if (scenario!=14 && scenario!=15 && scenario!=19 && scenario!=22 && scenario!=24)
            out.push_back({(HWND)1,1,false});
        if (scenario==14 || scenario==16 || scenario==17 || scenario==20)
            out.push_back({(HWND)8,8,false});
        if (scenario==13 || scenario==15 || scenario==20 || scenario==22 || scenario==23 || scenario==24)
            out.push_back({(HWND)4,4,true});
        return true;
    }
    DWORD Open(DWORD pid) const {
        return pid==1 && (scenario==14 || scenario==15) ? 0 : pid;
    }
    bool Gone() const {return scenario==14 || scenario==15;}
    std::wstring Image(DWORD pid) const{
        if (scenario==23 && pid==1) return other+app;
        return pid==8?root+app:Model::Image(pid);
    }
    bool StartedBeforeSetup(DWORD pid) const {return !(scenario==18 && pid==1);}
    E Wait(DWORD pid,DWORD ms){
        if(scenario==17 && pid==8) return E::Exited;
        if(scenario==19 && pid==1 && ms) return E::Exited;
        return Model::Wait(pid,ms);
    }
};

void TestInitiatorDrift() {
    using namespace upgrade_guard;
    const int f=failures,first=checks;
    int sentOther=0;
    for(int scenario=13;scenario<=24;++scenario) for (int i=0;i<100;++i) {
        UpgradeInitiatorModel model;
        model.scenario=scenario;
        const auto result=CloseSelected(model.root,scenario==21?6:(scenario==22?2:(scenario==24?999:1)),model);
        sentOther+=model.calls[8];
        EXPECT(!model.calls[2] && !model.calls[8] && !model.calls[6]);
        if (scenario==13 || scenario==17) {
            EXPECT(result==Stop::Ready && model.calls[1]==1 && model.calls[4]==(scenario==13?1u:0u));
        } else if (scenario==15 || scenario==19) {
            EXPECT(result==Stop::Ready && model.calls[1]==0 && model.calls[4]==(scenario==15?1u:0u));
        } else {
            EXPECT(result==Stop::Changed && !model.calls[1] && !model.calls[4]);
        }
    }
    std::printf("initiator scenarios=1200 other=%d checks=%d failures=%d\n",sentOther,checks-first,failures-f);
}

void TestSelectedCleanup(const fs::path& home) {
    const auto before=checks,prior=failures;
    const auto local=home/L"dummy-user/MacDock";
    const auto target=home/L"dummy-program/MacDock";
    std::vector<fs::path> disposable={L"logs/macdock.log",L"logs/macdock.log.1",L"cache/F0AB1245ABD01031.png",
                                     L"wallpapers_4k/thumbs/01_tahoe_lake.jpg"};
    std::vector<fs::path> retain={L"config.backup.json",L"logs/note.txt",L"cache/custom.png",
                                 L"wallpapers_4k/01_tahoe_lake.jpg",L"clipboard/history.json",L"clipboard/clip_42_20x10.png",
                                 L"unknown-personal.txt",L"wallpapers_4k/thumbs/private.jpg"};
    for(const auto& p:disposable) Write(local/p,"cache");
    for(const auto& p:retain) Write(local/p,"preserved");
    EXPECT(!local_cache::Clean(local,local));
    EXPECT(!local_cache::Clean(local,local/L"program"));
    EXPECT(!local_cache::Clean(local,local.parent_path()/L"MACDOCK"));
    EXPECT(!local_cache::Clean(local,local.parent_path()));
    EXPECT(!local_cache::Clean(local,(local/L"program").lexically_normal()));
    EXPECT(!local_cache::Clean(local,local/L""));
    EXPECT(!local_cache::Clean(home,target));
    Write(local/L"MacDock.exe","synthetic install marker, not executable");
    EXPECT(!local_cache::Clean(local,target));
    for(const auto& p:disposable) EXPECT(Read(local/p)=="cache");
    EXPECT(fs::remove(local/L"MacDock.exe"));
    auto locked=CreateFileW((local/disposable.front()).c_str(),GENERIC_READ,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(locked==INVALID_HANDLE_VALUE) throw std::runtime_error("lock cache");
    EXPECT(!local_cache::Clean(local,target));
    CloseHandle(locked);
    EXPECT(Read(local/disposable.front())=="cache");
    EXPECT(local_cache::Clean(local,target));
    for(const auto& p:disposable) EXPECT(!fs::exists(local/p));
    for(const auto& p:retain) EXPECT(Read(local/p)=="preserved");
    EXPECT(local_cache::Clean(local,target));
    std::printf("opt_in_cache selected=%zu protected=%zu checks=%d failures=%d\n",
                disposable.size(),retain.size(),checks-before,failures-prior);
}
void TestPolicy(){
    using namespace upgrade_guard;
    auto before=checks,failed=failures;
    TestInitiatorDrift();
    unsigned good=0,wrong=0,duplicate=0;
    for(int scenario=0;scenario<=12;++scenario) for(int i=0;i<100;++i){
        Model model;
        model.scenario=scenario;
        // Regular installs have no initiating PID. A stale alternate PID
        // is still enumerated as a decoy, plus explicit upgrade case 21.
        auto outcome=CloseSelected(model.root,(scenario==5||scenario==9)?1:0,model);
        const auto& sent=model.calls;
        wrong+=sent[2]+sent[3]+sent[5]+sent[6];
        duplicate+=sent[1]>1 || sent[4]>1;
        EXPECT(sent[1]<=1 && sent[4]<=1 && sent[2]==0 && sent[3]==0 && sent[5]==0 && sent[6]==0);
        EXPECT(model.ticks<=6000);
        switch(scenario){
            case 0:EXPECT(outcome==Stop::Ready && sent[1]==1 && sent[4]==1);good+=outcome==Stop::Ready&&sent[1]==1&&sent[4]==1;break;
            case 1:EXPECT(outcome==Stop::Pending && sent[1]==1);break;
            case 2:EXPECT(outcome==Stop::Changed && !sent[1]);break;
            case 3:EXPECT(outcome==Stop::Denied && sent[1]==1);break;
            case 4:EXPECT(outcome==Stop::Ready && !sent[1] && !sent[4]);break;
            case 5:EXPECT(outcome==Stop::Unknown && !sent[1]);break;
            case 6:EXPECT(outcome==Stop::Ready && !sent[1] && sent[4]==1);break;
            case 7:EXPECT(outcome==Stop::EnumerationFailed && !sent[1]);break;
            case 8:EXPECT(outcome==Stop::Ready && sent[1]==1 && !sent[4]);break;
            case 9:EXPECT(outcome==Stop::Pending && !sent[1] && !sent[4]);break;
            case 10:EXPECT(outcome==Stop::Unknown && !sent[1]);break;
            case 11:EXPECT(outcome==Stop::Ready && !sent[1] && !sent[4]);break;
            case 12:EXPECT(outcome==Stop::Ready && !sent[1] && sent[4]==1);break;
        }
        EXPECT((outcome==Stop::Ready)==(Explain(outcome)[0]==L'\0'));
    }
    EXPECT(SamePath(LR"(X:\Fixture\Selected)",LR"(\\?\X:\fixture\selected\)"));
    EXPECT(!SamePath(L"X:\\selected",L"selected"));
    EXPECT(!SamePath(L"X:\\selected",L"X:\\selected2"));
    EXPECT(!SamePath(L"",L""));
    for(int bits=0;bits<32;++bits) {
        auto flags=SilentPreferences(bits&1,bits&2,bits&4,bits&8,bits&16);
        const bool preserve=(bits&3)==1; // existing non-helper /S, with or without the updater
        EXPECT(flags.keepStartup==((preserve||bool(bits&16))&&!(bits&4)));
        EXPECT(flags.autoStart==!(bits&4));
        EXPECT(flags.createShortcuts==(!preserve&&!(bits&8)));
    }
    // Direct /S in an existing installation must keep a disabled startup
    // and previously removed shortcuts, including a silent UAC pass-through.
    auto reinstall=SilentPreferences(true,false,false,false,false);
    EXPECT(reinstall.keepStartup && !reinstall.createShortcuts);
    auto forwarded=SilentPreferences(true,true,!reinstall.autoStart,!reinstall.createShortcuts,reinstall.keepStartup);
    EXPECT(forwarded.keepStartup && !forwarded.createShortcuts);
    auto explicitDisable=SilentPreferences(true,false,true,false,true);
    EXPECT(!explicitDisable.keepStartup && !explicitDisable.autoStart && !explicitDisable.createShortcuts);
    auto fresh=SilentPreferences(false,false,false,false,false);
    EXPECT(!fresh.keepStartup && fresh.autoStart && fresh.createShortcuts);
    auto picked=SilentPreferences(true,true,true,false,false);
    EXPECT(!picked.keepStartup && !picked.autoStart && picked.createShortcuts);
    const std::wstring selected=LR"(X:\fixture\selected)",alt=LR"(X:\fixture\other)";
    EXPECT(ExclusiveInstall(selected,{selected},false));
    EXPECT(ExclusiveInstall(selected,{selected,selected+L"\\"},false));
    EXPECT(!ExclusiveInstall(selected,{selected,alt},false));
    EXPECT(!ExclusiveInstall(selected,{selected,L""},false));
    EXPECT(!ExclusiveInstall(selected,{selected},true));
    EXPECT(!ExclusiveInstall(selected,{},false));
    const auto main=selected+L"\\MacDock.exe";
    EXPECT(AllowStartupMutation(main,main));
    EXPECT(AllowStartupMutation(main,L"\""+main+L"\" --autostart"));
    EXPECT(AllowStartupMutation(main,main+L" --autostart"));
    EXPECT(!AllowStartupMutation(main,alt+L"\\MacDock.exe"));
    EXPECT(!AllowStartupMutation(main,L"\""+main+L"\"backup"));
    EXPECT(!AllowStartupMutation(main,L"\""+main));
    EXPECT(!AllowStartupMutation(main,main+L".old"));
    EXPECT(!AllowStartupMutation(main,L""));
    for(int bits=0;bits<32;++bits) {
        auto choice=InteractivePreferences(bits&1,bits&2,bits&4,bits&8,bits&16);
        EXPECT(choice.keepStartup==bool((bits&3)==1));
        EXPECT(choice.autoStart==bool(bits&8));
        EXPECT(choice.createShortcuts==bool((bits&16) && (bits&5)!=1));
        EXPECT(ShouldStartAfterInstall(bits&1,bits&2,bits&4,bits&8)==((bits&15)==3));
    }
    for (int bits=0;bits<16;++bits) {
        const bool started=bits&1,finished=bits&2,ok=bits&4,warning=bits&8;
        EXPECT(CompletionCode(started,finished,ok,warning)==
               (!started?static_cast<int>(ERROR_CANCELLED):(!finished||!ok)?1:warning?3:0));
    }
    EXPECT(Stalled(900000,0) && Stalled(360000,360000));
    EXPECT(!Stalled(899999,359999) && !Stalled(0,0));
    VS_FIXEDFILEINFO ver{};
    ver.dwSignature=VS_FFI_SIGNATURE;
    ver.dwFileVersionMS=ver.dwProductVersionMS=MAKELONG(2,4);
    ver.dwFileVersionLS=ver.dwProductVersionLS=MAKELONG(0,1);
    // LOCAL-421-023: do not downgrade an installed hotfix just because the
    // UI presents the same triplet. Older builds and repair remain supported.
    EXPECT(package_version::AllowsReplacement(ver,ver));
    for (auto member:{&VS_FIXEDFILEINFO::dwFileVersionMS,&VS_FIXEDFILEINFO::dwFileVersionLS,
                      &VS_FIXEDFILEINFO::dwProductVersionMS,&VS_FIXEDFILEINFO::dwProductVersionLS}) {
        auto old=ver;
        --(old.*member);
        EXPECT(package_version::AllowsReplacement(old,ver));
        auto advanced=ver;
        ++(advanced.*member);
        EXPECT(!package_version::AllowsReplacement(advanced,ver));
        EXPECT(!package_version::AllowsReplacement(old,advanced));
    }
    auto olderPatch=ver;
    olderPatch.dwProductVersionLS=olderPatch.dwFileVersionLS=MAKELONG(65535,0);
    EXPECT(package_version::AllowsReplacement(olderPatch,ver));
    auto malformed=ver;
    malformed.dwSignature=0;
    EXPECT(!package_version::AllowsReplacement(malformed,ver));
    EXPECT(!package_version::AllowsReplacement(ver,malformed));
    for(auto tag:{L"4.2.1",L"4.2.1.0",L"v4.2.1",L"4.2.1-rc.1",L"4.2.1+7",L"4.2.1+nightly.7",L"v4.2.1-rc.1+sha.42"}) EXPECT(package_version::Matches(ver,tag));
    for(auto tag:{L"4.2.0",L"4.2.1.1",L"4.2.2",L"4.2",L"",L"4.2.1-",L"4.2.1+",L"4.2.1++1",L"4.2.1+.rc",L"4.2.1+7 8",L"4.2.1.0.0"}) EXPECT(!package_version::Matches(ver,tag));
    for(auto member:{&VS_FIXEDFILEINFO::dwFileVersionMS,&VS_FIXEDFILEINFO::dwFileVersionLS,
                     &VS_FIXEDFILEINFO::dwProductVersionMS,&VS_FIXEDFILEINFO::dwProductVersionLS,
                     &VS_FIXEDFILEINFO::dwSignature}) {
        auto damaged=ver;
        damaged.*member+=1;
        EXPECT(!package_version::Matches(damaged,L"4.2.1"));
    }
    ver.dwFileVersionLS=ver.dwProductVersionLS=MAKELONG(6,1);
    EXPECT(!package_version::Matches(ver,L"4.2.1"));
    std::printf("selected_once=%u/100 injected=1200 other_targets=%u duplicates=%u checks=%d failures=%d\n",
                good,wrong,duplicate,checks-before,failures-failed);
}
#endif

} // namespace
int wmain(int argc,wchar_t** argv) {
    if (argc!=2) return 8;
    try {
        const auto base=fs::absolute(fs::path(argv[1]));
        if(!base.is_absolute() || base!=fs::canonical(base) || base.filename()!=L"work" ||
           !fs::is_directory(base) || fs::current_path()!=base) return 9;
        const auto home=base/(L"Install421-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64()));
        if (!fs::create_directory(home) || fs::canonical(home).parent_path()!=base) return 10;
        TestDeploy(home);
        TestPreservedTime(home);
        TestReceipts(home);
#ifndef DEPLOY_ONLY
        TestPolicy();
        TestSelectedCleanup(home);
#endif
        std::printf("Install421Tests checks=%d failures=%d\n",checks,failures);
        return failures?1:0;
    } catch(const std::exception& error) {
        std::printf("fixture exception: %s\n",error.what());
        return 11;
    }
}
