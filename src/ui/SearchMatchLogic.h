#pragma once

#include <Windows.h>
#include <filesystem>
#include <string>

#include "shell/AppResolver.h"

namespace search_match {

inline wchar_t CharPinyinInitial(wchar_t wc) {
    if (wc >= L'a' && wc <= L'z') return wc;
    if (wc >= L'A' && wc <= L'Z') return static_cast<wchar_t>(wc - L'A' + L'a');
    if (wc >= L'0' && wc <= L'9') return wc;
    if (wc < 0x4E00 || wc > 0x9FA5) return 0;

    // UX-16：常见应用名多音字与 GB2312 二级字（如 哔哩哔哩/咪咕/炫舞/魅族/云顶之弈/星穹铁道/氪金/遨游）精确首字母表
    switch (wc) {
        case L'微': case L'网': return L'w';
        case L'易': case L'云': case L'音': case L'乐': case L'弈': case L'曜': case L'柚': case L'樱': return L'y';
        case L'浏': case L'览': case L'哩': case L'噜': case L'岚': case L'翎': case L'鹭': case L'麟': return L'l';
        case L'哔': return L'b';
        case L'咪': case L'魅': case L'喵': case L'茗': case L'檬': case L'莓': case L'蒙': return L'm';
        case L'炫': return L'x';
        case L'穹': case L'麒': return L'q';
        case L'吒': return L'z';
        case L'氪': case L'咔': case L'鲲': return L'k';
        case L'噗': case L'鹏': return L'p';
        case L'哒': case L'咚': case L'嘀': return L'd';
        case L'喔': return L'w';
        case L'嗨': case L'鸿': return L'h';
        case L'遨': return L'a';
        case L'橘': case L'鲸': return L'j';
        case L'柠': return L'n';
        default: break;
    }

    char gbk[4]{};
    BOOL defUsed = FALSE;
    const int len = WideCharToMultiByte(936, 0, &wc, 1, gbk, sizeof(gbk), nullptr, &defUsed);
    if (len != 2 || defUsed) return 0;

    const unsigned char hi = static_cast<unsigned char>(gbk[0]);
    const unsigned char lo = static_cast<unsigned char>(gbk[1]);
    const int code = static_cast<int>(hi) * 256 + static_cast<int>(lo);

    struct Range {
        int lo;
        int hi;
        wchar_t ch;
    };
    static const Range kTable[] = {
        {0xB0A1, 0xB0C4, L'a'}, {0xB0C5, 0xB2C0, L'b'}, {0xB2C1, 0xB4ED, L'c'}, {0xB4EE, 0xB6E9, L'd'},
        {0xB6EA, 0xB7A1, L'e'}, {0xB7A2, 0xB8C0, L'f'}, {0xB8C1, 0xB9FD, L'g'}, {0xB9FE, 0xBBF6, L'h'},
        {0xBBF7, 0xBFA5, L'j'}, {0xBFA6, 0xC0AB, L'k'}, {0xC0AC, 0xC2E7, L'l'}, {0xC2E8, 0xC4C2, L'm'},
        {0xC4C3, 0xC5B5, L'n'}, {0xC5B6, 0xC5BD, L'o'}, {0xC5BE, 0xC6D9, L'p'}, {0xC6DA, 0xC8BA, L'q'},
        {0xC8BB, 0xC8F5, L'r'}, {0xC8F6, 0xCBF9, L's'}, {0xCBFA, 0xCDD9, L't'}, {0xCDDA, 0xCEF3, L'w'},
        {0xCEF4, 0xD1B8, L'x'}, {0xD1B9, 0xD4D0, L'y'}, {0xD4D1, 0xD7F9, L'z'},
    };
    for (const auto& r : kTable) {
        if (code >= r.lo && code <= r.hi) return r.ch;
    }
    return 0;
}

inline const wchar_t* LookupCommonCharFullPinyin(wchar_t wc) {
    switch (wc) {
        case L'微': return L"wei";   case L'信': return L"xin";   case L'网': return L"wang";  case L'易': return L"yi";
        case L'云': return L"yun";   case L'音': return L"yin";   case L'乐': return L"yue";   case L'哔': return L"bi";
        case L'哩': return L"li";    case L'腾': return L"teng";  case L'讯': return L"xun";   case L'会': return L"hui";
        case L'议': return L"yi";    case L'文': return L"wen";   case L'档': return L"dang";  case L'钉': return L"ding";
        case L'飞': return L"fei";   case L'书': return L"shu";   case L'夸': return L"kua";   case L'克': return L"ke";
        case L'百': return L"bai";   case L'度': return L"du";    case L'盘': return L"pan";   case L'迅': return L"xun";
        case L'雷': return L"lei";   case L'剪': return L"jian";  case L'映': return L"ying";  case L'抖': return L"dou";
        case L'小': return L"xiao";  case L'红': return L"hong";  case L'知': return L"zhi";   case L'乎': return L"hu";
        case L'淘': return L"tao";   case L'宝': return L"bao";   case L'京': return L"jing";  case L'东': return L"dong";
        case L'爱': return L"ai";    case L'奇': return L"qi";    case L'艺': return L"yi";    case L'优': return L"you";
        case L'酷': return L"ku";    case L'狗': return L"gou";   case L'汽': return L"qi";    case L'水': return L"shui";
        case L'火': return L"huo";   case L'绒': return L"rong";  case L'搜': return L"sou";   case L'高': return L"gao";
        case L'德': return L"de";    case L'地': return L"di";    case L'图': return L"tu";    case L'笔': return L"bi";
        case L'记': return L"ji";    case L'日': return L"ri";    case L'历': return L"li";    case L'计': return L"ji";
        case L'算': return L"suan";  case L'器': return L"qi";    case L'设': return L"she";   case L'置': return L"zhi";
        case L'终': return L"zhong"; case L'端': return L"duan";  case L'控': return L"kong";  case L'制': return L"zhi";
        case L'台': return L"tai";   case L'管': return L"guan";  case L'理': return L"li";    case L'任': return L"ren";
        case L'务': return L"wu";    case L'资': return L"zi";    case L'源': return L"yuan";  case L'浏': return L"liu";
        case L'览': return L"lan";   case L'压': return L"ya";    case L'缩': return L"suo";   case L'截': return L"jie";
        case L'屏': return L"ping";  case L'录': return L"lu";    case L'播': return L"bo";    case L'放': return L"fang";
        case L'原': return L"yuan";  case L'神': return L"shen";  case L'英': return L"ying";  case L'雄': return L"xiong";
        case L'联': return L"lian";  case L'盟': return L"meng";  case L'无': return L"wu";    case L'畏': return L"wei";
        case L'契': return L"qi";    case L'约': return L"yue";   case L'崩': return L"beng";  case L'坏': return L"huai";
        case L'星': return L"xing";  case L'穹': return L"qiong"; case L'铁': return L"tie";   case L'道': return L"dao";
        case L'鸣': return L"ming";  case L'潮': return L"chao";  case L'永': return L"yong";  case L'劫': return L"jie";
        case L'间': return L"jian";  case L'黑': return L"hei";   case L'悟': return L"wu";    case L'空': return L"kong";
        case L'金': return L"jin";   case L'山': return L"shan";  case L'石': return L"shi";   case L'墨': return L"mo";
        case L'坚': return L"jian";  case L'果': return L"guo";   case L'滴': return L"di";    case L'答': return L"da";
        case L'清': return L"qing";  case L'单': return L"dan";   case L'番': return L"fan";   case L'茄': return L"qie";
        case L'向': return L"xiang"; case L'葵': return L"kui";   case L'美': return L"mei";   case L'醒': return L"xing";
        case L'花': return L"hua";   case L'瓣': return L"ban";   case L'千': return L"qian";  case L'牛': return L"niu";
        case L'企': return L"qi";    case L'业': return L"ye";    case L'语': return L"yu";    case L'雀': return L"que";
        case L'有': return L"you";   case L'印': return L"yin";   case L'象': return L"xiang"; case L'邮': return L"you";
        case L'箱': return L"xiang"; case L'天': return L"tian";  case L'翼': return L"yi";    case L'阿': return L"a";
        case L'里': return L"li";    case L'支': return L"zhi";   case L'付': return L"fu";    case L'拼': return L"pin";
        case L'多': return L"duo";   case L'豆': return L"dou";   case L'包': return L"bao";   case L'元': return L"yuan";
        case L'通': return L"tong";  case L'义': return L"yi";    case L'问': return L"wen";   case L'智': return L"zhi";
        case L'谱': return L"pu";    case L'言': return L"yan";   case L'虎': return L"hu";    case L'牙': return L"ya";
        case L'斗': return L"dou";   case L'鱼': return L"yu";    case L'喜': return L"xi";    case L'马': return L"ma";
        case L'拉': return L"la";    case L'雅': return L"ya";    case L'画': return L"hua";   case L'板': return L"ban";
        case L'编': return L"bian";  case L'辑': return L"ji";    case L'翻': return L"fan";   case L'译': return L"yi";
        case L'词': return L"ci";    case L'典': return L"dian";  case L'下': return L"xia";   case L'载': return L"zai";
        case L'工': return L"gong";  case L'具': return L"ju";    case L'助': return L"zhu";   case L'手': return L"shou";
        case L'卫': return L"wei";   case L'士': return L"shi";   case L'安': return L"an";    case L'全': return L"quan";
        case L'中': return L"zhong"; case L'心': return L"xin";   case L'游': return L"you";   case L'戏': return L"xi";
        case L'盒': return L"he";    case L'子': return L"zi";    case L'加': return L"jia";   case L'速': return L"su";
        case L'桌': return L"zhuo";  case L'面': return L"mian";  case L'电': return L"dian";  case L'脑': return L"nao";
        case L'时': return L"shi";   case L'钟': return L"zhong"; case L'便': return L"bian";  case L'签': return L"qian";
        case L'灵': return L"ling";  case L'动': return L"dong";  case L'岛': return L"dao";   case L'启': return L"qi";
        default: return nullptr;
    }
}

inline std::wstring ExtractPinyinInitials(const std::wstring& text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t c : text) {
        const wchar_t ini = CharPinyinInitial(c);
        if (ini != 0) out.push_back(ini);
    }
    return out;
}

inline std::wstring ExtractPinyinFull(const std::wstring& text) {
    std::wstring out;
    out.reserve(text.size() * 4);
    for (wchar_t c : text) {
        if (c >= L'a' && c <= L'z') {
            out.push_back(c);
        } else if (c >= L'A' && c <= L'Z') {
            out.push_back(static_cast<wchar_t>(c - L'A' + L'a'));
        } else if (c >= L'0' && c <= L'9') {
            out.push_back(c);
        } else if (const wchar_t* full = LookupCommonCharFullPinyin(c)) {
            out.append(full);
        } else if (const wchar_t ini = CharPinyinInitial(c); ini != 0) {
            out.push_back(ini);
        }
    }
    return out;
}

inline int ScoreAppMatchPrecomputed(const std::wstring& nameLower, const std::wstring& pyInit,
                                    const std::wstring& pyFull, const std::wstring& stemLower,
                                    const std::wstring& queryLower) {
    if (queryLower.empty() || nameLower.empty()) return 0;

    if (nameLower == queryLower || (!stemLower.empty() && stemLower == queryLower)) return 1000;
    if (nameLower.rfind(queryLower, 0) == 0 ||
        (!stemLower.empty() && stemLower.rfind(queryLower, 0) == 0)) {
        return 820;
    }
    if ((!pyInit.empty() && (pyInit == queryLower || pyInit.rfind(queryLower, 0) == 0)) ||
        (!pyFull.empty() && (pyFull == queryLower || pyFull.rfind(queryLower, 0) == 0))) {
        return 740;
    }
    if (nameLower.find(queryLower) != std::wstring::npos) return 540;
    if ((!pyInit.empty() && pyInit.find(queryLower) != std::wstring::npos) ||
        (!pyFull.empty() && pyFull.find(queryLower) != std::wstring::npos)) {
        return 460;
    }
    if (!stemLower.empty() && stemLower.find(queryLower) != std::wstring::npos) return 320;
    return 0;
}

inline int ScoreAppMatch(const std::wstring& appName, const std::wstring& target,
                         const std::wstring& queryLower) {
    if (queryLower.empty() || appName.empty()) return 0;
    const std::wstring nl = AppResolver::NormalizeLower(appName);
    const std::wstring pyInit = ExtractPinyinInitials(appName);
    const std::wstring pyFull = ExtractPinyinFull(appName);

    std::wstring stemLower;
    if (!target.empty()) {
        const std::wstring tl = AppResolver::NormalizeLower(target);
        if (tl.rfind(L"shell:appsfolder\\", 0) != 0) {
            std::error_code ec;
            stemLower = AppResolver::NormalizeLower(std::filesystem::path(target).stem().wstring());
        }
    }

    return ScoreAppMatchPrecomputed(nl, pyInit, pyFull, stemLower, queryLower);
}

}  // namespace search_match
