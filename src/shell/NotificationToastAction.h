#pragma once
#include "shell/NotificationActivation.h"
#include <winrt/Windows.Data.Xml.Dom.h>

namespace notification_activation {
inline bool SameNotification(uint32_t liveId, std::wstring_view liveApp, uint64_t rowId, std::wstring_view rowApp) {
    return liveId && liveId == rowId && !liveApp.empty() && Same(liveApp, rowApp);
}

// The card itself is not an action button. Never infer a target from a title/body, an
// embedded URL in arbitrary launch arguments, or the first secondary action in a toast.
inline std::wstring DeclaredToastUri(const std::wstring& xml) {
    if (xml.empty() || xml.size() > 256 * 1024 || xml.find(L'\0') != std::wstring::npos) return {};
    try {
        using namespace winrt::Windows::Data::Xml::Dom;
        XmlLoadSettings settings;
        settings.ProhibitDtd(true);
        settings.ResolveExternals(false);
        settings.MaxElementDepth(32);
        XmlDocument doc;
        doc.LoadXml(xml, settings);
        const auto toast = doc.DocumentElement();
        if (!toast || toast.TagName() != L"toast") return {};
        const auto mode = toast.GetAttribute(L"activationType");
        if (!mode.empty() && mode != L"protocol" && mode != L"foreground") return {};
        std::wstring uri(toast.GetAttribute(L"launch"));
        if (SupportedProtocol(uri)) return uri;
        // Retain an explicit web URI as metadata only. Generic card clicks open the source application.
        const size_t prefix = Same(uri.substr(0, 8), L"https://") ? 8 : Same(uri.substr(0, 7), L"http://") ? 7 : 0;
        if (prefix && uri.size() > prefix && uri.size() <= 2048 && uri[prefix] != L'/' &&
            uri.find_first_of(L" \t\r\n\"<>\\") == uri.npos) return uri;
    } catch (const winrt::hresult_error&) {
        // Invalid/unavailable XML never promotes unstructured display text to a launch action.
    }
    return {};
}
} // namespace notification_activation
