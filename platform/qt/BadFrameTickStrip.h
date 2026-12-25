#ifndef BADFRAMETICKSTRIP_H
#define BADFRAMETICKSTRIP_H

// PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1: a transparent strip laid over the position slider. It paints one tick per
// bad frame (positions from BadFramePlaybackPolicy::tickPositions) and shades the frames outside an active cut
// (BadFramePlaybackPolicy::cutShadeSpans). It takes no input: every click reaches the slider underneath.

#include "BadFramePlaybackPolicy.h"

#include <QColor>
#include <QPainter>
#include <QWidget>

#include <vector>

class BadFrameTickStrip : public QWidget
{
public:
    explicit BadFrameTickStrip( QWidget *slider )
        : QWidget( slider )
    {
        setAttribute( Qt::WA_TransparentForMouseEvents );
        setAttribute( Qt::WA_NoSystemBackground );
        setFocusPolicy( Qt::NoFocus );
    }

    // Recomputes from the bad-frame list and the 1-based inclusive cut, and follows the slider's size.
    void update( const std::vector<uint64_t> &badFrames, uint64_t totalFrames, uint64_t cutIn1, uint64_t cutOut1 )
    {
        QWidget *slider = parentWidget();
        if( slider ) setGeometry( slider->rect() );
        m_ticks = BadFramePlaybackPolicy::tickPositions( badFrames, totalFrames, width() );
        m_shade = BadFramePlaybackPolicy::cutShadeSpans( cutIn1, cutOut1, totalFrames, width() );
        setVisible( !m_ticks.empty() || !m_shade.empty() );
        QWidget::update();
    }

protected:
    void paintEvent( QPaintEvent * ) override
    {
        QPainter painter( this );
        for( const BadFramePlaybackPolicy::ShadeSpan &span : m_shade )
        {
            painter.fillRect( span.x0, 0, span.x1 - span.x0, height(), QColor( 0, 0, 0, 110 ) );
        }
        painter.setPen( QColor( 230, 60, 50 ) );
        const int tickHeight = qMax( 3, height() / 3 );
        for( int x : m_ticks )
        {
            painter.drawLine( x, height() - tickHeight, x, height() - 1 );
        }
    }

private:
    std::vector<int> m_ticks;
    std::vector<BadFramePlaybackPolicy::ShadeSpan> m_shade;
};

#endif // BADFRAMETICKSTRIP_H
