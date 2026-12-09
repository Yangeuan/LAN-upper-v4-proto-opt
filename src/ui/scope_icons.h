#ifndef SCOPE_ICONS_H
#define SCOPE_ICONS_H

#include <QColor>
#include <QIcon>

namespace ScopeIcons {

enum class Glyph {
    Pin,
    Pinned,
    FloatWindow,
    DockBack,
    Close,
    Run,
    Stop,
    Pause,
    SingleShot,
    AutoSet,
    Camera,
    Export,
    Folder,
    Server,
    Refresh,
    Search,
    Layout,
    Fullscreen,
    ChevronUp,
    ChevronDown,
    First,
    Prev,
    Next,
    Last,
    More,
    Warning,
    Download,
    Trash,
    Settings
};

/**
 * @brief 生成带高分屏支持的正方形通道颜色标记图标。
 */
QIcon colorSwatch(const QColor &color, int size = 12);

/**
 * @brief 生成带高分屏支持的硬朗矢量线性图标（支持 1x / 2x 缩放）。
 */
QIcon glyph(Glyph g, const QColor &color = QColor(0x9B, 0xB2, 0xC8), int size = 14);

} // namespace ScopeIcons

#endif // SCOPE_ICONS_H
