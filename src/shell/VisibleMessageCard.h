#pragma once
#include "shell/MessagePreview.h"
#include <UIAutomation.h>
#include <winrt/base.h>

namespace message_preview {
inline bool ReadVisibleCard(HWND hwnd, std::wstring& outTitle, std::wstring& outBody) {
    outTitle.clear();
    outBody.clear();
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsHungAppWindow(hwnd)) return false;

    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = (hrCo == S_OK || hrCo == S_FALSE);
    std::vector<std::wstring> lines;
    {
        winrt::com_ptr<IUIAutomation> uia;
        if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(uia.put()))) &&
            uia) {
            winrt::com_ptr<IUIAutomationElement> root;
            if (SUCCEEDED(uia->ElementFromHandle(hwnd, root.put())) && root) {
                winrt::com_ptr<IUIAutomationCondition> cond;
                VARIANT vt{};
                vt.vt = VT_I4;
                vt.lVal = UIA_TextControlTypeId;
                if (SUCCEEDED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, cond.put())) && cond) {
                    winrt::com_ptr<IUIAutomationElementArray> arr;
                    if (SUCCEEDED(root->FindAll(TreeScope_Subtree, cond.get(), arr.put())) && arr) {
                        int len = 0;
                        arr->get_Length(&len);
                        const int cap = std::min(len, 24);
                        for (int i = 0; i < cap; ++i) {
                            winrt::com_ptr<IUIAutomationElement> el;
                            if (FAILED(arr->GetElement(i, el.put())) || !el) continue;
                            BOOL hidden = TRUE;
                            if (FAILED(el->get_CurrentIsOffscreen(&hidden)) || hidden) continue;
                            BSTR name = nullptr;
                            if (SUCCEEDED(el->get_CurrentName(&name)) && name) {
                                const UINT count = std::min<UINT>(SysStringLen(name), 2048);
                                lines.emplace_back(name, count);
                                SysFreeString(name);
                            }
                        }
                    }
                }
            }
        }
    }
    if (needUninit) CoUninitialize();

    return Parse(lines, outTitle, outBody);
}
}  // namespace message_preview
