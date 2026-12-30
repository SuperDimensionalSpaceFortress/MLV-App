#ifndef STARTUPUPDATECHECK_H
#define STARTUPUPDATECHECK_H

#include <QDate>
#include <QString>

// ASYNC-UPDATER-1138-1: whether the daily startup check is still owed, and whether a given run of it is still current.
// An open update dialog supersedes every run started before it, so no second dialog comes up over it. Only a check that
// succeeded, by the dialog or at startup, counts as the day's check. GUI thread only.
class StartupUpdateCheck
{
public:
    // What a launch does about the check of the day.
    enum class Launch { Due, NotDue, AutomatedRun };

    // The one place that decides it. Nobody is there to answer in an automated run (automationRun: automatedRun() below):
    // it makes no request, opens no window of its own and records no day.
    Launch atLaunch( bool automationRun, bool preferenceOn, const QString &recorded, const QDate &today )
    {
        if( automationRun ) return Launch::AutomatedRun;
        if( !preferenceOn || recorded == today.toString() ) return Launch::NotDue;
        schedule();
        return Launch::Due;
    }

    // main() returns from every mode before it builds the ordinary window, --receipt-parity as Qt left argv. So a start
    // that read the parity word before the application was built and still gets there had the word taken by Qt as the
    // value of one of its options: a user's start, although it was given the run-scoped store. hookAsked:
    // MLVAPP_AUTOPLAY_SECONDS or MLVAPP_AUTO_SESSION_SMOKE_DIR, which are automation whatever the words are.
    // main() calls this just before the ordinary window; no other window is built after it.
    static void beforeOrdinaryWindow( bool parityWordBeforeQt, bool hookAsked )
    {
        parityWordTakenByQt() = parityWordBeforeQt && !hookAsked;
    }

    // runScopedStore: automation_settings::isolated().
    static bool automatedRun( bool runScopedStore ) { return runScopedStore && !parityWordTakenByQt(); }

    void schedule() { m_owed = true; }
    bool owed() const { return m_owed; }
    bool dialogOpen() const { return m_dialogOpen; }

    // Taken when a run is armed or started; the run goes on only while mayRun() accepts it.
    quint64 ticket() const { return m_generation; }
    bool mayRun( quint64 ticket ) const { return m_owed && !m_dialogOpen && ticket == m_generation; }

    void dialogOpened()
    {
        ++m_generation;
        m_dialogOpen = true;
    }

    // Returns whether the day counts as checked. When it does not, a startup check that was owed still is.
    bool dialogClosed( bool succeeded )
    {
        m_dialogOpen = false;
        if( succeeded ) m_owed = false;
        return succeeded;
    }

    // The startup check has its answer. A failure is not tried again in this launch and leaves the day open.
    bool answered( bool success )
    {
        m_owed = false;
        return success;
    }

    // An older day never replaces a newer one, which another running copy can have recorded. A recorded day after today (a
    // clock that was once wrong) or one that cannot be read does not count as newer.
    static bool recordsDay( const QDate &day, const QString &recorded, const QDate &today )
    {
        const QDate newer = QDate::fromString( recorded );
        return day.isValid() && ( newer <= day || newer > today );
    }

private:
    static bool &parityWordTakenByQt()
    {
        static bool taken = false;
        return taken;
    }

    bool m_owed = false;
    bool m_dialogOpen = false;
    quint64 m_generation = 0;
};

#endif // STARTUPUPDATECHECK_H
