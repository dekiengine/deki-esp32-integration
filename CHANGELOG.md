# Changelog

Notable changes to `deki-esp32-integration`. Engine and editor changes are in the
[engine changelog](https://github.com/dekiengine/deki-engine/blob/master/CHANGELOG.md).

A package's `minEngine` names the engine version it needs. Before 1.0 a
breaking change bumps the minor across the editor, the engine and every
package together, so a package with no changes of its own is still released
alongside one that has them.

## Unreleased

### Added
- **Ethernet** (ESP32-P4), for deki-ethernet's Ethernet step: the chip's own
  controller with any Ethernet chip on RMII. The build brings in ESP-IDF's
  `esp_eth` only for a game that has the step. A game with it starts the same
  with or without a cable.
- **USB keyboards and mice** (ESP32-P4), for deki-input's USB Keyboard and Mouse
  step, on the high-speed USB port and through hubs, low-speed ones included.
  A mouse's wheel is found in its own description.
  The build brings in Espressif's `usb` (1.7) and `usb_host_hid` only for a game
  that has the step. They take about 15 KB of internal RAM.
- A master clock on I2S, for the chips that need one: deki-i2s's `MCLK` pin.
- **24-bit pictures over MIPI-DSI** (ESP32-P4), which deki-display's HDMI
  output needs: frame buffers of 24 bits a pixel, and the 2D-DMA swapping red
  and blue as each strip is copied in, about 0.4 ms for 20 rows of 1280.
- **Hardware fades on 24-bit screens** (ESP32-P4). Measured over HDMI at
  1280x720, a picture faded over the whole screen takes 25 ms instead of 87 on
  both cores, and a full-screen 16-bit background 21 instead of 34. Colours are
  within 3 of 255 of the CPU's.

- **Large pictures of 256 colours on an ESP32-P4** draw with its vector
  instructions, from rows its DMA brings into internal RAM ahead of them, on both
  cores while the strip before is sent. A board-sized picture slides over a
  1280x720 screen in 24 bits at 60 fps.
- **A frozen board restarts by itself** after 10 seconds, by the chip's own
  watchdog, which has its own clock. **Restart When Frozen** in the ESP32 section
  of Project Settings turns it off. Long loads do not count as a freeze.

### Fixed
- **USB on an ESP32-P4 no longer runs out of memory beside a big scene.** 96 KB of
  the memory DMA reaches is left to the drivers on every ESP32-P4, as it was with
  Wi-Fi on a second chip: with 16 KB, a scene of a few hundred objects left 1 KB,
  and USB could not open what was plugged in (`HCD Pipe alloc error`).

## 0.71.0

### Added
- **Part of a game can be compiled for size** (`sizeOptimizedSources` in the
  platform's `frameworkOptions`): folders or files of the project, and with a
  `!` in front those that stay fast. For screens that are only set up once,
  while what draws and moves keeps its speed: a home dashboard of 3.6 MB came
  down to 3.1 MB with it and fewer log lines.
- **A DSI panel's shown frame is read back by DMA** (ESP32-P4), for popups
  drawn over it.

### Changed
- **A block that moves across a DSI panel (ESP32-P4) starts sooner and is done
  sooner.** The list of its rows is written through the cache and sent to
  memory once (well under 1 ms instead of 3 for 500 rows), and a block of
  128 KB or more is shared between both of Deki's copy engines.
- **A touch played from the editor (`device_touch`) no longer holds a frame up**
  on boards with a USB console: the reply leaves while the game runs on, so
  what is measured is the game.

### Fixed
- **Wi-Fi on an ESP32-P4 no longer runs out of memory for its packets.** With
  Wi-Fi on a second chip 64 KB of the memory DMA reaches is left to the drivers
  (it was 48): on a panel that also moves and blends its picture by DMA the
  rest was used up, packets were dropped (`mempool OOM` in the log) and the
  connection went.
- **The camera starts beside a display that keeps refreshing while flash is
  written.** On a board with `CONFIG_LCD_DSI_ISR_CACHE_SAFE=y` in its
  `sdkconfig` list, the ESP32-P4's camera failed with "the chip's camera input
  did not start". Such a board now also gets
  `CONFIG_CAM_CTLR_MIPI_CSI_ISR_CACHE_SAFE=y`, and the camera keeps what its
  interrupt reads in internal RAM. Its own lines still win.
- **A board without an SD card, or with one that does not answer, starts.** On
  an ESP32-P4 whose Wi-Fi chip shares the SD controller, a 1-bit card that
  failed to mount took the Wi-Fi chip's slot away with its own, and the board
  restarted over and over.

## 0.70.0

### Added
- **Wi-Fi Power Saving**, in the "ESP32" section of Project Settings. On (the
  default, and what every build did before), the radio sleeps between the
  router's beacons. Off, it stays awake: a device that is plugged in no
  longer drops off the network for 8 to 100 seconds at a time when it misses
  beacons, and each reply comes about 100 ms sooner.
- **The ESP32-P4's JPEG decoder can be used.** The package now asks for
  ESP-IDF's `esp_driver_jpeg`, so a project can include
  `driver/jpeg_decode.h` and decode JPEG pictures in hardware. On chips
  without the decoder the component is empty.
- **The editor can touch a board's screen.** A board answers the editor's new
  `device_touch` tool: a tap or a drag is played as if a finger did it, so
  a screen can be tried, and its scrolling measured, from the computer.
- **A camera on the ESP32-P4** (`ESP32CameraSetup`, deki-camera): a MIPI-CSI
  sensor's pictures in RGB565, 1024x600 at 30 a second, made by the chip's
  own picture processor. It knows the SC2336 sensor, and follows the light
  and its colour by itself. Needs the `esp_driver_cam` and `esp_driver_isp`
  components, which the package now asks for.
### Changed
- **Pixels drawn beside a DMA copy on the ESP32-P4 are no longer lost.** The
  cache lines a copy starts and ends in are written back whole before they
  are dropped; a round button could show with a piece cut off. The rule is
  now in `blit/DmaCacheSync.h` and tested off the chip.
- **Builds and flashes are faster.** Building with nothing new, or with only
  an asset changed, no longer makes the program again; an edited source costs
  its own compile and the link; a first build compiles about half as long.
  What changed:
  - The standard library headers are compiled once for the game, the packages
    and the engine (a precompiled header), not again for every source. On
    Windows not for the ESP32, S2 and S3, whose compiler cannot load one
    reliably. Needs editor 0.70.0 or newer.
  - ESP-IDF's environment (`export.bat`, about seven seconds for every build
    and flash) is kept until ESP-IDF, its tools or the PATH change. It is in
    `esp-idf-environment.json` in the editor's data folder. Windows only.
  - ESP-IDF's linker script step reads only the libraries its rules name,
    and those only when they changed. ESP-IDF itself is not modified, and the
    script it writes is the same.
  - The build's date and time in the firmware are taken again only when
    something of the game was compiled, so an unchanged game keeps its
    firmware.
  - What ESP-IDF's compiler cache (ccache) holds serves every project, so the
    second project for a board finds ESP-IDF already compiled. A game that
    uses `__DATE__` or `__TIME__` still gets today's.
  - A first build configures and builds in one run of `idf.py`.
  - A build whose setup is up to date runs ESP-IDF's ninja directly, without
    `idf.py`, which took about two seconds to start every time. A build folder
    `idf.py` would check first (set up by another ESP-IDF, another Python or
    for another project) still goes through it.
  - A platform can set `flashBaud`, the serial speed its board is flashed at.
    The Elecrow CrowPanel Advanced 9" flashes at 921600, which writes its
    3.4 MB program in 34 seconds instead of 50. Without it, ESP-IDF's 460800.
  - The reflection generator, which runs when stripping is on, goes through
    the compiler cache too. Needs editor 0.70.0 or newer.
- **The same failed allocation is said once, then every 30 seconds with a
  count.** Printing it takes the serial port some 30 ms, in which the screen
  stood still: WiFi short of memory made a game stutter.
### Fixed
- **Switching Logging or Internal Logging now reaches the firmware** without
  a clean build. The options were read only when the build was configured.
- **WiFi on a second chip keeps the memory its packets need.** On a board
  with esp_hosted (the ESP32-P4 with an ESP32-C6), a game's small
  allocations now leave 48 KB of internal RAM free, not 16. Each packet
  takes 1.5 KB of it: a game of many objects left too little, and a long
  answer from a server never arrived. What no longer fits goes to PSRAM.

## 0.60.1

### Fixed
- **LilyGO boards build again.** The screenshot code set a UART console's
  rate back also on a board whose console is on USB, where that setting does
  not exist: the T-Deck, T-Deck Plus and T-Display S3 AMOLED stopped with an
  error since 0.60.0.

## 0.60.0

### Added
- **WiFi without waiting, and the time from the internet.** The ESP-IDF
  driver joins and searches in the background, tells a wrong password from a
  network out of range, joins a dropped network again, and sets the clock over
  SNTP once connected. The same on a board whose WiFi is a coprocessor (the
  ESP32-P4 with an ESP32-C6).
- **An SD card on the ESP32-P4's own slot.** A card on the P4's fixed
  SDMMC pins (CLK 43, CMD 44, D0 39) is mounted on the chip's first slot,
  leaving the second to a board's Wi-Fi chip. SDMMC cards get the chip's
  pull-ups on every board, for those without their own.
- **An "ESP32" section in Project Settings.** *Draw On Both Cores* (on by
  default, as before): off, the game draws on one core and the other is
  left to Wi-Fi, sound and your own tasks. *Hardware Fades* (on) and
  *Hardware Fade Memory MB* (6) switch the ESP32-P4's blender, below, and
  say how much PSRAM its copies may take. The boot log says what a board
  uses: `[ESP32] Drawing on one core; hardware fades on (6144 KB for
  copies)`. A board package can give its own values in its platform's
  `settings/packages/deki-esp32-hal`. In code, `DekiEsp32::ReadDrawingChoices`.
- **On the ESP32-P4 the chip's pixel accelerator (PPA) draws see-through
  pictures.** A picture that fades, or has see-through parts of its own, is blended by the hardware at about
  16 ns a pixel where the processor takes 80 to 100, so a room fading in
  or out keeps the screen's rate on one core. It works on frames drawn
  by one core (turn *Draw On Both Cores* off for a game made of fades), and
  is used when the board has 8 MB of PSRAM or more, of which up to 6 MB (a
  fifth at most) holds the copies the blender reads. The package drives
  the blender itself (`blit/P4PpaFast.c`, 17 µs a call against the IDF
  driver's 85), and for that keeps two of the chip's three 2D-DMA send
  channels and one of its two receive channels for as long as the game
  runs: a game using the 2D-DMA for something of its own has one send and
  one receive channel left. Needs the `esp_driver_ppa` component, which
  the package now asks for.
- **`DEKI:SAMPLE <microseconds>`: where the processor is.** For twelve
  seconds the board notes, 2500 times a second, the instruction the game's
  task is at and the one it returns to, then sends those noted in frames
  that took at least that long (`DEKI:SAMPLES kept= total= slowFrames=
  frames= periodUs=`, a `DEKI:SAMPLE <address> <returns to> <count>` line
  each, `DEKI:SAMPLES:END`). The editor's `device_code_profile` names the
  functions. It sees what no timer was put around, and costs the frames it
  measures about one percent.
- **`DEKI:PROFILE <microseconds>`** measures only the frames that took at
  least that long. The report says how long the frames took
  (`seen= averageMs= worstMs= slowerThanMs=`), the game's counters
  (`DEKI:PROFILE:COUNT`), and the slowest frames with what cost the most in
  each (`DEKI:PROFILE:SLOW`, `DEKI:PROFILE:SLOWPART`).
- **`DEKI:STATS` says the worst frame and what the player saw.**
  `worstFrameMs` (the longest frame of the second), `worstWorkMs` (the most
  any frame spent updating and drawing) and `shownFps` (frames the panel put
  up, where the display counts them). The frame held up by sending the reply
  is no longer counted, so asking every second no longer shows as a slow
  frame every second.

- **The Frame Debugger over the serial console.** A development build
  (`build_firmware` with `development`, now passed to the firmware as
  `DEKI_DEVELOPMENT`) answers `DEKI:FRAME [<baud>]`. It draws its next frame
  whole, sends it step by step as it draws, and pauses until
  `DEKI:FRAME:CONTINUE`. A UART console moves to the rate asked for while
  sending, then back. `ESP32ScreenCapture.h` has the protocol. Requests are
  now read on every pass of the main loop, so a paused game still answers.

### Changed
- **On the ESP32-P4, parts of rows reach the DSI panel's frame buffers by
  DMA** as whole rows did: many runs of pixels as one transfer
  (`DmaEngine::CopyPieces`). Fewer than 4 KB stay on the CPU. On a
  1024x600 demo drawn by one core, frames over 20 ms went from 1.1% to
  0.7%.
- **TLS 1.3 beside 1.2.** Every build turns on mbedTLS's TLS 1.3
  (`CONFIG_MBEDTLS_SSL_PROTO_TLS1_3`), which ESP-IDF leaves off, so https
  reaches a server that takes only TLS 1.3. The client offers both and the
  server picks. A board's own `sdkconfig` lines can turn it off.
- Code moved off C idioms, with no change in behaviour: `[[maybe_unused]]` in
  place of `(void)x`, `()` in place of `(void)` in parameter lists, named
  casts in place of C casts, `constexpr` in place of `#define` constants.

### Fixed
- **Screenshots survive a bridge that drops characters.** Asked with
  `DEKI:SCREENSHOT <baud> numbered`, the board sends the frame in numbered,
  checked lines and then resends the lines the editor asks for again
  (`DEKI:SCREENSHOT:AGAIN`), still at the fast rate and on the same frame.
  A CH340 at 921600 baud lost a few characters of every 1024x600 frame.
- **A WiFi start that failed can be tried again.** Each step of bringing the
  stack up runs once: a second try after one failed (the driver short of
  RAM) created the default station interface again, which asserts and
  restarts the board. A failed `esp_wifi_init` logs the internal RAM free.
- **A tall DMA copy on the ESP32-P4 no longer stalls the frame.** Its
  descriptors needed kilobytes of internal RAM. With WiFi on there were none,
  and each such copy failed, wrote three error lines to the serial port
  (40 ms at 115200 baud) and freed the descriptors the smaller copies used.
  Copies of up to 160 rows keep theirs in internal RAM, about 5 KB at most;
  taller ones keep theirs in PSRAM. A length that found no memory is not
  asked for again.

## 0.50.0

### Added
- ESP32-P4 builds (`idfTarget` `esp32p4`), with ESP-IDF 6.1; run on the
  Elecrow CrowPanel Advanced 9" (chip revision 1.3). Its PSRAM runs at 200 MHz (`psramMode` does not
  apply), `cpuFreqHz` must be 360 or 400 MHz, and its partition table is at
  0x9000 with a 16 KB NVS, since its bootloader starts at 0x2000. WiFi
  goes through the board's WiFi chip (below); there is no Bluetooth or QEMU.
  See the README's Chips section.
- The platform editor offers 360 and 400 MHz for a P4 and no PSRAM mode.
- deki-display's MIPI-DSI panels on ESP-IDF's esp_lcd DSI driver (the P4):
  commands over DBI, then frames streamed by DMA from up to three frame
  buffers the driver keeps in PSRAM. A Show takes effect at the end of the
  refresh going on; the buffers being sent and queued are reported busy. The
  backlight can be PWM on LEDC (timer 0, channel 0, 11 bits).
- ESP32-P4: large blits draw their lower rows on the other core
  (`blit/DualCoreRows.cpp`, deki-rendering's `RegisterParallelRows`), from
  2048 pixels. The farm's 2x sprites went from 9.8 to 6.9 ms; copies, which
  PSRAM bounds, gained nothing.
- ESP32-P4: large plain copies by the AXI DMA (`blit/P4DmaCopy.cpp`,
  deki-rendering's `RegisterRectCopy`), one transfer with a descriptor per
  row. The CPU's cache reads each line in before it overwrites it, so a CPU
  copy into PSRAM moves three times its size and the DMA twice: a 1.2 MB copy
  takes 15.9 ms on the CPU, 8.5 by DMA. Over whole rows of the frame the copy
  goes on while the CPU draws, each blit waiting only for its rows. The
  farm's map: 16 ms of CPU to 1.3 (setting the transfer up). Uses ESP-IDF's
  `esp_private` GDMA API, which its own async memcpy is built on.
- ESP32-P4: a DSI panel's strips go into its frame buffers by DMA, on a
  channel of their own (deki-display's `drawInStrips`). A copy whose rows
  follow on one another on both sides goes as one block in pieces of 3968
  bytes rather than a descriptor a row: a strip of 28 rows is set up in half
  the time.
- ESP32-P4 with 8 MB of PSRAM or more: the scaled cache holds a quarter of
  the PSRAM and 256 sizes, so an animated sprite keeps a scaled copy of each
  of its frames, and a full-screen background scaled up keeps one too
  (deki-rendering's `SetScaledCacheLimits`; a copy may take a quarter of the
  cache). On the Elecrow 9" (32 MB, an 8 MB cache): Tiny Farm in strips 52 to
  56.5 fps, a new project's full-screen gradient 42 to 56.4.
- WiFi on a chip without its own (the P4), through the board's WiFi chip
  over Espressif's `esp_hosted` 3.1: a platform names the chip in
  `wifiCoprocessor` and the link's settings in `wifiCoprocessorSdkconfig`,
  and a game that uses deki-wifi gets both. On the Elecrow 9" (ESP32-C6 over
  4-bit SDIO, its firmware 2.12.3) a scan finds the access points in about
  2.5 s; the link takes about 114 KB of internal RAM.
- `ESP32LdoSetup`: turns on one of the chip's LDO regulators at a set
  voltage for the program's life, such as the P4's DSI PHY supply (channel 3
  at 2.5 V). On a chip without them it fails, saying so.

### Fixed
- WiFi: a scan before any `Connect` always failed (WiFi was only started by
  `Connect`); it starts WiFi itself now. Starting WiFi no longer connects on
  its own unless `Connect` asked, a `Connect` after a scan connects, and
  `Disconnect` stops the reconnecting.
- A board wired to the computer through a USB-UART bridge answers the
  editor's requests (stats, screenshots, profiles, memory) on it. With
  ESP-IDF's default consoles (the UART, and USB Serial/JTAG as the second, as
  on the ESP32-P4 and ESP32-S3) the requests were read only from the chip's
  own USB port; now the UART is read too.

### Changed
- `minEngine` 0.50.0: uses what is new in engine 0.50.0, so an older editor keeps
  this package's previous version.
- On chips without `ext0` wake-up (the P4), light sleep wakes on the wake
  GPIO's level through ESP-IDF's GPIO wake-up. Other chips are unchanged.

## 0.40.0

### Added
- `DEKI:PROFILE` also reports each object in the scene, most expensive first:
  a `DEKI:PROFILE:OBJECT` line with its path, type, sorting order, its share
  of finding what changed, of making and drawing its pixels, how many times it
  was drawn and why (new, changed, still, overPin), per frame; the first 64,
  then `DEKI:PROFILE:OBJECTS` with how many there were.

### Changed
- `minEngine` 0.40.0: built against engine 0.40.0. A build of this package
  from before does not load and is rebuilt.
- Builds keep the WiFi driver's code in flash (`CONFIG_ESP_WIFI_IRAM_OPT=n`,
  `CONFIG_ESP_WIFI_RX_IRAM_OPT=n`): 18.5 KB more internal RAM for the game,
  the display and the radio's own buffers, whether WiFi is on or not.
  Measured on a T-Deck Plus: 1 MB downloads over a phone hotspot averaged
  140 KB/s against 149 KB/s (the ranges overlap), and frames cost the same
  while WiFi was busy. A board that wants the driver's code in internal RAM
  again sets both to `y` in its platform's `sdkconfig` list, which comes
  last. Existing projects get it on their next build: the builder regenerates
  a stale `sdkconfig` when its defaults change.
- Builds also keep the radio's PHY code and libc's locks in flash
  (`CONFIG_ESP_PHY_IRAM_OPT=n`, `CONFIG_LIBC_LOCKS_PLACE_IN_IRAM=n`): 1 KB
  more internal RAM. Frames on a T-Deck Plus cost the same (19.7 ms against
  19.6 on a farm map, 32.9 against 32.9 with 16 sprites walking). The heap's
  functions stay in internal RAM: in flash they cost about 5.5 ms a frame.
- ESP32-S3 builds have a 32 KB instruction cache
  (`CONFIG_ESP32S3_INSTRUCTION_CACHE_32KB=y`; ESP-IDF's default is 16 KB). A
  frame runs more code than 16 KB holds, and how often it missed depended on
  where a build placed the code: the same scene moved by a millisecond
  between unrelated builds. Measured on a T-Deck Plus with a scrolling farm:
  19.0 to 16.9 ms a frame, 21.9 to 18.5 ms with 4 sprites walking, 30.6 to
  26.0 ms with 16, and builds within 0.2 ms of each other. It takes 16 KB of
  internal RAM; a board that needs it back sets
  `CONFIG_ESP32S3_INSTRUCTION_CACHE_16KB=y` in its `sdkconfig` list.
- Boards with PSRAM keep the static data ESP-IDF's libraries allow there in
  PSRAM (`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`): 14.4 KB of WiFi,
  lwIP and network tables in a T-Deck build, which only WiFi touches.
- Allocations through `operator new`, `std::vector` and `std::string` go to
  PSRAM once DMA-capable internal RAM, not all internal RAM, is down to
  16 KB. An ESP32-S3's RTC fast memory (about 8 KB) is internal but no
  driver's DMA reaches it, so the old count let a scene's objects leave
  drivers almost nothing. With these three changes, a T-Deck Plus running the
  farm in whole frames keeps 14.9 KB of DMA-capable RAM free (largest block
  13.8 KB), room for an SD card and audio started mid-game.

### Fixed
- Choosing ESP-IDF in the New Platform dialog no longer crashes the panel: the package now takes the editor's ImGui context.

## 0.30.0

### Changed
- `minEngine` 0.30.0: built against engine 0.30.0. A build of this package
  from before does not load and is rebuilt.

### Fixed
- A firmware build from the editor runs ESP-IDF. On a machine whose PATH
  holds an entry with a stray quote (a Windows Kits installer leaves one), the
  build ran nothing and reported success: the variables it sets were `set`
  lines in one cmd line, and the quote, expanded from %PATH%, closed one early
  and turned the rest of the line, export.bat and idf.py included, into a
  value. They are the build's environment now, not part of its command, and
  such an entry's quote is left out of the build's PATH, which the build says,
  naming the entry (otherwise cmd finds nothing after it, and export.bat
  reports git missing).
- A build is a success only when it leaves the firmware
  (`build/DekiGame.bin`): one that exits 0 without it fails, saying so. A
  build with nothing to rebuild says the firmware was already up to date. The
  build output names the firmware file.
- ESP-IDF runs with `PYTHONUTF8=1`, as idf.py asks for on a console that is
  not UTF-8.

## 0.22.1

### Fixed
- Small allocations (operator new, std::vector, std::string) leave 16 KB of
  internal RAM free and go to PSRAM after that. ESP-IDF kept them internal
  until none was left, so a scene of many small objects (the demo's Widgets
  on the T-Deck) left 39 bytes, and a task stack, DMA buffer or driver asking
  for internal RAM afterwards failed.

## 0.22.0

### Added
- A board answers `DEKI:MEMORY` on its serial console with where its memory
  is: internal and external RAM in use by the engine with their peaks, the
  heap's free space, lowest free space since boot and size, and one
  `DEKI:MEMORY:SITE` line per call site that allocated through the engine. The
  editor's Memory panel and its `device_memory` MCP tool read it.

### Changed
- Firmware builds and flashes run at below-normal priority and with as many
  compile jobs as free memory holds (needs editor 0.22).
- `minEngine` 0.22.0: built against engine 0.22.0. A build of this package
  from before does not load and is rebuilt.

## 0.21.0

### Added
- The clock gives microseconds (`GetTicksUs`), so the engine times frames
  finer than a millisecond.

### Changed
- `minEngine` 0.21.0: built against engine 0.21.0. A build of this package
  from before does not load and is rebuilt.
- **Scenes open faster.** The game's data (the boot scene, `project_data.bin`
  and, on internal storage, the assets) is flashed as one read-only image in a
  `gamedata` partition and read where it lies, instead of from LittleFS. Finding
  a file took 6 to 13 ms on a T-Deck Plus and now takes microseconds: the first
  visit to the demo's meadow loads its assets in 35 ms instead of 615 ms, and
  flashing the data takes seconds, not a 13 MB image. Needs engine with
  `Deki::FileImage`.
- **Games can write files.** `F:/` files the game writes (saves, settings) go
  to a `userdata` LittleFS partition at the end of the flash: 1 MB on 16 MB,
  512 KB on 8 MB, 128 KB on 4 MB. Flashing never touches it, so they survive
  updates. A file of the game's data is never written: opening one to write
  fails and logs why. A board with its own `partitionTable` needs a `gamedata`
  partition; the build says so.
- The partitions are mounted on first use rather than in a static constructor,
  so what they log (a missing or damaged image) reaches the console.

## 0.20.0

### Changed
- `minEngine` 0.20.0: built against engine 0.20.0. A build of this package from before does not load and is rebuilt.

### Added
- `ESPIDFGPIO::WaitForEdge`: the edge interrupt that counts a pin's edges
  also gives the pin's semaphore, made the first time a task waits on it.
- `ESPIDFGPIO::TimeSinceEdge`: the edge interrupt also notes when it ran.
- The present worker gives deki-display a microsecond clock (esp_timer).
- `ESPIDFSPIDevice` reads at the device's `readClockHz` through a second
  driver handle at that clock. The two share the device's chip select, which
  the driver callbacks then drive themselves, low as a transfer starts and
  high after it unless the transfer keeps it; a read lets the bus go from
  the other handle and takes it back. `threeWire` sets `SPI_DEVICE_3WIRE`.
- deki-display's parallel panel bus on ESP-IDF's esp_lcd i80 driver (the
  ESP32-S3's LCD peripheral, I2S on an ESP32), 8 or 16 data lines,
  registered as deki-display's `ParallelBus` factory with the present worker.
  Pixels are queued for DMA and counted back as each transfer finishes; the
  few bytes at either end of a part that are off the DMA's alignment go out
  as parameter bytes. Brings ESP-IDF's `esp_lcd` component. Built, not yet
  run on a board.
- `ESPIDFSPIBus` and `ESPIDFSPIDevice`: deki-spi on ESP-IDF's `spi_master`,
  registered as deki-spi's factory. Long writes are queued and go out by DMA
  back to back; the data/command pin is set in the driver's pre-transfer
  callback as each transfer starts; chip select can stay low across a run of
  transfers while the bus is held. A bus another driver already started is
  joined. Optional, as the `spi` feature: installing this package does not
  bring deki-spi; the board that uses it does. A transfer of four bytes or less travels in the
  transaction itself, queued or not.
- deki-display's present worker: a FreeRTOS task pinned to the core the
  engine is not on, which sends a frame while the next is drawn. None on a
  single-core chip. Optional, as the `display_worker` feature: installing this
  package does not bring deki-display; the board that uses it does, so a
  project on LovyanGFX gets no new packages.
- `ESPIDFI2C::WriteRead` and `WriteRaw`, deki-i2c's reads and writes for
  devices with wider registers (`i2c_master_transmit_receive`,
  `i2c_master_transmit`).
- Big-endian RGB565 (`DEKI_RGB565_BIG_ENDIAN`): `DEKI:SCREENSHOT` names the format
  `RGB565_BE` or `RGB565A8_BE`. `ESP32QemuDisplay` refuses such a build: the
  QEMU panel is little-endian.
- A failed allocation prints its size, caps and caller, the internal and
  DMA-capable heaps' free bytes, largest block and low-water mark, and how
  much the engine placed in each region. ESP-IDF aborts when it cannot make
  a FreeRTOS lock, and the abort alone does not say memory ran out.
- `DEKI:PROFILE` names each component type and adds a
  `DEKI:PROFILE:PATH` line per blitter path, with nanoseconds per pixel.
- `DEKI:PROFILE:OFF` switches the render profiler off again. A report leaves
  it on, and it times every draw, which costs a few frames a second, so a
  measurement after profiling read low until the board restarted.

## 0.19.0

### Changed
- `minEngine` 0.19.0: built against engine 0.19.0, whose component metadata records the package each class is in. A build of this package from before does not load and is rebuilt.

### Added
- Japanese, Simplified Chinese and Korean: `editor/lang/ja.json`, `zh.json`
  and `ko.json` translate the names, tooltips and enum values this
  package's components show in the Inspector.
- The package's editor text goes through the editor's translation (`Tr`), so
  it shows in the editor's language. Needs the editor release that adds
  `Localization.h`; raise `minEngine` to it when releasing.

## 0.18.2

### Added
- **Frame statistics over serial**: the line `DEKI:STATS` is answered with
  the frames per second and the average frame, update, render and present
  times over the last second, and the free internal and external memory, for
  the editor's `device_stats`.
- **Screen capture over serial**: the firmware answers the line
  `DEKI:SCREENSHOT` on its console with the frame on screen (base64, with a
  CRC), for the editor's `device_screenshot`. Started at boot
  (`DekiESP32HALInitSystem`, `PACKAGE_HAS_SYSTEM_INIT`); a USB Serial/JTAG
  console is read from its FIFO, a UART one through stdin. A frame takes about
  a second to send; the game waits for it, and that second is not counted as
  frame time, so nothing timed jumps ahead.
- `DEKI:PROFILE` turns on deki-rendering's render profiler and then reports
  where the render time went since the request before, per component type.
  `DEKI:SCENE <guid>` opens that scene, for measuring each scene without
  pressing through the game.

### Changed
- `minEngine` 0.18.2: the frame statistics read the engine's
  `GetLastFrameTimings`.
- ESP32-S3 builds use 64-byte data cache lines, which make a frame in PSRAM
  quicker to draw and send. The cache stays 32 KB: 64 KB takes 32 KB more of
  internal RAM, which a scene with many sprites ran out of.

### Fixed
- **A UART ignored its `baudRate` and ran at 9600.** Only the key `baud` was
  read, and deki-gps and the components name it `baudRate`, so a GPS sending
  at 38400 (the T-Deck Plus's) was never understood. Both keys are read.
- A console reply's last bytes stayed on the board until the next reply
  pushed them out, so `device_stats` said the board did not answer. The USB
  Serial/JTAG console sends what it holds when flushed, and a flush made
  while the packet before is still going out is lost; it is now made again
  once the console takes it.
- A flash with no port named (MCP's `deploy_build`, the CLI) picks one: the
  only serial port there is, or, with several, the first that answers as an
  ESP32. It failed with "No board found" even with a board plugged in.
- Windows: an installed esptool showed as not installed. The editor unpacks
  its archive straight into `espressif/esptool`, and the toolchain definition
  looked for `esptool.exe` a folder deeper.
- Windows: ESP-IDF's setup and builds work on a machine with no Python of its
  own. The Python component was python.org's embeddable build, which has no
  venv, ensurepip or pip, so ESP-IDF's install.bat could not create its
  environment; and nothing put it on PATH, so install.bat and export.bat found
  only the Microsoft Store's stub and stopped with 9009. It is now the Python
  Software Foundation's full portable build (the `python` package on
  nuget.org, pinned by SHA-256), on PATH for install.bat (`pathEntries`, which
  needs the editor that reads them) and for export.bat in every build. An
  installed copy of the old one shows as not installed; install it again.
- The build's PATH is set in one `set`: a second `set PATH=...%PATH%...` on
  the same cmd line expands %PATH% to the value before the first and dropped
  what it added.
- A flash with no board connected, or with a refused port, fails with the
  reason ("No board found on a serial port..."). It used to stop without a
  result, so the build status stayed "Flashing firmware..." for good.

## 0.18.0

### Changed
- `minEngine` 0.18.0. Reflection ABI 21: the package must be rebuilt.
- **Names follow the code style** (deki-engine/docs/codestyle): types, functions and enum values are PascalCase, constants kPascalCase, members m_PascalCase, locals and parameters camelCase. The code is formatted with clang-format 22.
- The functions the editor finds by name are PascalCase: DekiESP32HALRegisterComponents, DekiESP32HALGetAutoComponentCount, DekiESP32HALEnsureRegistered and the rest. Built against engine ABI 21; a build of this package from before does not load and is rebuilt.
- Renamed: the S3 PIE blit kernels (`S3PIERGB565CopyRow`, ...); `SetWakeGpio(gpioNum, level)`.

### Fixed
- WiFi: a connect fails at once, with the reason, when the WiFi driver does
  not start. It waited out the whole connect timeout first.
- **A flash partition that fails to mount is no longer formatted.** It holds
  the boot payload, the assets and anything the game saved there, and any
  mount fault wiped all of it. Only a partition that was never written is
  formatted now; otherwise the board runs on without `F:/`, nothing on it is
  changed, and the console says to flash the firmware again.
- **HTTP responses are capped at 512 KB**, and a response is dropped (status
  -1, logged) when the board has no room left to hold it. With no limit, a
  large response grew until an allocation failed, which aborts the board.
- I2S: initializing twice leaked the first channel.
- External memory on the classic ESP32 (with PSRAM) works: every allocation
  asked for DMA-capable PSRAM, which only the S2 and S3 have, so all of them
  failed.
- WiFi and Bluetooth initialise NVS first. `esp_wifi_init` needs it, so
  connecting failed.
- Bluetooth starts on first use. It started from a static constructor, before
  FreeRTOS was running, where its wait loop asserts.

### Removed
- The `D:/` path prefix on the SD card. Paths use `S:/`.
- The former names from before 0.16.0 (bare class names, and deki-gpio's
  `DekiEsp32::ESP32PinSetup`). A scene that old is upgraded with 0.17 first.

## 0.17.0

### Added
- `ESP32QemuDisplaySetup` (feature `qemu_display`): the screen Espressif's
  QEMU gives an ESP32-S3 machine, so a firmware build runs its renderer under
  QEMU and a frame can be captured with `screendump`. RGB565 or ARGB8888. See
  the README.
- **Simulate in QEMU** for ESP32 and ESP32-S3 boards: the build keeps the
  board's boot steps, adds the QEMU screen in its own copy of the boot scene,
  moves an SPI SD card to QEMU's SD host, and builds into
  `generated/build/<board>_qemu` (DIO flash, quad PSRAM, UART0 console).
  Deploy is **Run**: QEMU runs with the board's flash size and PSRAM and a
  fresh SD card (the assets, for a target that keeps them on the card), its
  serial output in the build output, until its window is closed. The board's
  boot scene and firmware are not changed. See the README.
- **`ESPIDFGPIO`**, the ESP-IDF pins behind deki-gpio: drive, read, and count
  a pin's edges from an interrupt handler. Registered at start-up like the
  other buses. Requires `deki-gpio`. The boot step that drives a pin, briefly
  here as `ESP32PinSetup`, is deki-gpio's `GpioPinSetup` and works on any
  platform; scenes naming the old one load as the new one.
- `ESPIDFI2C::ReadRaw`: the ESP-IDF side of deki-i2c's register-less read
  (`i2c_master_receive`), which an I2C keyboard needs.
- **Built against ESP-IDF 6.1** (was 5.3.2). The pinned SDK is v6.1, and the
  build now refuses an installed ESP-IDF of any other version with a message
  saying which is installed and which is needed, rather than quietly building
  against headers this package was not written for. Update it from the Build
  panel or with `--install-toolchain esp-idf`.
- The build backend, its toolchain definition and the ESP-IDF component
  installer now ship in this package (`editor/`) instead of the editor. The
  toolchain definition travels inside the backend.
- "Flash" is this backend's deploy step (builder ABI 2): targets are the
  serial ports. The Build panel's chip/flash/PSRAM rows come from here.
- A board's chip, flash size, clock, display driver and bus, and component
  list are this backend's settings (`frameworkOptions`); existing platform
  files load unchanged. PSRAM size is the platform's `externalMemorySize`.
- Depends on the individual `esp_driver_*` components it uses instead of the
  deprecated `driver` umbrella, and no longer on `json`, which nothing here
  used and which ESP-IDF 6 removed.
- DMA-capable external memory is `heap_caps_malloc(SPIRAM | DMA | CACHE_ALIGNED)`,
  ESP-IDF 6's replacement for the removed `esp_dma_malloc`. The old fallback
  (plain `SPIRAM | DMA`) was not cache aligned.

### Changed
- `minEngine` 0.17.0. Reflection ABI 20: the package must be rebuilt.
- The default partition table's data partition (LittleFS, `F:/`) takes the
  rest of the flash instead of 960 KB: about 13 MB on a 16 MB board. A build
  that keeps its assets in internal storage puts them there, and the build
  stops with a message if they do not fit.
- ESP-IDF builds no longer define `DEKI_SCREEN_WIDTH`/`HEIGHT`: the engine takes
  the framebuffer size from the display.

### Fixed
- A changed platform setting (PSRAM, CPU frequency, the board's sdkconfig
  lines) did not reach a board already built: the stale `sdkconfig` removed
  was the old shared `generated/build/esp-idf` one, not the board's own.
- **The SD card can share the display's SPI bus.** `spi_bus_initialize`
  answering that SPI2 is already up used to fail the card; the card now joins
  that bus as one more device, and the pin pre-conditioning (which bit-bangs
  the pins as GPIO) and the bus release on shutdown happen only for a bus the
  card set up itself. The LilyGO T-Deck wires its card, display and radio to
  one bus.
- Bumping a dependency's version in a package (LovyanGFX, say) had no effect:
  ESP-IDF's component lock kept the old commit. A changed component manifest
  now invalidates the lock.
- The generated reflection tables could be compiled before they were
  regenerated, so a change to the generator never took effect.
- `displayBus` is validated by this backend before it reaches a shell line.

## 0.16.0

### Changed
- **Moved into the `DekiEsp32` namespace.** Every component was declared at global
  scope, which made its identity a bare class name - the name a scene file
  stores and the name the registry keys on - so two packages defining one name
  collided there with nothing to tell them apart. Each component carries
  `DEKI_FORMER_NAME` with the name it was saved under before, so existing
  scenes load unchanged and are written back qualified on the next save.
  Code naming these types needs the namespace: `using namespace DekiEsp32;` or a
  qualified name.
- Enum properties are stored by name rather than by number, so appending to an
  enum or reordering one no longer changes what a saved scene means. Files
  written before this still read.
- `minEngine` 0.16.0. Reflection ABI 17: the package must be rebuilt.

## 0.15.0

### Fixed
- Uses the new I2C driver, so a board with a display boots at all.
