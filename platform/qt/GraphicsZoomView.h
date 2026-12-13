/*!
 * \file GraphicsZoomView.h
 * \author masc4ii
 * \copyright 2017
 * \brief A QGraphicsView without scrolling but with zoom on mousewheel or y-axis on trackpad
 */

#ifndef GRAPHICSZOOMVIEW_H
#define GRAPHICSZOOMVIEW_H

#include <QGraphicsView>
#include <QPixmap>
#include <QString>
#include <QWheelEvent>
#include <QWidget>
#include <Qt>
#include <QDebug>
#include <QShortcut>
#include "PreviewPaintTiming.h"
#include "PlaybackSourceAdvanceTracker.h"

class GraphicsZoomView : public QGraphicsView
{
    Q_OBJECT
public:
    explicit GraphicsZoomView(QWidget *parent = 0);
    ~GraphicsZoomView();
    void setZoomEnabled(bool on);
    bool isZoomEnabled(void);
    void resetZoom(void);
    void setWbPickerActive(bool on);
    void setBpPickerActive(bool on);
    void setCrossCursorActive(bool on);
    // LOOK-FULLSCREEN-PARITY-1: the "current look" label in the viewport's bottom-right corner
    // (empty = none). Rasterised once per change of text or size, blitted in drawForeground().
    // INFO-2 r8 (sol r7 LABEL-STALL): `repaintNow` is pushLookLabelOverlay's decision, the one the GPU window's setter honours;
    // false stores the text with no paint of its own (playback_info_label::cpuLabelPaint), owed to the next frame's hand-over or
    // to the paint debt, which repaints an owed change with the same text and `repaintNow` true.
    void setLookLabel(const QString &text, bool repaintNow);
    // PLAYER-FULLSCREEN-CONTROL-BAR-LABEL-LIFT-1: whether the opaque strip MainWindow shows over the bottom of this view is shown;
    // the label is lifted above it (look_label::barInsetPixels). A change repaints the old and new label rects once, also while
    // playing, and the whole viewport while a handed-over frame waits for its paint.
    void setLookLabelBarShown(bool shown);
    // The label text the most recent viewport paint drew ("" when it drew none).
    QString lookLabelDrawnText(void) const { return m_lookLabelDrawnText; }
    // LOOK-LABEL-PLAYBACK-INFO-1 r21 (adversary pass 20 A1): blits the cached label in the viewport's corner with `painter` (viewport
    // coordinates) and records what it drew. drawForeground() calls it; so does the GPU widget viewport's paintGL, which owns the
    // Paint event while a frame is pending, so QGraphicsView::paintEvent (and drawForeground) never run on that path.
    // Q_INVOKABLE: the viewport calls it by name (GpuDisplayViewport.cpp never names this class; gui_tests also drives a plain QGraphicsView).
    Q_INVOKABLE void paintLookLabel(QPainter *painter);
    // Whether a label is set (the GPU widget viewport opens a QPainter only for one).
    Q_INVOKABLE bool hasLookLabel(void) const { return !m_lookLabelText.isEmpty(); }

    //Wall time of every preview paint (playback_smoke.gui_present_summary)
    using PaintTiming = preview_paint_timing::Totals;
    PaintTiming paintTiming(void) const;
    void resetPaintTiming(void);

    // HFR-NATIVE-60FPS-FULLRES-1 r28 fix iteration 2 (adversary A1 on 4201a437): the CPU pixmap route's deferred paint. The playback
    // present notes the request serial it handed the pixmap item; the next viewport paint draws it. Whether a frame with that serial
    // (or a later one) was handed over and not yet painted. r30 fix iteration 1 (adversary A2 on fad36acf): any other pixmap (the
    // clip-open placeholder) is noted as serial 0, so its paint never copies the frame it replaced.
    // INFO-2 r8: a label change stored without a paint (setLookLabel, repaintNow false) rides on this hand-over's paint.
    void notePixmapPresentSerial(quint64 serial);
    bool pixmapPaintPendingForSerial(quint64 serial) const
    {
        // r30 (adversary A1 on 71104385): a composed paint, never m_pixmapPaintedSerial (an offscreen viewport grab promotes it)
        return m_pixmapComposedPaint.pendingFor( m_pixmapPendingSerial, serial );
    }
    // EVERY-FRAME-TAIL-INFLIGHT-VS-NEVER-PAINTED-R5-RESIDUE-1 (sol r1 B1): the serial the last COMPOSED viewport paint drew; an offscreen grab
    // never counts (r30). Whether one is known; the --visual-capture-dir unforced capture's paint record on the pixmap route.
    bool composedPixmapPaintedSerial( quint64 *serial ) const
    {
        if( serial ) *serial = m_pixmapComposedPaint.valid() ? static_cast<quint64>( m_pixmapComposedPaint.serial() ) : 0;
        return m_pixmapComposedPaint.valid();
    }

public slots:
    void shortCutZoomIn(void);
    void shortCutZoomOut(void);

signals:
    void wbPicked( int x, int y );
    void bpPicked( int x, int y );

protected:
    enum PickerState{ NoPicker, WbPicker, BpPicker };
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    void enterEvent(QEvent *event);
#else
    void enterEvent(QEnterEvent *event);
#endif
    void mousePressEvent(QMouseEvent *event);
    void mouseReleaseEvent(QMouseEvent *event);
    void wheelEvent(QWheelEvent *event);
    void paintEvent(QPaintEvent *event) override;
    void setPipetteCursor();
    void drawForeground(QPainter *painter, const QRectF &rect) override;
    void scrollContentsBy(int dx, int dy) override;
    // LOOK-LABEL-PLAYBACK-INFO-1: brings the cached label pixmap up to date with m_lookLabelText and returns where it
    // sits, in viewport (logical) pixels; empty when there is no label.
    QRect refreshLookLabelPixmap(void);
    // Where the cached label pixmap sits in device pixels on a viewport of deviceSize: the corner, lifted above the shown strip.
    QRect lookLabelDeviceRect( const QSize &deviceSize, int fontPx ) const;
    QString m_lookLabelText;
    bool m_lookLabelBarShown = false;
    QString m_lookLabelPixmapText;
    int m_lookLabelPixmapFontPx = 0;
    qreal m_lookLabelPixmapDpr = 0.0;
    int m_lookLabelPixmapFitWidth = -1;   // r1b: the device width the pixmap was fitted to (look_label::fitWidthPixels)
    QPixmap m_lookLabelPixmap;
    QString m_lookLabelDrawnText;
    // INFO-2 r8: a label change stored with no paint: owed, and the viewport rects (old and new label) it must repaint.
    bool m_lookLabelPaintOwed = false;
    QRect m_lookLabelOwedRect;
    quint64 m_pixmapPendingSerial = 0;
    quint64 m_pixmapPaintedSerial = 0;
    playback_paint_credit::ComposedPaintSerial m_pixmapComposedPaint;   // r30: the pixmap serial last painted ON SCREEN
    bool m_isZoomEnabled;
    PickerState m_pickerState;
    bool m_isMousePressed;
    QShortcut *m_pZoomInSc;
    QShortcut *m_pZoomOutSc;
};

#endif // GRAPHICSZOOMVIEW_H
