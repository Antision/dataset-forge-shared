#ifndef LITEWIDGET2GEOMETRY_H
#define LITEWIDGET2GEOMETRY_H

/*
 * litewidget2geometry - LiteWidget2's contour geometry (pure function, does not rely on any controls).
 *
 * Normal state: a raised strip in the upper right corner, and a cos^2 curve on the left to transition to the top edge of body:
 *
 * +---------------+ <- strip top edge (y = 0)
 *      |   handle | x  |\
 * | | | \ <- cos^2 transition (width is calculated based on window width)
 *      +----------+----+  \
 * +---------------------+---------------+ <- body top edge (y = kStripHeight)
 *   |                                     |
 *   |                  body               |
 * +----------------------------------------+ <- Bottom edge (y = H)
 *
 * Maximized state: the raised bar becomes a title bar spanning the entire width (no text, three buttons on the right),
 * The outline is just an ordinary rounded rectangle.
 *
 * Scale: transition area + ground = window width * (1 - 0.618). The transition zone is fixed to
 * kStripHeight * pi/2 (center tangent 45°), only flat extension occurs when the window becomes wider.
 *
 * The border is divided into three layers, all drawn by filling difference (no stroke is needed to avoid non-integer DPI lower and upper borders being diluted):
 * 1. The outline itself -> light gray frame (kStroke logical pixel)
 * 2. Shrink the outline of kStroke -> gray inner frame (kInnerStroke logical pixel)
 * 3. body area (shrink two turns) -> body background color
 *
 * Shrinking is not simply shrinking the rectangle: kStroke is the width "perpendicular to the side", and the sampling points of the curve segment must be
 * Offset along the normal line, otherwise the 1px border on the 45° transition segment will only look 70% of the other sides.
 */

#include <QColor>
#include <QPainterPath>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QVector>

namespace litewidget2 {

/// The height of strip (also the y coordinate of the top edge of body).
constexpr int kStripHeight = 22;
/// Corner radius; 2px is enough, any larger will make it look soft.
constexpr int kBodyRadius = 2;
/// strip / The corner radius of the upper right corner of the title bar.
constexpr int kTabRadius = 2;
/// The width (logical pixels) of the outermost light gray border.
constexpr int kStroke = 1;
/// The width of the inner gray border (logical pixels). 1px is barely noticeable on a dark base, giving 4px.
constexpr int kInnerStroke = 4;

// ---- Color matching (shared by all lite windows, only changed here) ----
/// The outermost light gray border. 185 is too light and conflicts with the light-colored desktop; 140 is visible on both dark and light backgrounds.
inline const QColor kOutlineColor(92, 92, 92);
/// The raised bar/title bar is also the inner frame color.
inline const QColor kStripColor(0x18, 0x18, 0x18, 250);
/// Raised bar/the layer of "glass" above the title bar: translucent, allowing the title bar to reveal what is behind it; borders and inner frames
/// Still using opaque kStripColor, so the sharpness of the outline remains the same.
/// The transparency cannot be too low: this one is only as high as 22px, and not much brighter than body. When the transparency is too low
/// It will almost blend into the background, and you won't be able to find a place to grab it by dragging the window. 225 retains the sense of light transmission while keeping the title bar border clear.
inline const QColor kStripGlassColor(0x18, 0x18, 0x18, 225);
/// The title bar of a task in progress (a window bound to a running task): green for easy recognition at a glance
/// "This window is still working". (22,85,50) is clearly visible in dark interfaces without being dazzling.
inline const QColor kStripColorBusy(0x16, 0x55, 0x32, 250);
/// The task state glass layer (the title bar of LiteWidget2) also remains opaque, so the green color can be seen.
inline const QColor kStripGlassColorBusy(0x16, 0x55, 0x32, 235);
/// body background color. The title bar remains 0x18, and the content area is reduced to single digits: the same black space depends on this little difference,
/// The title bar reads "raised article".
inline const QColor kBodyColor(0x03, 0x03, 0x03, 250);
/// The unified background color of the content panel: darker than the title bar (0x18 = 24).
/// All content panels of LiteWindow / LiteWidget2 use this color; consumers can use their own
/// QSS override (the panel's own style sheet has higher priority), but the default must be this one.
inline const QColor kPanelColor(0x0e, 0x0e, 0x0e);
/// The distance between the content panel and the edge of the window (outer frame + inner frame).
inline constexpr int kContentInset = kStroke + kInnerStroke;
/// The width of the drag handle (the section to the left of the close button, which only occupies one space of strip in normal state).
constexpr int kHandleWidth = 36;
/// The width of each window button (shared by Close/Restore/Minimize).
constexpr int kCloseWidth = 36;
/// Transition area + flat area as a proportion of the window width (1 - 0.618).
constexpr qreal kTabWidthRatio = 0.382;
/// Width of the cos^2 transition: chosen so the centre tangent slope is 1 (45 degrees).
/// y = h*cos^2(pi t/2) has slope -h*pi/(2w) at t=0.5; setting it to 1 gives w = h*pi/2.
constexpr int kSlopeWidth = 35;   // = round(22 * pi / 2)

/// Border inset gain on curved segments: a 1px diagonal spreads over two antialiased pixels
/// and looks half as strong as a straight edge; thicken the middle to 1.75x and ease back to 1 at both ends with sin^2.
constexpr qreal kSlopeInsetGain = 1.75;

/// Minimum width of the flat part (handle + close).
int flatWidth();
/// Horizontal span of the cosine-squared transition; fixed at kSlopeWidth (45-degree centre tangent).
int slopeWidth(int windowWidth);
/// Total tab width (transition + flat), proportional to 0.382 of the window width.
int tabWidth(int windowWidth);

/// Flat segment of the tab (handle + close) pinned to the right edge; when maximized returns the whole title bar.
QRect stripRect(const QRect& window, bool maximized = false);
/// Drag area: In normal state, it is from the left end of the transition area to the left side of the close button; when maximized, it is the empty area on the left side of the title bar.
QRect handleRect(const QRect& window, bool maximized = false);
/// Close button (in the rightmost space in both states).
QRect closeRect(const QRect& window, bool maximized = false);
/// The restore button (only displayed when maximized) is one space to the left of the close button.
QRect toggleRect(const QRect& window, bool maximized = false);
/// Minimize button (only displayed when maximized), one space to the left of the restore button.
QRect minimizeRect(const QRect& window, bool maximized = false);
/// body Rectangular (y from kStripHeight).
QRect bodyRect(const QRect& window);

/**
 * @brief cos^2 Transition sampling points, arranged from left to right.
 *
 * t = (x - x0) / sw,y(x) = h * cos^2(pi * t / 2):
 * The leftmost point y = kStripHeight (connected to the top edge of body), the rightmost point y = 0 (connected to the top edge of strip),
 * The tangents at both ends are horizontal. The number of samples is at least 24 (LW-03), and the default is 32.
 *
 * When inset > 0, each point is offset inset along the normal line "pointing inside the shape", which is used to make a constant-width border.
 */
QVector<QPointF> slopePoints(const QRectF& window, int samples = 32,
                             qreal inset = 0.0);

/**
 * @brief The outline of the entire window (normal = raised bar shape, maximized = rounded rectangle).
 *
 * @param inset The distance of inward contraction is calculated as "perpendicular to the side": directly subtract inset, cos^2 from the straight side
 * The transition is offset along the normal line, so the border of the transition is as wide as the straight edge.
 */
QPainterPath outlinePath(const QRectF& window, bool maximized = false,
                         qreal inset = 0.0);

/**
 * @brief The filled shape of body (the two corners at the bottom are rounded and the top is straight).
 *
 * @param inset The distance between the left and right lower sides.
 * @param insetTop Is the top edge also retracted? In the normal state (the top edge is the outline of the window, it is necessary
 * Outer frame + inner frame); when maximized, the title bar is inside the window and the top edge is not retracted.
 * Otherwise, there will be an extra gray line between the title bar and body.
 */
QPainterPath bodyPath(const QRectF& window, int inset, bool insetTop = true);

/**
 * @brief The cropping shape of the content panel (upper left/lower left/lower right rounded corners, upper right right corner).
 *
 * The panel itself will be painted with a dark background according to the old color scheme (QSS for parent). If not cut, the corners of body will be rounded.
 * Covered in a square shape.
 */
QPainterPath contentPath(const QRectF& contentRect, qreal radius = kBodyRadius);

} // namespace litewidget2

#endif // LITEWIDGET2GEOMETRY_H
