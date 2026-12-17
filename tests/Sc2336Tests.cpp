// The SC2336 camera sensor's side that needs no chip: whether one is there,
// and how much light its pictures get.

#include <gtest/gtest.h>

#include "camera/Sc2336.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <vector>

using namespace DekiEsp32;

namespace
{
// Answers on one address, with the registers it has been given.
class FakeBus : public DekiI2c::IDekiI2C
{
public:
    uint8_t address = Sc2336::kAddress;
    std::map<uint16_t, uint8_t> registers{ { 0x3107, 0xCB }, { 0x3108, 0x3A } };

    const char* GetPackageId() const override { return "fake-i2c"; }
    const char* GetPackageName() const override { return "Fake I2C"; }
    void Configure(const Deki::PackageConfig&) override {}
    bool Initialize() override { return true; }
    void Shutdown() override {}
    void Update(float) override {}
    Deki::PackageState GetState() const override { return Deki::PackageState::Initialized; }
    const char* GetLastError() const override { return ""; }

    int GetPort() const override { return 1; }
    int GetSdaPin() const override { return 12; }
    int GetSclPin() const override { return 13; }
    int GetFrequencyHz() const override { return 400000; }
    bool Probe(uint8_t addr) override { return addr == address; }
    bool Read(uint8_t, uint8_t, uint8_t*, size_t) override { return false; }
    bool Write(uint8_t, uint8_t, const uint8_t*, size_t) override { return false; }
    bool WriteRead(uint8_t addr, const uint8_t* tx, size_t txLen, uint8_t* rx, size_t rxLen) override
    {
        if (addr != address || txLen != 2)
        {
            return false;
        }
        for (size_t i = 0; i < rxLen; ++i)
        {
            rx[i] = registers[static_cast<uint16_t>((tx[0] << 8 | tx[1]) + i)];
        }
        return true;
    }
    bool WriteRaw(uint8_t addr, const uint8_t* tx, size_t len) override
    {
        if (addr != address || len != 3)
        {
            return false;
        }
        registers[static_cast<uint16_t>(tx[0] << 8 | tx[1])] = tx[2];
        return true;
    }
};

float GainOf(const Sc2336::Exposure& e)
{
    const std::map<uint8_t, float> analog{ { 0x00, 1 }, { 0x08, 2 },  { 0x09, 4 },
                                           { 0x0B, 8 }, { 0x0F, 16 }, { 0x1F, 32 } };
    return analog.at(e.analogGain) * static_cast<float>(e.fineGain) / 128.0f;
}
}  // namespace

TEST(Sc2336, IsKnownByItsNumber)
{
    FakeBus bus;
    EXPECT_TRUE(Sc2336::IsThere(bus));
    // Another sensor at its address
    bus.registers[0x3108] = 0x00;
    EXPECT_FALSE(Sc2336::IsThere(bus));
    // No camera plugged in
    bus.registers[0x3108] = 0x3A;
    bus.address = 0x11;
    EXPECT_FALSE(Sc2336::IsThere(bus));
}

TEST(Sc2336, MoreLightIsAskedForInSmallSteps)
{
    float before = 0.0f;
    for (float wanted = Sc2336::kLeast; wanted < Sc2336::kMost; wanted *= 1.05f)
    {
        const Sc2336::Exposure e = Sc2336::ExposureFor(wanted);
        EXPECT_GE(e.lines, 1);
        EXPECT_LE(e.lines, Sc2336::kMostLines);
        const float given = static_cast<float>(e.lines) * GainOf(e);
        EXPECT_NEAR(given / wanted, 1.0f, 0.21f) << wanted;
        EXPECT_GE(given, before) << wanted;
        before = given;
    }
}

TEST(Sc2336, LampsMakeNoBands)
{
    // A lamp on 50 Hz mains flickers once in 300 lines.
    for (float wanted = 300.0f; wanted < Sc2336::kMost; wanted *= 1.1f)
    {
        EXPECT_EQ(Sc2336::ExposureFor(wanted).lines % 300, 0) << wanted;
    }
}

TEST(Sc2336, TheLinesAreWrittenInSixteenths)
{
    FakeBus bus;
    ASSERT_TRUE(Sc2336::SetExposure(bus, { .lines = 900, .analogGain = 0x09, .fineGain = 160 }));
    EXPECT_EQ(bus.registers[0x3E00] << 16 | bus.registers[0x3E01] << 8 | bus.registers[0x3E02], 900 * 16);
    EXPECT_EQ(bus.registers[0x3E09], 0x09);
    EXPECT_EQ(bus.registers[0x3E07], 160);
}

TEST(Sc2336, APhonesScreenInADarkRoomStaysReadable)
{
    // A third of the picture is the phone, 60 times as bright as the room
    constexpr float kPhone = 0.33f;
    float brightness = 30000.0f;
    const auto seen = [&brightness](float light) { return std::min(1.0f, light * brightness / 30000.0f); };
    int last = 0;
    for (int picture = 0; picture < 40; ++picture)
    {
        const float phone = seen(12.0f);
        const float room = seen(0.2f);
        const float step = Sc2336::NextBrightness(phone * kPhone + room * (1.0f - kPhone), phone);
        brightness *= step;
        last = step != 1.0f ? picture : last;
    }
    EXPECT_LT(seen(12.0f), 1.0f);
    EXPECT_GT(seen(12.0f), 0.5f);
    // And it comes to rest
    EXPECT_LT(last, 15);
}

TEST(Sc2336, ALampInTheCornerDoesNotMakeTheRoomDark)
{
    EXPECT_EQ(Sc2336::NextBrightness(0.40f, 0.80f), 1.0f);
    EXPECT_GT(Sc2336::NextBrightness(0.10f, 0.15f), 2.0f);
    EXPECT_LT(Sc2336::NextBrightness(0.90f, 0.95f), 0.6f);
}
