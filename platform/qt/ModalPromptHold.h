#ifndef MODALPROMPTHOLD_H
#define MODALPROMPTHOLD_H

#include <functional>
#include <utility>
#include <vector>

// ASYNC-UPDATER-1138-1: work that opens a prompt by itself (the startup update check's result) must not open it over a
// dialog that still has work to hand back. The dialog's exec() cannot return through the prompt's nested exec(), so its
// result would wait until the unrelated prompt is closed. GUI thread only.
class ModalPromptHold
{
public:
    void begin() { m_open = true; }

    // Ends the hold and returns the work that arrived during it, in the order it arrived.
    std::vector<std::function<void()>> end()
    {
        m_open = false;
        std::vector<std::function<void()>> held;
        held.swap( m_held );
        return held;
    }

    void runOrHold( std::function<void()> work )
    {
        if( m_open ) m_held.push_back( std::move( work ) );
        else work();
    }

private:
    bool m_open = false;
    std::vector<std::function<void()>> m_held;
};

#endif // MODALPROMPTHOLD_H
