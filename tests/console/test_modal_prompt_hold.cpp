// ASYNC-UPDATER-1138-1: the startup update check finishes on the event loop, so its prompt could open on top of the Transcode
// and Import dialog and keep that dialog's result waiting. MainWindow cannot be built headless, so the hold is driven here
// with callbacks that append to a list, and its use is pinned in MainWindow.cpp.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/ModalPromptHold.h"

#include <QFile>
#include <QString>
#include <QTextStream>

#include <functional>
#include <string>
#include <vector>

namespace
{

using Order = std::vector<std::string>;

QString sourceText( const QString &relativePath )
{
    const QString path = repo_file_path( relativePath );
    QFile file( path );
    if( path.isEmpty() || !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
    QTextStream in( &file );
    return in.readAll();
}

// The function whose definition starts at the signature, to its closing brace at column 0.
QString functionText( const QString &source, const QString &signature )
{
    const int at = source.indexOf( signature );
    if( at < 0 ) return QString();
    const int end = source.indexOf( QStringLiteral( "\n}\n" ), at );
    return end > at ? source.mid( at, end - at ) : QString();
}

void runAll( const std::vector<std::function<void()>> &held )
{
    for( const auto &work : held ) work();
}

} // namespace

TEST(ModalPromptHold, APromptThatArrivesDuringTheDialogRunsAfterTheImport)
{
    ModalPromptHold hold;
    Order order;
    hold.begin();
    hold.runOrHold( [&order]() { order.push_back( "prompt" ); } );
    order.push_back( "dialog closed" );
    order.push_back( "import" );
    runAll( hold.end() );
    ASSERT_TRUE( order == ( Order{ "dialog closed", "import", "prompt" } ) );
}

TEST(ModalPromptHold, WithNoDialogOpenThePromptRunsAtOnce)
{
    ModalPromptHold hold;
    Order order;
    hold.runOrHold( [&order]() { order.push_back( "prompt" ); } );
    order.push_back( "next" );
    ASSERT_TRUE( order == ( Order{ "prompt", "next" } ) );
    ASSERT_TRUE( hold.end().empty() );
}

TEST(ModalPromptHold, HeldWorkKeepsItsOrderAndRunsOnce)
{
    ModalPromptHold hold;
    Order order;
    hold.begin();
    hold.runOrHold( [&order]() { order.push_back( "first" ); } );
    hold.runOrHold( [&order]() { order.push_back( "second" ); } );
    ASSERT_TRUE( order.empty() );
    // Work that comes back to the hold while the held work runs is not held again: the dialog is gone.
    hold.runOrHold( [&order, &hold]() { hold.runOrHold( [&order]() { order.push_back( "third" ); } ); } );
    runAll( hold.end() );
    ASSERT_TRUE( order == ( Order{ "first", "second", "third" } ) );
    ASSERT_TRUE( hold.end().empty() );

    // A second dialog holds again.
    hold.begin();
    hold.runOrHold( [&order]() { order.push_back( "fourth" ); } );
    ASSERT_EQ( order.size(), static_cast<size_t>( 3 ) );
    runAll( hold.end() );
    ASSERT_EQ( order.size(), static_cast<size_t>( 4 ) );
}

TEST(ModalPromptHold, HeldWorkReadsItsConditionsWhenItRuns)
{
    ModalPromptHold hold;
    Order order;
    int generation = 0;
    const int captured = generation;
    hold.begin();
    hold.runOrHold( [&order, &generation, captured]() {
        if( captured != generation ) return;
        order.push_back( "prompt" );
    } );
    ++generation;
    runAll( hold.end() );
    ASSERT_TRUE( order.empty() );
}

TEST(ModalPromptHoldWiring, TheTranscodeDialogHoldsPromptsUntilItsFilesAreImported)
{
    const QString body = functionText( sourceText( QStringLiteral( "platform/qt/MainWindow.cpp" ) ),
                                       QStringLiteral( "void MainWindow::on_actionTranscodeAndImport_triggered(" ) );
    ASSERT_TRUE( !body.isEmpty() );
    const int begin = body.indexOf( QStringLiteral( "m_modalPromptHold.begin();" ) );
    // The release is a scope guard, so it runs after the last statement and on every other way out.
    const int guard = body.indexOf( QStringLiteral( "qScopeGuard(" ) );
    const int release = body.indexOf( QStringLiteral( "m_modalPromptHold.end() ) m_lookAssistPump.runOrHold( work );" ) );
    const int exec = body.indexOf( QStringLiteral( "pTranscode->exec();" ) );
    const int import = body.indexOf( QStringLiteral( "openMlvSet( list );" ) );
    ASSERT_TRUE( begin >= 0 && guard > begin && release > guard && exec > release && import > exec );
}

TEST(ModalPromptHoldWiring, TheWholeUpdateCompletionGoesThroughTheHold)
{
    const QString body = functionText( sourceText( QStringLiteral( "platform/qt/MainWindow.cpp" ) ),
                                       QStringLiteral( "void MainWindow::updateCheck(" ) );
    ASSERT_TRUE( !body.isEmpty() );
    const int completion = body.indexOf( QStringLiteral( "&Updater::checkFinished" ) );
    ASSERT_TRUE( completion >= 0 );
    const int hold = body.indexOf( QStringLiteral( "m_modalPromptHold.runOrHold(" ), completion );
    const int pump = body.indexOf( QStringLiteral( "m_lookAssistPump.runOrHold(" ), completion );
    const int conditions = body.indexOf( QStringLiteral( "if( m_manualUpdateDialogOpen || gen != m_updateCheckGeneration ) return;" ), completion );
    const int focusPixels = body.indexOf( QStringLiteral( "checkFocusPixelUpdate();" ), completion );
    ASSERT_TRUE( hold > completion && pump > hold && conditions > pump && focusPixels > conditions );
}

TEST(ModalPromptHoldWiring, TheStartupResultIsHandedToTheUpdateDialog)
{
    const QString source = sourceText( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    const QString automatic = functionText( source, QStringLiteral( "void MainWindow::updateCheck(" ) );
    ASSERT_TRUE( automatic.contains( QStringLiteral( "if( available ) showUpdateDialog( found, downloadUrl );" ) ) );
    // The menu entry has no result to hand over: its dialog makes its own request.
    const QString manual = functionText( source, QStringLiteral( "void MainWindow::on_actionCheckForUpdates_triggered(" ) );
    ASSERT_TRUE( manual.contains( QStringLiteral( "showUpdateDialog( Updater::ChangeLog(), QString() );" ) ) );
    const QString shared = functionText( source, QStringLiteral( "void MainWindow::showUpdateDialog(" ) );
    const int handed = shared.indexOf( QStringLiteral( "dialog.setFinishedResult( found, downloadUrl );" ) );
    const int exec = shared.indexOf( QStringLiteral( "dialog.exec();" ) );
    ASSERT_TRUE( handed >= 0 && exec > handed );
    ASSERT_TRUE( shared.contains( QStringLiteral( "set.setValue( \"lastUpdateCheck\", QDate::currentDate().toString() );" ) ) );
    // The dialog gives the result to its own checker, which is what test_updater_async.cpp drives.
    ASSERT_TRUE( sourceText( QStringLiteral( "platform/qt/Updater/updaterUI/cupdaterdialog.cpp" ) )
                     .contains( QStringLiteral( "_updater.setFinishedResult( found, downloadUrl );" ) ) );
}
