#include "../common/minitest.h"

#include "../../platform/qt/DualIsoLevelSyncPolicy.h"

using dual_iso_level_sync_policy::shouldSync;
using dual_iso_level_sync_policy::keepPlaybackLevels;

TEST(DualIsoLevelSyncPolicy, HqPlaybackKeepsReconstructedRangeAcrossRescue)
{
    // The original 14-bit range (2047..5530) would give a processing white
    // of 21965 instead of 55337 after the automatic rescue marker changed.
    ASSERT_TRUE(keepPlaybackLevels(true, true, 1, 16, 8188, 55728, true));
    ASSERT_TRUE(keepPlaybackLevels(true, true, 1, 16, 0, 65535, true));
    ASSERT_FALSE(keepPlaybackLevels(true, true, 1, 14, 2047, 5530, true));
}

TEST(DualIsoLevelSyncPolicy, StopModeChangesAndInvalidRangesResetLevels)
{
    // Processing levels changed after reconstruction, e.g. a manual RAW edit.
    ASSERT_FALSE(keepPlaybackLevels(true, true, 1, 16, 8188, 55728, false));
    ASSERT_FALSE(keepPlaybackLevels(false, true, 1, 16, 8188, 55728, true));
    ASSERT_FALSE(keepPlaybackLevels(true, false, 1, 16, 8188, 55728, true));
    ASSERT_FALSE(keepPlaybackLevels(true, true, 0, 16, 8188, 55728, true));
    ASSERT_FALSE(keepPlaybackLevels(true, true, 2, 16, 8188, 55728, true));
    ASSERT_FALSE(keepPlaybackLevels(true, true, 1, 16, -1, 55728, true));
    ASSERT_FALSE(keepPlaybackLevels(true, true, 1, 16, 8188, 8188, true));
    ASSERT_FALSE(keepPlaybackLevels(true, true, 1, 16, 8188, 8187, true));
    ASSERT_FALSE(keepPlaybackLevels(true, true, 1, 16, 8188, 65536, true));
}


TEST(DualIsoLevelSyncPolicy, TrueOnlyWhenAllThreeInputsAreTrue)
{
    ASSERT_TRUE(shouldSync(true, true, true));
}

TEST(DualIsoLevelSyncPolicy, FalseWhenSourceNotReady)
{
    ASSERT_FALSE(shouldSync(false, true, true));
}

TEST(DualIsoLevelSyncPolicy, FalseWhenBakeNotPending)
{
    ASSERT_FALSE(shouldSync(true, false, true));
}

TEST(DualIsoLevelSyncPolicy, FalseWhenLevelsAlreadyInSync)
{
    ASSERT_FALSE(shouldSync(true, true, false));
}

/* No dual-mode gate. The out-of-sync signal alone is
 * authoritative -- a normal (non-dual-ISO) clip whose levels are out of
 * sync must still sync, so the predicate has no fourth "dual mode" input.
 * This case pins that: sourceReady and levelsOutOfSync true, bakePending
 * true, is indistinguishable from a dual-ISO clip in this policy and must
 * still sync. */
TEST(DualIsoLevelSyncPolicy, NormalRawClipOutOfSyncStillSyncs)
{
    ASSERT_TRUE(shouldSync(/*sourceReady=*/true, /*bakePending=*/true, /*levelsOutOfSync=*/true));
}

TEST(DualIsoLevelSyncPolicy, AllFalseIsFalse)
{
    ASSERT_FALSE(shouldSync(false, false, false));
}

TEST(DualIsoLevelSyncPolicy, CompleteInputMatrix)
{
    const bool cases[][4] = {
        { false, false, false, false },
        { false, false, true,  false },
        { false, true,  false, false },
        { false, true,  true,  false },
        { true,  false, false, false },
        { true,  false, true,  false },
        { true,  true,  false, false },
        { true,  true,  true,  true  },
    };
    for (const auto &c : cases)
        ASSERT_EQ(shouldSync(c[0], c[1], c[2]), c[3]);
}
