#include "scope_icons.h"

#include <QHash>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPixmap>
#include <QPolygonF>

namespace ScopeIcons {

QIcon colorSwatch(const QColor &color, int size)
{
    static QHash<quint64, QIcon> s_cache;
    const quint64 key = (quint64(color.rgba()) << 16) | quint64(size & 0xFFFF);
    const auto it = s_cache.constFind(key);
    if (it != s_cache.cend()) return it.value();

    QIcon ic;
    for (int scale : {1, 2}) {
        QPixmap pm(size * scale, size * scale);
        pm.fill(Qt::transparent);
        pm.setDevicePixelRatio(scale);
        QPainter p(&pm);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(QPen(color.lighter(130), 1.0));
        p.setBrush(color);
        p.drawRoundedRect(QRectF(1.0, 1.0, size - 2.0, size - 2.0), 2.5, 2.5);
        ic.addPixmap(pm);
    }
    if (s_cache.size() > 256) s_cache.clear();
    s_cache.insert(key, ic);
    return ic;
}

static void drawGlyph(QPainter &p, Glyph g, const QColor &col, qreal s)
{
    p.setRenderHint(QPainter::Antialiasing, true);
    QPen pen(col, qMax(1.25, s / 10.5), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);

    auto pt = [s](qreal x, qreal y) { return QPointF(x * s / 16.0, y * s / 16.0); };
    auto rc = [s](qreal x, qreal y, qreal w, qreal h) {
        return QRectF(x * s / 16.0, y * s / 16.0, w * s / 16.0, h * s / 16.0);
    };

    switch (g) {
    case Glyph::Pin:
    case Glyph::Pinned: {
        QPainterPath path;
        path.moveTo(pt(5.2, 2.5));
        path.lineTo(pt(10.8, 2.5));
        path.lineTo(pt(9.8, 7.2));
        path.lineTo(pt(12.2, 9.4));
        path.lineTo(pt(3.8, 9.4));
        path.lineTo(pt(6.2, 7.2));
        path.closeSubpath();
        if (g == Glyph::Pinned) {
            p.setBrush(col);
        }
        p.drawPath(path);
        p.setBrush(Qt::NoBrush);
        p.drawLine(pt(8.0, 9.6), pt(8.0, 14.0));
        break;
    }
    case Glyph::FloatWindow: {
        p.drawRoundedRect(rc(2.5, 5.2, 8.2, 8.2), 1.2, 1.2);
        QPainterPath back;
        back.moveTo(pt(5.5, 5.2));
        back.lineTo(pt(5.5, 2.8));
        back.lineTo(pt(13.5, 2.8));
        back.lineTo(pt(13.5, 10.6));
        back.lineTo(pt(10.8, 10.6));
        p.drawPath(back);
        break;
    }
    case Glyph::DockBack: {
        p.drawRoundedRect(rc(2.5, 2.8, 11.0, 10.4), 1.4, 1.4);
        p.setBrush(col);
        p.setPen(Qt::NoPen);
        p.drawRect(rc(3.2, 3.5, 3.6, 9.0));
        break;
    }
    case Glyph::Close: {
        p.drawLine(pt(4.0, 4.0), pt(12.0, 12.0));
        p.drawLine(pt(12.0, 4.0), pt(4.0, 12.0));
        break;
    }
    case Glyph::Run: {
        QPolygonF tri;
        tri << pt(4.5, 2.8) << pt(13.0, 8.0) << pt(4.5, 13.2);
        p.setBrush(col);
        p.drawPolygon(tri);
        break;
    }
    case Glyph::Stop: {
        p.setBrush(col);
        p.drawRoundedRect(rc(3.6, 3.6, 8.8, 8.8), 1.6, 1.6);
        break;
    }
    case Glyph::Pause: {
        p.setBrush(col);
        p.setPen(Qt::NoPen);
        p.drawRoundedRect(rc(3.8, 3.0, 3.0, 10.0), 1.0, 1.0);
        p.drawRoundedRect(rc(9.2, 3.0, 3.0, 10.0), 1.0, 1.0);
        break;
    }
    case Glyph::SingleShot: {
        p.drawLine(pt(2.0, 11.5), pt(5.8, 11.5));
        p.drawLine(pt(5.8, 11.5), pt(8.0, 3.5));
        p.drawLine(pt(8.0, 3.5), pt(10.2, 11.5));
        p.drawLine(pt(10.2, 11.5), pt(14.0, 11.5));
        break;
    }
    case Glyph::AutoSet: {
        p.drawLine(pt(2.0, 8.0), pt(4.5, 8.0));
        p.drawLine(pt(4.5, 8.0), pt(6.5, 3.5));
        p.drawLine(pt(6.5, 3.5), pt(9.5, 12.5));
        p.drawLine(pt(9.5, 12.5), pt(11.5, 8.0));
        p.drawLine(pt(11.5, 8.0), pt(14.0, 8.0));
        break;
    }
    case Glyph::Camera: {
        p.drawRoundedRect(rc(2.0, 4.5, 12.0, 8.8), 1.6, 1.6);
        p.drawLine(pt(5.2, 4.5), pt(6.2, 2.8));
        p.drawLine(pt(6.2, 2.8), pt(9.8, 2.8));
        p.drawLine(pt(9.8, 2.8), pt(10.8, 4.5));
        p.drawEllipse(pt(8.0, 8.9), 2.3 * s / 16.0, 2.3 * s / 16.0);
        break;
    }
    case Glyph::Export: {
        p.drawLine(pt(8.0, 10.2), pt(8.0, 2.6));
        p.drawLine(pt(5.0, 5.4), pt(8.0, 2.6));
        p.drawLine(pt(11.0, 5.4), pt(8.0, 2.6));
        QPainterPath tray;
        tray.moveTo(pt(2.6, 9.6));
        tray.lineTo(pt(2.6, 13.2));
        tray.lineTo(pt(13.4, 13.2));
        tray.lineTo(pt(13.4, 9.6));
        p.drawPath(tray);
        break;
    }
    case Glyph::Folder: {
        QPainterPath fld;
        fld.moveTo(pt(2.0, 4.2));
        fld.lineTo(pt(6.4, 4.2));
        fld.lineTo(pt(7.8, 5.8));
        fld.lineTo(pt(14.0, 5.8));
        fld.lineTo(pt(14.0, 12.8));
        fld.lineTo(pt(2.0, 12.8));
        fld.closeSubpath();
        p.drawPath(fld);
        break;
    }
    case Glyph::Server: {
        p.drawRoundedRect(rc(2.2, 2.6, 11.6, 4.4), 1.2, 1.2);
        p.drawRoundedRect(rc(2.2, 9.0, 11.6, 4.4), 1.2, 1.2);
        p.setBrush(col);
        p.setPen(Qt::NoPen);
        p.drawEllipse(pt(4.6, 4.8), 0.9 * s / 16.0, 0.9 * s / 16.0);
        p.drawEllipse(pt(4.6, 11.2), 0.9 * s / 16.0, 0.9 * s / 16.0);
        break;
    }
    case Glyph::Refresh: {
        p.drawArc(rc(2.8, 2.8, 10.4, 10.4), 35 * 16, 285 * 16);
        p.drawLine(pt(12.2, 3.0), pt(12.5, 6.2));
        p.drawLine(pt(12.5, 6.2), pt(9.4, 5.8));
        break;
    }
    case Glyph::Search: {
        p.drawEllipse(pt(7.0, 7.0), 4.2 * s / 16.0, 4.2 * s / 16.0);
        p.drawLine(pt(10.2, 10.2), pt(13.6, 13.6));
        break;
    }
    case Glyph::Layout: {
        p.drawRoundedRect(rc(2.2, 2.4, 11.6, 11.2), 1.4, 1.4);
        p.drawLine(pt(6.6, 2.4), pt(6.6, 13.6));
        p.drawLine(pt(6.6, 8.8), pt(13.8, 8.8));
        break;
    }
    case Glyph::Fullscreen: {
        p.drawLine(pt(2.5, 6.0), pt(2.5, 2.5)); p.drawLine(pt(2.5, 2.5), pt(6.0, 2.5));
        p.drawLine(pt(10.0, 2.5), pt(13.5, 2.5)); p.drawLine(pt(13.5, 2.5), pt(13.5, 6.0));
        p.drawLine(pt(2.5, 10.0), pt(2.5, 13.5)); p.drawLine(pt(2.5, 13.5), pt(6.0, 13.5));
        p.drawLine(pt(10.0, 13.5), pt(13.5, 13.5)); p.drawLine(pt(13.5, 13.5), pt(13.5, 10.0));
        break;
    }
    case Glyph::ChevronUp: {
        p.drawLine(pt(3.5, 10.2), pt(8.0, 5.5));
        p.drawLine(pt(8.0, 5.5), pt(12.5, 10.2));
        break;
    }
    case Glyph::ChevronDown: {
        p.drawLine(pt(3.5, 5.8), pt(8.0, 10.5));
        p.drawLine(pt(8.0, 10.5), pt(12.5, 5.8));
        break;
    }
    case Glyph::First: {
        p.drawLine(pt(3.5, 3.5), pt(3.5, 12.5));
        QPolygonF tri;
        tri << pt(12.2, 3.8) << pt(5.8, 8.0) << pt(12.2, 12.2);
        p.setBrush(col);
        p.drawPolygon(tri);
        break;
    }
    case Glyph::Prev: {
        QPolygonF tri;
        tri << pt(10.8, 3.6) << pt(4.6, 8.0) << pt(10.8, 12.4);
        p.setBrush(col);
        p.drawPolygon(tri);
        break;
    }
    case Glyph::Next: {
        QPolygonF tri;
        tri << pt(5.2, 3.6) << pt(11.4, 8.0) << pt(5.2, 12.4);
        p.setBrush(col);
        p.drawPolygon(tri);
        break;
    }
    case Glyph::Last: {
        p.drawLine(pt(12.5, 3.5), pt(12.5, 12.5));
        QPolygonF tri;
        tri << pt(3.8, 3.8) << pt(10.2, 8.0) << pt(3.8, 12.2);
        p.setBrush(col);
        p.drawPolygon(tri);
        break;
    }
    case Glyph::More: {
        p.setBrush(col);
        p.setPen(Qt::NoPen);
        for (qreal x : {3.6, 8.0, 12.4})
            p.drawEllipse(pt(x, 8.0), 1.3 * s / 16.0, 1.3 * s / 16.0);
        break;
    }
    case Glyph::Warning: {
        QPolygonF tri;
        tri << pt(8.0, 2.4) << pt(14.0, 13.2) << pt(2.0, 13.2);
        p.drawPolygon(tri);
        p.drawLine(pt(8.0, 6.2), pt(8.0, 9.6));
        p.setBrush(col);
        p.setPen(Qt::NoPen);
        p.drawEllipse(pt(8.0, 11.4), 0.85 * s / 16.0, 0.85 * s / 16.0);
        break;
    }
    case Glyph::Download: {
        p.drawLine(pt(8.0, 2.6), pt(8.0, 10.2));
        p.drawLine(pt(5.0, 7.4), pt(8.0, 10.2));
        p.drawLine(pt(11.0, 7.4), pt(8.0, 10.2));
        QPainterPath tray;
        tray.moveTo(pt(2.6, 9.8));
        tray.lineTo(pt(2.6, 13.2));
        tray.lineTo(pt(13.4, 13.2));
        tray.lineTo(pt(13.4, 9.8));
        p.drawPath(tray);
        break;
    }
    case Glyph::Trash: {
        p.drawLine(pt(2.8, 4.4), pt(13.2, 4.4));
        p.drawLine(pt(6.0, 4.4), pt(6.5, 2.6));
        p.drawLine(pt(6.5, 2.6), pt(9.5, 2.6));
        p.drawLine(pt(9.5, 2.6), pt(10.0, 4.4));
        QPainterPath bin;
        bin.moveTo(pt(4.2, 4.4));
        bin.lineTo(pt(4.9, 13.4));
        bin.lineTo(pt(11.1, 13.4));
        bin.lineTo(pt(11.8, 4.4));
        p.drawPath(bin);
        p.drawLine(pt(6.8, 6.8), pt(6.8, 11.2));
        p.drawLine(pt(9.2, 6.8), pt(9.2, 11.2));
        break;
    }
    case Glyph::Settings: {
        p.drawEllipse(pt(8.0, 8.0), 2.5 * s / 16.0, 2.5 * s / 16.0);
        p.drawEllipse(pt(8.0, 8.0), 5.2 * s / 16.0, 5.2 * s / 16.0);
        p.drawLine(pt(8.0, 1.5), pt(8.0, 3.0));
        p.drawLine(pt(8.0, 13.0), pt(8.0, 14.5));
        p.drawLine(pt(1.5, 8.0), pt(3.0, 8.0));
        p.drawLine(pt(13.0, 8.0), pt(14.5, 8.0));
        break;
    }
    }
}

QIcon glyph(Glyph g, const QColor &color, int size)
{
    QIcon ic;
    const QColor disColor(0x52, 0x64, 0x78);
    for (int scale : {1, 2}) {
        QPixmap pm(size * scale, size * scale);
        pm.fill(Qt::transparent);
        pm.setDevicePixelRatio(scale);
        QPainter p(&pm);
        drawGlyph(p, g, color, qreal(size));
        ic.addPixmap(pm, QIcon::Normal, QIcon::Off);

        QPixmap pmDis(size * scale, size * scale);
        pmDis.fill(Qt::transparent);
        pmDis.setDevicePixelRatio(scale);
        QPainter pd(&pmDis);
        drawGlyph(pd, g, disColor, qreal(size));
        ic.addPixmap(pmDis, QIcon::Disabled, QIcon::Off);
    }
    return ic;
}

} // namespace ScopeIcons
