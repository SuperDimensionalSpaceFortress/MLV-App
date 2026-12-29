/*!
 * \file GraphicsZoomView.cpp
 * \author masc4ii
 * \copyright 2017
 * \brief A QGraphicsView without scrolling but with zoom on mousewheel or y-axis on trackpad
 */

#include "GraphicsZoomView.h"
#include "LookLabelOverlay.h"
#include "LookLabelPolicy.h"
#include "PlaybackInfoLabelPolicy.h"
#include "PlaybackSourceAdvanceTracker.h"
#include <QCursor>
#include <QPainter>
#include <QPixmap>

//Constructor
GraphicsZoomView::GraphicsZoomView(QWidget *parent) :
    QGraphicsView(parent)
{
    setTransformationAnchor(QGraphicsView::AnchorUnderMouse);
    setAcceptDrops( true );
    m_isZoomEnabled = false;
    m_pickerState = NoPicker;
    m_isMousePressed = false;

    m_pZoomInSc = new QShortcut( QKeySequence::ZoomIn, this, SLOT( shortCutZoomIn() ) );
    m_pZoomOutSc = new QShortcut( QKeySequence::ZoomOut, this, SLOT( shortCutZoomOut() ) );
    //Named in Help > Keyboard Shortcuts (PlayerShortcutBinding::shortcutRows)
    m_pZoomInSc->setWhatsThis( tr( "Zoom in" ) );
    m_pZoomOutSc->setWhatsThis( tr( "Zoom out" ) );
}

//Destructor
GraphicsZoomView::~GraphicsZoomView()
{
    delete m_pZoomInSc;
    delete m_pZoomOutSc;
}

//En-/disable zoom on mouse wheel
void GraphicsZoomView::setZoomEnabled(bool on)
{
    m_isZoomEnabled = on;
}

//return if zoom on mouse wheel is en-/disabled
bool GraphicsZoomView::isZoomEnabled()
{
    return m_isZoomEnabled;
}

//LOOK-FULLSCREEN-PARITY-1: set the corner look label ("" hides it); repaints once
//LOOK-LABEL-PLAYBACK-INFO-1: only the union of the old and new label rects, never the whole viewport -- unless a handed-over
//frame is still waiting for its paint: paintEvent credits that frame as on screen (r28-r30), so that paint must draw all of it.
//INFO-2 r8 (sol r7 LABEL-STALL): and only when pushLookLabelOverlay's repaintNow asks it (playback_info_label::cpuLabelPaint), as on
//the GPU window. A declined change is stored and owed: the next frame's hand-over (notePixmapPresentSerial) or the paint debt (the
//same text again with repaintNow) repaints the rects the screen still shows the old label in.
void GraphicsZoomView::setLookLabel(const QString &text, bool repaintNow)
{
    const bool changed = m_lookLabelText != text;
    if( !changed && !( repaintNow && m_lookLabelPaintOwed ) ) return;
    QRect dirty = m_lookLabelOwedRect.united( refreshLookLabelPixmap() );
    m_lookLabelText = text;
    if( changed ) dirty = dirty.united( refreshLookLabelPixmap() );
    switch( playback_info_label::cpuLabelPaint( repaintNow, m_pixmapPendingSerial != m_pixmapPaintedSerial, dirty.isEmpty() ) )
    {
    case playback_info_label::CpuLabelPaint::None:
        m_lookLabelPaintOwed = true;
        m_lookLabelOwedRect = dirty;
        return;
    case playback_info_label::CpuLabelPaint::LabelRects: viewport()->update( dirty ); break;
    case playback_info_label::CpuLabelPaint::WholeViewport: viewport()->update(); break;
    }
    m_lookLabelPaintOwed = false;
    m_lookLabelOwedRect = QRect();
}

//INFO-2 r8: the hand-over's paint is already queued and credits this frame (r28), so an owed label change widens it to the whole
//viewport: the stored text reaches the screen with the frame, adding no paint of its own.
void GraphicsZoomView::notePixmapPresentSerial(quint64 serial)
{
    m_pixmapPendingSerial = serial;
    if( !m_lookLabelPaintOwed ) return;
    m_lookLabelPaintOwed = false;
    m_lookLabelOwedRect = QRect();
    viewport()->update();
}

//PLAYER-FULLSCREEN-CONTROL-BAR-LABEL-LIFT-1: the opaque strip over the bottom of the view was shown or hidden; the label moves
//above it or back to its corner. Repaints the old and new rects (and any owed rect) once, also while playing, as the GPU window
//repaints on a show or hide; the whole viewport while a handed-over frame waits for its paint (r28-r30: that paint is credited).
void GraphicsZoomView::setLookLabelBarShown(bool shown)
{
    if( m_lookLabelBarShown == shown ) return;
    QRect dirty = m_lookLabelOwedRect.united( refreshLookLabelPixmap() );
    m_lookLabelBarShown = shown;
    dirty = dirty.united( refreshLookLabelPixmap() );
    // Adversary r1 A2: no label and nothing owed paints nothing; a cleared label stored without a paint still owes its old rect.
    if( m_lookLabelText.isEmpty() && !m_lookLabelPaintOwed ) return;
    const bool repaintNow = true;   // a show or hide repaints once, also while playing (the GPU window's rule)
    switch( playback_info_label::cpuLabelPaint( repaintNow, m_pixmapPendingSerial != m_pixmapPaintedSerial, dirty.isEmpty() ) )
    {
    case playback_info_label::CpuLabelPaint::LabelRects: viewport()->update( dirty ); break;
    case playback_info_label::CpuLabelPaint::None:   // never with repaintNow true
    case playback_info_label::CpuLabelPaint::WholeViewport: viewport()->update(); break;
    }
    m_lookLabelPaintOwed = false;
    m_lookLabelOwedRect = QRect();
}

QRect GraphicsZoomView::lookLabelDeviceRect( const QSize &deviceSize, int fontPx ) const
{
    // r2 (adversary r2 A1): the strip over this view is a widget sized in whole logical pixels, so the lift reserves the device
    // rows it really covers (look_label::barWidgetInsetPixels), not only the device strip height.
    const int inset = look_label::barWidgetInsetPixels( m_lookLabelBarShown, height(), viewport()->geometry(),
                                                        viewport()->devicePixelRatioF(), deviceSize.height() );
    return look_label::overlayRectAbove( deviceSize, m_lookLabelPixmap.size(), look_label::marginPixels( fontPx ), inset );
}

QRect GraphicsZoomView::refreshLookLabelPixmap()
{
    if( m_lookLabelText.isEmpty() ) return QRect();
    const qreal dpr = viewport()->devicePixelRatioF();
    const QSize deviceSize( qRound( viewport()->width() * dpr ), qRound( viewport()->height() * dpr ) );
    const int fontPx = look_label::fontPixels( deviceSize.height(), look_label::activeSizePreset() );
    // PLAYBACK-INFO-LABEL-CPU-WORDING-1 r1b (adversary A1 on 93e5e38c): a raster wider than the viewport was clipped here while the
    // whole text was reported as drawn; it is redrawn smaller to fit, and a resize to another width re-fits it.
    const int fitWidth = look_label::fitWidthPixels( deviceSize.width(), look_label::marginPixels( fontPx ) );
    if( m_lookLabelPixmapText != m_lookLabelText || m_lookLabelPixmapFontPx != fontPx || m_lookLabelPixmapDpr != dpr
        || m_lookLabelPixmapFitWidth != fitWidth )
    {
        // r2 (adversary A2 on d651eccb): a null raster (allocation failure) never replaces a cached label that differs only in its
        // fit width; the key stays uncommitted, so the next paint retries.
        QPixmap pixmap = QPixmap::fromImage( renderLookLabelOverlayImageFitted( m_lookLabelText, fontPx, fitWidth ) );
        const bool onlyFitWidthChanged = m_lookLabelPixmapText == m_lookLabelText && m_lookLabelPixmapFontPx == fontPx
                                         && m_lookLabelPixmapDpr == dpr;
        if( look_label::commitLabelRaster( pixmap.isNull(), onlyFitWidthChanged ) )
        {
            m_lookLabelPixmap = pixmap;
            m_lookLabelPixmap.setDevicePixelRatio( dpr );
            m_lookLabelPixmapText = m_lookLabelText;
            m_lookLabelPixmapFontPx = fontPx;
            m_lookLabelPixmapDpr = dpr;
            m_lookLabelPixmapFitWidth = fitWidth;
        }
    }
    if( m_lookLabelPixmap.isNull() ) return QRect();
    // r2 (adversary A1 on d651eccb): a raster still wider than the fit width at the floor height is not drawn (never clipped), so
    // paintLookLabel reports no text drawn.
    if( !look_label::labelFitsWidth( m_lookLabelPixmap.width(), fitWidth ) ) return QRect();
    const QRect deviceRect = lookLabelDeviceRect( deviceSize, fontPx );
    if( deviceRect.isEmpty() ) return QRect();
    // Logical pixels, widened by one so a fractional dpr never leaves an undrawn edge.
    return QRectF( deviceRect.x() / dpr, deviceRect.y() / dpr, deviceRect.width() / dpr, deviceRect.height() / dpr )
        .toAlignedRect().adjusted( -1, -1, 1, 1 );
}

//Blit the cached look label in the viewport's bottom-right corner. The frame's own repaints
//touch only the picture, so the label is redrawn when its region is exposed, not per frame.
void GraphicsZoomView::drawForeground(QPainter *painter, const QRectF &rect)
{
    QGraphicsView::drawForeground( painter, rect );
    paintLookLabel( painter );
}

//LOOK-LABEL-PLAYBACK-INFO-1 r21 (adversary pass 20 A1): the one label drawing routine. drawForeground (the CPU viewport's paint)
//and GpuDisplayViewport::paintGL (the GPU widget viewport consumes the Paint event, so drawForeground never runs there) both call it.
void GraphicsZoomView::paintLookLabel(QPainter *painter)
{
    m_lookLabelDrawnText.clear();
    if( m_lookLabelText.isEmpty() ) return;

    const qreal dpr = viewport()->devicePixelRatioF();
    const QSize deviceSize( qRound( viewport()->width() * dpr ), qRound( viewport()->height() * dpr ) );
    const int fontPx = look_label::fontPixels( deviceSize.height(), look_label::activeSizePreset() );
    if( refreshLookLabelPixmap().isEmpty() ) return;
    const QRect deviceRect = lookLabelDeviceRect( deviceSize, fontPx );
    if( deviceRect.isEmpty() ) return;
    painter->save();
    painter->resetTransform();   // viewport coordinates, not scene coordinates
    painter->drawPixmap( QPointF( deviceRect.x() / dpr, deviceRect.y() / dpr ), m_lookLabelPixmap );
    painter->restore();
    m_lookLabelDrawnText = m_lookLabelText;
}

//A scroll moves the viewport's pixels, label included: repaint so it stays in the corner
void GraphicsZoomView::scrollContentsBy(int dx, int dy)
{
    QGraphicsView::scrollContentsBy( dx, dy );
    if( !m_lookLabelText.isEmpty() ) viewport()->update();
}

//Reset the zoom to exact 100%
void GraphicsZoomView::resetZoom()
{
    //resetTransform(); //->kills anchor
    //Calculating this does not kill anchor -> latest anchor will be used
    qreal percentZoom = 100.0;
    qreal targetScale = (qreal)percentZoom / 100.0;
    qreal scaleFactor = targetScale / transform().m11();
    scale( scaleFactor, scaleFactor );
}

//Set white balance picker active
void GraphicsZoomView::setWbPickerActive(bool on)
{
    if( on )
    {
        m_pickerState = WbPicker;
        setPipetteCursor();
    }
    else
    {
        m_pickerState = NoPicker;
        viewport()->setCursor( Qt::OpenHandCursor );
    }
}

//Set bad pixel picker active
void GraphicsZoomView::setBpPickerActive(bool on)
{
    if( on )
    {
        m_pickerState = BpPicker;
        viewport()->setCursor( Qt::CrossCursor );
    }
    else
    {
        m_pickerState = NoPicker;
        viewport()->setCursor( Qt::OpenHandCursor );
    }
}

//Set cross cursor active
void GraphicsZoomView::setCrossCursorActive(bool on)
{
    if( on ) viewport()->setCursor( Qt::CrossCursor );
    else viewport()->setCursor( Qt::OpenHandCursor );
}

//Shortcut Zoom In
void GraphicsZoomView::shortCutZoomIn()
{
    //If disabled, do nothing
    if( !m_isZoomEnabled ) return;

    //else zoom
    setTransformationAnchor( QGraphicsView::AnchorUnderMouse) ;
    // Scale the view / do the zoom
    double scaleFactor = 1.5;
    // Zoom in
    scale( scaleFactor, scaleFactor );
}

//Shortcut Zoom Out
void GraphicsZoomView::shortCutZoomOut()
{
    //If disabled, do nothing
    if( !m_isZoomEnabled ) return;

    //else zoom
    setTransformationAnchor( QGraphicsView::AnchorUnderMouse );
    // Scale the view / do the zoom
    double scaleFactor = 1.5;
    // Zoom in
    scale( 1.0 / scaleFactor, 1.0 / scaleFactor );
}

//Methods for changing the cursor
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
void GraphicsZoomView::enterEvent(QEvent *event)
#else
void GraphicsZoomView::enterEvent(QEnterEvent *event)
#endif
{
    QGraphicsView::enterEvent(event);
    //viewport()->setCursor(QCursor(m_cursorPixmap,0,31));
}

//Mouse was pressed
void GraphicsZoomView::mousePressEvent(QMouseEvent *event)
{
    QGraphicsView::mousePressEvent(event);
    m_isMousePressed = true;
    //viewport()->setCursor(QCursor(m_cursorPixmap,0,31));
    if( m_pickerState == WbPicker )
    {
        //m_pickerState = false; //Needed for single click wb picking
        setPipetteCursor(); //Needed for wb picking until deactivation
        emit wbPicked( event->pos().x(), event->pos().y() );
    }
    else if( m_pickerState == BpPicker )
    {
        viewport()->setCursor( Qt::CrossCursor ); //Needed for bad pixel picking until deactivation
        emit bpPicked( event->pos().x(), event->pos().y() );
    }
}

//Mouse was released
void GraphicsZoomView::mouseReleaseEvent(QMouseEvent *event)
{
    m_isMousePressed = false;
    QGraphicsView::mouseReleaseEvent(event);
    //viewport()->setCursor(QCursor(m_cursorPixmap,0,31));

    //Needed for wb picking until deactivation
    if( m_pickerState == WbPicker )
    {
        setPipetteCursor();
    }
    //Needed for bad pixel picking until deactivation
    else if( m_pickerState == BpPicker )
    {
        viewport()->setCursor( Qt::CrossCursor );
    }
}

//The mousewheel event
void GraphicsZoomView::wheelEvent(QWheelEvent *event)
{
    //If disabled, do nothing
    if( !m_isZoomEnabled ) return;

    //else zoom
    setTransformationAnchor(QGraphicsView::AnchorUnderMouse);
    // Scale the view / do the zoom
    double scaleFactor = 1.05;
    if(event->angleDelta().y() > 0)
    {
        // Zoom in
        scale(scaleFactor, scaleFactor);
    }
    else if(event->angleDelta().y() < 0)
    {
        // Zooming out
        scale(1.0 / scaleFactor, 1.0 / scaleFactor);
    }
    else
    {
        //do nothing
    }
}

//Viewport paint, timed for the playback smoke telemetry; the paint itself is unchanged
void GraphicsZoomView::paintEvent(QPaintEvent *event)
{
    const preview_paint_timing::Scope timing;
    QGraphicsView::paintEvent(event);
    m_pixmapPaintedSerial = m_pixmapPendingSerial;   // r28: the pixmap handed over before this paint is on screen now
    playback_paint_credit::notePainted( m_pixmapPaintedSerial );   // r29 (adversary A1 on cf403dba): the conform tracker credits it now
    m_pixmapComposedPaint.notePaint( m_pixmapPaintedSerial );   // r30 (adversary A1 on 71104385): the gate's paint check; not inside a grab
}

//The shared preview paint sink, which also counts the GL viewport's and GL window's paints
GraphicsZoomView::PaintTiming GraphicsZoomView::paintTiming() const
{
    return preview_paint_timing::totals();
}

void GraphicsZoomView::resetPaintTiming()
{
    preview_paint_timing::reset();
}

//Show the wb picker icon as cursor
void GraphicsZoomView::setPipetteCursor()
{
    //Calc cursor here,to make it work when monitor changed on runtime to retina
    QPixmap cursorPixmap = QPixmap( ":/RetinaIMG/RetinaIMG/Actions-color-picker-icon.png" )
                                   .scaled( 32 * devicePixelRatio(),
                                            32 * devicePixelRatio(),
                                            Qt::KeepAspectRatio, Qt::SmoothTransformation);
    cursorPixmap.setDevicePixelRatio( devicePixelRatio() );
    viewport()->setCursor(QCursor(cursorPixmap,4,27));
}
