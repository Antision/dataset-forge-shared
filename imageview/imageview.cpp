#include "imageview.h"
#include "imageio.h"

#include <QFileInfo>
#include <QVBoxLayout>

ImageViewCanvas::ImageViewCanvas(QWidget *parent)
    : QWidget(parent)
{
    // ClickFocus: showing the preview window must not move the keyboard focus
    // into it. StrongFocus made the canvas the focus widget as soon as the
    // tool window was shown, so the tag editor kept the focus only in Qt's
    // bookkeeping while the arrows went to the preview's canvas (which moves
    // the tag list / switches pictures).
    setFocusPolicy(Qt::ClickFocus);
    setMouseTracking(true);
    setAttribute(Qt::WA_OpaquePaintEvent);
}

void ImageViewCanvas::setImageList(const QVector<QString> &list)
{
    QString prevPath = currentImagePath();
    m_images = list;

    if (m_images.isEmpty()) {
        m_curIndex = -1;
        m_image = QImage();
        update();
        emit imageChanged(QString());
        return;
    }

    m_curIndex = 0;
    if (prevPath != currentImagePath()) {
        loadImageAt(m_curIndex);
    } else {
        m_scale = 1.0;
        adjustToFit();
        update();
    }
}

void ImageViewCanvas::setImageList(const QVector<QString> &list, int currentIndex)
{
    m_images = list;
    if (m_images.isEmpty()) {
        m_curIndex = -1;
        m_image = QImage();
        update();
        emit imageChanged(QString());
        return;
    }
    m_curIndex = qBound(0, currentIndex, m_images.size() - 1);
    loadImageAt(m_curIndex);
}

void ImageViewCanvas::setImage(const QImage& image)
{
    m_images.clear();
    m_curIndex=-1;
    m_image=image;
    m_scale=1.0;
    m_offset={0.0,0.0};
    adjustToFit();
    update();
    emit imageChanged(QString());
}

void ImageViewCanvas::setCurrentIndex(int idx)
{
    if (idx < 0 || idx >= m_images.size()) return;

    if (m_curIndex != idx || currentImagePath() != m_images[idx]) {
        m_curIndex = idx;
        loadImageAt(idx);
    }
}

QString ImageViewCanvas::currentImagePath() const
{
    if (m_curIndex >= 0 && m_curIndex < m_images.size())
        return m_images[m_curIndex];
    return {};
}

void ImageViewCanvas::next()
{
    if (m_images.isEmpty()) return;
    int nextIdx = (m_curIndex + 1) % m_images.size();
    setCurrentIndex(nextIdx);
}

void ImageViewCanvas::prev()
{
    if (m_images.isEmpty()) return;
    int prevIdx = (m_curIndex - 1 + m_images.size()) % m_images.size();
    setCurrentIndex(prevIdx);
}

void ImageViewCanvas::loadImageAt(int idx)
{
    if (idx < 0 || idx >= m_images.size()) return;

    QImageReader reader(m_images[idx]);
    imageio::configureReader(reader, m_images[idx]);
    reader.setAutoTransform(true);
    QImage img = reader.read();
    m_image = img.isNull() ? QImage() : img;

    m_scale = 1.0;
    m_offset = {0.0, 0.0};
    adjustToFit();
    update();
    emit imageChanged(m_images.at(idx));
}

void ImageViewCanvas::adjustToFit()
{
    if (m_image.isNull() || width() <= 0 || height() <= 0) return;

    const double sx = width()  / double(m_image.width());
    const double sy = height() / double(m_image.height());
    m_scale = qMin(sx, sy);

    const double visibleW = width()  / m_scale;
    const double visibleH = height() / m_scale;

    // Center the image: m_offset is the image coordinate corresponding to the "upper left corner of the viewport"
    m_offset.setX((m_image.width()  - visibleW) / 2.0);
    m_offset.setY((m_image.height() - visibleH) / 2.0);

    ensureBounds();
}

void ImageViewCanvas::ensureBounds()
{
    if (m_image.isNull()) return;

    const double srcW = width()  / m_scale;
    const double srcH = height() / m_scale;

    // Ensure that the viewport intersects with the image, while allowing centering offset when zooming out
    const double minX = qMin(0.0, double(m_image.width())  - srcW);
    const double maxX = qMax(0.0, double(m_image.width())  - srcW);
    const double minY = qMin(0.0, double(m_image.height()) - srcH);
    const double maxY = qMax(0.0, double(m_image.height()) - srcH);

    if (m_offset.x() < minX) m_offset.setX(minX);
    if (m_offset.x() > maxX) m_offset.setX(maxX);
    if (m_offset.y() < minY) m_offset.setY(minY);
    if (m_offset.y() > maxY) m_offset.setY(maxY);
}

void ImageViewCanvas::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.fillRect(rect(), Qt::black);

    if (m_image.isNull()) {
        p.setPen(Qt::white);
        p.drawText(rect(), Qt::AlignCenter, QStringLiteral("No image"));
        return;
    }

    // The image source area corresponding to the viewport
    QRectF srcRect(m_offset, QSizeF(width() / m_scale, height() / m_scale));
    QRectF imgRect(QPointF(0, 0), QSizeF(m_image.size()));

    // Draw only the visible part
    QRectF inter = srcRect.intersected(imgRect);
    if (inter.isEmpty()) return;

    // Calculate where it should fall on widget
    const QRectF targetRect(
        (inter.left()   - srcRect.left()) * m_scale,
        (inter.top()    - srcRect.top())  * m_scale,
        inter.width()   * m_scale,
        inter.height()  * m_scale
        );

    // Only draw this area and no longer scale the entire image.
    // Magnifying uses nearest-neighbor (pixel peeping, same rule as the dedup
    // viewer); shrinking keeps smooth filtering. Compare in device pixels so a
    // fractional display scale does not blur a logical 1:1 view.
    const bool magnifying = m_scale * devicePixelRatioF() >= 1.0;
    p.setRenderHint(QPainter::SmoothPixmapTransform, !magnifying);
    p.drawImage(targetRect, m_image, inter);
}

void ImageViewCanvas::wheelEvent(QWheelEvent *ev)
{
    if (m_image.isNull()) return;

    const QPointF mouse = ev->position();

    // Image coordinates corresponding to the mouse point, recorded before scaling
    const QPointF imageCoord = m_offset + QPointF(mouse.x() / m_scale, mouse.y() / m_scale);

    const double factor = (ev->angleDelta().y() > 0) ? 1.1 : 0.9;
    m_scale *= factor;
    if (m_scale < 0.02)  m_scale = 0.02;
    if (m_scale > 128.0) m_scale = 128.0;

    // Recalculate offset to ensure that the image point pointed by the mouse does not drift
    m_offset = imageCoord - QPointF(mouse.x() / m_scale, mouse.y() / m_scale);

    ensureBounds();
    update();
    ev->accept();
}

void ImageViewCanvas::mousePressEvent(QMouseEvent *ev)
{
    if (ev->button() == Qt::LeftButton) {
        setFocus();
        m_lastMouse = ev->pos();
        m_mousePressPos = ev->pos();
        m_dragging = true;
        ev->accept();
        return;
    }

    if (ev->button() == Qt::RightButton) {
        emit requestDeleteCurrent();
        ev->accept();
        return;
    }

    QWidget::mousePressEvent(ev);
}

void ImageViewCanvas::mouseMoveEvent(QMouseEvent *ev)
{
    if (m_dragging && !m_image.isNull()) {
        const QPoint delta = ev->pos() - m_lastMouse;
        m_lastMouse = ev->pos();

        // How many pixels are dragged by the mouse and how much the image coordinates are translated in reverse
        m_offset -= QPointF(delta.x() / m_scale, delta.y() / m_scale);

        ensureBounds();
        update();
        ev->accept();
        return;
    }

    QWidget::mouseMoveEvent(ev);
}

void ImageViewCanvas::mouseReleaseEvent(QMouseEvent *ev)
{
    if (ev->button() == Qt::LeftButton) {
        m_dragging = false;
        // A click no longer asks for the next picture: the viewers open a picture
        // from their lists, and an accidental click flipping the image was in
        // the way (asked for by the user ). The arrow keys still walk.
        ev->accept();
        return;
    }

    QWidget::mouseReleaseEvent(ev);
}

void ImageViewCanvas::keyPressEvent(QKeyEvent *ev)
{
    if (ev->key() == Qt::Key_Left || ev->key() == Qt::Key_Up) {
        emit prevImageRequested();
        ev->accept();
        return;
    }

    if (ev->key() == Qt::Key_Right || ev->key() == Qt::Key_Down) {
        emit nextImageRequested();
        ev->accept();
        return;
    }

    QWidget::keyPressEvent(ev);
}

void ImageViewCanvas::resizeEvent(QResizeEvent *ev)
{
    QWidget::resizeEvent(ev);
    adjustToFit();
    update();
}

ImageView::ImageView(QWidget *parent)
    : LiteWindow(parent)
{
    setWindowTitle(QStringLiteral("Preview"));
    content_layout = new QVBoxLayout(contentWidget());
    content_layout->setContentsMargins(0, 0, 0, 0);
    content_layout->setSpacing(0);

    imgView = new ImageViewCanvas(this);
    imgView->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    content_layout->addWidget(imgView);
    connect(imgView,&ImageViewCanvas::nextImageRequested,this,&ImageView::nextImage);
    connect(imgView,&ImageViewCanvas::prevImageRequested,this,&ImageView::prevImage);
}
void ImageView::setImage(const QString &path)
{
    if (!imgView) return;
    setWindowTitle(QFileInfo(path).fileName());
    imgView->setImageList({path});
    imgView->setCurrentIndex(0);
}

void ImageView::setImage(const QImage& image,const QString& title)
{
    if(!imgView) return;
    setWindowTitle(title);
    imgView->setImage(image);
}

QString ImageView::currentImagePath() const
{
    return imgView?imgView->currentImagePath():QString();
}
void ImageView::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Right || event->key() == Qt::Key_Down) {
        emit nextImage();
        event->accept();
        return;
    }

    if (event->key() == Qt::Key_Left || event->key() == Qt::Key_Up) {
        emit prevImage();
        event->accept();
        return;
    }

    LiteWindow::keyPressEvent(event);
}

void ImageView::resizeEvent(QResizeEvent *event)
{
    LiteWindow::resizeEvent(event);
}
