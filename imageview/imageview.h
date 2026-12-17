#ifndef IMAGEVIEW_H
#define IMAGEVIEW_H

#include "litewindow.h"

#include <QImage>
#include <QPointF>
#include <QVector>
#include <QString>
#include <QWidget>

class QVBoxLayout;

/**
 * @brief The image canvas: zoom (wheel), pan (drag), click to advance.
 *
 * Moved out of tag_quick_editor unchanged; it knows nothing about the dataset,
 * the caption list or the program it runs in.
 */
class ImageViewCanvas : public QWidget {
    Q_OBJECT
public:
    explicit ImageViewCanvas(QWidget *parent = nullptr);

    void setImageList(const QVector<QString> &list);
    /// Same, but starting at `currentIndex` (one decode instead of two).
    void setImageList(const QVector<QString> &list, int currentIndex);
    /// Shows an in-memory image (the tag wiki post preview). The path list is
    /// cleared so the image cannot be mistaken for a dataset picture.
    void setImage(const QImage& image);
    void setCurrentIndex(int idx);

    QString currentImagePath() const;
    void next();
    void prev();

signals:
    /// A click (not a drag) or a key asked for the next/previous picture. The
    /// host decides whether it may change: a dirty caption has to be confirmed
    /// before the canvas is allowed to load another image.
    void nextImageRequested();
    void prevImageRequested();
    void requestDeleteCurrent();
    /// The canvas now shows `path` (empty when the list was cleared).
    void imageChanged(const QString &path);

protected:
    void paintEvent(QPaintEvent *) override;
    void wheelEvent(QWheelEvent *ev) override;
    void mousePressEvent(QMouseEvent *ev) override;
    void mouseMoveEvent(QMouseEvent *ev) override;
    void mouseReleaseEvent(QMouseEvent *ev) override;
    void resizeEvent(QResizeEvent *ev) override;
    void keyPressEvent(QKeyEvent *ev) override;

private:
    void loadImageAt(int idx);
    void adjustToFit();
    void ensureBounds();

private:
    QVector<QString> m_images;
    int m_curIndex = -1;

    QImage m_image;

    double m_scale = 1.0;
    QPointF m_offset {0.0, 0.0};   // Image coordinates corresponding to the upper left corner of the viewport
    QPoint  m_lastMouse;
    QPoint  m_mousePressPos;
    bool    m_dragging = false;
    int     m_clickThreshold = 4;
};

/**
 * @brief The preview window: a LiteWindow holding one ImageViewCanvas.
 *
 * The window look is the host's business (tqe applies its sheet in
 * teImageWidget), so this class stays usable from gallery_info as well.
 */
class ImageView : public LiteWindow {
    Q_OBJECT
public:
    explicit ImageView(QWidget *parent = nullptr);

    void keyPressEvent(QKeyEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void setImage(const QString &path);
    void setImage(const QImage &image,const QString &title=QString());
    QString currentImagePath() const;
signals:
    void nextImage();
    void prevImage();

private:
    QVBoxLayout *content_layout = nullptr;
    ImageViewCanvas *imgView = nullptr;
};

#endif // IMAGEVIEW_H
