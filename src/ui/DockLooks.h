#pragma once
#include "app/Config.h"
#include <optional>

namespace dock_looks {
// Veyrell ui/profiles.js, limited to the Dock's appearance. The snapshot
// deliberately excludes credentials, taskbar policy, pins, and desktop state.
struct Look {
    std::wstring theme, tint, indicator, music, accent;
    float size, zoom, opacity, blur, radius, response, damping;
    bool reflections, glass;
    bool operator==(const Look&) const = default;
    static Look Read(const DockConfig& c) {
        return {c.dockTheme,c.dockTintStyle,c.indicatorStyle,c.musicSkin,c.musicAccent,
                c.iconSize,c.magnification,c.glassOpacity,c.blurRadius,c.cornerRadius,
                c.springResponse,c.springDamping,c.enableIconReflections,c.dockGlassEnabled};
    }
    void Apply(DockConfig& c) const {
        c.dockTheme=theme; c.dockTintStyle=tint; c.indicatorStyle=indicator;
        c.musicSkin=music; c.musicAccent=accent;
        c.iconSize=size; c.magnification=zoom; c.glassOpacity=opacity; c.blurRadius=blur;
        c.cornerRadius=radius; c.springResponse=response; c.springDamping=damping;
        c.enableIconReflections=reflections; c.dockGlassEnabled=glass;
    }
};
inline const Look stock[] = {
    {L"lume_liquid",L"ice_crystal",L"dot",L"frosted_glass",L"cyan",50,1.70f,.20f,26,22,.21f,.82f,true,true},
    {L"obsidian_noir",L"obsidian_dark",L"pill",L"obsidian",L"pink",48,1.55f,.38f,34,20,.23f,.89f,true,true},
    {L"pearl_frost",L"frost_white",L"dot",L"minimal_icon",L"emerald",44,1.35f,.50f,40,16,.18f,1,false,true}
};
inline constexpr const wchar_t* names[] = {L"晨曦",L"夜航",L"专注"};
inline int Selected(const DockConfig& config) {
    const auto current=Look::Read(config);
    for (int i=0;i<3;++i) if (stock[i]==current) return i;
    return -1;
}
struct History {
    std::optional<Look> before;
    bool Select(DockConfig& c,int index) {
        if (index==3 && before) {
            before->Apply(c); before.reset(); return true;
        }
        if (index<0 || index>2 || index==Selected(c)) return false;
        before=Look::Read(c);
        stock[index].Apply(c);
        return true;
    }
};
} // namespace dock_looks
