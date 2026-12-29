// HUB-VM-NO-LOCAL-PLAYBACK-1 (owner objection 2026-10-11): no MLVApp GUI or playback start on the hub VM (Virtual-Ten, a
// guest on Ultra-Magnus) -- since r3 the ordinary interactive launch included. RED fixtures per surface:
//   1. the pure decision (HubHostPlaybackGuard.h): hub host refused, venue host / developer machine allowed, the CI-fixture
//      override honoured only in its exact, untrimmed spelling; every start that constructs a MainWindow is guarded, only
//      --batch / --trim-mlv without an automation request are not;
//   2. the wiring in main.cpp (needs a full GUI build, so the source is read as text, as the other *_wiring tests do): the
//      refusal sits in main() BEFORE the run-scoped settings store and before any window, covers the ordinary launch, and
//      sits at the top of both automation entry functions.
// Nothing here launches the app.
// The host list is pinned to tools/profiling/dual-venue/hub-hosts.json by tools/repo_hygiene/test_hub_vm_no_local_playback.py.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QByteArray>
#include <QFile>
#include <QString>
#include <QStringList>
#include <QTextStream>

#include "../../platform/qt/HubHostPlaybackGuard.h"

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

QByteArray noOverride() { return QByteArray(); }
QByteArray fixtureOverride() { return QByteArray("CI_FIXTURE_ONLY"); }

} // namespace

TEST(HubHostPlaybackGuard, TheHubVmIsRefusedAnyCase)
{
    ASSERT_TRUE(hub_host_playback_guard::refuses(QStringLiteral("VIRTUAL-TEN"), noOverride()));
    ASSERT_TRUE(hub_host_playback_guard::refuses(QStringLiteral("virtual-ten"), noOverride()));
    ASSERT_TRUE(hub_host_playback_guard::refuses(QStringLiteral("  Virtual-Ten \r\n"), noOverride()));
}

TEST(HubHostPlaybackGuard, VenuesAndOtherMachinesAreNotRefused)
{
    ASSERT_FALSE(hub_host_playback_guard::refuses(QStringLiteral("BACHELOR"), noOverride()));
    ASSERT_FALSE(hub_host_playback_guard::refuses(QStringLiteral("ULTRA-MAGNUS"), noOverride()));
    ASSERT_FALSE(hub_host_playback_guard::refuses(QStringLiteral("DESKTOP-ABC123"), noOverride()));
    ASSERT_FALSE(hub_host_playback_guard::refuses(QString(), noOverride()));
    // Whole-name match: a name that merely contains the hub's is not the hub.
    ASSERT_FALSE(hub_host_playback_guard::refuses(QStringLiteral("VIRTUAL-TEN-2"), noOverride()));
    ASSERT_FALSE(hub_host_playback_guard::refuses(QStringLiteral("MY-VIRTUAL-TEN"), noOverride()));
}

// PLAYBACK-SUMMARY-SELF-DESCRIBING-1: the label the run identity record prints for this host. The table is pinned to venues.json by
// tools/repo_hygiene/test_hub_vm_no_local_playback.py.
TEST(HubHostPlaybackGuard, TheHostLabelNamesAVenueOrTheHubAndNeverEchoesTheName)
{
    using hub_host_playback_guard::hostLabel;
    const struct { const char * name; const char * label; } rows[] = {
        { "BACHELOR", "bachelor" }, { "bachelor", "bachelor" }, { "  BaChElOr \r\n", "bachelor" },
        { "ULTRA-MAGNUS", "ultra-magnus" }, { "Ultra-Magnus", "ultra-magnus" }, { "\tultra-magnus ", "ultra-magnus" },
        { "VIRTUAL-TEN", "hub" }, { " virtual-ten ", "hub" },
        { "", "unknown" }, { "  \t\r\n", "unknown" },
        // whole names only
        { "BACHELOR-2", "other" }, { "MY-BACHELOR", "other" }, { "ULTRA MAGNUS", "other" }, { "VIRTUAL-TEN-2", "other" },
    };
    for (const auto & row : rows)
        ASSERT_EQ(std::string(row.label), hostLabel(QString::fromLatin1(row.name)).toStdString());
    ASSERT_EQ(std::string("unknown"), hostLabel(QString()).toStdString());
    // an unknown machine's name reaches no part of the label
    for (const char * name : { "DESKTOP-ABC123", "bachelor=1", "hub", "PC-MINI2 session=9", "%1" })
        ASSERT_EQ(std::string("other"), hostLabel(QString::fromLatin1(name)).toStdString());
}

// r3 (sol key on 75e72feb): a process started on ULTRA-MAGNUS with COMPUTERNAME=BACHELOR logged host=bachelor. The record's host is
// the operating system's name; an environment that names another machine makes it unknown.
TEST(HubHostPlaybackGuard, ARecordNeverTakesItsHostFromTheEnvironment)
{
    const struct { const char * os; const char * env; const char * label; } rows[] = {
        // two different names, venue or not, in either direction
        { "ULTRA-MAGNUS", "BACHELOR", "unknown" }, { "BACHELOR", "ULTRA-MAGNUS", "unknown" },
        { "BACHELOR", "PC-MINI2 session=9", "unknown" }, { "DESKTOP-ABC123", "BACHELOR", "unknown" },
        { "VIRTUAL-TEN", "BACHELOR", "unknown" }, { "BACHELOR", "VIRTUAL-TEN", "unknown" },
        { "DESKTOP-ABC123", "DESKTOP-DEF456", "unknown" }, { "BACHELOR", "BACHELOR-2", "unknown" },
        // the same name, also in another letter case or padded
        { "BACHELOR", "BACHELOR", "bachelor" }, { "ULTRA-MAGNUS", "ULTRA-MAGNUS", "ultra-magnus" },
        { "Ultra-Magnus", "ULTRA-MAGNUS", "ultra-magnus" }, { " bachelor\r\n", "\tBACHELOR ", "bachelor" },
        { "Virtual-Ten", "VIRTUAL-TEN", "hub" }, { "Desktop-Abc123", "DESKTOP-ABC123", "other" },
        // environment blank: the operating system's name stands alone
        { "BACHELOR", "", "bachelor" }, { "Ultra-Magnus", " \t\r\n", "ultra-magnus" }, { "DESKTOP-ABC123", "", "other" },
        // operating system name blank: the environment is never used in its place
        { "", "BACHELOR", "unknown" }, { "  ", "ULTRA-MAGNUS", "unknown" }, { "", "VIRTUAL-TEN", "unknown" },
        // both blank
        { "", "", "unknown" }, { " \r\n", "\t", "unknown" },
    };
    for (const auto & row : rows)
        ASSERT_EQ(std::string(row.os) + "|" + row.env + "|" + row.label,
                  std::string(row.os) + "|" + row.env + "|"
                      + hub_host_playback_guard::recordHostLabel(QString::fromLatin1(row.os), QByteArray(row.env)).toStdString());
}

TEST(HubHostPlaybackGuard, OnlyTheExactFixtureOverrideLiftsTheRefusal)
{
    ASSERT_FALSE(hub_host_playback_guard::refuses(QStringLiteral("VIRTUAL-TEN"), fixtureOverride()));
    // Untrimmed, as the launcher guards (-cne) and the lane lint (-ceq) compare: a padded value is not the override.
    ASSERT_TRUE(hub_host_playback_guard::refuses(QStringLiteral("VIRTUAL-TEN"), QByteArray(" CI_FIXTURE_ONLY ")));
    ASSERT_TRUE(hub_host_playback_guard::refuses(QStringLiteral("VIRTUAL-TEN"), QByteArray("CI_FIXTURE_ONLY\n")));
    // A truthy-looking value is NOT the override (an inherited MLVAPP_*=1 habit must not open the guard).
    ASSERT_TRUE(hub_host_playback_guard::refuses(QStringLiteral("VIRTUAL-TEN"), QByteArray("1")));
    ASSERT_TRUE(hub_host_playback_guard::refuses(QStringLiteral("VIRTUAL-TEN"), QByteArray("true")));
    ASSERT_TRUE(hub_host_playback_guard::refuses(QStringLiteral("VIRTUAL-TEN"), QByteArray("ci_fixture_only")));
}

TEST(HubHostPlaybackGuard, TheRefusalIsTypedAndNamesTheVenueRoute)
{
    const QString message = hub_host_playback_guard::refusalMessage(QStringLiteral("VIRTUAL-TEN"));
    ASSERT_TRUE(message.contains(QStringLiteral("HUB_VM_LOCAL_PLAYBACK_REFUSED")));
    ASSERT_TRUE(message.contains(QStringLiteral("VIRTUAL-TEN")));
    ASSERT_TRUE(message.contains(QStringLiteral("venue")));
    ASSERT_NE(0, hub_host_playback_guard::kRefusalExitCode);
}

// INAPP-BATCH-SPLIT-C-GUI-1 r10 (adversary 3f4120a7 A2, the json's input): MLVApp --batch --help --log --receipt-parity
// is batch help whose log file is named "--receipt-parity". main() dispatches --batch (and --trim-mlv) first, so the word
// is data: no parity mode, no automation request, and the hub guard does not apply to that headless start.
TEST(HubHostPlaybackGuard, AParityWordInABatchOrTrimStartIsData)
{
    const char *batchHelp[] = { "MLVApp", "--batch", "--help", "--log", "--receipt-parity" };
    ASSERT_FALSE(hub_host_playback_guard::receiptParityRequested(5, batchHelp));
    ASSERT_FALSE(hub_host_playback_guard::startIsGuarded(true, false,
                                                         hub_host_playback_guard::receiptParityRequested(5, batchHelp)));
    const char *wordFirst[] = { "MLVApp", "--log", "--receipt-parity", "--batch", "--help" };
    ASSERT_FALSE(hub_host_playback_guard::receiptParityRequested(5, wordFirst));
    const char *trim[] = { "MLVApp", "--trim-mlv", "--out", "--receipt-parity" };
    ASSERT_FALSE(hub_host_playback_guard::receiptParityRequested(4, trim));
    // the parity run itself is still recognised, and guarded
    const char *parity[] = { "MLVApp", "--receipt-parity", "--input", "C:/c/A" };
    ASSERT_TRUE(hub_host_playback_guard::receiptParityRequested(4, parity));
    const char *none[] = { "MLVApp", "--input", "C:/c/A" };
    ASSERT_FALSE(hub_host_playback_guard::receiptParityRequested(3, none));
}

// GUI-SMOKE-SKIPS-UPDATE-CHECK-1 (adversary 31337961 A1, 906dbbc6 A1): Qt takes these options and their values out of
// argv when the application is built. A word that is such a value is not the mode, so main() reads the same answer before
// and after: "-qwindowtitle --receipt-parity" is an ordinary window, which keeps its update check.
TEST(HubHostPlaybackGuard, AParityWordThatIsAQtOptionsValueIsNotTheMode)
{
    for (const char *option : {"-qwindowtitle", "--qwindowtitle", "-qwindowgeometry", "-qwindowicon", "-platform",
                               "-platformpluginpath", "-platformtheme", "-plugin", "-session", "-style", "-stylesheet"})
    {
        const char *value[] = { "MLVApp", option, "--receipt-parity" };
        ASSERT_FALSE(hub_host_playback_guard::receiptParityRequested(3, value));
        const char *afterIt[] = { "MLVApp", option, "x", "--receipt-parity" };
        ASSERT_TRUE(hub_host_playback_guard::receiptParityRequested(4, afterIt));
    }
    // A value written onto the option takes no word, nor does an option without one.
    const char *attached[] = { "MLVApp", "-style=fusion", "--receipt-parity" };
    ASSERT_TRUE(hub_host_playback_guard::receiptParityRequested(3, attached));
    const char *bare[] = { "MLVApp", "-reverse", "--receipt-parity" };
    ASSERT_TRUE(hub_host_playback_guard::receiptParityRequested(3, bare));
    // The first option takes the second as its value, which leaves the word to the application.
    const char *twice[] = { "MLVApp", "-style", "-style", "--receipt-parity" };
    ASSERT_TRUE(hub_host_playback_guard::receiptParityRequested(4, twice));
}

// r10 A2 wiring: main.cpp's raw scan is that decision, so automationRun, normal_gui and the dispatch all read it.
TEST(HubHostPlaybackGuard, MainReadsTheParityWordThroughTheBatchAwareDecision)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/main.cpp"));
    const int at = source.indexOf(QStringLiteral("static bool hasReceiptParityFlag(int argc, char *argv[])"));
    ASSERT_TRUE(at >= 0);
    const QString body = source.mid(at, source.indexOf(QLatin1Char('}'), at) - at);
    ASSERT_TRUE(body.contains(QStringLiteral("hub_host_playback_guard::receiptParityRequested(argc, argv)")));
    ASSERT_FALSE(body.contains(QStringLiteral("strcmp")));
}

TEST(HubHostPlaybackGuard, MainRefusesBeforeTheSettingsStoreAndBeforeAnyWindow)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/main.cpp"));
    const int mainAt = source.indexOf(QStringLiteral("int main(int argc, char *argv[])"));
    ASSERT_TRUE(mainAt >= 0);
    const QString mainBody = source.mid(mainAt);

    const int refuseAt = mainBody.indexOf(QStringLiteral(
        "if (hub_host_playback_guard::startIsGuarded(hasBatchFlag(argc, argv), hasTrimMlvFlag(argc, argv), automationRun)"));
    const int isolateAt = mainBody.indexOf(QStringLiteral("automation_settings::isolate("));
    const int appAt = mainBody.indexOf(QStringLiteral("MyApplication a(argc, argv);"));
    const int normalGuiAt = mainBody.indexOf(QStringLiteral("/* Normal GUI mode"));
    ASSERT_TRUE(refuseAt >= 0);
    ASSERT_TRUE(isolateAt > refuseAt);
    ASSERT_TRUE(appAt > refuseAt);
    ASSERT_TRUE(normalGuiAt > refuseAt);
    // The refusal covers every automation entry main() recognises: the smoke flag, the profile flag, the autoplay hook.
    const QString definition = mainBody.left(isolateAt);
    ASSERT_TRUE(definition.contains(QStringLiteral("hasGuiPlaybackSmokeFlag(argc, argv)")));
    ASSERT_TRUE(definition.contains(QStringLiteral("hasPlaybackProfileFlag(argc, argv)")));
    ASSERT_TRUE(definition.contains(QStringLiteral("MLVAPP_AUTOPLAY_SECONDS")));
    const QString condition = mainBody.mid(refuseAt, 260);
    ASSERT_TRUE(condition.contains(QStringLiteral("&& hubHostPlaybackRefused())")));
    ASSERT_TRUE(condition.contains(QStringLiteral("kRefusalExitCode")));

    // The Look Assist sampler child is refused by that same check: its branch comes after it, and only there does it make its
    // settings store and its application. The one isolate() call in main() stays the player's: app_play_scan.py pins its place by
    // the first occurrence, which a second call above it would take over.
    const int childAt = mainBody.indexOf(QStringLiteral("== DynamicLookAssistProcess::option()"));
    const int childStoreAt = mainBody.indexOf(QStringLiteral("|| !DynamicLookAssistProcess::useChildSettings()) return 14;"));
    const int childAppAt = mainBody.indexOf(QStringLiteral("QCoreApplication app(argc, argv);"));
    const int childServeAt = mainBody.indexOf(QStringLiteral("DynamicLookAssistProcess::serve("));
    ASSERT_TRUE(childAt > refuseAt);
    ASSERT_TRUE(childStoreAt > childAt && childAppAt > childStoreAt && childServeAt > childAppAt);
    ASSERT_TRUE(appAt > childServeAt);
    ASSERT_EQ(1, static_cast<int>(mainBody.count(QStringLiteral("automation_settings::isolate("))));
    ASSERT_TRUE(isolateAt > childServeAt);
}

TEST(HubHostPlaybackGuard, EachAutomationEntryFunctionRefusesFirst)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/main.cpp"));
    const QStringList signatures = {
        QStringLiteral("static int runPlaybackProfile(QApplication &app)"),
        QStringLiteral("static int runGuiPlaybackSmoke(QApplication &app)"),
    };
    for (const QString & signature : signatures)
    {
        const int at = source.indexOf(signature);
        ASSERT_TRUE(at >= 0);
        // The very first statement of the function body.
        const int bodyAt = source.indexOf(QLatin1Char('{'), at);
        ASSERT_TRUE(bodyAt > at);
        const QString firstLines = source.mid(bodyAt, 200);
        ASSERT_TRUE(firstLines.contains(QStringLiteral("if (hubHostPlaybackRefused()) return hub_host_playback_guard::kRefusalExitCode;")));
    }
}

// r3 (hub ruling on sol's r1 BLOCKER): an ordinary launch -- no flag, no MLVAPP_AUTOPLAY_SECONDS -- on a hub host is
// refused; the headless entries that never construct a MainWindow are not guarded. RED on b3d9dd8c, whose decision was
// "automationRun && refused", so the ordinary launch skipped the check and reached MainWindow w / w.show().
TEST(HubHostPlaybackGuard, TheOrdinaryHubLaunchIsRefused)
{
    using hub_host_playback_guard::refuses;
    using hub_host_playback_guard::startIsGuarded;
    const bool batch = true, trimMlv = true, automation = true;

    // The ordinary GUI start (the bare executable, with or without a file argument): guarded, and refused on the hub.
    ASSERT_TRUE(startIsGuarded(!batch, !trimMlv, !automation));
    ASSERT_TRUE(startIsGuarded(!batch, !trimMlv, !automation) && refuses(QStringLiteral("VIRTUAL-TEN"), noOverride()));
    // The same start on a venue or a user machine is not refused.
    ASSERT_FALSE(startIsGuarded(!batch, !trimMlv, !automation) && refuses(QStringLiteral("BACHELOR"), noOverride()));
    ASSERT_FALSE(startIsGuarded(!batch, !trimMlv, !automation) && refuses(QStringLiteral("ULTRA-MAGNUS"), noOverride()));
    ASSERT_FALSE(startIsGuarded(!batch, !trimMlv, !automation) && refuses(QStringLiteral("DESKTOP-ABC123"), noOverride()));
    // The automation entries stay guarded.
    ASSERT_TRUE(startIsGuarded(!batch, !trimMlv, automation));
    // Headless entries that never construct a MainWindow are not guarded (batch CDNG CLI incl. --batch --help, --trim-mlv)...
    ASSERT_FALSE(startIsGuarded(batch, !trimMlv, !automation));
    ASSERT_FALSE(startIsGuarded(!batch, trimMlv, !automation));
    // ...unless they carry an automation request, which stays refused on the hub exactly as in r1/r2.
    ASSERT_TRUE(startIsGuarded(batch, !trimMlv, automation));
    ASSERT_TRUE(startIsGuarded(!batch, trimMlv, automation));

    // Wiring: main() no longer gates the check on automationRun alone, and the guarded check precedes the normal-GUI window.
    const QString source = readRepoFile(QStringLiteral("platform/qt/main.cpp"));
    const int mainAt = source.indexOf(QStringLiteral("int main(int argc, char *argv[])"));
    ASSERT_TRUE(mainAt >= 0);
    const QString mainBody = source.mid(mainAt);
    ASSERT_FALSE(mainBody.contains(QStringLiteral("if (automationRun && hubHostPlaybackRefused())")));
    const int guardAt = mainBody.indexOf(QStringLiteral("startIsGuarded(hasBatchFlag(argc, argv), hasTrimMlvFlag(argc, argv), automationRun)"));
    const int windowAt = mainBody.indexOf(QStringLiteral("MainWindow w(argc, argv);"));
    const int showAt = mainBody.indexOf(QStringLiteral("w.show();"));
    ASSERT_TRUE(guardAt >= 0);
    ASSERT_TRUE(windowAt > guardAt);
    ASSERT_TRUE(showAt > windowAt);
}

TEST(HubHostPlaybackGuard, TheGuardHasExactlyThreeCallSites)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/main.cpp"));
    // Only these call sites exist: main() (covers the normal GUI too), runPlaybackProfile(), runGuiPlaybackSmoke(),
    // and runReceiptParity() (IN-APP-BATCH-PROCESSING-1: it builds a MainWindow, so the hub VM refuses it too).
    int calls = 0;
    int from = 0;
    const QString needle = QStringLiteral("hubHostPlaybackRefused()");
    while (true)
    {
        const int at = source.indexOf(needle, from);
        if (at < 0) break;
        ++calls;
        from = at + needle.length();
    }
    ASSERT_EQ(5, calls);   // the definition + the four call sites
    const int parityAt = source.indexOf(QStringLiteral("static int runReceiptParity(QApplication &app)"));
    ASSERT_TRUE(parityAt >= 0);
    const int parityGuardAt = source.indexOf(needle, parityAt);
    const int parityWindowAt = source.indexOf(QStringLiteral("MainWindow window("), parityAt);
    ASSERT_TRUE(parityGuardAt > parityAt);
    ASSERT_TRUE(parityWindowAt > parityGuardAt); /* refused before any window exists */
}
