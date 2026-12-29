#ifndef MODALPROMPTHOLD_H
#define MODALPROMPTHOLD_H

#include <functional>
#include <utility>
#include <vector>

// ASYNC-UPDATER-1138-1: work that opens a prompt by itself (the startup update check's result) must not open it over a
// dialog that still has work to hand back. The dialog's exec() cannot return through the prompt's nested exec(), so its
// result would wait until the unrelated prompt is closed. A dialog can start from the event pump of another one's import,
// so the holds are counted. GUI thread only.
class ModalPromptHold
{
public:
    void begin() { ++m_depth; }
    bool held() const { return m_depth > 0; }

    // Ends one hold. The outermost end returns the work that arrived since the first begin, in the order it arrived; an
    // inner end returns nothing.
    std::vector<std::function<void()>> end()
    {
        if( m_depth > 0 ) --m_depth;
        std::vector<std::function<void()>> released;
        if( !held() ) released.swap( m_held );
        return released;
    }

    void runOrHold( std::function<void()> work )
    {
        if( held() ) m_held.push_back( std::move( work ) );
        else work();
    }

private:
    int m_depth = 0;
    std::vector<std::function<void()>> m_held;
};

#endif // MODALPROMPTHOLD_H
