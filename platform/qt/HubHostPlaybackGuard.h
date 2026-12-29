#ifndef HUBHOSTPLAYBACKGUARD_H
#define HUBHOSTPLAYBACKGUARD_H

// HUB-VM-NO-LOCAL-PLAYBACK-1 (owner objection 2026-10-11): the hub VM (Virtual-Ten) is a VMware guest on Ultra-Magnus, so
// an automation playback run there shows a window on the owner's machine and contaminates the Ultra-Magnus venue legs.
// No MLVApp GUI or playback run of any kind starts on a hub host: playback, performance AND exactness, runs on a venue
// through the tracked venue chain. The refusal is placed where the action happens -- main(), before any window exists --
// so a lane that writes its own launcher script, or starts the app with no flag at all, is stopped as well as one that
// uses the tracked launchers.
//
// Refused on a hub host (r3, hub ruling 2026-10-11): every start that constructs a MainWindow -- the ordinary interactive
// GUI (manual Play would be reachable), --gui-smoke-playback, --profile-playback -- and any start carrying the
// MLVAPP_AUTOPLAY_* hook. Not refused: the headless entries that never construct a MainWindow and never play (--batch,
// including --batch --help, and --trim-mlv), local builds, and unit, console and pipeline tests.
//
// The host list and the three constants below are copies of tools/profiling/dual-venue/hub-hosts.json (the app cannot
// read a repo file at run time); tools/repo_hygiene/test_hub_vm_no_local_playback.py fails when a copy drifts.
//
//   MLVAPP_HUB_PLAYBACK_CI_FIXTURE=CI_FIXTURE_ONLY   lets a CI fixture / unit test exercise a guarded surface on a hub
//                                                    host. It is not a way to play on the hub: a command that assigns it
//                                                    in a lane is a hook-blocked act.

#include <QByteArray>
#include <QString>
#include <QSysInfo>

namespace hub_host_playback_guard {

inline const char *const kHubHosts[] = { "VIRTUAL-TEN" };
inline const char *const kRefusalToken = "HUB_VM_LOCAL_PLAYBACK_REFUSED";
inline const char *const kOverrideEnv = "MLVAPP_HUB_PLAYBACK_CI_FIXTURE";
inline const char *const kOverrideValue = "CI_FIXTURE_ONLY";
constexpr int kRefusalExitCode = 17;

// Whole-name, case-insensitive match against the tracked hub-host list.
inline bool isHubHost( const QString &computerName )
{
    const QString name = computerName.trimmed();
    if( name.isEmpty() ) return false;
    for( const char *host : kHubHosts )
    {
        if( name.compare( QString::fromLatin1( host ), Qt::CaseInsensitive ) == 0 ) return true;
    }
    return false;
}

// The exact value only, untrimmed: "1", "true", " CI_FIXTURE_ONLY " or any other spelling is not the override. The
// launcher guards (-cne) and the lane lint (-ceq) compare the same way, so the three layers open on the same set.
inline bool overrideActive( const QByteArray &overrideValue )
{
    return overrideValue == QByteArray( kOverrideValue );
}

// COMPUTERNAME first (what the venue table and every script key on), the OS host name as the fallback.
inline QString currentHostName( const QByteArray &computerNameEnv )
{
    const QString fromEnv = QString::fromLocal8Bit( computerNameEnv ).trimmed();
    return fromEnv.isEmpty() ? QSysInfo::machineHostName() : fromEnv;
}

// PLAYBACK-SUMMARY-SELF-DESCRIBING-1: the name a log line gives this host. A log leaves the machine it was written on, so the computer
// name itself is never printed: a measuring venue has its venue id, the hub is "hub" and every other machine is "other". The table
// is a copy of the venue ids and expectedHost values of tools/profiling/dual-venue/venues.json;
// tools/repo_hygiene/test_hub_vm_no_local_playback.py fails when the two differ in either direction.
struct VenueLabel
{
    const char *host;
    const char *label;
};
inline constexpr VenueLabel kVenueLabels[] = {
    { "BACHELOR", "bachelor" },
    { "ULTRA-MAGNUS", "ultra-magnus" },
};

// Whole-name, trimmed, case-insensitive, as isHubHost compares.
inline QString hostLabel( const QString &computerName )
{
    const QString name = computerName.trimmed();
    if( name.isEmpty() ) return QStringLiteral( "unknown" );
    if( isHubHost( name ) ) return QStringLiteral( "hub" );
    for( const VenueLabel &venue : kVenueLabels )
    {
        if( name.compare( QString::fromLatin1( venue.host ), Qt::CaseInsensitive ) == 0 ) return QString::fromLatin1( venue.label );
    }
    return QStringLiteral( "other" );
}

// r3 (sol key on 75e72feb): the host label of a log record. It is the label of the operating system's name; a launcher can start the app
// with any COMPUTERNAME, so an environment that names another machine makes the host unknown, and the environment never stands in for a
// blank operating system name. The refusal guard keeps its own rule (currentHostName).
inline QString recordHostLabel( const QString &osHostName, const QByteArray &computerNameEnv )
{
    const QString fromEnv = QString::fromLocal8Bit( computerNameEnv ).trimmed();
    if( !fromEnv.isEmpty() && fromEnv.compare( osHostName.trimmed(), Qt::CaseInsensitive ) != 0 ) return QStringLiteral( "unknown" );
    return hostLabel( osHostName );
}

// True when a guarded start must refuse on this host.
inline bool refuses( const QString &computerName, const QByteArray &overrideValue )
{
    return isHubHost( computerName ) && !overrideActive( overrideValue );
}

// True when main() must consult the hub-host guard for this start: anything that constructs a MainWindow (every start
// that is neither --batch nor --trim-mlv, the ordinary GUI included) or carries an automation flag / the autoplay hook.
// Only the headless entries with no automation request skip it.
inline bool startIsGuarded( bool batch, bool trimMlv, bool automationRun )
{
    return automationRun || ( !batch && !trimMlv );
}

// The options of Qt 6 that take the next word as their value. QApplication removes both from argv. -x and --x are the same.
inline bool qtOptionTakesAValue( QByteArray arg )
{
    if( arg.startsWith( "--" ) ) arg.remove( 0, 1 );
    for( const char *option : { "-platform", "-platformpluginpath", "-platformtheme", "-plugin", "-qwindowgeometry",
                                "-qwindowicon", "-qwindowtitle", "-session", "-style", "-stylesheet" } )
    {
        if( arg == option ) return true;
    }
#if defined( Q_OS_UNIX ) && !defined( Q_OS_MACOS )
    for( const char *x11 : { "-display", "-geometry", "-icon", "-title" } )
    {
        if( arg == x11 ) return true;
    }
#endif
    return false;
}

// INAPP-BATCH-SPLIT-C-GUI-1 r10 (adversary 3f4120a7 A2): is --receipt-parity the mode of this start? main() dispatches
// --batch and --trim-mlv first, so in those starts the word never runs the parity check: it is data (the file name
// after --log, say), and it is no automation request. Nor is it one as a Qt option's value: main() asks before and after
// the application takes those out, and both answers must agree.
inline bool receiptParityRequested( int argc, const char *const argv[] )
{
    bool parity = false;
    bool qtValue = false;
    for( int i = 1; i < argc; ++i )
    {
        const QByteArray arg( argv[i] );
        if( arg == "--batch" || arg == "--trim-mlv" ) return false;
        if( arg == "--receipt-parity" && !qtValue ) parity = true;
        qtValue = !qtValue && qtOptionTakesAValue( arg );
    }
    return parity;
}

inline QString refusalMessage( const QString &computerName )
{
    return QStringLiteral( "[GUI-SMOKE] ERROR: " ) + QString::fromLatin1( kRefusalToken )
        + QStringLiteral( " (host " ) + computerName.trimmed()
        + QStringLiteral( " is the hub VM, a guest on Ultra-Magnus: no MLVApp GUI, playback, smoke or profile run starts here. "
                          "Run it as a venue job (Bachelor / Ultra-Magnus) through the tracked venue chain.)" );
}

} // namespace hub_host_playback_guard

#endif // HUBHOSTPLAYBACKGUARD_H
