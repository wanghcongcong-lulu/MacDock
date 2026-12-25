#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct IconBitmap {
    int width = 0;
    int height = 0;
    // 预乘 Alpha 的 BGRA 像素数据（每像素 4 字节，行对齐紧凑）。
    std::vector<uint8_t> bgra;

    bool Empty() const { return width <= 0 || height <= 0 || bgra.empty(); }
};

namespace IconExtractor {
// 从 .exe / .lnk / UWP (shell:AppsFolder\...) / ms-settings: 等目标提取高分辨率透明通道图标。
// 返回像素已转换为 Premultiplied BGRA，直接匹配 Direct2D / CompositionDrawingSurface。
IconBitmap Extract(const std::wstring& target, int desiredSizePx = 256);

// 提取系统内置 Stock 图标（如回收站空/满 SIID_RECYCLER / SIID_RECYCLERFULL），优先 256px。
IconBitmap ExtractStock(SHSTOCKICONID siid, int desiredSizePx = 256);

// 将 HICON 转换为预乘 BGRA 位图。
IconBitmap FromHIcon(HICON hIcon, int targetSize = 256);

// 为运行中窗口提取图标（优先通过 exe/AUMID 提取高清图标，失败回退到窗口 HICON）。
// allowStockFallback=false 时，若仅拿到系统默认蓝顶白框图标（SIID_APPLICATION）或全部失败，返回空位图以便上层改用 PNG 快照或矢量徽标。
IconBitmap ExtractForWindow(HWND hwnd, const std::wstring& exePath, const std::wstring& aumid,
                            int desiredSizePx = 256, bool allowStockFallback = true);

// 直接解码自定义图标图片（.png / .ico / .jpg / .bmp）。
IconBitmap ExtractFileImage(const std::wstring& imagePath, int desiredSizePx = 256);

// 将用户选择的自定义图标拷贝到受管持久化目录（%APPDATA%\MacDock\custom_icons\，尊重 MACDOCK_DATA_DIR），
// 彻底防止原文件被删除/移动或位于临时目录导致自定义图标自动还原为默认图标！
std::wstring PersistCustomIconCopy(const std::wstring& srcPath);

// 解析并提取图标资源规范（如 "C:\...\Web Applications\_crx_...\Site.ico,0" 或 "app.dll,-101"），自动挑选 .ico 最高分辨率帧。
IconBitmap ExtractFromIconResource(const std::wstring& iconSpec, int desiredSizePx = 256);

// 检测提取出的位图是否为非 STA 套间或 Shell 失败退化出的纯白空白默认方框（防止将白块写入永久缓存）。
bool IsSuspiciousBlankWhiteIcon(const IconBitmap& bmp);

// 检测提取出的位图是否为 Windows 默认通用窗口图标（SIID_APPLICATION 蓝顶白底窗），避免遮蔽真实托盘快照或生成默认蓝框。
bool IsDefaultStockApplicationIcon(const IconBitmap& bmp);

// 跨机器通用视觉光学尺寸归一化（macOS HIG 统一网格标准）：
// 自动扫描透明通道核心实体包围盒与形状填充率（方圆角 85% / 圆形 88.5% / 异形剪影 91%），
// 采用双通道 Mitchell-Netravali 立方重采样等比居中，彻底消除不同软件 .ico/UWP 留白不一导致的图标忽大忽小。
void NormalizeOpticalSize(IconBitmap& bmp, int targetPx = 0);
}  // namespace IconExtractor
