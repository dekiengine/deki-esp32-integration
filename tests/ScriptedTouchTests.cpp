// The finger device_touch plays on a board (ScriptedTouch.h): where it goes
// down, what it passes, and when it lifts.

#include <gtest/gtest.h>

#include <vector>

#include "ScriptedTouch.h"

using DekiEsp32::ScriptedTouch;

namespace
{

struct Sent
{
    int x, y;
    char what;
    bool operator==(const Sent&) const = default;
};

std::vector<Sent> Play(ScriptedTouch& touch, uint64_t from, uint64_t until, uint64_t frame)
{
    std::vector<Sent> out;
    for (uint64_t now = from; now <= until; now += frame)
    {
        touch.Step(now, [&](int x, int y, bool down, bool move, bool up)
                   { out.push_back({ x, y, down ? 'd' : move ? 'm' : up ? 'u' : '?' }); });
    }
    return out;
}

}  // namespace

TEST(ScriptedTouch, ReadsARequest)
{
    ScriptedTouch::Plan plan;
    ASSERT_TRUE(ScriptedTouch::Read(" 10 20 30 40 500 3", plan));
    EXPECT_EQ(plan.toY, 40);
    EXPECT_EQ(plan.ms, 500u);
    EXPECT_EQ(plan.times, 3u);
    ASSERT_TRUE(ScriptedTouch::Read("5 6 5 6", plan));
    EXPECT_EQ(plan.times, 1u);
    EXPECT_FALSE(ScriptedTouch::Read("5 6", plan));
    EXPECT_FALSE(ScriptedTouch::Read("", plan));
    ASSERT_TRUE(ScriptedTouch::Read("1 2 3 4 0 0", plan));
    EXPECT_EQ(plan.ms, 1u);
    EXPECT_EQ(plan.times, 1u);
}

TEST(ScriptedTouch, ATapGoesDownAndUpWhereItIs)
{
    ScriptedTouch touch;
    touch.Start({ .x = 50, .y = 60, .toX = 50, .toY = 60, .ms = 60 });
    EXPECT_EQ(Play(touch, 1000, 2000, 10), (std::vector<Sent>{ { 50, 60, 'd' }, { 50, 60, 'u' } }));
    EXPECT_FALSE(touch.IsPlaying());
}

TEST(ScriptedTouch, ADragEndsWhereItWasSent)
{
    ScriptedTouch touch;
    touch.Start({ .x = 0, .y = 400, .toX = 0, .toY = 100, .ms = 100 });
    const std::vector<Sent> sent = Play(touch, 0, 1000, 20);
    ASSERT_EQ(sent.size(), 7u);
    EXPECT_EQ(sent[0], (Sent{ 0, 400, 'd' }));
    EXPECT_EQ(sent[1], (Sent{ 0, 340, 'm' }));
    EXPECT_EQ(sent[5], (Sent{ 0, 100, 'm' }));
    EXPECT_EQ(sent[6], (Sent{ 0, 100, 'u' }));
}

TEST(ScriptedTouch, ManyTimesGoThereAndBack)
{
    ScriptedTouch touch;
    touch.Start({ .x = 0, .y = 0, .toX = 100, .toY = 0, .ms = 50, .times = 2 });
    std::vector<Sent> ends;
    for (const Sent& s : Play(touch, 0, 2000, 10))
    {
        if (s.what != 'm')
        {
            ends.push_back(s);
        }
    }
    EXPECT_EQ(ends, (std::vector<Sent>{ { 0, 0, 'd' }, { 100, 0, 'u' }, { 100, 0, 'd' }, { 0, 0, 'u' } }));
}

TEST(ScriptedTouch, AnotherOneLiftsTheFingerFirst)
{
    ScriptedTouch touch;
    touch.Start({ .x = 0, .y = 0, .toX = 100, .toY = 0, .ms = 1000 });
    Play(touch, 0, 100, 10);
    touch.Start({ .x = 7, .y = 7, .toX = 7, .toY = 7 });
    const std::vector<Sent> sent = Play(touch, 110, 1000, 10);
    ASSERT_GE(sent.size(), 3u);
    EXPECT_EQ(sent[0].what, 'u');
    EXPECT_EQ(sent[1], (Sent{ 7, 7, 'd' }));
    EXPECT_EQ(sent.back(), (Sent{ 7, 7, 'u' }));
}
