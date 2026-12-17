#pragma once

#include <QHBoxLayout>
#include <QLabel>
#include <QStatusBar>

// A QStatusBar message hides every normal widget. Showing the quality
// label again during that message paints it directly over the message.
// Reserve the left edge for FPS and give the message and normal details
// mutually exclusive space. Keep Qt in charge of timeouts and ownership.
inline void installPlaybackStatusStrip( QStatusBar *bar, QLabel *fps, QLabel *frame,
                                        QLabel *debayer, QLabel *quality )
{
    auto *strip = new QWidget( bar );
    auto *row = new QHBoxLayout( strip );
    row->setContentsMargins( 0, 0, 0, 0 );
    row->addWidget( fps );

    auto *details = new QWidget( strip );
    auto *fields = new QHBoxLayout( details );
    fields->setContentsMargins( 0, 0, 0, 0 );
    fields->addWidget( frame );
    fields->addWidget( debayer );
    fields->addWidget( quality );
    fields->addStretch();
    row->addWidget( details, 1 );

    auto *notice = new QLabel( strip );
    notice->setTextFormat( Qt::PlainText );
    notice->setSizePolicy( QSizePolicy::Ignored, QSizePolicy::Preferred );
    row->addWidget( notice, 1 );
    const auto update = [details, notice]( const QString &text ) {
        details->setVisible( text.isEmpty() );
        notice->setText( text );
        notice->setToolTip( text );
        notice->setVisible( !text.isEmpty() );
    };
    QObject::connect( bar, &QStatusBar::messageChanged, strip, update );
    update( bar->currentMessage() );
    bar->insertPermanentWidget( 0, strip, 1 );
}
