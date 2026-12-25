#pragma once

#include <algorithm>
#include <cmath>
#include <charconv>
#include <cstdint>
#include <cwctype>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>

namespace math_eval {

struct CalcResult {
    bool valid = false;
    double value = 0.0;
    std::wstring expressionPretty;  // 美化后的算式，如 "1231 + 123"
    std::wstring displayValue;      // 带千分位的易读展示值，如 "1,354" 或 "3.141593"
    std::wstring copyValue;         // 无千分位纯数字，可直接粘贴使用，如 "1354"
};

inline std::wstring FormatCopyValue(double value) {
    if (value == 0.0) return L"0";
    // 常规数保留 15 位有效数字以滤掉 0.1 + 0.2 的尾差。较大值使用可往返的最短表示，
    // 避免按相对误差取整吞掉小数，也避免将有效的微小非零值显示为零。
    char buffer[64]{};
    const double magnitude = std::fabs(value);
    const auto result = magnitude >= 1e12
        ? std::to_chars(buffer, buffer + sizeof(buffer), value,
                        magnitude < 1e16 ? std::chars_format::fixed : std::chars_format::general)
        : std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::general, 15);
    if (result.ec != std::errc{}) return {};
    return std::wstring(buffer, result.ptr);
}

namespace detail {

inline wchar_t NormalizeMathChar(wchar_t ch) {
    if (ch >= L'０' && ch <= L'９') return static_cast<wchar_t>(L'0' + (ch - L'０'));
    if (ch == L'＋') return L'+';
    if (ch == L'－' || ch == L'−' || ch == L'—') return L'-';
    if (ch == L'×' || ch == L'＊' || ch == L'·') return L'*';
    if (ch == L'÷' || ch == L'／') return L'/';
    if (ch == L'（' || ch == L'［' || ch == L'[') return L'(';
    if (ch == L'）' || ch == L'］' || ch == L']') return L')';
    if (ch == L'．' || ch == L'。') return L'.';
    if (ch == L'％') return L'%';
    if (ch == L'＝') return L'=';
    if (ch == L'，') return L',';
    return ch;
}

class Parser {
public:
    explicit Parser(const std::wstring& s) : m_s(s) {}

    bool Parse(double& outVal, bool& outHasOp) {
        m_pos = 0;
        m_ok = true;
        m_hasOp = false;
        m_depth = 0;
        outVal = ParseAddSub();
        SkipSpaces();
        if (m_pos < m_s.size() && m_s[m_pos] == L'=') {
            ++m_pos;
            SkipSpaces();
        }
        if (!m_ok || m_pos != m_s.size() || !std::isfinite(outVal)) {
            return false;
        }
        outHasOp = m_hasOp;
        return true;
    }

private:
    void SkipSpaces() {
        while (m_pos < m_s.size() && iswspace(m_s[m_pos])) ++m_pos;
    }

    double ParseAddSub() {
        double lhs = ParseMulDiv();
        while (m_ok) {
            SkipSpaces();
            if (m_pos >= m_s.size()) break;
            const wchar_t op = m_s[m_pos];
            if (op != L'+' && op != L'-') break;
            ++m_pos;
            m_hasOp = true;
            // 支持常见百分比加减语义：100 + 10% = 110, 200 - 15% = 170
            bool rhsIsPercent = false;
            const double rhs = ParseMulDiv(&rhsIsPercent);
            if (!m_ok) return 0.0;
            const double delta = rhsIsPercent ? (lhs * rhs) : rhs;
            lhs = (op == L'+') ? (lhs + delta) : (lhs - delta);
        }
        return lhs;
    }

    double ParseMulDiv(bool* outWasPurePercent = nullptr) {
        if (outWasPurePercent) *outWasPurePercent = false;
        bool firstPct = false;
        double lhs = ParsePower(&firstPct);
        bool hadMulDiv = false;
        while (m_ok) {
            SkipSpaces();
            if (m_pos >= m_s.size()) break;
            const wchar_t ch = m_s[m_pos];
            if (ch == L'*' || ch == L'/' || ch == L'%') {
                // 跳过 "**"（由幂运算处理）
                if (ch == L'*' && m_pos + 1 < m_s.size() && m_s[m_pos + 1] == L'*') {
                    break;
                }
                ++m_pos;
                m_hasOp = true;
                hadMulDiv = true;
                const double rhs = ParsePower(nullptr);
                if (!m_ok) return 0.0;
                if (ch == L'*') {
                    lhs *= rhs;
                } else {
                    if (rhs == 0.0) {
                        m_ok = false;
                        return 0.0;
                    }
                    lhs = (ch == L'%') ? std::fmod(lhs, rhs) : lhs / rhs;
                }
            } else if (ch == L'(') {
                // 隐式乘法，如 2(3+4) 或 (1+2)(3+4)
                m_hasOp = true;
                hadMulDiv = true;
                const double rhs = ParsePower(nullptr);
                if (!m_ok) return 0.0;
                lhs *= rhs;
            } else {
                break;
            }
        }
        if (outWasPurePercent && !hadMulDiv && firstPct) {
            *outWasPurePercent = true;
        }
        return lhs;
    }

    double ParsePower(bool* outWasPurePercent) {
        if (outWasPurePercent) *outWasPurePercent = false;
        bool unaryPct = false;
        double base = ParseUnary(&unaryPct);
        SkipSpaces();
        if (m_ok && m_pos < m_s.size()) {
            bool isPow = false;
            if (m_s[m_pos] == L'^') {
                ++m_pos;
                isPow = true;
            } else if (m_s[m_pos] == L'*' && m_pos + 1 < m_s.size() && m_s[m_pos + 1] == L'*') {
                m_pos += 2;
                isPow = true;
            }
            if (isPow) {
                m_hasOp = true;
                const double expVal = ParsePower(nullptr);
                if (!m_ok) return 0.0;
                if (std::fabs(expVal) > 1024.0) {
                    m_ok = false;
                    return 0.0;
                }
                if (!std::isfinite(base) || !std::isfinite(expVal)) {
                    m_ok = false;
                    return 0.0;
                }
                base = std::pow(base, expVal);
                if (!std::isfinite(base)) m_ok = false;
                return base;
            }
        }
        if (outWasPurePercent) *outWasPurePercent = unaryPct;
        return base;
    }

    double ParseUnary(bool* outWasPurePercent) {
        if (outWasPurePercent) *outWasPurePercent = false;
        SkipSpaces();
        if (m_pos < m_s.size() && (m_s[m_pos] == L'+' || m_s[m_pos] == L'-')) {
            const wchar_t sign = m_s[m_pos++];
            bool innerPct = false;
            const double val = ParseUnary(&innerPct);
            if (outWasPurePercent) *outWasPurePercent = innerPct;
            return (sign == L'-') ? -val : val;
        }
        return ParsePostfix(outWasPurePercent);
    }

    double ParsePostfix(bool* outWasPurePercent) {
        if (outWasPurePercent) *outWasPurePercent = false;
        double val = ParsePrimary();
        bool sawPct = false;
        while (m_ok) {
            SkipSpaces();
            if (m_pos < m_s.size() && m_s[m_pos] == L'%') {
                // 数字、小数点或左括号作为右操作数时，留给乘除层执行取余。
                // 末尾及加减号前仍是百分比，如 100+10%、100%+3。
                size_t next = m_pos + 1;
                while (next < m_s.size() && iswspace(m_s[next])) ++next;
                if (next < m_s.size() && ((m_s[next] >= L'0' && m_s[next] <= L'9') ||
                                          m_s[next] == L'.' || m_s[next] == L'(')) break;
                ++m_pos;
                m_hasOp = true;
                val *= 0.01;
                sawPct = true;
            } else {
                break;
            }
        }
        if (outWasPurePercent) *outWasPurePercent = sawPct;
        return val;
    }

    double ParsePrimary() {
        SkipSpaces();
        if (m_pos >= m_s.size()) {
            m_ok = false;
            return 0.0;
        }
        if (m_s[m_pos] == L'(') {
            if (++m_depth > 48) {
                m_ok = false;
                return 0.0;
            }
            ++m_pos;
            m_hasOp = true;
            const double val = ParseAddSub();
            SkipSpaces();
            if (!m_ok || m_pos >= m_s.size() || m_s[m_pos] != L')') {
                m_ok = false;
                return 0.0;
            }
            ++m_pos;
            --m_depth;
            return val;
        }

        // 数字解析（允许小数点与数字内千分位逗号如 1,000）
        const size_t start = m_pos;
        std::string numUtf8;
        bool hasDigit = false;
        bool hasDot = false;
        bool grouped = false;
        size_t groupLength = 0;
        while (m_pos < m_s.size()) {
            const wchar_t ch = m_s[m_pos];
            if (ch >= L'0' && ch <= L'9') {
                numUtf8.push_back(static_cast<char>(ch));
                hasDigit = true;
                if (!hasDot) ++groupLength;
                ++m_pos;
            } else if (ch == L'.' && !hasDot) {
                numUtf8.push_back('.');
                hasDot = true;
                ++m_pos;
            } else if (ch == L',' && hasDigit && !hasDot) {
                if (!groupLength || groupLength > 3 || (grouped && groupLength != 3)) {
                    m_ok = false;
                    return 0.0;
                }
                grouped = true;
                groupLength = 0;
                ++m_pos;
            } else {
                break;
            }
        }
        if (!hasDigit || m_pos == start || (grouped && groupLength != 3)) {
            m_ok = false;
            return 0.0;
        }
        double value = 0.0;
        const auto end = numUtf8.data() + numUtf8.size();
        const auto parsed = std::from_chars(numUtf8.data(), end, value, std::chars_format::fixed);
        if (parsed.ec != std::errc{} || parsed.ptr != end) m_ok = false;
        return value;
    }

    const std::wstring& m_s;
    size_t m_pos = 0;
    bool m_ok = true;
    bool m_hasOp = false;
    int m_depth = 0;
};

inline void FormatNumber(double val, std::wstring& outCopy, std::wstring& outDisplay) {
    outCopy = FormatCopyValue(val);

    // 为展示值添加千分位逗号（科学计数法除外）
    if (outCopy.find(L'e') != std::wstring::npos || outCopy.find(L'E') != std::wstring::npos) {
        outDisplay = outCopy;
        return;
    }
    const bool neg = (!outCopy.empty() && outCopy.front() == L'-');
    const size_t start = neg ? 1 : 0;
    const size_t dot = outCopy.find(L'.', start);
    const std::wstring intPart = (dot == std::wstring::npos) ? outCopy.substr(start) : outCopy.substr(start, dot - start);
    const std::wstring fracPart = (dot == std::wstring::npos) ? L"" : outCopy.substr(dot);

    std::wstring grouped;
    grouped.reserve(outCopy.size() + intPart.size() / 3);
    if (neg) grouped.push_back(L'-');
    for (size_t i = 0; i < intPart.size(); ++i) {
        if (i > 0 && (intPart.size() - i) % 3 == 0) grouped.push_back(L',');
        grouped.push_back(intPart[i]);
    }
    grouped += fracPart;
    outDisplay = std::move(grouped);
}

inline std::wstring BuildPrettyExpression(const std::wstring& norm) {
    std::wstring out;
    out.reserve(norm.size() + 8);
    for (size_t i = 0; i < norm.size(); ++i) {
        const wchar_t ch = norm[i];
        if (iswspace(ch) || ch == L'=') continue;
        if (ch == L'*' && i + 1 < norm.size() && norm[i + 1] == L'*') {
            out += L"^";
            ++i;
            continue;
        }
        if (ch == L'+' || ch == L'-' || ch == L'*' || ch == L'/') {
            const bool isUnary = out.empty() || out.back() == L'(' || out.back() == L' ' || out.back() == L'^';
            const wchar_t sym = (ch == L'*') ? L'×' : (ch == L'/' ? L'÷' : ch);
            if (isUnary && (ch == L'+' || ch == L'-')) {
                out.push_back(sym);
            } else {
                out.push_back(L' ');
                out.push_back(sym);
                out.push_back(L' ');
            }
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

}  // namespace detail

inline CalcResult EvaluateExpression(std::wstring_view raw) {
    CalcResult res;
    if (raw.empty() || raw.size() > 160) return res;

    std::wstring norm;
    norm.reserve(raw.size());
    bool hasDigit = false;
    for (wchar_t rawCh : raw) {
        const wchar_t ch = detail::NormalizeMathChar(rawCh);
        if (ch >= L'0' && ch <= L'9') hasDigit = true;
        norm.push_back(ch);
    }
    if (!hasDigit) return res;

    detail::Parser parser(norm);
    double val = 0.0;
    bool hasOp = false;
    if (!parser.Parse(val, hasOp) || !hasOp) {
        return res;
    }

    res.valid = true;
    res.value = val;
    res.expressionPretty = detail::BuildPrettyExpression(norm);
    detail::FormatNumber(val, res.copyValue, res.displayValue);
    return res;
}

}  // namespace math_eval
