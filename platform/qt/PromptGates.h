#ifndef PROMPTGATES_H
#define PROMPTGATES_H

#include "ModalPromptHold.h"

#include <deque>
#include <functional>
#include <utility>

// ASYNC-UPDATER-1138-1: work that opens a prompt by itself waits here until no dialog holds prompts and no Look Assist
// analysis is open, both at the moment it runs. The work stays in one queue and never moves into a gate: a closed gate
// gets one wake-up, which looks at both gates again. So the arrival order is kept, each piece runs once, and a wake-up
// comes only from a gate that opened. GUI thread only.
template <typename AnalysisGate>
class PromptGates
{
public:
    PromptGates( ModalPromptHold &dialogs, AnalysisGate &analysis ) : m_dialogs( dialogs ), m_analysis( analysis ) {}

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
        while( !m_queue.empty() && !m_dialogs.held() && !m_analysis.sessionOpen() )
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
        else m_analysis.hold( wake );
    }

    ModalPromptHold &m_dialogs;
    AnalysisGate &m_analysis;
    std::deque<std::function<void()>> m_queue;
    bool m_draining = false;
    bool m_wakePending = false;
};

#endif // PROMPTGATES_H
