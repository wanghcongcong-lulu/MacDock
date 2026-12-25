#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#ifdef _WIN32
#include <d2d1_1.h>
#include <dwrite.h>
#include <winrt/base.h>
#endif

// 全库统一自绘文本输入框光标、选区与编辑逻辑（UTF-16 代理对安全，支持单行/多行、方向键、Home/End、Delete、Ctrl+A/C/X/V、鼠标点击/拖拽定位与 IME 组合态）
namespace text_edit {

struct TextEditState {
    size_t caret = 0;       // 当前光标 UTF-16 索引
    size_t anchor = 0;      // 选区锚点 UTF-16 索引（anchor == caret 表示无选区）
    float scrollX = 0.0f;   // 单行水平滚动像素偏移
    float scrollY = 0.0f;   // 多行垂直滚动像素偏移
    std::wstring imeComp;   // 中文 IME 预编辑拼音串

    wchar_t pendingHigh = 0;

    void ResetToEnd(size_t textLen) {
        pendingHigh = 0;
        caret = textLen;
        anchor = textLen;
        imeComp.clear();
    }

    void Clamp(size_t textLen) {
        if (caret > textLen) caret = textLen;
        if (anchor > textLen) anchor = textLen;
    }

    bool HasSelection() const { return caret != anchor; }
    size_t SelStart() const { return std::min(caret, anchor); }
    size_t SelEnd() const { return std::max(caret, anchor); }
};

inline bool IsHighSurrogate(wchar_t c) { return c >= 0xD800 && c <= 0xDBFF; }
inline bool IsLowSurrogate(wchar_t c) { return c >= 0xDC00 && c <= 0xDFFF; }

inline size_t StepBackwardIndex(const std::wstring& s, size_t idx) {
    if (idx == 0 || s.empty()) return 0;
    size_t p = std::min(idx, s.size()) - 1;
    if (p > 0 && IsLowSurrogate(s[p]) && IsHighSurrogate(s[p - 1])) {
        --p;
    }
    return p;
}

inline size_t StepForwardIndex(const std::wstring& s, size_t idx) {
    if (idx >= s.size()) return s.size();
    size_t p = idx + 1;
    if (p < s.size() && IsHighSurrogate(s[idx]) && IsLowSurrogate(s[p])) {
        ++p;
    }
    return p;
}

inline void MoveLeft(const std::wstring& s, TextEditState& st, bool extendSel) {
    st.pendingHigh = 0;
    st.Clamp(s.size());
    if (!extendSel && st.HasSelection()) {
        st.caret = st.SelStart();
        st.anchor = st.caret;
        return;
    }
    st.caret = StepBackwardIndex(s, st.caret);
    if (!extendSel) st.anchor = st.caret;
}

inline void MoveRight(const std::wstring& s, TextEditState& st, bool extendSel) {
    st.pendingHigh = 0;
    st.Clamp(s.size());
    if (!extendSel && st.HasSelection()) {
        st.caret = st.SelEnd();
        st.anchor = st.caret;
        return;
    }
    st.caret = StepForwardIndex(s, st.caret);
    if (!extendSel) st.anchor = st.caret;
}

inline void MoveHome(const std::wstring& s, TextEditState& st, bool extendSel, bool multiline = false) {
    st.pendingHigh = 0;
    st.Clamp(s.size());
    size_t pos = 0;
    if (multiline && st.caret > 0) {
        size_t nl = s.rfind(L'\n', st.caret - 1);
        pos = (nl == std::wstring::npos) ? 0 : (nl + 1);
    }
    st.caret = pos;
    if (!extendSel) st.anchor = st.caret;
}

inline void MoveEnd(const std::wstring& s, TextEditState& st, bool extendSel, bool multiline = false) {
    st.pendingHigh = 0;
    st.Clamp(s.size());
    size_t pos = s.size();
    if (multiline) {
        size_t nl = s.find(L'\n', st.caret);
        pos = (nl == std::wstring::npos) ? s.size() : nl;
    }
    st.caret = pos;
    if (!extendSel) st.anchor = st.caret;
}

inline void SelectAll(const std::wstring& s, TextEditState& st) {
    st.anchor = 0;
    st.caret = s.size();
}

inline std::wstring GetSelectedText(const std::wstring& s, const TextEditState& st) {
    const size_t a = std::min(st.SelStart(), s.size());
    const size_t b = std::min(st.SelEnd(), s.size());
    return (b > a) ? s.substr(a, b - a) : std::wstring{};
}

inline bool DeleteSelection(std::wstring& s, TextEditState& st) {
    st.pendingHigh = 0;
    st.Clamp(s.size());
    if (!st.HasSelection()) return false;
    const size_t a = st.SelStart();
    const size_t b = st.SelEnd();
    s.erase(a, b - a);
    st.caret = a;
    st.anchor = a;
    return true;
}

inline bool InsertText(std::wstring& s, TextEditState& st, const std::wstring& insert, size_t maxLen) {
    st.pendingHigh = 0;
    st.Clamp(s.size());
    const size_t start = st.SelStart();
    const size_t selected = st.SelEnd() - start;
    const size_t kept = s.size() - selected;
    if (insert.empty() || kept >= maxLen) return false;
    const size_t avail = maxLen - kept;
    size_t count = std::min(insert.size(), avail);
    if (IsHighSurrogate(insert[count - 1])) --count;
    if (!count) return false;
    s.replace(start, selected, insert, 0, count);
    st.caret = start + count;
    st.anchor = st.caret;
    return true;
}

// 合并 WM_CHAR 的两个代理单元后再替换选区、更新索引或保存便签。
inline bool InsertChar(std::wstring& text, TextEditState& st, wchar_t ch, size_t maxLen) {
    const wchar_t high = st.pendingHigh;
    st.pendingHigh = 0;
    if (IsHighSurrogate(ch)) { st.pendingHigh = ch; return false; }
    if (IsLowSurrogate(ch)) return high && InsertText(text, st, std::wstring{high, ch}, maxLen);
    return InsertText(text, st, std::wstring(1, ch), maxLen);
}

inline bool Backspace(std::wstring& s, TextEditState& st) {
    st.pendingHigh = 0;
    st.Clamp(s.size());
    if (DeleteSelection(s, st)) return true;
    if (st.caret == 0) return false;
    const size_t prev = StepBackwardIndex(s, st.caret);
    s.erase(prev, st.caret - prev);
    st.caret = prev;
    st.anchor = prev;
    return true;
}

inline bool DeleteForward(std::wstring& s, TextEditState& st) {
    st.pendingHigh = 0;
    st.Clamp(s.size());
    if (DeleteSelection(s, st)) return true;
    if (st.caret >= s.size()) return false;
    const size_t next = StepForwardIndex(s, st.caret);
    s.erase(st.caret, next - st.caret);
    st.anchor = st.caret;
    return true;
}

#ifdef _WIN32

// 创建带 IME 预编辑串的展示文本，并计算展示光标下标
inline std::wstring BuildDisplayTextWithIme(const std::wstring& text, const TextEditState& st,
                                            size_t& outDisplayCaret) {
    const size_t c = std::min(st.caret, text.size());
    if (st.imeComp.empty()) {
        outDisplayCaret = c;
        return text;
    }
    std::wstring out = text;
    out.insert(c, st.imeComp);
    outDisplayCaret = c + st.imeComp.size();
    return out;
}

// 依据 DirectWrite TextLayout 将控件内局部像素坐标 (relX, relY) 精确映射为字符串字符索引
inline size_t HitTestCaretIndex(IDWriteFactory* dw, IDWriteTextFormat* fmt, const std::wstring& text,
                                float layoutW, float layoutH, float relX, float relY, bool multiline) {
    if (!dw || !fmt || text.empty()) return 0;
    winrt::com_ptr<IDWriteTextLayout> tl;
    const float maxW = multiline ? std::max(16.0f, layoutW) : 16000.0f;
    const float maxH = multiline ? 16000.0f : std::max(16.0f, layoutH);
    if (FAILED(dw->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), fmt, maxW, maxH, tl.put())) ||
        !tl) {
        return text.size();
    }
    tl->SetWordWrapping(multiline ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    tl->SetParagraphAlignment(multiline ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    BOOL isTrailing = FALSE;
    BOOL isInside = FALSE;
    DWRITE_HIT_TEST_METRICS htm{};
    if (FAILED(tl->HitTestPoint(std::max(0.0f, relX), std::max(0.0f, relY), &isTrailing, &isInside, &htm))) {
        return text.size();
    }
    size_t idx = static_cast<size_t>(htm.textPosition) + (isTrailing ? static_cast<size_t>(htm.length) : 0);
    return std::min(idx, text.size());
}

// 多行模式下基于 DirectWrite 精确上移 / 下移一行
inline void MoveVertical(IDWriteFactory* dw, IDWriteTextFormat* fmt, const std::wstring& text,
                         TextEditState& st, float layoutW, int dir, bool extendSel) {
    st.Clamp(text.size());
    if (!dw || !fmt || text.empty()) return;
    winrt::com_ptr<IDWriteTextLayout> tl;
    if (FAILED(dw->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), fmt, std::max(16.0f, layoutW),
                                    16000.0f, tl.put())) ||
        !tl) {
        return;
    }
    tl->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    tl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    FLOAT cx = 0.0f, cy = 0.0f;
    DWRITE_HIT_TEST_METRICS hm{};
    if (FAILED(tl->HitTestTextPosition(static_cast<UINT32>(st.caret), FALSE, &cx, &cy, &hm))) return;
    const float targetY = std::max(0.0f, cy + (dir < 0 ? -hm.height * 0.6f : hm.height * 1.4f));
    BOOL isTrailing = FALSE, isInside = FALSE;
    DWRITE_HIT_TEST_METRICS dst{};
    if (SUCCEEDED(tl->HitTestPoint(cx, targetY, &isTrailing, &isInside, &dst))) {
        size_t idx = static_cast<size_t>(dst.textPosition) + (isTrailing ? static_cast<size_t>(dst.length) : 0);
        st.caret = std::min(idx, text.size());
        if (!extendSel) st.anchor = st.caret;
    }
}

// 绘制单行或多行可编辑文本框内容（含选区高亮、自动滚动跟随、矢量圆角闪烁光标、IME 预编辑下划线），并返回屏幕内相对光标坐标供 IME 候选窗跟随
struct DrawEditResult {
    float caretRelX = 0.0f;
    float caretRelY = 0.0f;
    float caretH = 16.0f;
    float maxScrollY = 0.0f;
};

inline DrawEditResult DrawEditableText(ID2D1DeviceContext* ctx, IDWriteFactory* dw, IDWriteTextFormat* fmt,
                                       const D2D1_RECT_F& contentRc, const std::wstring& text,
                                       const std::wstring& placeholder, TextEditState& st, bool focused,
                                       bool caretVisible, bool multiline, bool darkTheme, float dpiScale,
                                       ID2D1Brush* textBrush, ID2D1Brush* placeholderBrush,
                                       ID2D1Brush* caretBrushOverride = nullptr, bool followCaret = true) {
    DrawEditResult res{};
    if (!ctx || !dw || !fmt) return res;
    const float availW = std::max(8.0f, contentRc.right - contentRc.left);
    const float availH = std::max(12.0f, contentRc.bottom - contentRc.top);
    const float caretW = std::max(1.6f, 1.8f * dpiScale);

    winrt::com_ptr<ID2D1SolidColorBrush> defCaretB, selB, imeLineB;
    ctx->CreateSolidColorBrush(
        darkTheme ? D2D1::ColorF(0.28f, 0.76f, 1.0f, 0.98f) : D2D1::ColorF(0.0f, 0.45f, 1.0f, 0.98f),
        defCaretB.put());
    ctx->CreateSolidColorBrush(
        darkTheme ? D2D1::ColorF(0.16f, 0.56f, 1.0f, 0.36f) : D2D1::ColorF(0.0f, 0.48f, 1.0f, 0.24f),
        selB.put());
    ctx->CreateSolidColorBrush(
        darkTheme ? D2D1::ColorF(0.42f, 0.80f, 1.0f, 0.92f) : D2D1::ColorF(0.0f, 0.45f, 1.0f, 0.92f),
        imeLineB.put());
    ID2D1Brush* caretB = caretBrushOverride ? caretBrushOverride : defCaretB.get();

    size_t dispCaret = 0;
    const std::wstring disp = focused ? BuildDisplayTextWithIme(text, st, dispCaret) : text;

    ctx->PushAxisAlignedClip(contentRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (disp.empty()) {
        st.scrollX = 0.0f;
        st.scrollY = 0.0f;
        // 空态先画占位提示（聚焦时轻微右移 3*s 给光标留出清晰空间）
        const float phOff = focused ? (3.0f * dpiScale) : 0.0f;
        if (!placeholder.empty() && placeholderBrush) {
            winrt::com_ptr<IDWriteTextLayout> phTl;
            if (SUCCEEDED(dw->CreateTextLayout(placeholder.c_str(), static_cast<UINT32>(placeholder.size()), fmt,
                                               std::max(8.0f, availW - phOff), availH, phTl.put())) &&
                phTl) {
                phTl->SetWordWrapping(multiline ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
                ctx->DrawTextLayout(D2D1::Point2F(contentRc.left + phOff, contentRc.top), phTl.get(),
                                    placeholderBrush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
        // 空态聚焦：依然绘制清晰锐利的矢量竖条光标！
        const float ch = std::min(availH - 4.0f * dpiScale, std::max(14.0f * dpiScale, fmt->GetFontSize() * 1.25f));
        const float cy = multiline ? (contentRc.top + 2.0f * dpiScale)
                                   : (contentRc.top + (availH - ch) * 0.5f);
        res = {0.0f, cy - contentRc.top, ch};
        if (focused && caretVisible && caretB) {
            const float cx = std::round(contentRc.left + 1.0f * dpiScale);
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(cx, cy, cx + caretW, cy + ch), caretW * 0.5f, caretW * 0.5f),
                caretB);
        }
        ctx->PopAxisAlignedClip();
        return res;
    }

    winrt::com_ptr<IDWriteTextLayout> tl;
    const float layoutMaxW = multiline ? availW : 16000.0f;
    const float layoutMaxH = multiline ? 16000.0f : availH;
    if (SUCCEEDED(dw->CreateTextLayout(disp.c_str(), static_cast<UINT32>(disp.size()), fmt, layoutMaxW, layoutMaxH,
                                       tl.put())) &&
        tl) {
        tl->SetWordWrapping(multiline ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        if (!multiline) {
            tl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        } else {
            tl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
        DWRITE_TEXT_METRICS tm{};
        tl->GetMetrics(&tm);

        FLOAT cx = 0.0f, cy = 0.0f;
        DWRITE_HIT_TEST_METRICS chm{};
        tl->HitTestTextPosition(static_cast<UINT32>(dispCaret), FALSE, &cx, &cy, &chm);
        if (chm.height < 4.0f) chm.height = std::max(14.0f * dpiScale, fmt->GetFontSize() * 1.25f);

        // 自动滚动确保光标始终位于可视区内
        if (!multiline) {
            if (cx - st.scrollX > availW - caretW - 2.0f * dpiScale) {
                st.scrollX = cx - (availW - caretW - 2.0f * dpiScale);
            } else if (cx - st.scrollX < 0.0f) {
                st.scrollX = cx;
            }
            const float maxSX = std::max(0.0f, tm.widthIncludingTrailingWhitespace - availW + caretW + 4.0f * dpiScale);
            st.scrollX = std::clamp(st.scrollX, 0.0f, maxSX);
            st.scrollY = 0.0f;
        } else {
            st.scrollX = 0.0f;
            if (followCaret) {
                if (cy + chm.height - st.scrollY > availH - 2.0f * dpiScale) {
                    st.scrollY = cy + chm.height - (availH - 2.0f * dpiScale);
                } else if (cy - st.scrollY < 0.0f) {
                    st.scrollY = cy;
                }
            }
            const float maxSY = std::max(0.0f, tm.height - availH + 4.0f * dpiScale);
            st.scrollY = std::clamp(st.scrollY, 0.0f, maxSY);
            res.maxScrollY = maxSY;
        }

        const float drawX = contentRc.left - st.scrollX;
        const float drawY = contentRc.top - st.scrollY;

        // 选区高亮底衬
        if (focused && st.HasSelection() && st.imeComp.empty() && selB) {
            const UINT32 selStart = static_cast<UINT32>(std::min(st.SelStart(), disp.size()));
            const UINT32 selLen = static_cast<UINT32>(std::min(st.SelEnd(), disp.size()) - selStart);
            UINT32 actualCount = 0;
            tl->HitTestTextRange(selStart, selLen, drawX, drawY, nullptr, 0, &actualCount);
            if (actualCount > 0) {
                std::vector<DWRITE_HIT_TEST_METRICS> ranges(actualCount);
                if (SUCCEEDED(tl->HitTestTextRange(selStart, selLen, drawX, drawY, ranges.data(), actualCount,
                                                   &actualCount))) {
                    for (UINT32 i = 0; i < actualCount; ++i) {
                        const auto& r = ranges[i];
                        ctx->FillRoundedRectangle(
                            D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.left + std::max(2.0f, r.width),
                                                          r.top + r.height),
                                              3.0f * dpiScale, 3.0f * dpiScale),
                            selB.get());
                    }
                }
            }
        }

        // 正文绘制
        if (textBrush) {
            ctx->DrawTextLayout(D2D1::Point2F(drawX, drawY), tl.get(), textBrush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // IME 预编辑下划线
        if (focused && !st.imeComp.empty() && imeLineB) {
            const UINT32 compStart = static_cast<UINT32>(std::min(st.caret, text.size()));
            const UINT32 compLen = static_cast<UINT32>(st.imeComp.size());
            UINT32 cnt = 0;
            tl->HitTestTextRange(compStart, compLen, drawX, drawY, nullptr, 0, &cnt);
            if (cnt > 0) {
                std::vector<DWRITE_HIT_TEST_METRICS> ranges(cnt);
                if (SUCCEEDED(tl->HitTestTextRange(compStart, compLen, drawX, drawY, ranges.data(), cnt, &cnt))) {
                    for (UINT32 i = 0; i < cnt; ++i) {
                        const auto& r = ranges[i];
                        const float uy = r.top + r.height - 1.0f * dpiScale;
                        ctx->DrawLine(D2D1::Point2F(r.left, uy), D2D1::Point2F(r.left + r.width, uy),
                                      imeLineB.get(), std::max(1.2f, 1.3f * dpiScale));
                    }
                }
            }
        }

        // 矢量圆角竖条光标
        res.caretRelX = cx - st.scrollX;
        res.caretRelY = cy - st.scrollY;
        res.caretH = chm.height;
        if (focused && caretVisible && caretB) {
            const float px = std::round(drawX + cx);
            const float py0 = drawY + cy + 1.0f * dpiScale;
            const float py1 = drawY + cy + chm.height - 1.0f * dpiScale;
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(px, py0, px + caretW, std::max(py0 + 6.0f, py1)),
                                  caretW * 0.5f, caretW * 0.5f),
                caretB);
        }
    }

    ctx->PopAxisAlignedClip();
    return res;
}

#endif  // _WIN32

}  // namespace text_edit
