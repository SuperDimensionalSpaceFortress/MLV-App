// WINDOWS-FULLSCREEN-HDR-BORDER-1: unit tests for pure policy WindowsFullscreenBorderPolicy.h
#include "../common/minitest.h"

#include "../../platform/qt/WindowsFullscreenBorderPolicy.h"

TEST(WindowsFullscreenBorderPolicy, UnsetOrEmptyDefaultsEnabledWithoutInvalidWarning)
{
    for (const char *raw : { static_cast<const char *>(nullptr), "", "   ", "\t\r\n" })
    {
        const auto d = windows_fullscreen_border::evaluate(raw);
        ASSERT_TRUE(d.enabled);
        ASSERT_FALSE(d.invalidEnv);
        bool invalid = true;
        ASSERT_TRUE(windows_fullscreen_border::isEnabled(raw, &invalid));
        ASSERT_FALSE(invalid);
    }
}

TEST(WindowsFullscreenBorderPolicy, ExplicitKillSwitchValuesDisableCleanly)
{
    for (const char *off : { "0", "false", "off", "no", "OFF", " No ", "\tFalse\n" })
    {
        const auto d = windows_fullscreen_border::evaluate(off);
        ASSERT_FALSE(d.enabled);
        ASSERT_FALSE(d.invalidEnv);
        ASSERT_FALSE(windows_fullscreen_border::shouldEnableForPlatform(true, off));
    }
}

TEST(WindowsFullscreenBorderPolicy, ExplicitEnableValuesEnableWithoutInvalidWarning)
{
    for (const char *on : { "1", "true", "on", "yes", "TRUE", " On ", "\tYes\n" })
    {
        const auto d = windows_fullscreen_border::evaluate(on);
        ASSERT_TRUE(d.enabled);
        ASSERT_FALSE(d.invalidEnv);
        ASSERT_TRUE(windows_fullscreen_border::shouldEnableForPlatform(true, on));
    }
}

TEST(WindowsFullscreenBorderPolicy, InvalidValuesKeepDefaultEnabledAndFlagInvalidEnv)
{
    for (const char *bad : { "2", "enable", "disable", "0x1", "1garbage", "-1", "yes please" })
    {
        const auto d = windows_fullscreen_border::evaluate(bad);
        ASSERT_TRUE(d.enabled);
        ASSERT_TRUE(d.invalidEnv);
        bool invalid = false;
        ASSERT_TRUE(windows_fullscreen_border::shouldEnableForPlatform(true, bad, &invalid));
        ASSERT_TRUE(invalid);
    }
}

TEST(WindowsFullscreenBorderPolicy, NonWindowsPlatformsAlwaysStayDisabled)
{
    for (const char *raw : { static_cast<const char *>(nullptr), "1", "0", "bad" })
    {
        bool invalid = true;
        ASSERT_FALSE(windows_fullscreen_border::shouldEnableForPlatform(false, raw, &invalid));
        ASSERT_FALSE(invalid);
    }
}

TEST(WindowsFullscreenBorderPolicy, BorderDisabledRequiresExactTargetGeometry)
{
    ASSERT_TRUE(windows_fullscreen_border::fullscreenWindowMatchesTarget(
        3840, 2160, 3840, 2160, 3840, 2160, false, 1.0));
    ASSERT_FALSE(windows_fullscreen_border::fullscreenWindowMatchesTarget(
        3840, 2160, 3838, 2158, 3840, 2160, false, 1.0));
    ASSERT_TRUE(windows_fullscreen_border::fullscreenGpuViewportMatchesTarget(
        3840, 2160, 3840, 2160, 3840, 2160, false, 1.0));
    ASSERT_FALSE(windows_fullscreen_border::fullscreenGpuViewportMatchesTarget(
        3840, 2160, 3840, 2160, 3838, 2158, false, 1.0));
}

TEST(WindowsFullscreenBorderPolicy, BorderEnabledAcceptsPhysicalOnePixelInsetAcrossDprsAndRejectsMismatches)
{
    ASSERT_EQ(2, windows_fullscreen_border::maxLogicalBorderInsetForDpr(1.0));
    ASSERT_EQ(2, windows_fullscreen_border::maxLogicalBorderInsetForDpr(1.25));
    ASSERT_EQ(2, windows_fullscreen_border::maxLogicalBorderInsetForDpr(1.5));
    ASSERT_EQ(1, windows_fullscreen_border::maxLogicalBorderInsetForDpr(2.0));

    // LG 4K HDR at 150% DPI (logical 2560x1440): 1 physical px border inset on each side -> 2559x1439 or 2558x1438
    ASSERT_TRUE(windows_fullscreen_border::fullscreenWindowMatchesTarget(
        2560, 1440, 2558, 1438, 2560, 1440, true, 1.5));
    ASSERT_TRUE(windows_fullscreen_border::fullscreenWindowMatchesTarget(
        2560, 1440, 2559, 1439, 2560, 1440, true, 1.5));
    ASSERT_TRUE(windows_fullscreen_border::fullscreenWindowMatchesTarget(
        2560, 1440, 2560, 1440, 2560, 1440, true, 1.5));
    ASSERT_TRUE(windows_fullscreen_border::fullscreenGpuViewportMatchesTarget(
        2560, 1440, 2558, 1438, 2558, 1438, true, 1.5));

    // Ultra-Magnus LG TV (4096x2160 @ 150% DPI -> 2731x1440 logical): Qt client geometry is 2729x1439
    // while Win32 GetWindowRect outer HWND is 2731x1440 logical (negative QWidget::frameGeometry() must not fail it).
    ASSERT_TRUE(windows_fullscreen_border::fullscreenWindowMatchesTarget(
        2731, 1440, 2729, 1439, 2731, 1440, true, 1.5));
    ASSERT_FALSE(windows_fullscreen_border::fullscreenWindowMatchesTarget(
        2731, 1440, 2729, 1439, 2715, 1433, true, 1.5));

    // At 200% DPI (1920x1080 logical), max logical inset is 1px; 2px inset or wrong-screen fails closed
    ASSERT_TRUE(windows_fullscreen_border::fullscreenWindowMatchesTarget(
        1920, 1080, 1919, 1079, 1920, 1080, true, 2.0));
    ASSERT_FALSE(windows_fullscreen_border::fullscreenWindowMatchesTarget(
        1920, 1080, 1918, 1078, 1920, 1080, true, 2.0));
    ASSERT_FALSE(windows_fullscreen_border::fullscreenWindowMatchesTarget(
        3840, 2160, 1920, 1080, 1920, 1080, true, 1.0));
    ASSERT_FALSE(windows_fullscreen_border::fullscreenGpuViewportMatchesTarget(
        2560, 1440, 2558, 1438, 1280, 720, true, 1.5));
    ASSERT_FALSE(windows_fullscreen_border::fullscreenWindowMatchesTarget(
        0, 1080, 0, 1080, 0, 1080, true, 1.0));

    // Active fullscreen windows take HWND_TOPMOST to cover taskbar/desktop widgets (e.g. SlopBar),
    // dropping topmost immediately on Alt-Tab deactivation or fullscreen exit.
    ASSERT_TRUE(windows_fullscreen_border::shouldApplyFullscreenTopmost(true, true));
    ASSERT_FALSE(windows_fullscreen_border::shouldApplyFullscreenTopmost(true, false));
    ASSERT_FALSE(windows_fullscreen_border::shouldApplyFullscreenTopmost(false, true));
    ASSERT_FALSE(windows_fullscreen_border::shouldApplyFullscreenTopmost(false, false));
}
