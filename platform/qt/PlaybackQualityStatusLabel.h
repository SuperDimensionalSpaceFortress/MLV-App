#pragma once

#include <QLabel>
#include <QStatusBar>

class PlaybackQualityStatusLabel final : public QLabel
{
public:
    explicit PlaybackQualityStatusLabel( QStatusBar *bar )
        : QLabel( bar ), m_bar( bar )
    {
        connect( bar, &QStatusBar::messageChanged, this, [this] { syncVisibility(); } );
    }

    void setIndicatorVisible( bool enabled )
    {
        m_enabled = enabled;
        syncVisibility();
    }

private:
    void syncVisibility()
    {
        // A temporary QStatusBar message owns the normal widgets' space.
        // A playback refresh must not show this label again over that message.
        const bool showLabel = m_enabled && m_bar->currentMessage().isEmpty();
        if( isHidden() == showLabel )
            setVisible( showLabel );
    }

    QStatusBar *const m_bar;
    bool m_enabled = true;
};
