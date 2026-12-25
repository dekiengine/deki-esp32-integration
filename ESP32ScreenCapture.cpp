#include "ESP32ScreenCapture.h"

#include "ScriptedTouch.h"

#if defined(ESP32)

#include <deki/Engine.h>
#include <deki/Scene.h>
#include <deki/Time.h>
#include <deki/providers/IInputSystem.h>
#include <deki/providers/Memory.h>
#include <deki/assets/AssetManager.h>
#include <deki/reflection/ComponentRegistry.h>

#include "DekiRenderSystem.h"  // from deki-rendering
// from deki-rendering
#include "FrameDebug.h"
#include "RenderProfiler.h"    // from deki-rendering

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

// The consoles the editor may talk to. ESP-IDF reads the USB Serial/JTAG
// console only through its driver, which the firmware does not install (the
// console would then go through it too), so that one is read from its FIFO
// here; a UART console is read through stdin, which works without a driver.
// A UART console with USB Serial/JTAG as the second one (ESP-IDF's default on
// the ESP32-S3 and the P4) is read on both: a board wired to the computer
// through a USB-UART bridge talks on the UART, one plugged into the chip's
// own USB port on the other. Replies go to stdout, which reaches both.
#if defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG) || defined(CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG)
#include "hal/usb_serial_jtag_ll.h"
#define DEKI_CAPTURE_USB_SERIAL_JTAG 1
#endif
#if !defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG)
#define DEKI_CAPTURE_STDIN 1
#endif
// A UART console can change its rate for a frame sent whole or taken apart.
#if defined(CONFIG_ESP_CONSOLE_UART)
#include "driver/uart.h"
#define DEKI_CAPTURE_UART_RATE 1
#endif

namespace DekiEsp32
{

namespace
{

constexpr char kRequest[] = "DEKI:SCREENSHOT";
constexpr size_t kRequestLength = sizeof(kRequest) - 1;
constexpr char kStatsRequest[] = "DEKI:STATS";
constexpr size_t kStatsRequestLength = sizeof(kStatsRequest) - 1;
constexpr char kProfileRequest[] = "DEKI:PROFILE";
constexpr size_t kProfileRequestLength = sizeof(kProfileRequest) - 1;
constexpr char kProfileOffRequest[] = "DEKI:PROFILE:OFF";
constexpr size_t kProfileOffRequestLength = sizeof(kProfileOffRequest) - 1;
constexpr char kMemoryRequest[] = "DEKI:MEMORY";
constexpr char kSampleRequest[] = "DEKI:SAMPLE";
constexpr size_t kSampleRequestLength = sizeof(kSampleRequest) - 1;
constexpr size_t kMemoryRequestLength = sizeof(kMemoryRequest) - 1;
constexpr char kSceneRequest[] = "DEKI:SCENE ";
constexpr size_t kSceneRequestLength = sizeof(kSceneRequest) - 1;
constexpr char kTouchRequest[] = "DEKI:TOUCH ";
constexpr size_t kTouchRequestLength = sizeof(kTouchRequest) - 1;
constexpr char kFrameRequest[] = "DEKI:FRAME";
constexpr size_t kFrameRequestLength = sizeof(kFrameRequest) - 1;
constexpr char kFrameContinueRequest[] = "DEKI:FRAME:CONTINUE";
constexpr size_t kFrameContinueRequestLength = sizeof(kFrameContinueRequest) - 1;

// Frame statistics over windows of about a second: how many frames, how long
// they took from one update to the next, and the engine's split of each.
struct FrameWindow
{
    uint32_t frames = 0;
    int64_t frameUs = 0;
    uint32_t updateMs = 0;
    uint32_t renderMs = 0;
    uint32_t presentMs = 0;
    // the longest frame, to the one after it
    uint64_t worstUs = 0;
    // the most any frame spent updating, drawing and presenting
    uint32_t worstWorkMs = 0;
    // frames the panel put up meanwhile, where the display counts them
    uint32_t shown = 0;
    // how long the window lasted
    uint32_t windowUs = 0;
};
uint64_t s_ShownAtWindowStart = 0;
FrameWindow s_Window;
FrameWindow s_LastWindow;  // the last complete one, for DEKI:STATS
int64_t s_WindowStartUs = 0;
int64_t s_LastPollUs = 0;

// "DEKI:SCENE " and a GUID is the longest request.
char s_Line[64];
size_t s_LineLength = 0;
bool s_LineTooLong = false;

// Frames left to wait for a screenshot asked of a frame drawn in strips,
// which has no whole frame until the next one is put together for it.
int s_ScreenshotWait = 0;
// The rate the screenshot waited for is to be sent at, 0 for the console's.
uint32_t s_ScreenshotBaud = 0;
// Whether the screenshot waited for is to be sent in numbered lines.
bool s_ScreenshotNumbered = false;

// Sends what was written. The USB Serial/JTAG console sends a packet when its
// 64-byte FIFO fills or is flushed, and a flush made while the packet before
// is still going out is lost: a reply's last packet then waited for the next
// reply to push it out. Flushing again once the FIFO takes it sends it now.
void Flush()
{
    std::fflush(stdout);
#if defined(DEKI_CAPTURE_USB_SERIAL_JTAG)
    const int64_t until = esp_timer_get_time() + 50000;
    while (!usb_serial_jtag_ll_txfifo_writable() && esp_timer_get_time() < until)
    {
    }
    usb_serial_jtag_ll_txfifo_flush();
#endif
}

// A short reply sent while the game is being measured: the frame does not wait
// for the packet before it to leave, which the computer may take tens of
// milliseconds to fetch. It is flushed from a later pass of the main loop.
bool s_FlushDue = false;

void FlushLater()
{
    std::fflush(stdout);
    s_FlushDue = true;
}

void FlushIfDue()
{
    if (!s_FlushDue)
    {
        return;
    }
#if defined(DEKI_CAPTURE_USB_SERIAL_JTAG)
    if (!usb_serial_jtag_ll_txfifo_writable())
    {
        return;
    }
    usb_serial_jtag_ll_txfifo_flush();
#endif
    s_FlushDue = false;
}

const char* FormatName(Deki::ColorFormat format)
{
    switch (format)
    {
        // A big-endian build (DEKI_RGB565_BIG_ENDIAN) says so, since the
        // bytes are sent as they sit in memory.
        case Deki::ColorFormat::RGB565: return Deki::kRGB565BigEndian ? "RGB565_BE" : "RGB565";
        case Deki::ColorFormat::RGB888: return "RGB888";
        case Deki::ColorFormat::ARGB8888: return "ARGB8888";
        case Deki::ColorFormat::RGB565A8: return Deki::kRGB565BigEndian ? "RGB565A8_BE" : "RGB565A8";
    }
    return "UNKNOWN";
}

// Moves a UART console to `baud`, for megabytes to send; false on a console
// that has no rate to change (USB Serial/JTAG), which says nothing of it.
bool SetConsoleRate(uint32_t baud)
{
#if defined(DEKI_CAPTURE_UART_RATE)
    // What was written leaves at the old rate first.
    std::fflush(stdout);
    uart_wait_tx_idle_polling(static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM));
    uart_set_baudrate(static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM), baud);
    return true;
#else
    (void)baud;
    return false;
#endif
}

// One byte from the console, or -1 when none is waiting: from the USB
// Serial/JTAG FIFO or stdin, whichever this console reads (see above).
int ReadConsoleByte()
{
#if defined(DEKI_CAPTURE_USB_SERIAL_JTAG)
    if (usb_serial_jtag_ll_rxfifo_data_available())
    {
        uint8_t c = 0;
        if (usb_serial_jtag_ll_read_rxfifo(&c, 1) == 1)
        {
            return c;
        }
    }
#endif
#if defined(DEKI_CAPTURE_STDIN)
    static bool s_NonBlocking = false;
    if (!s_NonBlocking)
    {
        const int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
        fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
        s_NonBlocking = true;
    }
    char c = 0;
    if (read(STDIN_FILENO, &c, 1) == 1)
    {
        return static_cast<unsigned char>(c);
    }
#endif
    return -1;
}

// The frame goes in lines of 72 bytes.
constexpr size_t kFrameLineBytes = 72;

// Line `index` of the frame: its bytes in base64, marked with a '~' (the
// console turns a newline byte into CR LF, so the bytes cannot be sent as
// they are, and a log line another task writes in between is told apart).
// A numbered line is `~<index>:<base64>:<check>`, the check the low 16 bits
// of the CRC-32 of its bytes begun from the index: the editor puts it in its
// place, and tells one a character went missing from.
void SendFrameLine(const uint8_t* frame, size_t bytes, size_t index, bool numbered)
{
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const size_t at = index * kFrameLineBytes;
    const uint8_t* b = frame + at;
    const size_t n = std::min(bytes - at, kFrameLineBytes);
    char line[128];
    size_t out = 0;
    line[out++] = '~';
    if (numbered)
    {
        out += static_cast<size_t>(std::snprintf(line + out, sizeof(line) - out, "%u:", static_cast<unsigned>(index)));
    }
    for (size_t i = 0; i < n; i += 3)
    {
        const uint32_t b0 = b[i];
        const uint32_t b1 = (i + 1 < n) ? b[i + 1] : 0;
        const uint32_t b2 = (i + 2 < n) ? b[i + 2] : 0;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        line[out++] = kAlphabet[(v >> 18) & 63];
        line[out++] = kAlphabet[(v >> 12) & 63];
        line[out++] = (i + 1 < n) ? kAlphabet[(v >> 6) & 63] : '=';
        line[out++] = (i + 2 < n) ? kAlphabet[v & 63] : '=';
    }
    if (numbered)
    {
        const uint32_t check = esp_rom_crc32_le(static_cast<uint32_t>(index), b, static_cast<uint32_t>(n)) & 0xFFFFu;
        out += static_cast<size_t>(
            std::snprintf(line + out, sizeof(line) - out, ":%04x", static_cast<unsigned>(check)));
    }
    line[out++] = '\n';
    std::fwrite(line, 1, out, stdout);
}

// After a numbered frame, the lines the editor asks for again: a bridge such
// as the CH340 drops a character now and then at 921600 baud. Each
// `DEKI:SCREENSHOT:AGAIN <index> <index> ...` is answered with those lines
// and the end line again, until `DEKI:SCREENSHOT:DONE` or three quiet
// seconds. The game still waits, so the lines are of the same frame.
void SendLinesAgain(const uint8_t* frame, size_t bytes, uint32_t crc)
{
    static constexpr char kAgain[] = "DEKI:SCREENSHOT:AGAIN";
    static constexpr char kDone[] = "DEKI:SCREENSHOT:DONE";
    constexpr int64_t kQuietUs = 3000000;
    const size_t lines = (bytes + kFrameLineBytes - 1) / kFrameLineBytes;
    char request[160];
    size_t length = 0;
    bool tooLong = false;
    int64_t now = esp_timer_get_time();
    int64_t quietUntil = now + kQuietUs;
    int64_t yieldedUs = now;
    while (now < quietUntil)
    {
        const int c = ReadConsoleByte();
        now = esp_timer_get_time();
        if (c < 0)
        {
            // a moment for the idle task now and then, as while sending
            if (now - yieldedUs > 200000)
            {
                Deki::Time::Delay(1);
                yieldedUs = esp_timer_get_time();
            }
            continue;
        }
        if (c != '\n' && c != '\r')
        {
            if (length < sizeof(request))
            {
                request[length++] = static_cast<char>(c);
            }
            else
            {
                tooLong = true;
            }
            continue;
        }
        const std::string_view line(request, tooLong ? 0 : length);
        length = 0;
        tooLong = false;
        if (line == kDone)
        {
            return;
        }
        if (line.substr(0, sizeof(kAgain) - 1) != kAgain)
        {
            continue;
        }
        // the numbers after the name; one out of range is passed over
        size_t index = 0;
        size_t digits = 0;
        for (size_t i = sizeof(kAgain) - 1; i <= line.size(); ++i)
        {
            const char d = i < line.size() ? line[i] : ' ';
            if (d >= '0' && d <= '9')
            {
                if (++digits <= 7)
                {
                    index = index * 10u + static_cast<size_t>(d - '0');
                }
                continue;
            }
            if (digits > 0 && digits <= 7 && index < lines)
            {
                SendFrameLine(frame, bytes, index, true);
            }
            index = 0;
            digits = 0;
        }
        std::printf("DEKI:SCREENSHOT:END %08x\n", static_cast<unsigned>(crc));
        Flush();
        now = esp_timer_get_time();
        quietUntil = now + kQuietUs;
    }
}

void SendFrame(uint32_t baud, bool numbered)
{
    const Deki::Engine& engine = Deki::Engine::GetInstance();
    const uint8_t* frame = engine.GetFrameBuffer();
    const int32_t width = engine.GetScreenWidth();
    const int32_t height = engine.GetScreenHeight();
    if (!frame || width <= 0 || height <= 0)
    {
        std::printf("\nDEKI:SCREENSHOT:ERROR no frame has been drawn yet\n");
        Flush();
        return;
    }

    const Deki::ColorFormat format = engine.GetFrameBufferFormat();
    const size_t bytes = Deki::FrameBufferBytes(format, width, height);
    const uint32_t crc = esp_rom_crc32_le(0, frame, static_cast<uint32_t>(bytes));

    // At the rate asked for, where the console has one to change: a 1024x600
    // frame is two and a half minutes at 115200.
    bool moved = false;
#if defined(DEKI_CAPTURE_UART_RATE)
    if (baud != 0 && baud != CONFIG_ESP_CONSOLE_UART_BAUDRATE)
    {
        std::printf("\nDEKI:SCREENSHOT:BAUD %u\n", static_cast<unsigned>(baud));
        Flush();
        moved = SetConsoleRate(baud);
        // The other end moves to it once it reads the line.
        Deki::Time::Delay(300);
    }
#else
    (void)baud;
#endif

    // A newline first: the request can arrive in the middle of a log line.
    std::printf("\nDEKI:SCREENSHOT:BEGIN %d %d %s %u%s\n", static_cast<int>(width), static_cast<int>(height),
                FormatName(format), static_cast<unsigned>(bytes), numbered ? " numbered" : "");

    int64_t yieldedUs = esp_timer_get_time();
    const size_t lines = (bytes + kFrameLineBytes - 1) / kFrameLineBytes;
    for (size_t index = 0; index < lines; ++index)
    {
        // A big frame holds this core for many seconds: a moment for its
        // idle task now and then keeps the task watchdog from printing into
        // the lines.
        if (esp_timer_get_time() - yieldedUs > 500000)
        {
            Deki::Time::Delay(1);
            yieldedUs = esp_timer_get_time();
        }
        SendFrameLine(frame, bytes, index, numbered);
    }

    std::printf("DEKI:SCREENSHOT:END %08x\n", static_cast<unsigned>(crc));
    Flush();
    if (numbered)
    {
        SendLinesAgain(frame, bytes, crc);
    }
    // Only a UART console has that setting: a board whose console is on USB has none
#if defined(DEKI_CAPTURE_UART_RATE)
    if (moved)
    {
        SetConsoleRate(CONFIG_ESP_CONSOLE_UART_BAUDRATE);
    }
#else
    (void)moved;
#endif

    // Sending took about a second the game did not see go by: without this
    // the next frame is a second long, and everything timed jumps ahead.
    Deki::Time::ResetFrameTime();
}

// The heap's own figures, which also cover what the engine does not place
// (containers, ESP-IDF's own). Only heap_caps can say them.
struct HeapFigures
{
    unsigned internalFree;
    unsigned externalFree;
    unsigned internalMinFree;  ///< the least free since boot
    unsigned externalMinFree;
    unsigned internalTotal;
    unsigned externalTotal;
};

HeapFigures ReadHeap()
{
    HeapFigures h{};
    h.internalFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);  // deki-alloc-ok: a query, not an allocation
    h.externalFree = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);    // deki-alloc-ok: a query, not an allocation
    h.internalMinFree =
        heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);  // deki-alloc-ok: a query, not an allocation
    h.externalMinFree =
        heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);           // deki-alloc-ok: a query, not an allocation
    h.internalTotal = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);  // deki-alloc-ok: a query, not an allocation
    h.externalTotal = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);    // deki-alloc-ok: a query, not an allocation
    return h;
}

void SendStats()
{
    const FrameWindow& w = s_LastWindow;
    if (w.frames == 0)
    {
        std::printf("\nDEKI:STATS:ERROR no frames counted yet\n");
        Flush();
        return;
    }
    // In hundredths, formatted as integers, and the line written whole.
    const uint32_t frames = w.frames;
    const uint32_t frameCs = static_cast<uint32_t>(w.frameUs / 10 / frames);
    const uint32_t fpsDs = frameCs > 0 ? 1000000u / frameCs : 0;  // tenths
    const uint32_t updateCs = w.updateMs * 100 / frames;
    const uint32_t renderCs = w.renderMs * 100 / frames;
    const uint32_t presentCs = w.presentMs * 100 / frames;
    // How frames reach the screen (RenderingProjectSettings::frameMode as
    // the render system decided it); the reason is in the boot log.
    const int32_t bandRows = DekiRendering::DekiRenderSystem::LastFrameModeRows();
    const HeapFigures heap = ReadHeap();
    // Frames the panel showed a second, in tenths; 0 where the display does
    // not count them.
    const uint32_t shownDs =
        w.windowUs > 0 ? static_cast<uint32_t>(static_cast<uint64_t>(w.shown) * 10000000u / w.windowUs) : 0;
    char line[340];
    const int n = std::snprintf(
        line, sizeof(line),
        "\nDEKI:STATS fps=%u.%u frameMs=%u.%02u updateMs=%u.%02u renderMs=%u.%02u presentMs=%u.%02u frames=%u "
        "worstFrameMs=%u.%02u worstWorkMs=%u shownFps=%u.%u internalFree=%u externalFree=%u frameMode=%s "
        "bandRows=%d\n",
        static_cast<unsigned>(fpsDs / 10), static_cast<unsigned>(fpsDs % 10), static_cast<unsigned>(frameCs / 100),
        static_cast<unsigned>(frameCs % 100), static_cast<unsigned>(updateCs / 100),
        static_cast<unsigned>(updateCs % 100), static_cast<unsigned>(renderCs / 100),
        static_cast<unsigned>(renderCs % 100), static_cast<unsigned>(presentCs / 100),
        static_cast<unsigned>(presentCs % 100), static_cast<unsigned>(frames),
        static_cast<unsigned>(w.worstUs / 1000), static_cast<unsigned>(w.worstUs / 10 % 100),
        static_cast<unsigned>(w.worstWorkMs), static_cast<unsigned>(shownDs / 10),
        static_cast<unsigned>(shownDs % 10), heap.internalFree, heap.externalFree,
        bandRows > 0 ? "strips" : "whole", static_cast<int>(bandRows));
    std::fwrite(line, 1, n > 0 ? static_cast<size_t>(n) : 0, stdout);
    Flush();
}

// The last two parts of a path, such as "deki-2d/BitmapFont.cpp": the folder
// says which package, and the whole build path would only add noise.
const char* ShortPath(const char* path)
{
    if (!path)
    {
        return "?";
    }
    const char* last = path;
    const char* before = path;
    for (const char* p = path; *p; ++p)
    {
        if (*p == '/' || *p == '\\')
        {
            before = last;
            last = p + 1;
        }
    }
    return before;
}

// Where the memory is: each region's use, peak, free space, low-water mark and
// size, then one line per call site that allocated through the engine. The
// engine counts what it placed; the heap's own figures say what else is there.
void SendMemory()
{
    const Deki::MemoryStats stats = Deki::Memory::GetStats();
    const HeapFigures heap = ReadHeap();
    const uint32_t sites = Deki::Memory::GetSiteCount();
    std::printf("\nDEKI:MEMORY internal=%u external=%u internalPeak=%u externalPeak=%u internalFree=%u "
                "externalFree=%u internalMinFree=%u externalMinFree=%u internalTotal=%u externalTotal=%u sites=%u\n",
                static_cast<unsigned>(stats.internalRamAllocated), static_cast<unsigned>(stats.externalAllocated),
                static_cast<unsigned>(Deki::Memory::GetPeakInternal()),
                static_cast<unsigned>(Deki::Memory::GetPeakExternal()), heap.internalFree, heap.externalFree,
                heap.internalMinFree, heap.externalMinFree, heap.internalTotal, heap.externalTotal,
                static_cast<unsigned>(sites));
    for (uint32_t i = 0; i < sites; ++i)
    {
        Deki::MemorySite site{};
        if (!Deki::Memory::GetSite(i, site))
        {
            break;
        }
        // The function goes last: its signature has spaces in it.
        std::printf("DEKI:MEMORY:SITE internal=%u external=%u peak=%u blocks=%u at=%s:%u fn=%s\n",
                    static_cast<unsigned>(site.internalBytes), static_cast<unsigned>(site.externalBytes),
                    static_cast<unsigned>(site.peakBytes), static_cast<unsigned>(site.blocks),
                    site.file ? ShortPath(site.file) : "-", static_cast<unsigned>(site.line),
                    site.function ? site.function : "-");
    }
    std::printf("DEKI:MEMORY:END\n");
    Flush();
}

// ---------------------------------------------------------------------------
// Where the processor is: sampled
// ---------------------------------------------------------------------------
// DEKI:SAMPLE <microseconds> notes, 2500 times a second for twelve seconds,
// the instruction the game's task was at and the one it returns to, then
// sends those noted in frames that took at least that long, each address
// pair with how often it was seen. The editor turns addresses into function
// names. What no timer in the code was put around shows here.
struct CodeSample
{
    uint32_t pc, ra, frame;
};
constexpr uint32_t kSamplePeriodUs = 400;
constexpr uint32_t kSampleMost = 30000;
constexpr uint32_t kSampleFramesMost = 2048;
CodeSample* s_Samples = nullptr;
uint32_t* s_SampleFrameUs = nullptr;
volatile uint32_t s_SampleCount = 0;
volatile uint32_t s_SampleFrame = 0;
uint32_t s_SampleSlowerUs = 0;
int64_t s_SampleFrameStartUs = 0;
int64_t s_SampleEndUs = 0;
TaskHandle_t s_SampleTask = nullptr;
esp_timer_handle_t s_SampleTimer = nullptr;
bool s_Sampling = false;

// From the timer's task, above the game's and on its core: the game's task
// is not running, and what it was at is at the top of its stack (the frame
// the port saves there starts with the instruction's address, then ra).
void SampleTick(void*)
{
    const uint32_t n = s_SampleCount;
    if (n < kSampleMost)
    {
        const uint32_t* top = *reinterpret_cast<const uint32_t* const*>(s_SampleTask);
        s_Samples[n] = CodeSample{ top[0], top[1], s_SampleFrame };
        s_SampleCount = n + 1;
    }
}

void StartSampling(uint32_t slowerThanUs)
{
    if (s_Sampling)
    {
        return;
    }
    if (!s_Samples)
    {
        s_Samples = static_cast<CodeSample*>(heap_caps_malloc(sizeof(CodeSample) * kSampleMost, MALLOC_CAP_SPIRAM));
        s_SampleFrameUs = static_cast<uint32_t*>(heap_caps_malloc(sizeof(uint32_t) * kSampleFramesMost, MALLOC_CAP_SPIRAM));
    }
    if (!s_SampleTimer)
    {
        esp_timer_create_args_t args = {};
        args.callback = &SampleTick;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "deki_sample";
        esp_timer_create(&args, &s_SampleTimer);
    }
    if (!s_Samples || !s_SampleFrameUs || !s_SampleTimer)
    {
        std::printf("\nDEKI:SAMPLES:ERROR no memory\n");
        Flush();
        return;
    }
    s_SampleTask = xTaskGetCurrentTaskHandle();
    s_SampleSlowerUs = slowerThanUs;
    s_SampleCount = 0;
    s_SampleFrame = 0;
    s_SampleFrameStartUs = esp_timer_get_time();
    s_SampleEndUs = s_SampleFrameStartUs + 12000000;
    s_Sampling = true;
    esp_timer_start_periodic(s_SampleTimer, kSamplePeriodUs);
}

void RestartCount();

// Once a frame while sampling: the frame's length is noted, and once the
// time is up the samples are sent.
void SampleFrame()
{
    const int64_t now = esp_timer_get_time();
    const uint32_t frame = s_SampleFrame;
    s_SampleFrameUs[frame] = static_cast<uint32_t>(now - s_SampleFrameStartUs);
    s_SampleFrameStartUs = now;
    if (frame + 1 < kSampleFramesMost && now < s_SampleEndUs && s_SampleCount < kSampleMost)
    {
        s_SampleFrame = frame + 1;
        return;
    }
    esp_timer_stop(s_SampleTimer);
    s_Sampling = false;
    const uint32_t frames = frame + 1;
    const uint32_t total = s_SampleCount;
    uint32_t slowFrames = 0;
    for (uint32_t f = 0; f < frames; ++f)
    {
        slowFrames += s_SampleFrameUs[f] >= s_SampleSlowerUs ? 1u : 0u;
    }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < total; ++i)
    {
        const CodeSample c = s_Samples[i];
        if (c.frame < frames && s_SampleFrameUs[c.frame] >= s_SampleSlowerUs)
        {
            s_Samples[kept++] = c;
        }
    }
    std::sort(s_Samples, s_Samples + kept, [](const CodeSample& a, const CodeSample& b)
              { return a.pc != b.pc ? a.pc < b.pc : a.ra < b.ra; });
    std::printf("\nDEKI:SAMPLES kept=%u total=%u slowFrames=%u frames=%u periodUs=%u\n", static_cast<unsigned>(kept),
                static_cast<unsigned>(total), static_cast<unsigned>(slowFrames), static_cast<unsigned>(frames),
                static_cast<unsigned>(kSamplePeriodUs));
    // Which frames those were: when each began, and how long it took.
    uint64_t atUs = 0;
    for (uint32_t f = 0; f < frames; ++f)
    {
        if (s_SampleFrameUs[f] >= s_SampleSlowerUs)
        {
            std::printf("DEKI:SAMPLE:FRAME at=%u ms=%u\n", static_cast<unsigned>(atUs / 1000),
                        static_cast<unsigned>(s_SampleFrameUs[f] / 1000));
        }
        atUs += s_SampleFrameUs[f];
    }
    for (uint32_t i = 0; i < kept;)
    {
        uint32_t j = i;
        while (j < kept && s_Samples[j].pc == s_Samples[i].pc && s_Samples[j].ra == s_Samples[i].ra)
        {
            ++j;
        }
        std::printf("DEKI:SAMPLE %08x %08x %u\n", static_cast<unsigned>(s_Samples[i].pc),
                    static_cast<unsigned>(s_Samples[i].ra), static_cast<unsigned>(j - i));
        if ((i & 0xFF) == 0)
        {
            Flush();
        }
        i = j;
    }
    std::printf("DEKI:SAMPLES:END\n");
    Flush();
    RestartCount();
}

// Counts the frame that just ended. Called once a frame, from Poll.
void CountFrame()
{
    const int64_t now = esp_timer_get_time();
    if (s_LastPollUs != 0)
    {
        const Deki::Engine::FrameTimings t = Deki::Engine::GetInstance().GetLastFrameTimings();
        ++s_Window.frames;
        s_Window.frameUs += now - s_LastPollUs;
        s_Window.updateMs += t.update;
        s_Window.renderMs += t.render;
        s_Window.presentMs += t.present;
        // The slowest frame of the window: how long until the next one, and
        // how much of that was the game's own work. An average hides a few
        // frames that each took two refreshes.
        s_Window.worstUs = std::max<uint64_t>(s_Window.worstUs, static_cast<uint64_t>(now - s_LastPollUs));
        s_Window.worstWorkMs = std::max<uint32_t>(s_Window.worstWorkMs, t.update + t.render + t.present);
    }
    else if (s_Window.frames == 0)
    {
        s_WindowStartUs = now;
    }
    s_LastPollUs = now;
    if (now - s_WindowStartUs >= 1000000 && s_Window.frames > 0)
    {
        // What the player saw: the frames the panel put up, which a game
        // faster or slower than the panel does not match frame for frame.
        uint64_t shown = 0, lastShownUs = 0;
        Deki::IDisplay* display = Deki::Engine::GetInstance().GetDisplay();
        if (display && display->GetFramesShown(&shown, &lastShownUs))
        {
            s_Window.shown = static_cast<uint32_t>(shown - s_ShownAtWindowStart);
            s_ShownAtWindowStart = shown;
        }
        s_Window.windowUs = static_cast<uint32_t>(now - s_WindowStartUs);
        s_LastWindow = s_Window;
        s_Window = FrameWindow{};
        s_WindowStartUs = now;
    }
}

// After a pause that is not the game's (sending a screenshot), counting starts
// afresh, so the pause is not taken for a slow frame.
void RestartCount()
{
    s_Window = FrameWindow{};
    s_LastPollUs = 0;
}

// Opens the scene asset `guid` as the game's scene, as a scene link would:
// for measuring each scene without someone there to press its button.
void OpenScene(const std::string& guid)
{
    auto* assets = Deki::AssetManager::Get();
    if (!assets || assets->LookupPath(guid).empty())
    {
        std::printf("\nDEKI:SCENE:ERROR no scene %s\n", guid.c_str());
        Flush();
        return;
    }
    // Opened at the end of this frame, after the scene on screen is freed.
    Deki::Engine::GetInstance().OpenScene(guid);
    std::printf("\nDEKI:SCENE:OK %s\n", guid.c_str());
    Flush();
}

ScriptedTouch s_Touch;

// Plays a tap or a drag, from the next frame on.
void StartTouch(const std::string& numbers)
{
    ScriptedTouch::Plan plan;
    if (!Deki::Engine::GetInstance().GetInputSystem() || !ScriptedTouch::Read(numbers.c_str(), plan))
    {
        std::printf("\nDEKI:TOUCH:ERROR %s\n",
                    Deki::Engine::GetInstance().GetInputSystem() ? "two points are needed: x y to_x to_y"
                                                                 : "this game takes no touches");
        Flush();
        return;
    }
    s_Touch.Start(plan);
    std::printf("\nDEKI:TOUCH:OK %u\n", static_cast<unsigned>(ScriptedTouch::Lasts(plan)));
    FlushLater();
}

uint64_t MicrosNow()
{
    return static_cast<uint64_t>(esp_timer_get_time());
}

// The first request turns the render profiler on; each one after reports
// what it measured since the one before, per frame, and starts again.
// "DEKI:PROFILE <microseconds>" measures only the frames that took at least
// that long from then on (what the slow frames of a mostly smooth game
// cost); the request alone measures every frame again.
void SendProfile(uint32_t slowerThanUs)
{
    namespace Profiler = DekiRendering::RenderProfiler;
    // What this report holds was measured under the last request's choice.
    const Profiler::FrameTimes times = Profiler::IsEnabled() ? Profiler::TakeFrameTimes() : Profiler::FrameTimes{};
    Profiler::OnlyFramesSlowerThan(slowerThanUs);
    if (!Profiler::IsEnabled())
    {
        Profiler::Enable(&MicrosNow);
        std::printf("\nDEKI:PROFILE:ON\n");
        Flush();
        return;
    }
    uint32_t frames = 0;
    const std::vector<Profiler::PathEntry> paths = Profiler::TakePaths();
    const std::vector<Profiler::ObjectEntry> objects = Profiler::TakeObjects();
    const std::vector<Profiler::CounterEntry> counters = Profiler::TakeCounters();
    const std::vector<Profiler::SlowFrame> slow = Profiler::TakeSlowFrames();
    const std::vector<Profiler::Entry> entries = Profiler::Take(frames);
    // frames: those the report is of. seen: every frame there was, with how
    // long they took on average and at worst.
    std::printf("\nDEKI:PROFILE frames=%u seen=%u averageMs=%.2f worstMs=%.2f slowerThanMs=%.2f\n",
                static_cast<unsigned>(frames), static_cast<unsigned>(times.frames),
                times.frames > 0 ? times.totalUs / 1000.0 / times.frames : 0.0, times.worstUs / 1000.0,
                times.slowerThanUs / 1000.0);
    const double perFrame = frames > 0 ? 1.0 / frames : 0.0;
    for (const Profiler::Entry& e : entries)
    {
        const char* name = "?";
        if (e.typeId == Profiler::kClear)
        {
            name = "Clear";
        }
        else if (e.name)
        {
            name = e.name;
        }
        else if (const Deki::ComponentMeta* meta = Deki::ComponentRegistry::Instance().GetMeta(e.typeId))
        {
            name = meta->name;
        }
        std::printf("DEKI:PROFILE:ITEM %s draws=%.1f contentUs=%.0f blitUs=%.0f pixels=%.0f\n", name,
                    e.draws * perFrame, e.contentUs * perFrame, e.blitUs * perFrame, e.pixels * perFrame);
    }
    for (const Profiler::PathEntry& p : paths)
    {
        std::printf("DEKI:PROFILE:PATH %s blits=%.1f pixels=%.0f us=%.0f nsPerPixel=%.1f\n", p.name ? p.name : "?",
                    p.blits * perFrame, p.pixels * perFrame, p.us * perFrame,
                    p.pixels ? 1000.0 * static_cast<double>(p.us) / static_cast<double>(p.pixels) : 0.0);
    }
    // Each object, most expensive first: its share of finding what changed,
    // making and drawing its pixels, and why its area was drawn again, per
    // frame. The serial line is slow, so only the first kShown.
    constexpr size_t kShown = 64;
    const size_t shown = std::min(objects.size(), kShown);
    for (size_t i = 0; i < shown; ++i)
    {
        const Profiler::ObjectEntry& o = objects[i];
        std::printf("DEKI:PROFILE:OBJECT \"%s\" type=%s order=%d measureUs=%.1f contentUs=%.1f blitUs=%.1f "
                    "pixels=%.0f draws=%.2f new=%.2f changed=%.2f still=%.2f overPin=%.2f\n",
                    o.path.c_str(), o.type ? o.type : "?", static_cast<int>(o.order), o.measureUs * perFrame,
                    o.contentUs * perFrame, o.blitUs * perFrame, o.pixels * perFrame, o.draws * perFrame,
                    o.redraws[0] * perFrame, o.redraws[1] * perFrame, o.redraws[2] * perFrame,
                    o.redraws[3] * perFrame);
        if (i % 16 == 15)
        {
            Flush();
        }
    }
    std::printf("DEKI:PROFILE:OBJECTS shown=%u of=%u\n", static_cast<unsigned>(shown),
                static_cast<unsigned>(objects.size()));
    // A developer's own counters (RenderProfiler::Count): a frame, and in all.
    for (const Profiler::CounterEntry& c : counters)
    {
        std::printf("DEKI:PROFILE:COUNT \"%s\" perFrame=%.2f total=%llu\n", c.name.c_str(), c.count * perFrame,
                    static_cast<unsigned long long>(c.count));
    }
    // The slowest frames, slowest first: how long each took, when (seconds
    // into the measure), and under it what cost the most in it.
    for (const Profiler::SlowFrame& f : slow)
    {
        std::printf("DEKI:PROFILE:SLOW ms=%.2f at=%.2f\n", f.us / 1000.0, f.atUs / 1000000.0);
        for (const Profiler::SlowFrame::Part& part : f.parts)
        {
            std::printf("DEKI:PROFILE:SLOWPART \"%s\" type=%s ms=%.2f\n", part.path.c_str(),
                        part.type ? part.type : "?", part.us / 1000.0);
        }
    }
    std::printf("DEKI:PROFILE:END\n");
    Flush();
}

// The Frame Debugger's frame, sent as it is taken (FrameDebug::StreamTo):
// base64 lines of 72 bytes, each marked with a '~' so a log line that
// slips in between is told apart, and a CRC of them all.
#if defined(DEKI_FRAME_DEBUG)
struct FrameSend
{
    // DEKI:FRAME came; the frame is not all sent yet
    bool asked = false;
    int64_t askedUs = 0;
    // the rate the console moved to, 0 when it did not
    uint32_t baud = 0;
    uint32_t crc = 0;
    size_t bytes = 0;
    int64_t yieldedUs = 0;
    uint8_t chunk[72];
    size_t chunkLength = 0;
};
FrameSend s_FrameSend;

// A frame that has not begun this long after it was asked for will not.
constexpr int64_t kFrameWaitUs = 10000000;

void SendChunk()
{
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const uint8_t* b = s_FrameSend.chunk;
    const size_t n = s_FrameSend.chunkLength;
    char line[100];
    size_t out = 0;
    line[out++] = '~';
    for (size_t i = 0; i < n; i += 3)
    {
        const uint32_t v = (static_cast<uint32_t>(b[i]) << 16) | ((i + 1 < n ? b[i + 1] : 0u) << 8) |
                           (i + 2 < n ? b[i + 2] : 0u);
        line[out++] = kAlphabet[(v >> 18) & 63];
        line[out++] = kAlphabet[(v >> 12) & 63];
        line[out++] = (i + 1 < n) ? kAlphabet[(v >> 6) & 63] : '=';
        line[out++] = (i + 2 < n) ? kAlphabet[v & 63] : '=';
    }
    line[out++] = '\n';
    std::fwrite(line, 1, out, stdout);
    s_FrameSend.chunkLength = 0;
}

void EndFrameSend()
{
    DekiRendering::FrameDebug::StreamTo(nullptr, nullptr);
#if defined(DEKI_CAPTURE_UART_RATE)
    if (s_FrameSend.baud != 0)
    {
        SetConsoleRate(CONFIG_ESP_CONSOLE_UART_BAUDRATE);
    }
#endif
    s_FrameSend.asked = false;
    s_FrameSend.baud = 0;
    // Sending took a while the game did not see go by.
    Deki::Time::ResetFrameTime();
    RestartCount();
}

// Taking a big frame apart and sending it holds this core for many seconds,
// a megabyte step for ten: a moment for its idle task now and then keeps the
// task watchdog from printing into the lines. Only while sending, so no
// step's time counts it.
void LetIdleRun()
{
    const int64_t now = esp_timer_get_time();
    if (now - s_FrameSend.yieldedUs > 500000)
    {
        Deki::Time::Delay(1);
        s_FrameSend.yieldedUs = esp_timer_get_time();
    }
}

void SendFramePiece(const uint8_t* bytes, size_t size, bool end, void*)
{
    LetIdleRun();
    s_FrameSend.crc = esp_rom_crc32_le(s_FrameSend.crc, bytes, static_cast<uint32_t>(size));
    s_FrameSend.bytes += size;
    while (size > 0)
    {
        const size_t take = std::min(size, sizeof(s_FrameSend.chunk) - s_FrameSend.chunkLength);
        std::memcpy(s_FrameSend.chunk + s_FrameSend.chunkLength, bytes, take);
        s_FrameSend.chunkLength += take;
        bytes += take;
        size -= take;
        if (s_FrameSend.chunkLength == sizeof(s_FrameSend.chunk))
        {
            SendChunk();
            LetIdleRun();
        }
    }
    if (end)
    {
        if (s_FrameSend.chunkLength > 0)
        {
            SendChunk();
        }
        std::printf("DEKI:FRAME:END %08x %u\n", static_cast<unsigned>(s_FrameSend.crc),
                    static_cast<unsigned>(s_FrameSend.bytes));
        Flush();
        EndFrameSend();
    }
}

void AskForFrame(uint32_t baud)
{
    if (s_FrameSend.asked)
    {
        std::printf("\nDEKI:FRAME:ERROR a frame is on its way already\n");
        Flush();
        return;
    }
    s_FrameSend = FrameSend{};
    s_FrameSend.asked = true;
    s_FrameSend.askedUs = esp_timer_get_time();
#if defined(DEKI_CAPTURE_UART_RATE)
    if (baud != 0 && baud != CONFIG_ESP_CONSOLE_UART_BAUDRATE)
    {
        std::printf("\nDEKI:FRAME:BAUD %u\n", static_cast<unsigned>(baud));
        Flush();
        SetConsoleRate(baud);
        s_FrameSend.baud = baud;
        // The other end moves to it once it reads the line.
        Deki::Time::Delay(300);
    }
#else
    (void)baud;
#endif
    std::printf("\nDEKI:FRAME:BEGIN\n");
    DekiRendering::FrameDebug::StreamTo(&SendFramePiece, nullptr);
    DekiRendering::FrameDebug::Request();
}

// A frame asked for that the game never drew (no camera, say): the console
// goes back to its rate and says so.
void CheckFrameSend()
{
    if (s_FrameSend.asked && DekiRendering::FrameDebug::Requested() &&
        esp_timer_get_time() - s_FrameSend.askedUs > kFrameWaitUs)
    {
        std::printf("\nDEKI:FRAME:ERROR no frame was drawn\n");
        Flush();
        EndFrameSend();
        DekiRendering::FrameDebug::Continue();
    }
}
// DEKI_FRAME_DEBUG
#endif

bool LineIs(const char* request, size_t length)
{
    return !s_LineTooLong && s_LineLength == length && std::memcmp(s_Line, request, length) == 0;
}

// The number a request's line gives after its name ("DEKI:FRAME 921600"), 0
// when it gives none.
uint32_t NumberAfter(size_t nameLength)
{
    uint32_t number = 0;
    for (size_t i = nameLength + 1; i < s_LineLength; ++i)
    {
        if (s_Line[i] >= '0' && s_Line[i] <= '9' && number < 100000000u)
        {
            number = number * 10u + static_cast<uint32_t>(s_Line[i] - '0');
        }
    }
    return number;
}

void Feed(char c)
{
    if (c == '\n' || c == '\r')
    {
        if (!s_LineTooLong && s_LineLength >= kRequestLength &&
            std::memcmp(s_Line, kRequest, kRequestLength) == 0 &&
            (s_LineLength == kRequestLength || s_Line[kRequestLength] == ' '))
        {
            const uint32_t baud = NumberAfter(kRequestLength);
            // "DEKI:SCREENSHOT 921600 numbered": an editor that asks again
            // for the lines that came damaged
            const bool numbered = std::string_view(s_Line, s_LineLength).find(" numbered") != std::string_view::npos;
            if (Deki::Engine::GetInstance().GetFrameBuffer())
            {
                SendFrame(baud, numbered);
                RestartCount();
            }
            else
            {
                // Drawn in strips: the next frame is put together whole too,
                // and sent from the next Poll.
                DekiRendering::DekiRenderSystem::RequestFrameCapture();
                s_ScreenshotWait = 3;
                s_ScreenshotBaud = baud;
                s_ScreenshotNumbered = numbered;
            }
        }
        else if (LineIs(kStatsRequest, kStatsRequestLength))
        {
            SendStats();
            // Sending the reply holds this frame up: it is not counted, or
            // every asking would itself be the window's slowest frame.
            s_LastPollUs = 0;
        }
        else if (!s_LineTooLong && s_LineLength >= kSampleRequestLength &&
                 std::memcmp(s_Line, kSampleRequest, kSampleRequestLength) == 0 &&
                 (s_LineLength == kSampleRequestLength || s_Line[kSampleRequestLength] == ' '))
        {
            StartSampling(NumberAfter(kSampleRequestLength));
        }
        else if (LineIs(kMemoryRequest, kMemoryRequestLength))
        {
            SendMemory();
            RestartCount();
        }
        else if (LineIs(kProfileOffRequest, kProfileOffRequestLength))
        {
            // A report leaves the profiler on, timing every draw, until it is
            // switched off here or the board restarts.
            DekiRendering::RenderProfiler::Enable(nullptr);
            std::printf("\nDEKI:PROFILE:OFF\n");
            Flush();
            RestartCount();
        }
        else if (!s_LineTooLong && s_LineLength >= kProfileRequestLength &&
                 std::memcmp(s_Line, kProfileRequest, kProfileRequestLength) == 0 &&
                 (s_LineLength == kProfileRequestLength || s_Line[kProfileRequestLength] == ' '))
        {
            SendProfile(NumberAfter(kProfileRequestLength));
        }
        else if (LineIs(kFrameContinueRequest, kFrameContinueRequestLength))
        {
#if defined(DEKI_FRAME_DEBUG)
            DekiRendering::FrameDebug::Continue();
            std::printf("\nDEKI:FRAME:CONTINUED\n");
#else
            std::printf("\nDEKI:FRAME:ERROR the Frame Debugger needs a development build\n");
#endif
            Flush();
        }
        else if (!s_LineTooLong && s_LineLength >= kFrameRequestLength &&
                 std::memcmp(s_Line, kFrameRequest, kFrameRequestLength) == 0 &&
                 (s_LineLength == kFrameRequestLength || s_Line[kFrameRequestLength] == ' '))
        {
#if defined(DEKI_FRAME_DEBUG)
            AskForFrame(NumberAfter(kFrameRequestLength));
#else
            std::printf("\nDEKI:FRAME:ERROR the Frame Debugger needs a development build\n");
            Flush();
#endif
        }
        else if (!s_LineTooLong && s_LineLength > kSceneRequestLength &&
                 std::memcmp(s_Line, kSceneRequest, kSceneRequestLength) == 0)
        {
            OpenScene(std::string(s_Line + kSceneRequestLength, s_LineLength - kSceneRequestLength));
            RestartCount();
        }
        else if (!s_LineTooLong && s_LineLength > kTouchRequestLength &&
                 std::memcmp(s_Line, kTouchRequest, kTouchRequestLength) == 0)
        {
            StartTouch(std::string(s_Line + kTouchRequestLength, s_LineLength - kTouchRequestLength));
        }
        s_LineLength = 0;
        s_LineTooLong = false;
        return;
    }
    if (s_LineLength < sizeof(s_Line))
    {
        s_Line[s_LineLength++] = c;
    }
    else
    {
        s_LineTooLong = true;
    }
}

// Once a frame, before it is drawn: the framebuffer still holds the frame on
// screen.
void Poll(uint32_t)
{
    CountFrame();
    if (s_Sampling)
    {
        SampleFrame();
    }
    if (s_Touch.IsPlaying())
    {
        s_Touch.Step(static_cast<uint64_t>(esp_timer_get_time() / 1000),
                     [](int32_t x, int32_t y, bool down, bool move, bool up)
                     {
                         if (Deki::IInputSystem* input = Deki::Engine::GetInstance().GetInputSystem())
                         {
                             input->DispatchPointer(x, y, down, move, up);
                         }
                     });
    }
    if (s_ScreenshotWait > 0 && (Deki::Engine::GetInstance().GetFrameBuffer() || --s_ScreenshotWait == 0))
    {
        s_ScreenshotWait = 0;
        // reports an error if there is still no frame
        SendFrame(s_ScreenshotBaud, s_ScreenshotNumbered);
        RestartCount();
    }
}

// On every pass of the main loop, before its frame, paused or not: a game
// paused on a frame the Frame Debugger took still hears DEKI:FRAME:CONTINUE.
void ReadRequests()
{
#if defined(DEKI_FRAME_DEBUG)
    CheckFrameSend();
#endif
    FlushIfDue();
    for (int c = ReadConsoleByte(); c >= 0; c = ReadConsoleByte())
    {
        Feed(static_cast<char>(c));
    }
}

}  // namespace

void StartScreenCapture()
{
    static bool s_Started = false;
    if (s_Started)
    {
        return;
    }
    s_Started = true;
    Deki::Engine::GetInstance().RegisterUpdate(&Poll);
    Deki::Engine::GetInstance().RegisterLoopPoll(&ReadRequests);
}

}  // namespace DekiEsp32

#else  // !ESP32

namespace DekiEsp32
{
void StartScreenCapture()
{
}
}  // namespace DekiEsp32

#endif
