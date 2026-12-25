#include "core/VeyrellCommands.h"
#include "core/FocusTimer.h"
#include "core/FileShelf.h"
#include "core/SpotlightCatalog.h"
#include "core/PasteGuard.h"
#include "dock/UndoPin.h"
#include "dock/DividerGesture.h"
#include "ui/DockLooks.h"
#include "ui/PanelFit.h"
#include "../installer/SetupViewport.h"
#include <cstdio>
#define CHECK(x) do { ++checks; if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while(0)
int main(){
    int checks=0, failures=0;
    for (auto edge:{DockOrientation::Bottom,DockOrientation::Top,DockOrientation::Left,DockOrientation::Right}) {
        const bool vertical=divider::Vertical(edge);
        DockLayoutResult layout{};
        layout.orientation=edge;
        DockItemLayout line{};
        line.kind=DockSlotKind::Separator;
        line.width=vertical?30.f:1.5f; line.height=vertical?1.5f:30.f;
        line.centerX=line.width/2; line.centerY=line.height/2;
        layout.items.push_back(line);
        CHECK(divider::Hit(layout,line.centerX,line.centerY));
        CHECK(!divider::Hit(layout,15,15));
        for(float scale:{1.f,1.25f,1.5f,2.f,3.f}) {
            divider::Drag drag{edge,48,scale,-300,70,5,48};
            const int delta=static_cast<int>(12*scale)*(edge==DockOrientation::Bottom || edge==DockOrientation::Right?-1:1);
            CHECK(drag.Size(-300+(vertical?delta:0),70+(vertical?0:delta))==60);
            CHECK(drag.Size(-300+delta*10,70+delta*10)==76);
            CHECK(drag.Size(-300-delta*10,70-delta*10)==32);
            CHECK(drag.Size(-299,71)==48);
            CHECK(drag.Current(5,edge,scale,48) && !drag.Current(6,edge,scale,48) && !drag.Current(5,edge,scale,49));
        }
    }
    {
        std::vector<DockItemConfig> custom{
            {L"Studio",LR"(C:\Studio 2018\Studio.exe)",L"/Profile=A",L""},
            {L"Studio",LR"(C:\Studio 2018\Studio.exe)",L"/Profile=a",L""},
            {L"Studio",LR"(C:\Studio 2026\Studio.exe)",L"",L""}};
        const std::vector<DockItemConfig> pins{
            {L"Studio",L"c:/studio 2026/STUDIO.EXE",L"",L""},
            {L"Studio",L"ms-demo://studio/A",L"",L""},
            {L"Studio",L"ms-demo://studio/a",L"",L""}};
        const std::vector<DockItemConfig> scanned{{L"Studio",L"shell:AppsFolder\\Studio",L"",L""},
            {L"卸载 Studio",L"remove.exe",L"",L""},{L"Other",L"other.exe",L"",L""}};
        using spotlight_catalog::PreferenceKey;
        std::unordered_map<std::wstring,int> counts{{L"a",INT_MAX-1}};
        spotlight_catalog::RecordUse(counts,L"a");
        spotlight_catalog::RecordUse(counts,L"a");
        spotlight_catalog::RecordUse(counts,L"b");
        spotlight_catalog::RecordUse(counts,L"");
        CHECK(counts[L"a"]==INT_MAX && counts[L"b"]==1 && counts.size()==2);
        DockConfig legacy;
        legacy.launchpadCustomApps={{L"one",L"app",L"A"},{L"two",L"app",L""}};
        legacy.launchpadUseCounts[L"app"]=42;
        legacy.launchpadAppCategories[L"app"]=L"test";
        legacy.launchpadAppCategories[PreferenceKey(L"app",L"A")]=L"custom";
        spotlight_catalog::MigratePreferences(legacy,[](const std::wstring& v){return v;});
        CHECK(legacy.launchpadUseCounts.size()==1 && legacy.launchpadUseCounts[L"app"]==42);
        CHECK(legacy.launchpadAppCategories.at(PreferenceKey(L"app",L"A"))==L"custom");
        CHECK(PreferenceKey(L"test.exe",L"")==L"test.exe");
        CHECK(PreferenceKey(L"test.exe",L"/Profile=A")!=PreferenceKey(L"test.exe",L"/Profile=a"));
        CHECK(PreferenceKey(L"test.exe",L"/Profile=A").find(L"Profile")==std::wstring::npos);
        auto friendly=[](const std::wstring& s){return s;};
        auto matches=spotlight_catalog::Build(custom,pins,scanned,friendly);
        CHECK(matches.size()==7);
        CHECK(matches.size()>=3 && matches[0].app.args==L"/Profile=A" && matches[1].app.args==L"/Profile=a");
        CHECK(matches.size()>=3 && matches[0].detail!=matches[1].detail && matches[1].detail!=matches[2].detail);
        CHECK(matches.size()>=3 && matches[2].detail.find(L"2026")!=std::wstring::npos);
        for (const auto& match:matches) CHECK(match.detail.find(L"/Profile")==std::wstring::npos);
        custom.clear();
        matches=spotlight_catalog::Build(custom,{},scanned,friendly);
        CHECK(matches.size()==2 && matches[0].app.target==L"shell:AppsFolder\\Studio");
        CHECK(spotlight_catalog::Build({}, {}, {}, friendly).empty());
    }
    {
        using namespace search_activation;
        CHECK(CurrentInput(2500,2500));
        CHECK(CurrentInput(2500,10499));
        CHECK(!CurrentInput(2500,10500));
        CHECK(!CurrentInput(2500,2499));
        CHECK(CurrentInput(0xfffffff0u,10));
        CHECK(!CurrentInput(20,0xfffffff0u));
        CHECK(Observe(false,false,false,false,0)==Action::Prompt);
        CHECK(Observe(false,false,false,false,7999)==Action::Prompt);
        CHECK(Observe(false,false,false,false,8000)==Action::Dismiss);
        CHECK(Observe(true,true,false,false,8100)==Action::Ready);
        CHECK(Observe(false,true,false,false,1)==Action::Dismiss);
        CHECK(Observe(false,false,true,false,1)==Action::Dismiss);
        CHECK(Observe(false,false,false,true,1)==Action::Dismiss);
    }
    {
        using namespace paste_guard;
        CHECK(Check({true,true,false,Focus::Original,false})==Decision::Paste);
        CHECK(Check({true,true,false,Focus::Original,true})==Decision::Wait);
        CHECK(Check({true,true,false,Focus::Transition,false})==Decision::Wait);
        CHECK(Check({true,true,false,Focus::Other,false})==Decision::Cancel);
        for(auto focus:{Focus::Transition,Focus::Original,Focus::Other}) {
            CHECK(Check({false,true,false,focus,false})==Decision::Cancel);
            CHECK(Check({true,false,false,focus,true})==Decision::Cancel);
            CHECK(Check({true,true,true,focus,false})==Decision::Cancel);
        }
    }
    using namespace veyrell;
    auto conversion=[&](View query,View expected){
        const auto value=Convert(query);
        CHECK(value && value->result==expected);
    };
    conversion(L"1234567890123 B to B",L"1234567890123 B");
    conversion(L"1234567890.1234 L to mL",L"1234567890123.4 mL");
    conversion(L"－０米转千米",L"0 km");
    conversion(L"0.0000000000001°C to ℃",math_eval::FormatCopyValue(1e-13)+L" °C");
    conversion(L"-459.67 °F to K",L"0 K");
    conversion(L"36 km/h to m/s",L"10 m/s");
    conversion(L"３　公斤转斤",L"6 斤");
    conversion(L"32℉ 转 ℃",L"0 °C");
    conversion(L"−40 °C → °F",L"-40 °F");
    conversion(L"273.15K到摄氏度",L"0 °C");
    conversion(L"5 ft in in",L"60 in");
    conversion(L"1in in cm",L"2.54 cm");
    conversion(L"1 GiB=MB",L"1073.741824 MB");
    conversion(L"2升换成毫升",L"2000 mL");
    conversion(L"1 公顷换算成平米",L"10000 m²");
    conversion(L"1.5h to min",L"90 min");
    conversion(L".5 km转米",L"500 m");
    conversion(L"1米转公里",L"0.001 km");
    for(auto q:{L"4kg转m",L"2++2",L"1 m to s",L"2 m in",L"5%2",L"body",L"3.1.2 cm转米",L"1.5小时",L"专注 15"})
        CHECK(!Convert(q));
    for(const auto& u:units){
        auto x=Convert(L"1 "+std::wstring(u.name)+L" → "+std::wstring(u.symbol));
        CHECK(x && x->value==1);
    }
    for (auto q : {L"专注 15 分钟",L"１５ 分钟倒计时",L"timer 15",L"15min",L"计时15"}) {
        const auto x=Quick(q); CHECK(x && x->type==Action::Timer && x->value==15);
    }
    for (auto q : {L"音量 ０％",L"Volume 0",L"volume0%"}) {
        const auto x=Quick(q); CHECK(x && x->type==Action::Volume && x->value==0);
    }
    for (auto q : {L"专注0",L"181分",L"音量 101%",L"计时-5",L"音量",L"50%",L"5",L"专注 20分钟 & echo",L"音量20;exit",L"1 0 分钟"})
        CHECK(!Quick(q));
    CHECK(FoldWidth(L"ＡＢｃ１２３　微信")==L"ABc123 微信");
    CHECK(math_eval::EvaluateExpression(L"100+10%").copyValue==L"110");
    CHECK(math_eval::EvaluateExpression(L"100%+3").copyValue==L"4");
    CHECK(math_eval::EvaluateExpression(L"5%2").copyValue==L"1");
    FocusTimer clock;
    CHECK(!clock.Start(0,0) && !clock.Start(181,0));
    CHECK(clock.Start(1,1000) && !clock.Start(90,1100));
    CHECK(clock.Remaining(11500)==50);
    clock.Toggle(11500);
    CHECK(clock.active && !clock.running && !clock.Start(1,20000) && clock.Remaining(20000)==50);
    CHECK(clock.AddMinute(21000) && clock.Remaining(21000)==110);
    clock.Toggle(25000);
    CHECK(clock.AddMinute(27000) && clock.Remaining(27000)==168);
    // A pause at 10.5 s must preserve the remaining half second.
    CHECK(!clock.Finish(194499) && clock.Finish(194500) && !clock.Finish(194501));
    CHECK(clock.Start(180,0) && !clock.AddMinute(0));
    CHECK(clock.AddMinute(1000) && clock.Remaining(1000)==10800);
    clock.Reset(); CHECK(!clock.active && clock.Remaining(0)==1500);
    CHECK(clock.Start(1,0));
    for (int n=0;n<100;++n) {
        clock.Toggle(n*1000+500);
        clock.Toggle(n*1000+1000);
    }
    CHECK(clock.Remaining(100000)==10);
    CHECK(!clock.Finish(109999) && clock.Finish(110000));
    clock.Reset();
    CHECK(clock.Start(1,100));
    clock.Toggle(60100);
    CHECK(!clock.active && !clock.running);
    CHECK(clock.Start(2,60101));
    clock.Reset();
    CHECK(clock.Start(1,0) && clock.Start(2,60000) && clock.Remaining(60000)==120);
    clock.Reset();
    std::vector<std::wstring> files;
    for(int n=0;n<16;n++) CHECK(Shelve(files,std::to_wstring(n))==ShelfResult::Added);
    CHECK(Shelve(files,L"16")==ShelfResult::Full && files.back()==L"0");
    CHECK(Shelve(files,L"8")==ShelfResult::Duplicate && files.size()==16);
    int offset=14;
    CHECK(RemoveEntry(files,L"1",offset) && offset==13 && files.back()==L"0");
    CHECK(!RemoveEntry(files,L"missing",offset));
    files.clear();
    CHECK(Shelve(files,L"C:\\Test\\文件.txt")==ShelfResult::Added);
    CHECK(Shelve(files,L"c:\\TEST\\文件.TXT")==ShelfResult::Duplicate && files.size()==1);
    CHECK(Shelve(files,L"C:/Test/文件.txt")==ShelfResult::Duplicate && files.size()==1);
    CHECK(RemoveEntry(files,L"c:\\test\\文件.TXT",offset) && files.empty() && offset==0);
    // Restoring does not touch the disk. The order in JSON is newest first.
    files.clear();
    for(int i=0;i<20;++i) RestoreEntry(files,L"Z:\\离线卷\\item"+std::to_wstring(i));
    CHECK(files.size()==16 && files.front()==L"Z:\\离线卷\\item0" && files.back()==L"Z:\\离线卷\\item15");
    files.clear();
    for(auto p:{L"",L"..\\a",L"C:name",L"\\one",L"X:\\A",L"x:/a",L"\\\\server\\share\\onhold"})
        RestoreEntry(files,p);
    CHECK(files.size()==2 && files[0]==L"X:\\A" && files[1]==L"\\\\server\\share\\onhold");
    // Work-area tests include portrait monitors, negative virtual desktop
    // coordinates, reserved edges, fractional DPI and live resolution changes.
    for(int w:{620,800,1024,1280,1366,1440,1920,2560,3840}) {
        for(int h:{432,496,540,640,705,796,980,1400,2136}) {
            for(float dpi:{1.f,1.25f,1.5f,1.75f,2.f,2.5f,3.f}) {
                const RECT area{-w-7,-h+20,-7,20};
                for(auto spec:{panel_fit::Card{890,480,14}, panel_fit::Card{840,538,20},
                               panel_fit::Card{604,358,18}, panel_fit::Card{348,488,14},
                               panel_fit::Card{352,380,14}, panel_fit::Card{334,86,12}, panel_fit::Card{712,590,22}}) {
                    auto fit=panel_fit::Scale(area,dpi,spec);
                    CHECK(fit>0 && fit<=dpi);
                    const int pw=static_cast<int>(std::round(fit*spec.width))+2*static_cast<int>(std::round(fit*spec.pad));
                    const int ph=static_cast<int>(std::round(fit*spec.height))+2*static_cast<int>(std::round(fit*spec.pad));
                    auto pos=panel_fit::Place(area,pw,ph,1320,2000);
                    CHECK(pos.x>=area.left && pos.x+pw<=area.right && pos.y>=area.top && pos.y+ph<=area.bottom);
                    pos=panel_fit::Place(area,pw,ph,-10902,-12000);
                    CHECK(pos.x==area.left && pos.y==area.top);
                }
            }
        }
    }
    // A live dock occupies the bottom 72 px. The old 468 -> 616 px
    // drawer kept y=66 and ended at y=682 on an 800x600 desktop.
    {
        RECT work{0,0,800,600};
        setup_view::ReserveEdge(work,{0,0,800,28},true);
        setup_view::ReserveEdge(work,{75,528,725,600},false);
        CHECK(work.top==28 && work.bottom==528 && work.left==0);
        auto fit=setup_view::Fit(work,96,680,616);
        CHECK(fit<1 && fit>0.79f);
        for (float h : {468.f,480.f,531.f,616.f}) {
            auto box=setup_view::Place(work,fit,680,h,60,66);
            CHECK(box.top>=28 && box.bottom<=528 && box.left>=0 && box.right<=800);
            CHECK(box.bottom>box.top && box.right>box.left);
        }
        RECT left{-1920,-400,0,680};
        setup_view::ReserveEdge(left,{0,0,800,28},true);
        setup_view::ReserveEdge(left,{-1920,-345,-1848,630},false);
        CHECK(left.top==-400 && left.left==-1848 && left.right==0);
        setup_view::ReserveEdge(left,{-1800,-200,-300,490},false);
        CHECK(left.top==-400 && left.left==-1848 && left.right==0 && left.bottom==680);
        for (auto dpi:{96u,120u,144u,192u,240u,288u}) {
            for (int wid:{540,680}) for(int ht:{368,616}) {
                auto s=setup_view::Fit(left,dpi,float(wid),float(ht));
                auto box=setup_view::Place(left,s,float(wid),float(ht),1300,900);
                CHECK(s<=float(dpi)/96.f && box.left>=left.left && box.top>=left.top);
                CHECK(box.right<=left.right && box.bottom<=left.bottom);
            }
        }
    }
    DockConfig cfg;
    cfg.iconSize=57; cfg.dockPosition=L"right"; cfg.taskbarMode=L"keep";
    cfg.pinned.push_back({L"Work",L"C:\\Work.exe",L"--profile a",L"Work.ico"});
    const auto original=dock_looks::Look::Read(cfg);
    dock_looks::History history;
    for(int i=0;i<3;i++){
        CHECK(history.Select(cfg,i) && dock_looks::Selected(cfg)==i && !history.Select(cfg,i));
        CHECK(cfg.dockPosition==L"right" && cfg.taskbarMode==L"keep" && cfg.pinned.size()==1);
        cfg.pinned[0].name=L"Updated";
        CHECK(history.Select(cfg,3) && original==dock_looks::Look::Read(cfg) && cfg.pinned[0].name==L"Updated");
        CHECK(!history.Select(cfg,3));
    }
    dock_undo::Removed pin{cfg.pinned[0],2,100};
    CHECK(pin.Available(6100) && !pin.Available(6101));
    CHECK(!pin.Position(cfg.pinned));
    cfg.pinned[0].args=L"--profile b";
    CHECK(pin.Position(cfg.pinned)==1 && pin.item.customIcon==L"Work.ico");
    std::printf("FusionTests: %d checks, %d failed\n",checks,failures);
    return failures ? 1 : 0;
}
