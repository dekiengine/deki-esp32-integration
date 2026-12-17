#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <utility>

namespace DekiEsp32
{

/// A finger that is not there: a tap or a drag played frame by frame, for
/// trying a board's screen from the editor (the device_touch tool).
///
/// Asked for as `DEKI:TOUCH <x> <y> <to x> <to y> <ms> <times>`, in screen
/// pixels: the finger goes down at the first point, is at the second after
/// that many milliseconds, rests there a moment and lifts. More than once, it
/// goes there and back by turns, lifting in between.
class ScriptedTouch
{
public:
    struct Plan
    {
        int32_t x = 0, y = 0;
        int32_t toX = 0, toY = 0;
        uint32_t ms = 60;
        uint32_t times = 1;
    };

    /// How long it rests at the end before it lifts, so that a drag ends
    /// there and is not a flick, and how long it is away before the next.
    static constexpr uint32_t kRestMs = 80;
    static constexpr uint32_t kAwayMs = 250;

    /// Reads a request's numbers: two points, and the rest if it has them.
    static bool Read(const char* numbers, Plan& out)
    {
        Plan plan;
        long x = 0, y = 0, toX = 0, toY = 0;
        unsigned long ms = plan.ms, times = plan.times;
        const int got = std::sscanf(numbers, "%ld %ld %ld %ld %lu %lu", &x, &y, &toX, &toY, &ms, &times);
        if (got < 4)
        {
            return false;
        }
        plan.x = static_cast<int32_t>(x);
        plan.y = static_cast<int32_t>(y);
        plan.toX = static_cast<int32_t>(toX);
        plan.toY = static_cast<int32_t>(toY);
        plan.ms = static_cast<uint32_t>(std::clamp(ms, 1ul, 20000ul));
        plan.times = static_cast<uint32_t>(std::clamp(times, 1ul, 100ul));
        out = plan;
        return true;
    }

    static uint32_t Lasts(const Plan& plan) { return plan.times * (plan.ms + kRestMs + kAwayMs); }

    /// From the next Step on. One that plays is let go of first (Step lifts it).
    void Start(const Plan& plan)
    {
        m_Next = plan;
        m_Waiting = true;
    }

    bool IsPlaying() const { return m_Left > 0 || m_Down || m_Waiting; }

    /// Once a frame. `send(x, y, down, move, up)` has what the finger did.
    template <typename Send> void Step(uint64_t nowMs, Send&& send)
    {
        if (m_Waiting)
        {
            if (m_Down)
            {
                Lift(send);
                return;
            }
            m_Waiting = false;
            m_Plan = m_Next;
            m_Left = m_Plan.times;
            m_StartMs = nowMs;
        }
        if (m_Left == 0)
        {
            return;
        }
        const uint64_t in = nowMs - m_StartMs;
        if (!m_Down)
        {
            if (nowMs < m_StartMs)
            {
                return;
            }
            m_X = m_Plan.x;
            m_Y = m_Plan.y;
            m_Down = true;
            send(m_X, m_Y, true, false, false);
            return;
        }
        const int64_t part = static_cast<int64_t>(std::min<uint64_t>(in, m_Plan.ms));
        const int64_t whole = m_Plan.ms;
        const int32_t x = m_Plan.x + static_cast<int32_t>((m_Plan.toX - m_Plan.x) * part / whole);
        const int32_t y = m_Plan.y + static_cast<int32_t>((m_Plan.toY - m_Plan.y) * part / whole);
        if (x != m_X || y != m_Y)
        {
            m_X = x;
            m_Y = y;
            send(m_X, m_Y, false, true, false);
            return;
        }
        if (in >= m_Plan.ms + kRestMs)
        {
            Lift(send);
            --m_Left;
            std::swap(m_Plan.x, m_Plan.toX);
            std::swap(m_Plan.y, m_Plan.toY);
            m_StartMs = nowMs + kAwayMs;
        }
    }

private:
    template <typename Send> void Lift(Send&& send)
    {
        m_Down = false;
        send(m_X, m_Y, false, false, true);
    }

    Plan m_Plan{};
    Plan m_Next{};
    bool m_Waiting = false;
    bool m_Down = false;
    uint32_t m_Left = 0;
    uint64_t m_StartMs = 0;
    int32_t m_X = 0, m_Y = 0;
};

}  // namespace DekiEsp32
