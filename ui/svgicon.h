#ifndef SVGICON_H
#define SVGICON_H

/**
 * @file svgicon.h
 * @brief Lucide (licensed by ISC) Runtime shading rendering of line SVG icon.
 *
 * The resource is the line icon of 24x24 viewBox (fill:none,stroke:currentColor).
 * QtSvg does not support runtime modification to currentColor, so change "currentColor" in the source text before rendering.
 * Change to the target color - the file is only a few hundred bytes, and the overhead of reading the resource is negligible; the rendering results are cached in
 * In QPixmapCache, the same icon will not be rendered repeatedly when the menu is built repeatedly.
 *
 * When glow > 0, stack a few circles of low-transparency ghosting under the icon to obtain a soft outer glow.
 * (The check mark/plus sign/close buttons in the quick add window are used).
 *
 * `QT += svg` is required (common.pri has already been brought, the consumer does not need to add it again).
 */

#include <QColor>
#include <QFile>
#include <QIcon>
#include <QPainter>
#include <QPixmap>
#include <QPixmapCache>
#include <QRectF>
#include <QString>
#include <QSvgRenderer>

#include <cmath>

namespace svgicon {

/// The path of the icon in the resource (":/icons/check.svg") to the shader rendering of QColor.
/// `glow` is the radius of the ghost in each circle (px); 0 means no light. Results are cached by parameter.
/// When the canvas is illuminated, press glow to enlarge the edges (otherwise the halo will be cropped), and the icon itself is still `size`.
inline QPixmap tinted(const QString& path,const QColor& color,
                      const QSize& size=QSize(16,16),qreal glow=0.0)
{
    const QString key=QStringLiteral("svgicon|%1|%2|%3x%4|%5")
        .arg(path,color.name(QColor::HexArgb)).arg(size.width()).arg(size.height()).arg(glow);
    QPixmap cached;
    if(QPixmapCache::find(key,&cached))
        return cached;

    QFile file(path);
    QString source;
    if(file.open(QIODevice::ReadOnly))
        source=QString::fromUtf8(file.readAll());
    if(!source.isEmpty())
        source.replace(QLatin1String("currentColor"),color.name(QColor::HexRgb));

    // The halo can be painted up to 3*glow, leaving the same margin around the canvas.
    const int margin = glow>0 ? int(std::ceil(glow*3.0)) : 0;
    QSvgRenderer renderer(source.toUtf8());
    QPixmap pixmap(size+QSize(margin*2,margin*2));
    pixmap.fill(Qt::transparent);
    if(renderer.isValid()){
        QPainter painter(&pixmap);
        painter.setRenderHint(QPainter::Antialiasing,true);
        const QRectF area(margin,margin,size.width(),size.height());
        if(glow>0){
            // Three circles
            // QGraphicsBlurEffect (requires scene) is much lighter. 0.12 instead of 0.08:
            // It can also be seen under normal conditions (the version that only lights up in hover is regarded as "not glowing").
            for(int ring=1;ring<=3;++ring){
                const qreal radius=ring*glow;
                for(int step=0;step<12;++step){
                    const qreal angle=2*M_PI*step/12.0;
                    painter.setOpacity(0.09);
                    renderer.render(&painter,
                        area.translated(radius*std::cos(angle),radius*std::sin(angle)));
                }
            }
            painter.setOpacity(1.0);
        }
        renderer.render(&painter,area);
    }
    QPixmapCache::insert(key,pixmap);
    return pixmap;
}

/// Same as tinted(), packaged as QIcon (for menu action).
inline QIcon icon(const QString& path,const QColor& color,
                  const QSize& size=QSize(16,16),qreal glow=0.0)
{
    return QIcon(tinted(path,color,size,glow));
}

/// The default gray and white color of menu icons.
inline QIcon menuIcon(const QString& path,const QSize& size=QSize(15,15))
{
    return icon(path,QColor(200,200,210),size);
}

} // namespace svgicon

#endif // SVGICON_H
