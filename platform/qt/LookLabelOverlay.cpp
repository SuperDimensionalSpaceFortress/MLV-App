/*!
 * \file LookLabelOverlay.cpp
 * \brief LOOK-FULLSCREEN-PARITY-1: the fullscreen look label's pixels (see header).
 */

#include "LookLabelOverlay.h"
#include "LookLabelPolicy.h"

#include <QColor>
#include <QFont>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QPainter>
#include <QPainterPath>
#include <QStringList>
#include <QtGlobal>

QFont lookLabelFont( int fontPx )
{
#ifdef Q_OS_WIN
    QFont font( QStringLiteral( "Segoe UI" ) );
#else
    QFont font = QFontDatabase::systemFont( QFontDatabase::GeneralFont );
#endif
    font.setPixelSize( fontPx );
    font.setWeight( QFont::DemiBold );
    return font;
}

namespace {

// PLAYBACK-INFO-LABEL-CPU-WORDING-1 r2 (adversary A3 on d651eccb): the label's one padding and line math, shared by the
// metrics-only size query (lookLabelOverlaySize) and the renderer, so the fit can measure without rasterising. `labelFont` is
// lookLabelFont( fontPx ).
struct LabelLayout
{
    LabelLayout( const QString &text, const QFont &labelFont, int fontPx )
        : font( labelFont ), metrics( font ),
          padX( qMax( 4, qRound( fontPx * 0.55 ) ) ), padY( qMax( 2, qRound( fontPx * 0.30 ) ) ),
          // LOOK-LABEL-PLAYBACK-INFO-1: one line per '\n' (the look line, then the playback-info lines), each right-aligned in
          // the widest line's width. One line is laid out exactly as before, so its pixels are unchanged.
          lines( text.split( QLatin1Char( '\n' ) ) ), lineStep( metrics.lineSpacing() )
    {
        for( const QString &line : lines ) textWidth = qMax( textWidth, metrics.horizontalAdvance( line ) );
        const int textHeight = metrics.height() + ( lines.size() - 1 ) * lineStep;
        size = QSize( textWidth + 2 * padX, textHeight + 2 * padY );
    }
    const QFont font;
    const QFontMetrics metrics;
    const int padX;
    const int padY;
    const QStringList lines;
    const int lineStep;
    int textWidth = 0;
    QSize size;
};

} // namespace

QSize lookLabelOverlaySize( const QString &text, int fontPx )
{
    if( text.isEmpty() || fontPx <= 0 ) return QSize();
    return LabelLayout( text, lookLabelFont( fontPx ), fontPx ).size;
}

QImage renderLookLabelOverlayImage( const QString &text, int fontPx )
{
    if( text.isEmpty() || fontPx <= 0 ) return QImage();

    const QFont font = lookLabelFont( fontPx );
    const LabelLayout layout( text, font, fontPx );
    const QFontMetrics &metrics = layout.metrics;
    const int padX = layout.padX;
    const int padY = layout.padY;
    const QStringList &lines = layout.lines;
    const int textWidth = layout.textWidth;
    const int lineStep = layout.lineStep;
    const QSize size = layout.size;

    QImage image( layout.size, QImage::Format_ARGB32_Premultiplied );
    image.fill( Qt::transparent );
    QPainter painter( &image );
    painter.setRenderHint( QPainter::Antialiasing, true );
    painter.setRenderHint( QPainter::TextAntialiasing, true );

    // The corner radius is the one-line label's, so a taller block keeps the same corners.
    const qreal radius = ( metrics.height() + 2 * padY ) * 0.28;
    QPainterPath backing;
    backing.addRoundedRect( QRectF( 0.5, 0.5, size.width() - 1.0, size.height() - 1.0 ), radius, radius );
    painter.fillPath( backing, QColor( 0, 0, 0, 140 ) );
    painter.setPen( QColor( 255, 255, 255, 40 ) );
    painter.drawPath( backing );

    painter.setFont( font );
    const int shadowDy = qMax( 1, fontPx / 20 );
    for( int i = 0; i < lines.size(); ++i )
    {
        const QString &line = lines.at( i );
        const int lineWidth = metrics.horizontalAdvance( line );
        const QRect textRect( padX + textWidth - lineWidth, padY + i * lineStep, lineWidth, metrics.height() );
        // A one-pixel shadow under the text: legible even where the backing meets a bright edge.
        painter.setPen( QColor( 0, 0, 0, 160 ) );
        painter.drawText( textRect.translated( 0, shadowDy ), Qt::AlignLeft | Qt::AlignVCenter, line );
        painter.setPen( QColor( 255, 255, 255, 235 ) );
        painter.drawText( textRect, Qt::AlignLeft | Qt::AlignVCenter, line );
    }
    painter.end();
    return image;
}

QImage renderLookLabelOverlayImageFitted( const QString &text, int fontPx, int maxWidthPx )
{
    // r2 (adversary A3 on d651eccb): each candidate height is measured from the metrics alone, so the label is rasterised once,
    // at the height the fit chose (the base rasterised once per cache change too).
    const int px = look_label::fittedFontPixels( fontPx, maxWidthPx, [&]( int candidate ) {
        return lookLabelOverlaySize( text, candidate ).width();
    } );
    // r2 pass 3 A2 (on 25898b43): a label still wider than maxWidthPx at the floor height is never drawn (look_label::labelFitsWidth),
    // so it is not rasterised either. The null image never replaces a cached label that differs only in its fit width
    // (look_label::commitLabelRaster), so the last drawable label survives a too-narrow surface.
    if( !look_label::labelFitsWidth( lookLabelOverlaySize( text, px ).width(), maxWidthPx ) ) return QImage();
    return renderLookLabelOverlayImage( text, px );
}
