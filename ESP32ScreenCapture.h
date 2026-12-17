#pragma once

namespace DekiEsp32
{

/// Sends the frame on screen over the serial console when the editor asks,
/// for its device_screenshot tool: shows what the board really drew, which the
/// editor's play mode cannot.
///
/// The request is the line `DEKI:SCREENSHOT`, or `DEKI:SCREENSHOT <baud>`.
/// The answer is
///
///     [DEKI:SCREENSHOT:BAUD <baud>]
///     DEKI:SCREENSHOT:BEGIN <width> <height> <format> <bytes>
///     ~<the framebuffer, base64, in lines>
///     DEKI:SCREENSHOT:END <crc32 of the bytes, 8 hex digits>
///
/// or `DEKI:SCREENSHOT:ERROR <reason>`. A line without the '~' between BEGIN
/// and END is a log line of another task's, not the frame's. With a baud
/// rate, a UART console moves to it for the frame as it does for DEKI:FRAME
/// below (a 1024x600 frame is two and a half minutes at 115200). The bytes are the engine's framebuffer
/// as it sits in memory (RGB565 is little-endian; RGB565_BE and RGB565A8_BE
/// on a board built with DEKI_RGB565_BIG_ENDIAN), as last presented: the
/// request is answered from a per-frame update, before the frame is drawn.
///
/// `DEKI:SCREENSHOT <baud> numbered` asks for numbered lines, for a bridge
/// that drops a character now and then at a fast rate (a CH340 at 921600):
///
///     DEKI:SCREENSHOT:BEGIN <width> <height> <format> <bytes> numbered
///     ~<index>:<72 bytes, base64>:<check>
///     DEKI:SCREENSHOT:END <crc32>
///
/// where the check is the low 16 bits of the CRC-32 of the line's bytes begun
/// from its index, 4 hex digits. The board then stays at that rate, the game
/// still paused, and answers `DEKI:SCREENSHOT:AGAIN <index> <index> ...` with
/// those lines and the END line again, until `DEKI:SCREENSHOT:DONE` or three
/// quiet seconds.
///
/// Two more requests, for measuring a game on the hardware:
///
///     DEKI:STATS          -> DEKI:STATS fps=.. frameMs=.. updateMs=.. renderMs=..
///                            presentMs=.. worstFrameMs=.. worstWorkMs=.. shownFps=..
///                            frames=.. internalFree=.. externalFree=..
///                            (since the last DEKI:STATS: averages, the longest
///                            frame, the most a frame spent updating and drawing,
///                            and the frames the panel put up a second where the
///                            display counts them; the frame held up by sending
///                            the reply is not counted)
///     DEKI:SAMPLE <us>    -> DEKI:SAMPLES kept=.. total=.. slowFrames=.. frames=.. periodUs=..
///                            DEKI:SAMPLE <address, hex> <returns to, hex> <count>   (one a place)
///                            DEKI:SAMPLES:END
///                         or DEKI:SAMPLES:ERROR <reason>
///                            (twelve seconds later: where the game's task was,
///                            2500 times a second, in the frames that took at
///                            least that many microseconds; 0 is every frame. The
///                            editor's device_code_profile names the functions.)
///     DEKI:SCENE <guid>   -> DEKI:SCENE:OK <guid>, having opened that scene asset
///                            as the game's scene, or DEKI:SCENE:ERROR ...
///     DEKI:TOUCH <x> <y> <to x> <to y> <ms> <times>
///                         -> DEKI:TOUCH:OK <how long it takes, ms>, and a
///                            finger that is not there taps or drags
///                            (ScriptedTouch.h), or DEKI:TOUCH:ERROR ...
///
/// The game pauses while the frame is sent (about a second for 320x240), and
/// that time is not counted as a frame: nothing timed jumps ahead.
///
/// And the Frame Debugger's, in a development build (DEKI_DEVELOPMENT), for a
/// board with no network to reach it by (FrameDebugLink.h):
///
///     DEKI:FRAME [<baud>] -> [DEKI:FRAME:BAUD <baud>]
///                            DEKI:FRAME:BEGIN
///                            ~<the frame, FrameDebug::StreamTo's bytes, base64, in lines>
///                            DEKI:FRAME:END <crc32 of the bytes, 8 hex digits> <bytes>
///                         or DEKI:FRAME:ERROR <reason>
///     DEKI:FRAME:CONTINUE -> DEKI:FRAME:CONTINUED
///
/// The next frame is drawn whole and taken apart step by step, each step
/// sent as it is drawn, and the game pauses on it until DEKI:FRAME:CONTINUE.
/// With a baud rate, a UART console says DEKI:FRAME:BAUD at the one it has,
/// moves to that rate for the frame (the other end has 0.3 s to follow), and
/// back once it is sent: a frame is megabytes, minutes at 115200. A USB
/// Serial/JTAG console has no rate to change and says nothing of it.
///
/// Started by the package at boot; costs one FIFO poll a frame.
void StartScreenCapture();

}  // namespace DekiEsp32
