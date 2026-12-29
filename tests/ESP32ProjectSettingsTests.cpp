// The "ESP32" section of the project's settings: what a build uses of its
// chip to draw. The editor reads the loaded settings; with none loaded (a
// board before its project_data.bin says otherwise) the defaults hold.

#include <gtest/gtest.h>

#include "ESP32ProjectSettings.h"

#include <deki/reflection/SettingsRegistry.h>

using namespace DekiEsp32;

TEST(ESP32ProjectSettings, WithNothingSetBothCoresDrawAndTheChipFades)
{
    const DrawingChoices choices = ReadDrawingChoices();
    EXPECT_TRUE(choices.bothCores);
    EXPECT_TRUE(choices.hardwareFades);
    EXPECT_EQ(choices.fadeCopyBytes, 6u * 1024u * 1024u);
}

TEST(ESP32ProjectSettings, WithNothingSetTheWifiRadioSavesPower)
{
    EXPECT_TRUE(ReadWifiPowerSaving());
}

TEST(ESP32ProjectSettings, WithNothingSetAFrozenBoardRestarts)
{
    EXPECT_TRUE(ReadRestartWhenFrozen());
}

TEST(ESP32ProjectSettings, HardwareFadesGetAFifthOfThePsramAtMost)
{
    const size_t mb = 1024u * 1024u;
    bool fades = false;
    EXPECT_EQ(FadeCopyBytes(6 * mb, 32 * mb, fades), 6 * mb);
    EXPECT_TRUE(fades);
    EXPECT_EQ(FadeCopyBytes(6 * mb, 16 * mb, fades), 16 * mb / 5);
    EXPECT_TRUE(fades);
    // Plain pictures only.
    EXPECT_EQ(FadeCopyBytes(0, 32 * mb, fades), 0u);
    EXPECT_TRUE(fades);
    // Too little PSRAM for the blender's copies and the game's pictures.
    EXPECT_EQ(FadeCopyBytes(6 * mb, 4 * mb, fades), 0u);
    EXPECT_FALSE(fades);
    EXPECT_EQ(FadeCopyBytes(6 * mb, 0, fades), 0u);
    EXPECT_FALSE(fades);
}
