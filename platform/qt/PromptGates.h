#ifndef PROMPTGATES_H
#define PROMPTGATES_H

#include "ModalPromptHold.h"

#include <QEvent>
#include <QScopedValueRollback>

#include <deque>
#include <functional>
#include <utility>

// ASYNC-UPDATER-1138-1: work that opens a prompt by itself waits here until no dialog holds prompts, no Look Assist
// analysis is open and nothing else is running that the prompt would stop, all at the moment it runs. The work stays in
// one queue and never moves into a gate: a closed gate gets one wake-up, which looks at all of them again. So the arrival
// order is kept and each piece runs once. GUI thread only.
template <typename AnalysisGate>
class PromptGates
{
public:
    // Other running work (an export, an import, any open dialog) has no one signal for its end, also when it fails or is
    // aborted. So while work waits for it, and only then, one timer at a time looks again after this long.
    static constexpr int kRecheckMs = 250;

    // busy: such work is running. later: runs the wake-up on the event loop after that many milliseconds.
    PromptGates( ModalPromptHold &dialogs, AnalysisGate &analysis, std::function<bool()> busy,
                 std::function<void( int, std::function<void()> )> later )
        : m_dialogs( dialogs ), m_analysis( analysis ), m_busy( std::move( busy ) ), m_later( std::move( later ) ) {}

    void run( std::function<void()> work )
    {
        if( !work ) return;
        m_queue.push_back( std::move( work ) );
        drain();
    }

private:
    void drain()
    {
        // A prompt keeps an event loop of its own. What arrives meanwhile is run by the loop below, after that prompt.
        if( m_draining ) return;
        m_draining = true;
        while( !m_queue.empty() && !m_dialogs.held() && !m_analysis.sessionOpen() && !m_busy() )
        {
            const std::function<void()> work = std::move( m_queue.front() );
            m_queue.pop_front();
            work();
        }
        m_draining = false;

        if( m_queue.empty() || m_wakePending ) return;
        m_wakePending = true;
        const auto wake = [this]() {
            m_wakePending = false;
            drain();
        };
        if( m_dialogs.held() ) m_dialogs.runOrHold( wake );
        else if( m_analysis.sessionOpen() ) m_analysis.hold( wake );
        else m_later( kRecheckMs, wake );
    }

    ModalPromptHold &m_dialogs;
    AnalysisGate &m_analysis;
    std::function<bool()> m_busy;
    std::function<void( int, std::function<void()> )> m_later;
    std::deque<std::function<void()>> m_queue;
    bool m_draining = false;
    bool m_wakePending = false;
};

// An event pump in the middle of running work. pumping is part of the gates' busy rule. What the pump runs can start the
// same work again, so the end of a pump gives back what it found and does not clear it.
template <typename Pump>
void pumpInsideWork( bool &pumping, Pump pump )
{
    const QScopedValueRollback<bool> inside( pumping, true );
    pump();
}

// Lives as long as a window's close event is handled. closing is part of the gates' busy rule. It ends with an event that
// was ignored (the user goes on working), and stays after any other: the window goes, and what still waits goes with it.
class ClosingHold
{
public:
    ClosingHold( bool &closing, const QEvent &close ) : m_closing( closing ), m_before( closing ), m_close( close ) { m_closing = true; }
    ~ClosingHold() { m_closing = m_before || m_close.isAccepted(); }
    ClosingHold( const ClosingHold & ) = delete;
    ClosingHold &operator=( const ClosingHold & ) = delete;

private:
    bool &m_closing;
    const bool m_before;
    const QEvent &m_close;
};

#endif // PROMPTGATES_H
