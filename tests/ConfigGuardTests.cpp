// Real file locks, JSON serialization and atomic replacements. Never run
// against a normal profile or mutex, including when linked to the R3 baseline.
#include "pch.h"
#include "app/Config.h"
#include "core/AtomicFile.h"
#include "core/IslandState.h"
#include "core/SpotlightCatalog.h"
#include "core/OfflineTest.h"
#include "core/StringUtil.h"
#include <cstdio>
#include <fstream>
#include <future>
#if __has_include("app/ConfigLock.h")
#include "app/ConfigLock.h"
#endif
#ifndef MACDOCK_TEST_SOURCE_ROOT
#error Internal test isolation is required
#endif

namespace {
namespace fs=std::filesystem;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValue;
int checks{},failures{};
void Check(bool ok,int line,const char* text) {
    ++checks;
    if (!ok) {++failures; printf("FAIL %d %s\n",line,text);}
}
#define EXPECT(q) Check(!!(q),__LINE__,#q)
std::string Read(const std::wstring& path) {
    std::ifstream s(fs::path(path),std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(s),{});
}
void Write(const std::wstring& path,const std::string& raw) {
    if(!atomic_file::Write(path,raw)) throw std::runtime_error("fixture write");
}
JsonObject Object(const std::wstring& path) {
    return JsonObject::Parse(Str::FromUtf8(Read(path)));
}
std::string Bytes(const JsonObject& object) {
    return Str::ToUtf8(std::wstring(object.Stringify()));
}
std::wstring LockName() {
#ifdef MACDOCK_TEST_BASELINE_ISOLATED
    return L"Local\\MD417_BaselineLayout_" + std::to_wstring(GetCurrentProcessId());
#else
    return config_lock::Name();
#endif
}
void PresetChoiceRoundTrip() {
    // Code 0 omitted, 1 false, 2 true, 3 invalid type.
    for(int current=0;current<3;++current) for (int panel=0;panel<4;++panel)
    for (int dock=0;dock<4;++dock) {
        DockConfig cfg{};
        cfg.hideOnMaximized=current==1;
        cfg.dockHideOnMaximized=current==2;
        const auto saved=cfg.hideOnMaximized;
        const auto dockSaved=cfg.dockHideOnMaximized;
        JsonObject input;
        auto add=[&](const wchar_t* name,int field) {
            if(field==3) input.Insert(name,JsonValue::CreateStringValue(L"bad-type"));
            else if(field) input.Insert(name,JsonValue::CreateBooleanValue(field==2));
        };
        add(L"hideOnMaximized",panel);
        add(L"dockHideOnMaximized",dock);
        auto json=Str::ToUtf8(input.Stringify().c_str());
        bool wantPanel=panel==2 || ((panel==0 || panel==3) && saved);
        bool wantDock=dock==2 || ((dock==0 || dock==3) && dockSaved);
        if(dock==2)wantPanel=false;
        else if(panel==2)wantDock=false;
        const unsigned accepted=unsigned(panel==1||panel==2)+unsigned(dock==1||dock==2);
        for(int pass=0;pass<2;++pass){
            PresetImportStats stats{};
            std::wstring error;
            bool ok=DockConfig::ImportSanitizedJson(json,cfg,error,&stats);
            EXPECT(ok==(accepted>0) && error.empty()==ok);
            EXPECT(stats.accepted==accepted && stats.ignored==unsigned(panel==3)+unsigned(dock==3));
            EXPECT(cfg.hideOnMaximized==wantPanel && cfg.dockHideOnMaximized==wantDock);
            auto changes=unsigned(wantPanel!=saved)+unsigned(wantDock!=dockSaved);
            EXPECT(stats.changed==(pass?0u:changes));
        }
    }
}

void Exercise() {
    PresetChoiceRoundTrip();
    const auto path=DockConfig::ConfigPath();
    const auto shadow=DockConfig::ShadowBackupPath();
    const std::array<std::wstring,3> paths{path,path+L".bak",shadow};
    const auto profile=fs::path(Str::EnvVar(L"MACDOCK_DATA_DIR"));
    if (fs::path(path).parent_path()!=profile || fs::path(shadow).parent_path().parent_path()!=profile)
        throw std::runtime_error("incorrect test root");
    auto seed=DockConfig::Defaults();
    seed.pinned={{L"测试入口",L"fixture.exe",L"--unchanged",L""}};
    seed.quickNote=L"before";
    seed.islandStyle=L"capsule";
    seed.dynamicIslandEnabled=true;
    seed.onboardingSeenVersion=kMacDockVersionStr;
    if(!seed.Save())throw std::runtime_error("seed");
    const auto baseline=Read(path);
    auto restore=[&]{for (const auto& p:paths)Write(p,baseline);};
    EXPECT(baseline.size()>64 && Read(paths[1])==baseline && Read(paths[2])==baseline);

    // The maintenance executable may share its stamp with a profile extended
    // outside this branch. An unrelated edit must not erase opaque fields.
    {
        auto fixtureData=Object(path);
        fixtureData.Insert(L"opaqueRoot",JsonValue::CreateStringValue(L"root extension"));
        fixtureData.Insert(L"macWindowTrafficLights",JsonValue::CreateBooleanValue(true));
        auto pin=fixtureData.GetNamedArray(L"pinned").GetObjectAt(0);
        pin.Insert(L"opaquePin",JsonValue::CreateNumberValue(23));
        pin.Insert(L"customIcon",JsonValue::CreateStringValue(L"fixture.ico"));
        winrt::Windows::Data::Json::JsonArray boxes;
        JsonObject row;
        row.Insert(L"id",JsonValue::CreateStringValue(L"fixture-id"));
        row.Insert(L"title",JsonValue::CreateStringValue(L"fixture-title"));
        row.Insert(L"opaqueBox",JsonValue::CreateNumberValue(27));
        row.Insert(L"monitorId",JsonValue::CreateStringValue(L"sample-monitor"));
        boxes.Append(row);
        fixtureData.Insert(L"desktopBoxes",boxes);
        for (const auto& p:paths) Write(p,Bytes(fixtureData));
        auto current=DockConfig::LoadOrCreateDefault();
        EXPECT(!current.runtimeConfigUnavailable && current.desktopBoxes.size()==1 && current.pinned.size()==1);
        if (!current.desktopBoxes.empty() && !current.pinned.empty()) {
            current.quickNote=L"modified";
            current.desktopBoxes[0].monitorId.clear();
            current.pinned[0].customIcon.clear();
            EXPECT(current.Save());
            for (const auto& p:paths) {
                const auto stored=Object(p);
                const auto storedBox=stored.GetNamedArray(L"desktopBoxes").GetObjectAt(0);
                const auto storedPin=stored.GetNamedArray(L"pinned").GetObjectAt(0);
                EXPECT(stored.GetNamedString(L"quickNote")==L"modified");
                EXPECT(stored.GetNamedString(L"opaqueRoot",L"")==L"root extension");
                EXPECT(storedPin.GetNamedNumber(L"opaquePin",0)==23);
                EXPECT(storedBox.GetNamedNumber(L"opaqueBox",0)==27);
                EXPECT(!storedBox.HasKey(L"monitorId") && !storedPin.HasKey(L"customIcon"));
                EXPECT(!stored.HasKey(L"macWindowTrafficLights"));
            }
        }
        restore();
    }

    // LOCAL-421-019. Same-schema module ids added by a release branch
    // remain opaque on disk, never actionable in this client. Changing a
    // known order or removing a known icon must still work normally.
    {
        using winrt::Windows::Data::Json::JsonArray;
        const int checksBefore=checks, failedBefore=failures;
        for(const wchar_t* prior:{L"4.1.7",L"4.2.0",L"4.2.1"}) for(int variant:{0,1}) {
            auto root=JsonObject::Parse(Str::FromUtf8(baseline));
            root.SetNamedValue(L"lastAppliedAppVersion", JsonValue::CreateStringValue(prior));
            root.SetNamedValue(L"rightModules",JsonArray::Parse(
                LR"(["future-A","music","future-B","tray","downloads","power","clock","iphone","trash","future-C",{"id":"future-D","layout":42},["future-E",99]])"));
            root.SetNamedValue(L"moduleCustomIcons",JsonObject::Parse(
                LR"({"future-A":"opaque.ico","future-B":{"tint":42},"music":"original.ico"})"));
            for(const auto& p:paths)Write(p,Bytes(root));
            for(int pass=0;pass<3;++pass) {
                auto copy=DockConfig::LoadOrCreateDefault();
                EXPECT(!copy.runtimeConfigUnavailable && copy.rightModules.size()==7 &&
                       copy.moduleCustomIcons.count(L"future-A")==0 && copy.moduleCustomIcons.count(L"future-B")==0);
                if(!pass) {
                    if(copy.rightModules.size()==7)std::swap(copy.rightModules[0],copy.rightModules[1]);
                    copy.moduleCustomIcons.clear();
                    if(variant)copy.moduleCustomIcons[L"tray"]=L"custom.ico";
                }
                copy.quickNote=L"another unrelated edit";
                EXPECT(copy.Save());
                for(const auto& p:paths) {
                    auto written=Object(p);
                    const auto order=written.GetNamedArray(L"rightModules");
                    EXPECT(order.Size()>=10 && order.GetStringAt(0)==L"future-A" && order.GetStringAt(1)==L"tray" &&
                           order.GetStringAt(2)==L"future-B" && order.GetStringAt(3)==L"music" &&
                           order.GetStringAt(9)==L"future-C");
                    EXPECT(order.Size()==12 && order.GetObjectAt(10).GetNamedString(L"id")==L"future-D" &&
                           order.GetObjectAt(10).GetNamedNumber(L"layout")==42 && order.GetArrayAt(11).Size()==2 &&
                           order.GetArrayAt(11).GetNumberAt(1)==99);
                    auto icons=written.GetNamedObject(L"moduleCustomIcons",JsonObject{});
                    EXPECT(icons.GetNamedString(L"future-A",L"")==L"opaque.ico" &&
                           icons.HasKey(L"future-B") && icons.GetNamedObject(L"future-B").GetNamedNumber(L"tint",0)==42);
                    EXPECT(!icons.HasKey(L"music") && (variant?
                            icons.GetNamedString(L"tray",L"")==L"custom.ico":!icons.HasKey(L"tray")));
                }
            }
        }
        printf("profile_modules checks=%d failures=%d\n",checks-checksBefore,failures-failedBefore);
        restore();
    }

    {
        using winrt::Windows::Data::Json::JsonArray;
        const std::wstring a=spotlight_catalog::PreferenceKey(L"work.exe",L"--A");
        const std::wstring b=spotlight_catalog::PreferenceKey(L"work.exe",L"--B");
        auto v=JsonObject::Parse(Str::FromUtf8(baseline));
        v.SetNamedValue(L"lastAppliedAppVersion",JsonValue::CreateStringValue(L"4.3.0"));
        v.SetNamedValue(L"launchpadCustomApps",JsonArray::Parse(
            LR"([{"target":"WORK.exe","args":"--A","labelExt":"kept"},{"target":"Work.exe","args":"--B"}])"));
        v.SetNamedValue(L"launchpadAppCategories",JsonObject::Parse(LR"({"work.exe":"图形"})"));
        v.SetNamedValue(L"launchpadHiddenApps",JsonArray::Parse(LR"(["work.exe","untouched.exe"])"));
        v.SetNamedValue(L"launchpadUseCounts",JsonObject::Parse(LR"({"work.exe":23,"bad.exe":1e32,"tiny.exe":-6})"));
        Write(path,Bytes(v));
        auto upgraded=DockConfig::LoadOrCreateDefault();
        EXPECT(!upgraded.runtimeConfigUnavailable);
        const auto contains=[](const DockConfig& cfg,const std::wstring& k){
            const auto& v=cfg.launchpadHiddenApps;
            return std::find(v.begin(),v.end(),k)!=v.end();
        };
        EXPECT(contains(upgraded,a) && contains(upgraded,b) && contains(upgraded,L"untouched.exe"));
        EXPECT(upgraded.launchpadAppCategories[a]==L"图形" && upgraded.launchpadAppCategories[b]==L"图形");
        EXPECT(upgraded.launchpadUseCounts[a]==23 && upgraded.launchpadUseCounts[b]==0);
        EXPECT(upgraded.launchpadUseCounts[L"bad.exe"]==0 && upgraded.launchpadUseCounts[L"tiny.exe"]==0);
        auto stored=Object(path);
        EXPECT(stored.GetNamedArray(L"launchpadCustomApps").GetObjectAt(0).GetNamedString(L"labelExt")==L"kept");
        EXPECT(stored.GetNamedObject(L"launchpadAppCategories").HasKey(b));
        std::erase(upgraded.launchpadHiddenApps,b);
        upgraded.launchpadAppCategories.erase(a);
        upgraded.launchpadUseCounts[a]=25;
        EXPECT(upgraded.Save());
        const auto again=DockConfig::LoadOrCreateDefault();
        EXPECT(contains(again,a) && !contains(again,b));
        EXPECT(!again.launchpadAppCategories.contains(a) && again.launchpadAppCategories.contains(b));
        EXPECT(again.launchpadUseCounts.contains(a) && again.launchpadUseCounts.at(a)==25);
        restore();
    }

    // LOCAL-421-001: the schema and product version have different lifetimes.
    // Every file here belongs to the synthetic redirected profile. No providers
    // are contacted; empty authentication fields never exercise a user key.
    {
        using winrt::Windows::Data::Json::JsonArray;
        for(const wchar_t* prior:{L"4.1.7",L"4.2.0"}) for(int state:{0,1,2,3}) {
            const int checksBefore=checks, failedBefore=failures;
            auto v=JsonObject::Parse(Str::FromUtf8(baseline));
            v.SetNamedValue(L"lastAppliedAppVersion", JsonValue::CreateStringValue(prior));
            v.SetNamedValue(L"onboardingSeenVersion", JsonValue::CreateStringValue(prior));
            v.SetNamedValue(L"hideOnMaximized", JsonValue::CreateBooleanValue(state&1));
            v.SetNamedValue(L"dockHideOnMaximized", JsonValue::CreateBooleanValue(state&2));
            v.SetNamedValue(L"menuBarTrayCollapsed", JsonValue::CreateBooleanValue(!(state&1)));
            v.SetNamedValue(L"pinnedTrayApps", JsonArray::Parse(LR"(["tray-B","tray-A"])"));
            v.SetNamedValue(L"quickNote", JsonValue::CreateStringValue(L"保留的便签\n123"));
            v.SetNamedValue(L"enableGlobalHotkeys", JsonValue::CreateBooleanValue(true));
            v.SetNamedValue(L"quickSearchHotkey", JsonValue::CreateStringValue(L"ctrl+alt+k"));
            v.SetNamedValue(L"pinned", JsonArray::Parse(LR"([{"target":"B.exe","args":"--b","extra":11},{"target":"A.exe","extra":22}])"));
            v.SetNamedValue(L"launchpadCustomApps", JsonArray::Parse(LR"([{"target":"C.exe","args":"--c","extra":33}])"));
            v.SetNamedValue(L"desktopBoxes", JsonArray::Parse(LR"([{"id":"f","title":"资料","extra":44}])"));
            v.SetNamedValue(L"widgets", JsonArray::Parse(LR"([{"id":"w","extra":55}])"));
            v.SetNamedValue(L"aiProviders", JsonArray::Parse(LR"([{"id":"fixture","endpoint":"test:local","extra":66,"enabled":false}])"));
            v.SetNamedValue(L"emailAccounts", JsonArray::Parse(LR"([{"id":"test-persona","address":"box@dummy.invalid","extra":77,"enabled":false}])"));
            v.SetNamedValue(L"launchpadAppCategories", JsonObject::Parse(LR"({"A.exe":"test-group"})"));
            v.SetNamedValue(L"launchpadUseCounts", JsonObject::Parse(LR"({"A.exe":9})"));
            v.SetNamedValue(L"futureHistory",JsonObject::Parse(LR"({"retained":true})"));
            const auto old=Bytes(v);
            for(auto& p:paths) Write(p,old);
            // Synthetic profile only. Keep a closed set of before/upgrade/
            // restart snapshots to prove a rollback restores ALL mirrors as a
            // pair with its same-version binary; never touch an old client.
            auto checkpoint=[&](const wchar_t* phase) {
                if(std::wstring_view(prior)!=L"4.2.0") return;
                const auto dir=profile/L"upgrade-proof"/std::to_wstring(state)/phase;
                if (!fs::create_directories(dir) || fs::weakly_canonical(dir)!=dir)
                    throw std::runtime_error("fresh profile checkpoint required");
                for(const auto& from:paths) {
                    const auto stamp=(dir/fs::path(from).filename()).wstring();
                    const auto payload=Read(from);
                    Write(stamp,payload);
                    EXPECT(!payload.empty() && Read(stamp)==payload);
                }
            };
            checkpoint(L"4.2.0");
            for(int pass=0;pass<2;++pass) {
                auto upgraded=DockConfig::LoadOrCreateDefault();
                EXPECT(!upgraded.runtimeConfigUnavailable && upgraded.lastAppliedAppVersion==kMacDockVersionStr);
                EXPECT(upgraded.runtimeStartupOnboardingMode==(pass==0?2:0));
                EXPECT(upgraded.hideOnMaximized==(state==1) && upgraded.dockHideOnMaximized==!!(state&2));
                EXPECT(upgraded.menuBarTrayCollapsed==!(state&1));
                EXPECT(upgraded.pinnedTrayApps==std::vector<std::wstring>({L"tray-B",L"tray-A"}));
                EXPECT(upgraded.quickNote==L"保留的便签\n123" && upgraded.enableGlobalHotkeys && upgraded.quickSearchHotkey==L"ctrl+alt+k");
                EXPECT(upgraded.pinned.size()==2 && upgraded.pinned[0].target==(pass?L"A.exe":L"B.exe") &&
                       upgraded.pinned[1].target==(pass?L"B.exe":L"A.exe") && upgraded.pinned[pass].args==L"--b");
                EXPECT(upgraded.launchpadAppCategories[L"A.exe"]==L"test-group" && upgraded.launchpadUseCounts[L"A.exe"]==9);
                for(auto& copy:paths) {
                    auto doc=Object(copy);
                    EXPECT(doc.GetNamedNumber(L"configVersion")==12);
                    EXPECT(doc.GetNamedString(L"lastAppliedAppVersion")==kMacDockVersionStr);
                    EXPECT(doc.HasKey(L"futureHistory") && doc.GetNamedObject(L"futureHistory").GetNamedBoolean(L"retained"));
                    EXPECT(doc.GetNamedArray(L"pinned").GetObjectAt(pass).GetNamedNumber(L"extra",0)==11);
                    EXPECT(doc.GetNamedArray(L"pinned").GetObjectAt(1-pass).GetNamedNumber(L"extra",0)==22);
                    EXPECT(doc.GetNamedArray(L"launchpadCustomApps").GetObjectAt(0).GetNamedNumber(L"extra",0)==33);
                    EXPECT(doc.GetNamedArray(L"desktopBoxes").GetObjectAt(0).GetNamedNumber(L"extra",0)==44);
                    EXPECT(doc.GetNamedArray(L"widgets").GetObjectAt(0).GetNamedNumber(L"extra",0)==55);
                    EXPECT(doc.GetNamedArray(L"aiProviders").GetObjectAt(0).GetNamedNumber(L"extra",0)==66);
                    EXPECT(doc.GetNamedArray(L"emailAccounts").GetObjectAt(0).GetNamedNumber(L"extra",0)==77);
                    EXPECT(Read(copy)==Read(path));
                }
                checkpoint(pass?L"4.2.1-restart":L"4.2.1");
                if(!pass && upgraded.pinned.size()==2) {
                    std::swap(upgraded.pinned[0],upgraded.pinned[1]);
                    upgraded.onboardingSeenVersion=kMacDockVersionStr;
                    EXPECT(upgraded.Save());
                } else if(pass && !upgraded.emailAccounts.empty() && !upgraded.aiProviders.empty()) {
                    // An account or provider redirected to another service must
                    // not inherit private, unknown fields from its former owner.
                    upgraded.emailAccounts[0].address=L"other@dummy.invalid";
                    upgraded.aiProviders[0].endpoint=L"test:other";
                    upgraded.launchpadCustomApps.clear();
                    upgraded.quickNote.clear();
                    EXPECT(upgraded.Save());
                    auto again=Object(path);
                    EXPECT(!again.GetNamedArray(L"emailAccounts").GetObjectAt(0).HasKey(L"extra"));
                    EXPECT(!again.GetNamedArray(L"aiProviders").GetObjectAt(0).HasKey(L"extra"));
                    EXPECT(!again.HasKey(L"launchpadCustomApps") && again.GetNamedString(L"quickNote").empty());
                }
            }
            printf("profile_migration=%ls->%ls flags=%d checks=%d failures=%d\n",
                   prior,kMacDockVersionStr,state,checks-checksBefore,failures-failedBefore);
        }
        restore();
    }

    // Same archive, three mirrors. The only file-shaped objects below are
    // text markers in the synthetic profile. They are never loaded as PEs.
    {
        const int before=checks,prior=failures;
        using winrt::Windows::Data::Json::JsonArray;
        const auto bundled=profile/L"candidate/tools/DynamicIsland/MacDockIsland.exe";
        const auto exists=profile/L"still_here/tools/DynamicIsland/MacDockIsland.exe";
        for(auto& file:{bundled,exists}) {
            fs::create_directories(file.parent_path());
            Write(file.wstring(),"synthetic fixture; not executable");
        }
        const std::array<std::wstring,7> original{{
            (profile/L"old/tools/DynamicIsland/MacDockIsland.exe").wstring(),
            L"builtin:dynamic_island",
            (profile/L"Backup/MyMacDockIsland.exe").wstring(),
            (profile/L"MacDockIsland.exe_Backup/external.lnk").wstring(),
            (profile/L"independent/MacDockIsland.exe").wstring(),
            exists.wstring(),
            (profile/L"tools/DynamicIsland/MacDockIsland.exe.old").wstring()}};
        offline_test::configIslandFixture=bundled.wstring();
        auto v=JsonObject::Parse(Str::FromUtf8(baseline));
        v.SetNamedValue(L"lastAppliedAppVersion",JsonValue::CreateStringValue(L"4.2.0"));
        JsonArray pins;
        for(size_t i=0;i<original.size();++i) {
            JsonObject item;
            item.Insert(L"target",JsonValue::CreateStringValue(original[i]));
            item.Insert(L"name",JsonValue::CreateStringValue(L"fixture"+std::to_wstring(i)));
            item.Insert(L"extra",JsonValue::CreateNumberValue(static_cast<double>(i+1)));
            pins.Append(item);
        }
        v.SetNamedValue(L"pinned",pins);
        v.SetNamedValue(L"emailAccounts", JsonArray::Parse(LR"([{"address":"sample@dummy.invalid","extra":391,"enabled":false}])"));
        const auto raw=Bytes(v);
        for(auto& p:paths) Write(p,raw);
        auto state=DockConfig::LoadOrCreateDefault();
        EXPECT(!state.runtimeConfigUnavailable && state.pinned.size()==original.size());
        EXPECT(state.emailAccounts.size()==1 && state.emailAccounts.front().id==L"mail_1");
        EXPECT(state.Save());
        for(auto& p:paths) {
            auto doc=Object(p);
            auto list=doc.GetNamedArray(L"pinned");
            EXPECT(list.Size()==original.size());
            for(uint32_t i=0;i<list.Size() && i<original.size();++i){
                auto item=list.GetObjectAt(i);
                EXPECT(item.GetNamedString(L"target")== (i<2?bundled.wstring():original[i]));
                EXPECT(item.GetNamedNumber(L"extra",0)==double(i+1));
            }
            EXPECT(doc.GetNamedArray(L"emailAccounts").GetObjectAt(0).GetNamedNumber(L"extra",0)==391);
        }
        offline_test::configIslandFixture.clear();
        restore();
        for(int mode=0;mode<4;++mode) {
            auto sample=Object(path);
            auto rows=JsonArray::Parse(LR"([{"target":"same.exe","name":"A","customIcon":"a.ico","extra":1},{"target":"same.exe","name":"B","customIcon":"b.ico","extra":2}])");
            if(mode==2) rows.GetObjectAt(1).SetNamedValue(L"name",JsonValue::CreateStringValue(L"A"));
            sample.SetNamedValue(L"pinned",rows);
            auto rawSample=Bytes(sample);
            for(auto& p:paths) Write(p,rawSample);
            auto active=DockConfig::LoadOrCreateDefault();
            if(active.pinned.size()!=2) throw std::runtime_error("duplicate pin fixture");
            if(mode==1) active.pinned.erase(active.pinned.begin());
            else std::swap(active.pinned[0],active.pinned[1]);
            if(mode==3) active.pinned[0].customIcon.clear();
            EXPECT(active.Save());
            for(auto& p:paths){
                auto items=Object(p).GetNamedArray(L"pinned");
                EXPECT(items.GetObjectAt(0).GetNamedNumber(L"extra",0)==2);
                if(mode!=1) EXPECT(items.GetObjectAt(1).GetNamedNumber(L"extra",0)==1);
                if(mode==3) EXPECT(!items.GetObjectAt(0).HasKey(L"customIcon"));
            }
            restore();
        }
        printf("pin_relocation checks=%d failures=%d\n",checks-before,failures-prior);
    }

    // A primary file explicitly disabling both controls wins over two old
    // snapshots still asking for maximum-window hiding, and over a backup
    // used only to fill a missing required key.
    {
        const int before=checks,prior=failures;
        for(int mode=0;mode<4;++mode) {
            auto original=Object(path);
            original.SetNamedValue(L"hideOnMaximized",JsonValue::CreateBooleanValue(false));
            original.SetNamedValue(L"dockHideOnMaximized",JsonValue::CreateBooleanValue(false));
            original.SetNamedValue(L"lastAppliedAppVersion",JsonValue::CreateStringValue(L"4.2.0"));
            auto backup=JsonObject::Parse(original.Stringify());
            backup.SetNamedValue(L"hideOnMaximized",JsonValue::CreateBooleanValue(true));
            backup.SetNamedValue(L"dockHideOnMaximized",JsonValue::CreateBooleanValue(true));
            if(mode==1) original.Remove(L"pinned");
            if(mode==2) original.Remove(L"widgets");
            if(mode==3) original.Remove(L"desktopBoxes");
            Write(path,Bytes(original));
            Write(paths[1],Bytes(backup));Write(paths[2],Bytes(backup));
            auto first=DockConfig::LoadOrCreateDefault();
            EXPECT(!first.runtimeConfigUnavailable && !first.hideOnMaximized && !first.dockHideOnMaximized);
            EXPECT(first.Save());
            auto second=DockConfig::LoadOrCreateDefault();
            EXPECT(!second.runtimeConfigUnavailable && !second.hideOnMaximized && !second.dockHideOnMaximized);
            for(auto& p:paths){
                auto doc=Object(p);
                EXPECT(!doc.GetNamedBoolean(L"hideOnMaximized",true) && !doc.GetNamedBoolean(L"dockHideOnMaximized",true));
            }
            restore();
        }
        printf("profile_flags checks=%d failures=%d\n",checks-before,failures-prior);
    }

    // LOCAL-421-009: hide-on-maximize and dock-only are one mutually
    // exclusive choice. Losing an unrelated field must not turn the other
    // mode back on from an older snapshot or override an explicit choice.
    {
        const int before=checks,prior=failures;
        int profiles=0,wrong=0;
        for (int state=0;state<6;++state) for (int mode=0;mode<4;++mode) {
            const bool haveTop=state<2,haveDock=state>=2 && state<4;
            auto original=Object(path);
            auto backup=JsonObject::Parse(original.Stringify());
            const bool topBefore=state>=4?state==4:haveDock;
            const bool dockBefore=state>=4?state==5:haveTop;
            backup.SetNamedValue(L"hideOnMaximized",JsonValue::CreateBooleanValue(topBefore));
            backup.SetNamedValue(L"dockHideOnMaximized",JsonValue::CreateBooleanValue(dockBefore));
            if (haveTop) original.SetNamedValue(L"hideOnMaximized",JsonValue::CreateBooleanValue(state==1));
            else original.Remove(L"hideOnMaximized");
            if (haveDock) original.SetNamedValue(L"dockHideOnMaximized",JsonValue::CreateBooleanValue(state==3));
            else original.Remove(L"dockHideOnMaximized");
            original.SetNamedValue(L"lastAppliedAppVersion",JsonValue::CreateStringValue(L"4.2.0"));
            if (mode==0) original.Remove(L"widgets");
            if (mode==1) original.Remove(L"quickNote");
            if (mode==2) original.Remove(L"pinned");
            if (mode==3) original.Remove(L"desktopBoxes");
            Write(path,Bytes(original));
            Write(paths[1],Bytes(backup));Write(paths[2],Bytes(backup));
            const bool top=state==1 || state==4,dock=state==3 || state==5;
            auto same=[&](const DockConfig& v){
                return !v.runtimeConfigUnavailable && v.hideOnMaximized==top && v.dockHideOnMaximized==dock;
            };
            auto first=DockConfig::LoadOrCreateDefault();
            ++profiles;
            if (!same(first)) ++wrong;
            EXPECT(same(first));
            EXPECT(!first.runtimeConfigUnavailable && first.quickNote==L"before" && first.pinned.size()==1);
            EXPECT(first.Save());
            EXPECT(same(DockConfig::LoadOrCreateDefault()));
            for (auto& p:paths) {
                auto doc=Object(p);
                EXPECT(doc.GetNamedBoolean(L"hideOnMaximized",!top)==top &&
                       doc.GetNamedBoolean(L"dockHideOnMaximized",!dock)==dock);
            }
            restore();
        }
        printf("paired_flags profiles=%d unexpected=%d checks=%d failures=%d\n",profiles,wrong,checks-before,failures-prior);
    }

    // A maintenance line must not silently downgrade a later installed profile
    // or discard metadata unknown to this source when changing an unrelated field.
    auto newer=Object(path);
    newer.SetNamedValue(L"lastAppliedAppVersion",JsonValue::CreateStringValue(L"99.1.7"));
    newer.SetNamedValue(L"onboardingSeenVersion",JsonValue::CreateStringValue(L"99.1.7"));
    newer.SetNamedValue(L"futureExample",JsonValue::CreateStringValue(L"keep"));
    newer.GetNamedArray(L"pinned").GetObjectAt(0).SetNamedValue(L"futurePin",JsonValue::CreateNumberValue(13));
    const auto exact=Bytes(newer);
    Write(path,exact);
    auto loaded=DockConfig::LoadOrCreateDefault();
    EXPECT(!loaded.runtimeConfigUnavailable && loaded.runtimeStartupOnboardingMode==0);
    EXPECT(loaded.lastAppliedAppVersion==L"99.1.7" && loaded.onboardingSeenVersion==L"99.1.7");
    EXPECT(Read(path)==exact);
    loaded.quickNote=L"changed";
    EXPECT(loaded.Save());
    auto current=Object(path);
    EXPECT(current.GetNamedString(L"lastAppliedAppVersion")==L"99.1.7");
    EXPECT(current.GetNamedString(L"futureExample",L"")==L"keep");
    EXPECT(current.GetNamedArray(L"pinned").GetObjectAt(0).GetNamedNumber(L"futurePin",0)==13);
    EXPECT(current.GetNamedString(L"quickNote")==L"changed");
    const auto beforeDowngrade=Read(path);
    loaded.lastAppliedAppVersion=L"4.1.4";
    loaded.onboardingSeenVersion.clear();
    EXPECT(!loaded.Save() && Read(path)==beforeDowngrade);
    newer.SetNamedValue(L"configVersion",JsonValue::CreateNumberValue(13));
    const auto future=Bytes(newer);
    for(const auto& p:paths)Write(p,future);
    auto blocked=DockConfig::LoadOrCreateDefault();
    EXPECT(blocked.runtimeConfigUnavailable && !blocked.Save());
    for(const auto& p:paths) EXPECT(Read(p)==future);

    // A pre-existing pending host snapshot must not erase a later Island edit.
    // 未知扩展只跟随原条目；用户主动清空的显示器与叠放字段不能被“保留”回来。
    auto extended=JsonObject::Parse(Str::FromUtf8(exact));
    auto appendOwner=[&](const wchar_t* key) {
        winrt::Windows::Data::Json::JsonArray array;
        JsonObject first;
        first.SetNamedValue(L"id",JsonValue::CreateStringValue(L"unique"));
        first.SetNamedValue(L"monitorId",JsonValue::CreateStringValue(L"old"));
        first.SetNamedValue(L"futureOwner",JsonValue::CreateStringValue(L"kept"));
        array.Append(first);
        extended.SetNamedValue(key,array);
    };
    appendOwner(L"desktopBoxes");appendOwner(L"widgets");
    auto pins=extended.GetNamedArray(L"pinned");
    auto duplicate=JsonObject::Parse(pins.GetObjectAt(0).Stringify());
    duplicate.SetNamedValue(L"futurePin",JsonValue::CreateNumberValue(17));
    pins.Append(duplicate);
    for(const auto& p:paths)Write(p,Bytes(extended));
    auto changed=DockConfig::LoadOrCreateDefault();
    EXPECT(!changed.runtimeConfigUnavailable && !changed.desktopBoxes.empty() && !changed.widgets.empty());
    if(!changed.desktopBoxes.empty() && !changed.widgets.empty()) {
        changed.desktopBoxes[0].monitorId.clear();
        changed.widgets[0].monitorId.clear();
        EXPECT(changed.Save());
        auto savedDisk=Object(path);
        for(auto key:{L"desktopBoxes",L"widgets"}) {
            auto entry=savedDisk.GetNamedArray(key).GetObjectAt(0);
            EXPECT(!entry.HasKey(L"monitorId"));
        if(std::wstring_view(key)==L"desktopBoxes") EXPECT(!entry.HasKey(L"title"));
            EXPECT(entry.GetNamedString(L"futureOwner",L"")==L"kept");
        }
        auto savedPins=savedDisk.GetNamedArray(L"pinned");
        EXPECT(savedPins.Size()==2 && savedPins.GetObjectAt(0).GetNamedNumber(L"futurePin",0)==13 &&
            savedPins.GetObjectAt(1).GetNamedNumber(L"futurePin",0)==17);
    }

    // 主档损坏或缺少固定项时，恢复不得丢弃 99.1.7 的扩展元数据。
    for(auto damage:{"{",R"({"configVersion":12,"lastAppliedAppVersion":"99.1.7","quickNote":"primary","futureExample":"keep"})"}) {
        Write(path,damage);Write(paths[1],exact);Write(paths[2],exact);
        const auto healed=DockConfig::LoadOrCreateDefault();
        EXPECT(!healed.runtimeConfigUnavailable && healed.lastAppliedAppVersion==L"99.1.7");
        auto repaired=Object(path);
        EXPECT(repaired.GetNamedString(L"futureExample",L"")==L"keep");
        EXPECT(repaired.GetNamedArray(L"pinned").GetObjectAt(0).GetNamedNumber(L"futurePin",0)==13);
        EXPECT(Read(path)==Read(paths[1]) && Read(path)==Read(paths[2]));
    }

    // 全损坏不可看作全新档；无版本凭据的默认快照不能覆盖较新配置。
    for(const auto& p:paths) Write(p,"truncated");
    auto damaged=DockConfig::LoadOrCreateDefault();
    EXPECT(damaged.runtimeConfigUnavailable && !damaged.Save());
    for(const auto& p:paths)EXPECT(Read(p)=="truncated");
    for(auto futureBytes:{future,exact}) {
        for(const auto& p:paths)Write(p,futureBytes);
        EXPECT(!DockConfig::Defaults().Save());
        for(const auto& p:paths) EXPECT(Read(p)==futureBytes);
    }

    // 主档可保存时，无法理解的未来格式备份仍须原样保留。
    restore();
    auto editable=DockConfig::LoadOrCreateDefault();
    Write(paths[1],future);
    editable.quickNote=L"another";
    EXPECT(editable.Save());
    EXPECT(Read(paths[1])==future && Read(paths[2])==Read(path));

    restore();
    auto host=DockConfig::LoadOrCreateDefault();
    auto fromIsland=Object(path);
    fromIsland.SetNamedValue(L"islandStyle",JsonValue::CreateStringValue(L"notch"));
    fromIsland.SetNamedValue(L"dynamicIslandEnabled",JsonValue::CreateBooleanValue(false));
    for(const auto& p:paths) Write(p,Bytes(fromIsland));
    for(int pass=0;pass<3;++pass) {
        host.quickNote=L"note"+std::to_wstring(pass);
        EXPECT(host.Save());
        auto disk=Object(path);
        EXPECT(disk.GetNamedString(L"islandStyle")==L"notch" && !disk.GetNamedBoolean(L"dynamicIslandEnabled"));
        EXPECT(std::wstring(disk.GetNamedString(L"quickNote"))==host.quickNote);
        EXPECT(Read(path)==Read(paths[1]) && Read(path)==Read(paths[2]));
    }
    // A fresh load can deliberately change those same fields.
    auto synced=DockConfig::LoadOrCreateDefault();
    synced.islandStyle=L"capsule";synced.dynamicIslandEnabled=true;
    EXPECT(synced.Save());
    EXPECT(Object(path).GetNamedString(L"islandStyle")==L"capsule" && Object(path).GetNamedBoolean(L"dynamicIslandEnabled"));

    // A newer unrelated host change is not a mergeable Island delta.
    restore();
    // LOCAL-042. Host observed the independent island's settings through
    // incremental sync. The revision still describes all prior *host* fields.
    for (int field=0;field<5;++field) {
        restore();
        auto visible=DockConfig::LoadOrCreateDefault();
        auto island=DockConfig::LoadOrCreateDefault();
        switch(field) {
        case 0:island.islandStyle=L"notch"; break;
        case 1:island.dynamicIslandEnabled=!visible.dynamicIslandEnabled; break;
        case 2:island.islandAutoLineMode=!visible.islandAutoLineMode; break;
        case 3:island.islandAutoCollapse=!visible.islandAutoCollapse; break;
        case 4:island.islandWeChatAlert=!visible.islandWeChatAlert; break;
        }
        EXPECT(island.Save());
        const auto observed=DockConfig::LoadOrCreateDefault();
        // The user explicitly moved the single changed field back immediately.
        visible.runtimeIslandView=observed.runtimeIslandView;
        EXPECT(visible.Save());
        const auto after=DockConfig::LoadOrCreateDefault();
        EXPECT(after.islandStyle==seed.islandStyle && after.dynamicIslandEnabled==seed.dynamicIslandEnabled &&
               after.islandAutoLineMode==seed.islandAutoLineMode &&
               after.islandAutoCollapse==seed.islandAutoCollapse && after.islandWeChatAlert==seed.islandWeChatAlert);
        EXPECT(Read(path)==Read(paths[1]) && Read(path)==Read(paths[2]));
    }
    restore();
    auto visible=DockConfig::LoadOrCreateDefault();
    auto concurrent=DockConfig::LoadOrCreateDefault();
    concurrent.islandStyle=L"notch";concurrent.quickNote=L"unexpected host edit";
    EXPECT(concurrent.Save());
    const auto retained=Read(path);
    visible.runtimeIslandView=DockConfig::LoadOrCreateDefault().runtimeIslandView;
    EXPECT(!visible.Save() && Read(path)==retained);

    // LOCAL-043. A valid JSON shell is not an old configuration.
    // Protect independently persisted user data when a parseable snapshot is truncated
    // to a few keys. Explicit empty/false values are edits, not a request for a backup.
    {
        auto complete=JsonObject::Parse(Str::FromUtf8(baseline));
        auto boxes=winrt::Windows::Data::Json::JsonArray::Parse(LR"([{"id":"bx-A","title":"first"},{"id":"bx-B","title":"second"}])");
        complete.SetNamedValue(L"desktopBoxes",boxes);
        complete.SetNamedValue(L"desktopBoxesEnabled",JsonValue::CreateBooleanValue(true));
        complete.SetNamedValue(L"iconSize",JsonValue::CreateNumberValue(79));
        const auto good=Bytes(complete);
        for(const char* truncated:{
                R"({"configVersion":12,"lastAppliedAppVersion":"4.1.4"})",
                R"({"configVersion":12,"onboardingSeenVersion":"4.1.4"})",
                R"({"configVersion":12,"quickNote":"primary","desktopBoxesEnabled":false})",
                R"({"configVersion":12,"pinned":[],"quickNote":""})",
                R"({"configVersion":12,"pinned":[{"target":"new.exe"}]})",
                R"({"configVersion":12,"desktopBoxes":[],"quickNote":"primary"})",
                R"({"configVersion":12,"pinned":"bad","desktopBoxesEnabled":false})",
                R"({"configVersion":12,"pinned":[],"lastAppliedAppVersion":"4.1.7","futureThing":9})"}) {
            Write(path,truncated);
            const auto original=Object(path);
            for(int i=1;i<3;++i)Write(paths[i],good);
            for(int pass=0;pass<2;++pass){
                auto ready=DockConfig::LoadOrCreateDefault();
                const auto count=original.HasKey(L"desktopBoxes")?0u:2u;
                const bool ownPins=original.HasKey(L"pinned") &&
                    original.Lookup(L"pinned").ValueType()==winrt::Windows::Data::Json::JsonValueType::Array;
                EXPECT(!ready.runtimeConfigUnavailable && ready.iconSize==79);
                EXPECT(ready.desktopBoxes.size()==count);
                if (ready.desktopBoxes.size()==2)
                    EXPECT(ready.desktopBoxes[0].id==L"bx-A" && ready.desktopBoxes[1].id==L"bx-B");
                EXPECT(ready.desktopBoxesEnabled==!original.HasKey(L"desktopBoxesEnabled"));
                EXPECT(ready.quickNote==std::wstring(original.GetNamedString(L"quickNote",L"before")));
                EXPECT(ready.pinned.size()==(ownPins?original.GetNamedArray(L"pinned").Size():1));
                if (!ready.pinned.empty()) EXPECT(ready.pinned.front().target==(ownPins?L"new.exe":L"fixture.exe"));
                if(original.HasKey(L"futureThing")) EXPECT(ready.lastAppliedAppVersion==kMacDockVersionStr);
                if(!pass) EXPECT(ready.Save());
                for (auto& copy:paths) {
                    auto obj=Object(copy);
                    EXPECT(obj.HasKey(L"desktopBoxes") && obj.GetNamedArray(L"desktopBoxes").Size()==count);
                    EXPECT(std::wstring(obj.GetNamedString(L"quickNote",L"@"))==std::wstring(original.GetNamedString(L"quickNote",L"before")));
                    if(original.HasKey(L"futureThing")) EXPECT(obj.GetNamedNumber(L"futureThing",0)==9);
                }
            }
        }
        // Newest backup retains an intentional pin removal, older one still owns
        // the last readable copy of the boxes and note.
        for(int newerSlot=1;newerSlot<3;++newerSlot) {
            Write(path,"{");Write(paths[3-newerSlot],good);
            Write(paths[newerSlot],R"({"configVersion":12,"pinned":[]})");
            fs::last_write_time(paths[newerSlot],fs::last_write_time(paths[3-newerSlot])+std::chrono::seconds(5));
            auto healed=DockConfig::LoadOrCreateDefault();
            EXPECT(!healed.runtimeConfigUnavailable && healed.pinned.empty() && healed.quickNote==L"before");
            EXPECT(healed.desktopBoxes.size()==2);
            for(const auto& copy:paths) EXPECT(Object(copy).GetNamedArray(L"desktopBoxes").Size()==2);
        }
        // A box id alone can be enough to recover the verified original folder
        // from the other copies. Do not derive its identity from a default label.
        const auto missingTitle=R"({"configVersion":12,"pinned":[],"quickNote":"primary","desktopBoxesEnabled":true,"desktopBoxes":[{"id":"bx-A","collapsed":true}],"widgets":[]})";
        for(int slot=1;slot<=2;++slot) {
            Write(path,missingTitle);
            Write(paths[slot],good);Write(paths[3-slot],missingTitle);
            fs::last_write_time(paths[3-slot],fs::last_write_time(paths[slot])+std::chrono::seconds(5));
            auto healed=DockConfig::LoadOrCreateDefault();
            EXPECT(!healed.runtimeConfigUnavailable && healed.desktopBoxes.size()==1 &&
                   healed.desktopBoxes.front().title==L"first" && healed.desktopBoxes.front().collapsed);
            EXPECT(healed.quickNote==L"primary" && healed.pinned.empty() && healed.Save());
            for(const auto& copy:paths)
                EXPECT(Object(copy).GetNamedArray(L"desktopBoxes").GetObjectAt(0).GetNamedString(L"title")==L"first");
        }
        for(auto ambiguous:{R"({"configVersion":12,"pinned":[],"desktopBoxes":[{"id":"bx-A","title":"second"}]})",
                           R"({"configVersion":12,"pinned":[],"desktopBoxes":[{"id":"bx-A","title":"first"},{"id":"bx-A","title":"second"}]})"}) {
            Write(path,missingTitle);Write(paths[1],good);Write(paths[2],ambiguous);
            auto halted=DockConfig::LoadOrCreateDefault();
            EXPECT(halted.runtimeConfigUnavailable && !halted.Save());
            EXPECT(Read(path)==missingTitle && Read(paths[1])==good && Read(paths[2])==ambiguous);
        }
        for(const auto& p:paths)Write(p,missingTitle);
        auto orphaned=DockConfig::LoadOrCreateDefault();
        EXPECT(orphaned.runtimeConfigUnavailable && !orphaned.Save());
        for(const auto& p:paths)EXPECT(Read(p)==missingTitle);
        // If the user explicitly renamed the folder, an old backup must not undo it.
        Write(path,R"({"configVersion":12,"desktopBoxes":[{"id":"bx-A","title":"new folder"}]})");
        Write(paths[1],good);Write(paths[2],good);
        auto keep=DockConfig::LoadOrCreateDefault();
        EXPECT(keep.desktopBoxes.size()==1 && keep.desktopBoxes.front().title==L"new folder");
        // Damaged pin lists must not suppress still-usable box or note data in
        // a different copy. The current primary remains authoritative per field.
        for (auto item:{R"({"configVersion":12,"desktopBoxes":[{"id":"A","title":"A1"}]})",
                        R"({"configVersion":12,"desktopBoxes":[{"id":"A","title":"A1"}],"pinned":false})"}) {
            for(int slot=1;slot<=2;++slot) {
                Write(path,R"({"configVersion":12,"quickNote":"new"})");
                Write(paths[slot],item);Write(paths[3-slot],R"({"configVersion":12,"pinned":false,"quickNote":"old"})");
                fs::last_write_time(paths[slot],fs::last_write_time(paths[3-slot])+std::chrono::seconds(3));
                auto merged=DockConfig::LoadOrCreateDefault();
                EXPECT(!merged.runtimeConfigUnavailable && merged.quickNote==L"new");
                EXPECT(merged.desktopBoxes.size()==1 && merged.desktopBoxes[0].title==L"A1");
                EXPECT(merged.Save());
                for(const auto& copy:paths) {
                    auto obj=Object(copy);
                    EXPECT(obj.GetNamedArray(L"desktopBoxes").Size()==1);
                    EXPECT(obj.GetNamedString(L"quickNote")==L"new");
                }
            }
            Write(path,"{");
            Write(paths[1],item);Write(paths[2],R"({"configVersion":12,"pinned":false,"quickNote":"survivor"})");
            auto mixed=DockConfig::LoadOrCreateDefault();
            EXPECT(!mixed.runtimeConfigUnavailable && mixed.desktopBoxes.size()==1 && mixed.quickNote==L"survivor");
            EXPECT(mixed.Save());
        }
        // Two windows must never be able to claim the same logical box id.
    // The name and the transaction note must round-trip as one record. An
    // explicit successful transition must not resurrect the note as an extension.
    for (const auto& copy : paths) Write(copy,good);
    auto renaming=DockConfig::LoadOrCreateDefault();
    EXPECT(renaming.desktopBoxes.size()==2);
    if (renaming.desktopBoxes.size()==2) {
        const auto priorTitle=renaming.desktopBoxes[0].title;
        renaming.desktopBoxes[0].pendingStorageRename=L"R1:123:4:567:资料 2";
        EXPECT(renaming.Save());
        auto staged=DockConfig::LoadOrCreateDefault();
        EXPECT(staged.desktopBoxes.size()==2);
        if (staged.desktopBoxes.size()==2) {
            EXPECT(staged.desktopBoxes[0].title==priorTitle &&
                   staged.desktopBoxes[0].pendingStorageRename==renaming.desktopBoxes[0].pendingStorageRename);
            EXPECT(staged.desktopBoxes[1].pendingStorageRename.empty());
            staged.desktopBoxes[0].title=L"资料 2";
            staged.desktopBoxes[0].pendingStorageRename.clear();
            EXPECT(staged.Save());
            for (const auto& copy : paths) {
                const auto row=Object(copy).GetNamedArray(L"desktopBoxes").GetObjectAt(0);
                EXPECT(!row.HasKey(L"macDockStorageRenameV1") && row.GetNamedString(L"title")==L"资料 2");
            }
        }
    }
        const auto duplicates=R"({"configVersion":12,"pinned":[],"quickNote":"held","desktopBoxesEnabled":true,"desktopBoxes":[{"id":"box","title":"alpha"},{"id":"box","title":"beta"}]})";
        for(int mode=0;mode<3;++mode){
            auto primary=mode==0?std::string(duplicates):mode==1?std::string("{"):std::string(R"({"configVersion":12,"quickNote":"held"})");
            Write(path,primary);
            Write(paths[1],duplicates);Write(paths[2],duplicates);
            auto unsafe=DockConfig::LoadOrCreateDefault();
            EXPECT(unsafe.runtimeConfigUnavailable && !unsafe.Save());
            EXPECT(Read(path)==primary && Read(paths[1])==duplicates && Read(paths[2])==duplicates);
        }
        for(auto& copy:paths) Write(copy,good);
        auto invalid=DockConfig::LoadOrCreateDefault();
        EXPECT(invalid.desktopBoxes.size()==2);
        if(invalid.desktopBoxes.size()==2){
            invalid.desktopBoxes[1].id=invalid.desktopBoxes[0].id;
            EXPECT(!invalid.Save());
            for(auto& copy:paths)EXPECT(Read(copy)==good);
        }
        // A parseable, but mixed-validity list is not evidence that the user cleared it.
        for (auto shape:{R"({"configVersion":12,"quickNote":null,"pinned":[]})",
                        R"({"configVersion":12,"desktopBoxes":[{"id":"box"},null]})",
                        R"({"configVersion":12,"desktopBoxes":[{"title":"untagged"}]})"}) {
            Write(path,shape);Write(paths[1],good);Write(paths[2],good);
            auto held=DockConfig::LoadOrCreateDefault();
            EXPECT(held.runtimeConfigUnavailable && !held.Save());
            EXPECT(Read(path)==shape && Read(paths[1])==good && Read(paths[2])==good);
        }
        for(const auto& p:paths)Write(p,R"({"configVersion":12,"lastAppliedAppVersion":"4.1.4","onboardingSeenVersion":"4.1.4"})");
        const auto shell=Read(path);
        auto held=DockConfig::LoadOrCreateDefault();
        EXPECT(held.runtimeConfigUnavailable && !held.Save());
        for(const auto& p:paths)EXPECT(Read(p)==shell);
    }
    for (const auto* blank:{"{}",R"({"configVersion":9})",R"({"configVersion":12})"}) {
        restore();Write(path,blank);
        auto fixed=DockConfig::LoadOrCreateDefault();
        EXPECT(!fixed.runtimeConfigUnavailable && fixed.quickNote==seed.quickNote &&
               fixed.pinned.size()==1 && fixed.pinned.front().target==L"fixture.exe");
        EXPECT(Read(path)==Read(paths[1]) && Read(path)==Read(paths[2]));
        for(const auto& p:paths)Write(p,blank);
        auto stopped=DockConfig::LoadOrCreateDefault();
        EXPECT(stopped.runtimeConfigUnavailable && !stopped.Save());
        for(const auto& p:paths)EXPECT(Read(p)==blank);
        for (int slot=1;slot<=2;++slot) {
            restore();Write(path,"{");Write(paths[slot],blank);
            fs::last_write_time(paths[slot],fs::last_write_time(paths[3-slot])+std::chrono::seconds(5));
            auto recovered=DockConfig::LoadOrCreateDefault();
            EXPECT(!recovered.runtimeConfigUnavailable && recovered.quickNote==seed.quickNote &&
                   recovered.pinned.size()==1 && recovered.pinned.front().target==L"fixture.exe");
            EXPECT(Read(path)==Read(paths[1]) && Read(path)==Read(paths[2]));
        }
    }
    for(auto badSchema:{R"({"configVersion":0,"quickNote":"hold"})",
                        R"({"configVersion":10.25,"quickNote":"hold"})"}) {
        restore();Write(path,badSchema);
        auto stopped=DockConfig::LoadOrCreateDefault();
        EXPECT(stopped.runtimeConfigUnavailable && !stopped.Save() && Read(path)==badSchema);
        EXPECT(Read(paths[1])==baseline && Read(paths[2])==baseline);
    }
    restore();Write(path,R"({"quickNote":"legacy note"})");
    const auto legacy=DockConfig::LoadOrCreateDefault();
    EXPECT(!legacy.runtimeConfigUnavailable && legacy.quickNote==L"legacy note");
    restore();Write(path,R"({"pinned":[],"quickNote":"clear"})");
    const auto cleared=DockConfig::LoadOrCreateDefault();
    EXPECT(!cleared.runtimeConfigUnavailable && cleared.pinned.empty() && cleared.quickNote==L"clear");
    restore();
    auto first=DockConfig::LoadOrCreateDefault(), second=DockConfig::LoadOrCreateDefault();
    first.quickNote=L"latest";
    EXPECT(first.Save());
    const auto newest=Read(path);
    second.iconSize=77;
    EXPECT(!second.Save());
    for (const auto& p:paths) EXPECT(Read(p)==newest);

    // Read sharing and range locks can permit replacement of an unread file.
    // Never write back an old snapshot just because FILE_SHARE_DELETE permits it.
    restore();
    auto pending=DockConfig::LoadOrCreateDefault();
    const auto padded=baseline+std::string(32768,' ');
    Write(path,padded);
    HANDLE file=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                             nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(file==INVALID_HANDLE_VALUE)throw std::runtime_error("lock fixture");
    OVERLAPPED ov{};ov.Offset=static_cast<DWORD>(padded.size()-4);
    if (!LockFileEx(file,LOCKFILE_EXCLUSIVE_LOCK|LOCKFILE_FAIL_IMMEDIATELY,0,1,0,&ov))
        throw std::runtime_error("range lock");
    auto unavailable=DockConfig::LoadOrCreateDefault();
    EXPECT(unavailable.runtimeConfigUnavailable && !unavailable.Save());
    pending.quickNote=L"stale";
    EXPECT(!pending.Save());
    EXPECT(UnlockFileEx(file,0,1,0,&ov));CloseHandle(file);
    EXPECT(Read(path)==padded && Read(paths[1])==baseline && Read(paths[2])==baseline);

    // Another writer owns this test-only mutex. The UI must neither observe
    // an uncommitted transaction nor stall for the original 1800ms timeout.
    restore();
    auto old=DockConfig::LoadOrCreateDefault();
    const auto lockName=LockName();
    if(lockName.find(L"MD417_BaselineLayout_")==std::wstring::npos &&
       lockName.find(L"MacDockLayoutTestsConfig_")==std::wstring::npos)
        throw std::runtime_error("non-private mutex");
    auto lock=CreateMutexW(nullptr,TRUE,lockName.c_str());
    if(!lock || GetLastError()==ERROR_ALREADY_EXISTS)throw std::runtime_error("unexpected mutex");
    auto task=std::async(std::launch::async,[&] {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        const auto start=GetTickCount64();
        auto read=DockConfig::LoadOrCreateDefault();
        old.quickNote=L"new intent";
        const bool saved=old.Save();
        const auto duration=GetTickCount64()-start;
        winrt::uninit_apartment();
        return std::make_tuple(read.runtimeConfigUnavailable,saved,duration);
    });
    const bool completed=task.wait_for(std::chrono::seconds(4))==std::future_status::ready;
    ReleaseMutex(lock);
    CloseHandle(lock);
    const auto [refused,saved,duration]=task.get();
    printf("contended_load_blocked=%d contended_saved=%d duration_ms=%llu\n",refused,saved,duration);
    EXPECT(completed && refused && !saved && duration<500);
    EXPECT(Read(path)==baseline && old.Save());
    EXPECT(Object(path).GetNamedString(L"quickNote")==L"new intent");
    restore();
}
}  // namespace

int wmain(int argc,wchar_t** argv){
    if(argc!=2) return 2;
    const auto base=fs::weakly_canonical(fs::path(argv[1]));
    if(!base.is_absolute() || base.filename()!=L"work" || !fs::is_directory(base))return 3;
    const auto profile=base/(L"config-fixture-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64()));
    if(!fs::create_directory(profile) || fs::canonical(profile).parent_path()!=base)return 4;
    if(!SetEnvironmentVariableW(L"MACDOCK_DATA_DIR",profile.c_str()) ||
       !SetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE",L"1") ||
       !SetEnvironmentVariableW(L"MACDOCK_INSTANCE_TAG",profile.filename().c_str())) return 5;
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    try{
        for(const auto* name:{L"WINDIR",L"ProgramFiles(x86)",L"ProgramFiles",L"LOCALAPPDATA",L"APPDATA",L"USERPROFILE"})
            if(!SetEnvironmentVariableW(name,profile.c_str()))return 6;
        {
            using namespace island_state;
            const auto file=(profile/L"island_state.json").wstring();
            const auto update=[](JsonObject& obj){obj.SetNamedValue(L"compactMode",JsonValue::CreateNumberValue(2));};
            JsonObject json{nullptr};
            Document fresh;
            EXPECT(fresh.Load(file,json)==ReadResult::Missing);
            EXPECT(fresh.Save(file,update) && fresh.Save(file,update));
            EXPECT(Object(file).GetNamedNumber(L"compactMode")==2);
            Write(file,R"({"uiStyleVersion":267,"likedTracks":["音乐🎵"],"qa":{"nested":7}})");
            Document existing;
            EXPECT(existing.Load(file,json)==ReadResult::Complete && existing.Save(file,update));
            EXPECT(Object(file).GetNamedObject(L"qa").GetNamedNumber(L"nested")==7);
            EXPECT(Object(file).GetNamedArray(L"likedTracks").GetStringAt(0)==L"音乐🎵");
            const std::string newer=R"({"uiStyleVersion":268,"untouched":true})";
            Write(file,newer);
            EXPECT(!existing.Save(file,update) && Read(file)==newer);
            for(const auto& fixture:{newer,std::string("{"),std::string(R"({"shelvedFiles":[{}]})"),
                    std::string(R"({"likedTracks":1})"),std::string("{\"x\":1}\0{}",10),
                    std::string(kMaxBytes+1,' ')+"{}"}) {
                Write(file,fixture);
                Document invalid;
                EXPECT(invalid.Load(file,json)!=ReadResult::Complete);
                EXPECT(!invalid.Save(file,update) && Read(file)==fixture);
            }
            Write(file,"{}");
            Document locked;
            HANDLE h=CreateFileW(file.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,0,nullptr);
            EXPECT(h!=INVALID_HANDLE_VALUE);
            EXPECT(locked.Load(file,json)==ReadResult::Unavailable && !locked.Save(file,update));
            if(h!=INVALID_HANDLE_VALUE) CloseHandle(h);
            EXPECT(!locked.Save(file,update) && Read(file)=="{}");
            EXPECT(Unsigned(-1)==0 && Unsigned(1.25)==0 && Unsigned(1e100)==0);
            EXPECT(Unsigned(412)==412 && Unsigned(4294967296.0,UINT32_MAX)==0);
            EXPECT(Position(-3840)==-3840 && Position(1e200)==-1 && Position(-1e200)==-1);
        }
        Exercise();
    } catch(const winrt::hresult_error& e) {
        printf("fixture WinRT error 0x%08x\n",static_cast<unsigned>(e.code()));return 7;
    } catch(const std::exception& e){printf("fixture error %s\n",e.what());return 8;}
    winrt::uninit_apartment();
    printf("ConfigGuardTests checks=%d failures=%d\n",checks,failures);
    return failures?1:0;
}
