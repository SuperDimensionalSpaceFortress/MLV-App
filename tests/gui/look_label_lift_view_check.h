// PLAYER-FULLSCREEN-CONTROL-BAR-LABEL-LIFT-1 r2 (sol r1 hardening, opus key3 LOOK-LABEL-BAR-LIFT-VIEW-BEHAVIOUR-TEST-1, fable r1 F2):
// a behavioural test of GraphicsZoomView::setLookLabelBarShown. It drives the real view (show, hide, show) and reads back where
// the view places its label, which viewport rects the transition repainted, and whether a label change stored without a paint
// (the owed debt) was paid. The source-text pins in test_look_label_policy.cpp survive an early return in the setter and the
// deletion of the two lines that clear the debt; this test does not.
//
// Header-only so a focused runner can drive the same checks; GuiSmokeTest::lookLabelLift_viewDrivesTheBarTransition calls run().
#ifndef LOOK_LABEL_LIFT_VIEW_CHECK_H
#define LOOK_LABEL_LIFT_VIEW_CHECK_H

#include <QCoreApplication>
#include <QPaintEvent>
#include <QRegion>
#include <QtTest>

#include "../../platform/qt/FullscreenControlBarPolicy.h"
#include "../../platform/qt/GraphicsZoomView.h"
#include "../../platform/qt/LookLabelPolicy.h"

namespace look_label_lift_view_check
{

// The real view, with read access to the state the setter changes and a record of the viewport regions painted.
class ProbeView : public GraphicsZoomView
{
public:
    QRegion painted;
    int paints = 0;

    bool owed() const { return m_lookLabelPaintOwed; }
    QRect owedRect() const { return m_lookLabelOwedRect; }
    bool barShown() const { return m_lookLabelBarShown; }
    QSize pixmapSize() const { return m_lookLabelPixmap.size(); }
    QSize deviceSize() const
    {
        const qreal dpr = viewport()->devicePixelRatioF();
        return QSize( qRound( viewport()->width() * dpr ), qRound( viewport()->height() * dpr ) );
    }
    int fontPx() const { return look_label::fontPixels( deviceSize().height(), look_label::activeSizePreset() ); }
    // Where the view places its label now, device pixels (the rect both of its placers draw at).
    QRect placedDeviceRect() const { return lookLabelDeviceRect( deviceSize(), fontPx() ); }
    // The same, in the viewport's logical pixels as repainted (refreshLookLabelPixmap's widened rect).
    QRect placedLogicalRect() { return refreshLookLabelPixmap(); }
    void clearPaints()
    {
        painted = QRegion();
        paints = 0;
    }

protected:
    bool viewportEvent( QEvent *event ) override
    {
        if( event->type() == QEvent::Paint )
        {
            painted += static_cast<QPaintEvent *>( event )->region();
            ++paints;
        }
        return GraphicsZoomView::viewportEvent( event );
    }
};

inline bool covers( const QRegion &painted, const QRect &rect )
{
    return !rect.isEmpty() && ( QRegion( rect ) - painted ).isEmpty();
}

inline void flushPaints( ProbeView &view )
{
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();
    view.clearPaints();
}

inline void run()
{
    look_label::setActiveSizePreset( look_label::SizePreset::Medium );
    ProbeView view;
    view.resize( 960, 540 );
    view.show();
    QVERIFY( QTest::qWaitForWindowExposed( &view ) );

    view.setLookLabel( QStringLiteral( "Look: Cinematic" ), true );
    QVERIFY( !view.owed() );
    QVERIFY( !view.barShown() );
    const QSize device = view.deviceSize();
    QVERIFY( !device.isEmpty() );
    QVERIFY( !view.pixmapSize().isEmpty() );
    const int margin = look_label::marginPixels( view.fontPx() );
    const fullscreen_bar::Layout bar = fullscreen_bar::layoutFor( device );
    QVERIFY( !bar.bar.isEmpty() );
    const QRect flat = look_label::overlayRect( device, view.pixmapSize(), margin );
    QCOMPARE( view.placedDeviceRect(), flat );
    QVERIFY( flat.intersects( bar.bar ) );   // the defect: unlifted, the label lies under the shown bar
    const QRect flatLogical = view.placedLogicalRect();
    QVERIFY( !flatLogical.isEmpty() );
    flushPaints( view );

    // Show: the label rises by exactly the bar's height, one margin above the bar, and both rects are repainted.
    view.setLookLabelBarShown( true );
    QVERIFY( view.barShown() );
    const QRect lifted = view.placedDeviceRect();
    QCOMPARE( lifted, flat.translated( 0, -bar.bar.height() ) );
    QCOMPARE( lifted.bottom() + 1 + margin, bar.bar.top() );
    QVERIFY( !lifted.intersects( bar.bar ) );
    QVERIFY( !view.owed() );
    QVERIFY( view.owedRect().isEmpty() );
    const QRect liftedLogical = view.placedLogicalRect();
    QVERIFY( liftedLogical != flatLogical );
    QTRY_VERIFY( view.paints > 0 );
    QVERIFY( covers( view.painted, flatLogical ) );
    QVERIFY( covers( view.painted, liftedLogical ) );
    flushPaints( view );

    // A repeat show changes nothing and paints nothing of its own.
    view.setLookLabelBarShown( true );
    QCOMPARE( view.placedDeviceRect(), lifted );

    // Hide: back in the old corner exactly, both rects repainted.
    flushPaints( view );
    view.setLookLabelBarShown( false );
    QVERIFY( !view.barShown() );
    QCOMPARE( view.placedDeviceRect(), flat );
    QTRY_VERIFY( view.paints > 0 );
    QVERIFY( covers( view.painted, liftedLogical ) );
    QVERIFY( covers( view.painted, flatLogical ) );
    flushPaints( view );

    // Owed debt, label cleared: a clear stored without a paint (repaintNow false) leaves its old rect owed. The next show pays it:
    // the debt is cleared and the old rect repainted, although the view now has no label.
    view.setLookLabel( QString(), false );
    QVERIFY( view.owed() );
    QCOMPARE( view.owedRect(), flatLogical );
    flushPaints( view );
    view.setLookLabelBarShown( true );
    QVERIFY( view.barShown() );
    QVERIFY( !view.owed() );
    QVERIFY( view.owedRect().isEmpty() );
    QTRY_VERIFY( view.paints > 0 );
    QVERIFY( covers( view.painted, flatLogical ) );
    flushPaints( view );

    // Owed debt, label set while the bar is shown: stored without a paint, it owes its lifted rect. The hide pays it and paints
    // the label's corner rect too.
    view.setLookLabel( QStringLiteral( "Look: Cinematic" ), false );
    QVERIFY( view.owed() );
    QCOMPARE( view.owedRect(), liftedLogical );
    QCOMPARE( view.placedDeviceRect(), lifted );
    flushPaints( view );
    view.setLookLabelBarShown( false );
    QVERIFY( !view.owed() );
    QVERIFY( view.owedRect().isEmpty() );
    QCOMPARE( view.placedDeviceRect(), flat );
    QTRY_VERIFY( view.paints > 0 );
    QVERIFY( covers( view.painted, liftedLogical ) );
    QVERIFY( covers( view.painted, flatLogical ) );
    flushPaints( view );

    // A handed-over frame waiting for its paint: the show repaints the whole viewport (that paint is credited as the frame's).
    view.notePixmapPresentSerial( 7 );
    QVERIFY( view.pixmapPaintPendingForSerial( 7 ) );
    view.setLookLabelBarShown( true );
    QCOMPARE( view.placedDeviceRect(), lifted );
    QVERIFY( !view.owed() );
    QTRY_VERIFY( view.paints > 0 );
    QVERIFY( covers( view.painted, view.viewport()->rect() ) );
}

} // namespace look_label_lift_view_check

#endif // LOOK_LABEL_LIFT_VIEW_CHECK_H
