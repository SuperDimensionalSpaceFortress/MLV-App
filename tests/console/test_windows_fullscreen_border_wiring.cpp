// WINDOWS-FULLSCREEN-HDR-BORDER-1: wiring/contract pins for QWindowsWindow::setHasBorderInFullScreen
// on Windows Qt 6 so fullscreen OpenGL viewports remain DWM-composited instead of promoting
// to exclusive fullscreen (which disables Windows HDR and blanks monitors). MainWindow.cpp needs
// the full GUI build, so call sites and guards are pinned as source text, mirroring
// test_playback_fullscreen_ui_wiring.cpp and test_viewer_idle_wiring.cpp.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QFile>
#include <QString>
#include <QTextStream>

namespace
{

QString readRepoFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stream.readAll();
}

QString functionBody(const QString & source, const QString & signature, const QString & nextSignature)
{
    const int at = source.indexOf(signature);
    const int next = source.indexOf(nextSignature, at);
    if (at < 0 || next <= at) return QString();
    return source.mid(at, next - at);
}

QString functionBodyToBrace(const QString & source, const QString & signature)
{
    const int start = source.indexOf(signature);
    if (start < 0) return QString();
    const int end = source.indexOf(QStringLiteral("\n}\n"), start);
    if (end <= start) return QString();
    return source.mid(start, end - start);
}

} // namespace

TEST(WindowsFullscreenBorderWiring, PurePolicyHeaderDefinesEnvKillSwitchAndReusesPlaybackEnvFlags)
{
    const QString policy = readRepoFile(QStringLiteral("platform/qt/WindowsFullscreenBorderPolicy.h"));
    ASSERT_FALSE(policy.isEmpty());
    ASSERT_TRUE(policy.contains(QStringLiteral("#include \"PlaybackEnvFlags.h\"")));
    ASSERT_TRUE(policy.contains(QStringLiteral("MLVAPP_WINDOWS_FULLSCREEN_BORDER")));
    ASSERT_TRUE(policy.contains(QStringLiteral("kDefaultEnabled = true")));
    // Pure header: console_tests compiles without QtGui/QtWidgets/QPA headers.
    ASSERT_FALSE(policy.contains(QStringLiteral("qplatformwindow_p.h")));
    ASSERT_FALSE(policy.contains(QStringLiteral("<QWindow>")));
    ASSERT_FALSE(policy.contains(QStringLiteral("<QWidget>")));
}

TEST(WindowsFullscreenBorderWiring, MlvAppProEnablesGuiPrivateOnlyOnWindowsQt6AndListsPolicyHeader)
{
    const QString pro = readRepoFile(QStringLiteral("platform/qt/MLVApp.pro"));
    ASSERT_TRUE(pro.contains(QStringLiteral("win32:greaterThan(QT_MAJOR_VERSION, 5): QT += gui-private")));
    ASSERT_TRUE(pro.contains(QStringLiteral("WindowsFullscreenBorderPolicy.h")));
}

TEST(WindowsFullscreenBorderWiring, MainWindowGuardedPrivateIncludeAndNativeHelper)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral("#include \"WindowsFullscreenBorderPolicy.h\"")));

    const int qpaAt = source.indexOf(QStringLiteral("#include <qpa/qplatformwindow_p.h>"));
    ASSERT_TRUE(qpaAt >= 0);
    const int guardAt = source.lastIndexOf(
        QStringLiteral("#if defined(Q_OS_WIN) && QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)"), qpaAt);
    const int endAt = source.indexOf(QStringLiteral("#endif"), qpaAt);
    ASSERT_TRUE(guardAt >= 0);
    ASSERT_TRUE(endAt > qpaAt);
    ASSERT_TRUE(source.indexOf(QStringLiteral("#endif"), guardAt) == endAt);

    const QString helper = functionBodyToBrace(
        source, QStringLiteral("static void applyWindowsFullscreenBorderPreference( QWidget *windowWidget )"));
    ASSERT_FALSE(helper.isEmpty());
    ASSERT_TRUE(helper.contains(QStringLiteral("windows_fullscreen_border::kEnvVarName")));
    ASSERT_TRUE(helper.contains(QStringLiteral("windows_fullscreen_border::evaluate(")));
    ASSERT_TRUE(helper.contains(QStringLiteral("topLevel->winId()")));
    ASSERT_TRUE(helper.contains(QStringLiteral("nativeInterface<QNativeInterface::Private::QWindowsWindow>()")));
    ASSERT_TRUE(helper.contains(QStringLiteral("setHasBorderInFullScreen( decision.enabled )")));
    // Non-Windows / Qt5 branch must suppress unused parameter warnings under -Wall -Wextra.
    ASSERT_TRUE(helper.contains(QStringLiteral("Q_UNUSED( windowWidget )")));
}

TEST(WindowsFullscreenBorderWiring, FullscreenSlotAppliesBorderPreferenceBeforeShowFullScreen)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString slot = functionBody(source,
        QStringLiteral("void MainWindow::on_actionFullscreen_triggered( bool checked )"),
        QStringLiteral("void MainWindow::exportHandler( void )"));
    ASSERT_FALSE(slot.isEmpty());

    const QString call = QStringLiteral("applyWindowsFullscreenBorderPreference( this );");
    const int callAt = slot.indexOf(call);
    const int showFsAt = slot.indexOf(QStringLiteral("this->showFullScreen();"));
    ASSERT_TRUE(callAt >= 0);
    ASSERT_TRUE(showFsAt > callAt);
    // Called exactly once across MainWindow.cpp (outside its own definition).
    ASSERT_EQ(1, int(source.count(call)));
}
