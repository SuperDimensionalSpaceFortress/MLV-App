#ifndef MLV_APP_TEST_BOUNDED_WAIT_H
#define MLV_APP_TEST_BOUNDED_WAIT_H

// The two loops with which the settings store and its tests wait. The clock and the sleep come from the caller, so
// SettingsStore.EachBoundedWaitEndsExactlyAtItsBound can drive them without waiting.

namespace bounded_wait {

// Calls attempt() until it returns true, at most `tries` times. pause() runs between two tries only, so a loop that gives
// up has taken `tries` attempts and `tries - 1` pauses.
template <typename Attempt, typename Pause>
bool try_times(int tries, Attempt attempt, Pause pause)
{
    for (int i = 0; i < tries; ++i) {
        if (i > 0) pause();
        if (attempt()) return true;
    }
    return false;
}

// Calls step() until it returns true, as long as elapsed() is below the limit before the call. A loop that gives up ends at
// the limit, or later by the rest of the one step that was running then.
template <typename Elapsed, typename Step>
bool poll_below(long long limit, Elapsed elapsed, Step step)
{
    while (elapsed() < limit) {
        if (step()) return true;
    }
    return false;
}

} // namespace bounded_wait

#endif
