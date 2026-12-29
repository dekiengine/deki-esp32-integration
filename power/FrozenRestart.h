#pragma once

namespace DekiEsp32
{

/// Restarts the board when it freezes: the chip's own watchdog, which has a
/// clock of its own, restarts all of it once it has not been fed for
/// kFrozenSeconds. A timer feeds it, not the game's frames, so a long load
/// does not count as a freeze. A debugger that stops the chip turns it off.
constexpr int kFrozenSeconds = 10;

/// False when the timer could not be made; the watchdog is then left off.
bool StartFrozenRestart();

/// Before a sleep the board wakes from by starting again.
void StopFrozenRestart();

}
