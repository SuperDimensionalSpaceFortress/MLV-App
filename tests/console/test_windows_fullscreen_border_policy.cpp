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
