#include "ESPIDFBuilder.h"
#include <deki-editor/build/BuilderWidgets.h>
#include <deki-editor/FeatureResolver.h>
#include <deki-editor/build/SimulationBootScene.h>
#include <deki-editor/SafeNames.h>
#include <algorithm>
#include <deki-editor/Paths.h>
#include <deki-editor/build/ProjectPaths.h>
#include <deki-editor/EditorTheme.h>
#include <deki-editor/EditorUI.h>
#include <deki-editor/Localization.h>
#include <deki-editor/build/CMakeGenUtils.h>
#include <deki-editor/build/BuilderDefinition.h>
#include <deki-editor/EditorPaths.h>
#include <deki-editor/EditorSettings.h>
#include <deki-editor/build/PlatformConfig.h>
#include "ESPIDFInstaller.h"
#include "LdgenHelper.h"
#include "ESPIDFToolchainDefinition.h"
#include <deki-editor/SerialPorts.h>
#include <deki/FileImage.h>
#include <deki/LogSystem.h>
#include "imgui.h"
#include "imgui_internal.h"
#include <deki/interop/Plugin.h>
#include <filesystem>
#include <sstream>
#include <fstream>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#endif

namespace fs = std::filesystem;

namespace DekiEditor
{

// The chips idf.py accepts as set-target. Lives here, not in the editor's
// platform type: the editor is target-agnostic, and a new Espressif chip
// should be a change to this builder, not an editor release.
const std::vector<std::string>& SupportedIdfTargets()
{
    static const std::vector<std::string> kTargets = { "esp32",   "esp32s2", "esp32s3", "esp32c3",
                                                       "esp32c6", "esp32h2", "esp32p4" };
    return kTargets;
}

// The CPU speeds ESP-IDF offers the ESP32-P4: 360 MHz on chips before
// revision 3, 400 from it. It has none of the other chips' 80/160/240.
static bool IsP4CpuSpeed(uint32_t mhz)
{
    return mhz == 360 || mhz == 400;
}

// "SPI", "PARALLEL_8BIT", "SOFTWARE".
bool IsValidDisplayBus(const std::string& bus)
{
    if (bus.empty() || bus.size() > 32)
    {
        return false;
    }
    for (unsigned char c : bus)
    {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok)
        {
            return false;
        }
    }
    return true;
}

std::vector<std::string> ESPIDFBuilder::ValidatePlatform(const PlatformConfig& config) const
{
    std::vector<std::string> problems;

    // idfTarget reaches the shell line that runs idf.py and the generated
    // CMake, and a platform JSON can arrive in a board pack, so it is checked
    // against an allowlist, not trusted. A bad value is reported here, so a
    // typo does not turn into a confusing failure later.
    if (config.Option("idfTarget").empty())
    {
        problems.push_back("idfTarget is not set; an ESP-IDF platform must name its chip");
    }
    else
    {
        const auto& targets = SupportedIdfTargets();
        if (std::find(targets.begin(), targets.end(), config.Option("idfTarget")) == targets.end())
        {
            std::string known;
            for (const auto& t : targets)
            {
                known += (known.empty() ? "" : ", ") + t;
            }
            problems.push_back("idfTarget '" + config.Option("idfTarget") +
                               "' is not a supported ESP-IDF target; use one of: " + known);
        }
    }

    // displayBus reaches the shell line that exports the build environment
    // (DEKI_DISPLAY_BUS), so it must be an identifier or the build is
    // refused. The setting and its rule belong to this backend.
    const std::string displayBus = config.Option("displayBus");
    if (!displayBus.empty() && !IsValidDisplayBus(displayBus))
    {
        problems.push_back("displayBus '" + displayBus + "' is not an identifier (A-Z, 0-9, '_')");
    }

    // A speed the chip has no setting for would be dropped by ESP-IDF with a
    // warning in the build log, and the board would run at another one.
    const uint32_t cpuMhz = config.OptionU32("cpuFreqHz") / 1000000;
    if (config.Option("idfTarget") == "esp32p4" && cpuMhz != 0 && !IsP4CpuSpeed(cpuMhz))
    {
        problems.push_back("cpuFreqHz " + std::to_string(cpuMhz) +
                           " MHz is not a speed the ESP32-P4 runs at; use 360 MHz (chip revisions before 3) "
                           "or 400 MHz");
    }

    // The serial speed the board is flashed at. Its USB-serial chip sets the
    // most it can take; ESP-IDF uses 460800 when none is given.
    const uint32_t flashBaud = config.OptionU32("flashBaud");
    if (flashBaud != 0 && (flashBaud < 9600 || flashBaud > 5000000))
    {
        problems.push_back("flashBaud " + std::to_string(flashBaud) +
                           " is not a serial speed a board is flashed at; use 115200 to 2000000, or leave it out for "
                           "460800");
    }

    return problems;
}

std::string ESPIDFBuilder::FlashCommand(const std::string& port, uint32_t baud)
{
    std::string command = "idf.py";
    if (!port.empty())
    {
        command += " -p " + port;
    }
    if (baud != 0)
    {
        command += " -b " + std::to_string(baud);
    }
    return command + " flash";
}

ESPIDFBuilder::ESPIDFBuilder()
{
    // The definition is compiled into this backend (see
    // ESPIDFToolchainDefinition.h), so it cannot go missing.
    BuilderDefinition def;
    std::string error;
    if (ParseBuilderDefinition(kESPIDFToolchainDefinition, def, error))
    {
        m_ToolchainMgr.Initialize(def);
        for (const auto& comp : def.components)
        {
            if (comp.id == "esp-idf")
            {
                m_Toolchain.SetRequiredVersion(comp.fallback.version);
            }
        }
    }
    else
    {
        DEKI_LOG_ERROR("ESP-IDF backend: its own toolchain definition does not parse (%s); "
                       "no toolchain component can be installed or detected",
                       error.c_str());
    }
}

ESPIDFBuilder::~ESPIDFBuilder()
{
    Cancel();
    if (m_BuildThread.joinable())
    {
        m_BuildThread.join();
    }
}

// ============================================================================
// Toolchain: handed on to ESPIDFToolchain
// ============================================================================

std::string ESPIDFBuilder::GetIDFPath() const
{
    return m_Toolchain.GetIDFPath();
}
bool ESPIDFBuilder::IsToolchainInstalled() const
{
    return m_Toolchain.IsInstalled();
}
std::string ESPIDFBuilder::GetToolchainStatus() const
{
    return m_Toolchain.GetStatus();
}

ESPIDFExecContext ESPIDFBuilder::MakeExecContext()
{
    return { m_HasPlatformConfig, &m_PlatformConfig, &m_PackageDefines, m_CancelRequested };
}

// ============================================================================
// Identity
// ============================================================================

std::vector<DeployTarget> ESPIDFBuilder::EnumerateDeployTargets() const
{
    std::vector<DeployTarget> targets;
    if (m_BuildOptions.simulate)
    {
        return targets;  // runs on this machine, in QEMU
    }
    for (const std::string& port : EnumerateSerialPorts())
    {
        targets.push_back({ port, port });
    }
    return targets;
}

std::vector<std::pair<std::string, std::string>> ESPIDFBuilder::DescribePlatform(const PlatformConfig& config) const
{
    std::vector<std::pair<std::string, std::string>> rows;
    if (!config.Option("mcuChip").empty())
    {
        rows.emplace_back(TrMark("Chip"), config.Option("mcuChip"));
    }
    if (config.OptionU32("flashSize") > 0)
    {
        rows.emplace_back(TrMark("Flash Size"), std::to_string(config.OptionU32("flashSize") / (1024 * 1024)) + " MB");
    }
    if (config.externalMemorySize > 0)
    {
        rows.emplace_back("PSRAM", std::to_string(config.externalMemorySize / (1024 * 1024)) + " MB");
    }
    if (!config.Option("displayDriver").empty())
    {
        rows.emplace_back(TrMark("Driver"), config.Option("displayDriver"));
    }
    return rows;
}

// QEMU gives these chips a screen (the ESP32QemuDisplaySetup panel).
// The ESP-IDF project the generated CMakeLists declares, which names the
// firmware image a build writes (build/<name>.bin).
static constexpr const char* kFirmwareProjectName = "DekiGame";

// The esp_hosted the P4 side of WiFi is built with. Its version has to suit
// the firmware on the board's WiFi chip; a project can pin another in
// deki-packages.json's "dependencies".
static constexpr const char* kEspHosted = "espressif/esp_hosted";
static constexpr const char* kEspHostedVersion = "~3.1.0";

// Espressif's USB host library and its keyboard and mouse driver. 1.7 is the
// first that waits long enough after a hub resets a port.
static constexpr const char* kUsbHost = "espressif/usb";
static constexpr const char* kUsbHostVersion = "^1.7.0";
static constexpr const char* kUsbHidHost = "espressif/usb_host_hid";
static constexpr const char* kUsbHidHostVersion = "^1.3.0";

// Chips with WiFi of their own; the others reach it through a WiFi chip.
static bool HasOwnWifi(const std::string& idfTarget)
{
    return idfTarget != "esp32p4" && idfTarget != "esp32h2";
}

static bool QemuHasScreen(const std::string& idfTarget)
{
    return idfTarget == "esp32s3" || idfTarget == "esp32";
}

bool ESPIDFBuilder::SupportsSimulation() const
{
    if (!m_HasPlatformConfig)
    {
        return false;
    }
    const std::string chip = !m_PlatformConfig.Option("idfTarget").empty() ? m_PlatformConfig.Option("idfTarget")
                                                                           : m_PlatformConfig.Option("mcuChip");
    return QemuHasScreen(chip);
}

// Every component of `type` in the scene's object tree.
static void ForEachComponent(nlohmann::json& objects, const char* type,
                             const std::function<void(nlohmann::json& object, nlohmann::json& component)>& fn)
{
    if (!objects.is_array())
    {
        return;
    }
    for (nlohmann::json& object : objects)
    {
        if (object.contains("components") && object["components"].is_array())
        {
            for (nlohmann::json& component : object["components"])
            {
                if (component.value("type", std::string()) == type)
                {
                    fn(object, component);
                }
            }
        }
        if (object.contains("children"))
        {
            ForEachComponent(object["children"], type, fn);
        }
    }
}

bool ESPIDFBuilder::MakeSimulationBootScene(std::string& scene, const PlatformConfig& config,
                                            std::vector<std::string>& notes, std::string& error) const
{
    nlohmann::json json;  // null: the platform has no boot scene of its own
    if (!scene.empty())
    {
        json = nlohmann::json::parse(scene, nullptr, /*allow_exceptions*/ false);
        if (json.is_discarded())
        {
            error = "the boot scene is not valid JSON";
            return false;
        }
    }

    // The QEMU screen at the board's own size, after the board's steps, so it
    // is the display the game renders to. It has two formats; a board whose
    // screen has another gets the nearer one.
    const bool wide = config.colorFormat == "ARGB8888" || config.colorFormat == "RGB888";
    const char* format = wide ? "ARGB8888" : "RGB565";
    nlohmann::json steps = nlohmann::json::array();
    steps.push_back(
        { { "name", "QEMU Display" },
          { "type", "DekiEsp32::ESP32QemuDisplaySetup" },
          { "properties",
            { { "width", config.screenWidth }, { "height", config.screenHeight }, { "format", format } } } });
    if (!AddSimulationSteps(json, steps, error))
    {
        return false;
    }
    notes.push_back("QEMU Display (" + std::to_string(config.screenWidth) + "x" + std::to_string(config.screenHeight) +
                    " " + format + ") added after the board's steps");

    // QEMU has no SPI controller for a card, but it has the SD host. A card
    // wired for SPI moves to the SD host in 1-bit mode, the SD pinout of the
    // same wires: CMD on the MOSI pin, D0 on the MISO pin, the same clock.
    ForEachComponent(json["objects"], "DekiSdCard::SDCardComponent",
                     [&notes](nlohmann::json& object, nlohmann::json& component)
                     {
                         nlohmann::json& props = component["properties"];
                         if (props.value("mode", std::string("SPI")) != "SPI")
                         {
                             return;
                         }
                         const int cmd = props.value("mosiPin", 23);
                         const int d0 = props.value("misoPin", 19);
                         props["mode"] = "SDMMC1Bit";
                         props["cmdPin"] = cmd;
                         props["d0Pin"] = d0;
                         notes.push_back(object.value("name", std::string("SD card")) +
                                         ": on QEMU's SD host (SDMMC 1-bit, CMD " + std::to_string(cmd) + ", D0 " +
                                         std::to_string(d0) + "); QEMU has no SPI for it");
                     });

    scene = json.dump(2);
    return true;
}

std::string ESPIDFBuilder::GetBuildDirectory(const std::string& projectPath) const
{
    // A simulated build beside the board's, never in it. Still one level under
    // generated/build: the generated CMake finds the project three levels up.
    if (m_HasPlatformConfig && !m_PlatformConfig.id.empty() && m_BuildOptions.simulate)
    {
        return (ProjectPaths::Build(projectPath) / (m_PlatformConfig.id + "_qemu")).string();
    }
    if (m_HasPlatformConfig && !m_PlatformConfig.id.empty())
    {
        return (ProjectPaths::Build(projectPath) / m_PlatformConfig.id).string();
    }
    return (ProjectPaths::Build(projectPath) / "esp-idf").string();
}

// ============================================================================
// Build helpers
// ============================================================================

// The ESP-IDF target chip from the platform config.
static std::string GetIdfTarget(const PlatformConfig& config)
{
    if (!config.Option("idfTarget").empty())
    {
        return config.Option("idfTarget");
    }
    if (!config.Option("mcuChip").empty())
    {
        return config.Option("mcuChip");
    }
    // "esp32" last: it is part of every other chip's name.
    static const std::vector<std::string> kKnownChips = {
        "esp32s3", "esp32s2", "esp32c3", "esp32c6", "esp32h2", "esp32p4", "esp32"
    };
    for (const auto& chip : kKnownChips)
    {
        if (config.id.find(chip) != std::string::npos)
        {
            return chip;
        }
    }
    return "";
}

// CONFIG_IDF_TARGET from an existing sdkconfig file.
static std::string ReadSdkConfigTarget(const std::string& buildDir)
{
    std::ifstream f(fs::path(buildDir) / "sdkconfig");
    std::string line;
    while (std::getline(f, line))
    {
        if (line.rfind("CONFIG_IDF_TARGET=", 0) == 0)
        {
            std::string val = line.substr(18);
            if (val.size() >= 2 && val.front() == '"')
            {
                val = val.substr(1, val.size() - 2);
            }
            return val;
        }
    }
    return "";
}

// ============================================================================
// Core operations, run on RunOnBuildThread()
// ============================================================================

void ESPIDFBuilder::Build(const std::string& projectPath, BuildOutputCallback outputCallback,
                          BuildProgressCallback progressCallback)
{
    RunOnBuildThread([this, projectPath, outputCallback, progressCallback]()
                     { DoBuild(projectPath, outputCallback, progressCallback); });
}

void ESPIDFBuilder::Deploy(const std::string& projectPath, const std::string& port, BuildOutputCallback outputCallback,
                           BuildProgressCallback progressCallback)
{
    if (m_BuildOptions.simulate)
    {
        RunOnBuildThread([this, projectPath, outputCallback, progressCallback]()
                         { DoRunQemu(projectPath, outputCallback, progressCallback); });
        return;
    }
    RunOnBuildThread([this, projectPath, port, outputCallback, progressCallback]()
                     { DoFlash(projectPath, port, outputCallback, progressCallback); });
}

void ESPIDFBuilder::Clean(const std::string& projectPath, BuildOutputCallback outputCallback,
                          BuildProgressCallback progressCallback)
{
    RunOnBuildThread([this, projectPath, outputCallback, progressCallback]()
                     { DoClean(projectPath, outputCallback, progressCallback); });
}

// ============================================================================
// Workers
// ============================================================================

void ESPIDFBuilder::DoBuild(const std::string& projectPath, BuildOutputCallback outputCallback,
                            BuildProgressCallback progressCallback)
{
    SetProgress(BuildState::Building, "Starting build...", 0.0f);
    if (progressCallback)
    {
        progressCallback(GetProgress());
    }

    if (!IsToolchainInstalled())
    {
        SetError("ESP-IDF is not installed. Please download and install it first.");
        if (progressCallback)
        {
            progressCallback(GetProgress());
        }
        return;
    }

    std::string buildDir = GetBuildDirectory(projectPath);
    std::string enginePath = GetEnginePath(projectPath);
    if (outputCallback)
    {
        outputCallback("Building firmware with ESP-IDF...", false);
    }
    if (outputCallback)
    {
        outputCallback("Build directory: " + buildDir, false);
    }
    if (outputCallback)
    {
        outputCallback("Engine path: " + enginePath, false);
    }

    // Regenerate build files before every build so platform config changes always apply.
    if (m_HasPlatformConfig)
    {
        if (!GenerateBuildFiles(projectPath, m_PlatformConfig, m_PackageDefines))
        {
            SetError("Failed to generate build files.");
            if (progressCallback)
            {
                progressCallback(GetProgress());
            }
            return;
        }
    }

    {
        ESPIDFInstaller installer;
        // Packages the user installed
        installer.MergePackageDeps(projectPath);
        // The engine's own packages (framework from PlatformConfig)
        if (m_HasPlatformConfig)
        {
            auto engineDeps = ReadEnginePackageDeps(enginePath, projectPath, GetPlatformKey());
            if (!engineDeps.empty())
            {
                installer.MergeDeps(projectPath, engineDeps);
            }
        }
    }

    // Configuring and building in one command when both are due: idf.py alone
    // takes some seconds to start.
    std::string buildCommand = "idf.py build";
    if (m_HasPlatformConfig)
    {
        std::string expectedTarget = GetIdfTarget(m_PlatformConfig);
        bool cmakeCacheExists = fs::exists(fs::path(buildDir) / "build" / "CMakeCache.txt");
        bool sdkconfigExists = fs::exists(fs::path(buildDir) / "sdkconfig");
        std::string currentTarget = sdkconfigExists ? ReadSdkConfigTarget(buildDir) : "";

        bool needsReconfigure =
            !cmakeCacheExists || !sdkconfigExists || (!expectedTarget.empty() && currentTarget != expectedTarget);

        if (needsReconfigure)
        {
            if (!expectedTarget.empty() && sdkconfigExists && currentTarget != expectedTarget)
            {
                // Target changed: remove sdkconfig and the whole build/ directory.
                // CMakeCache.txt alone is not enough: subprojects like the bootloader
                // have their own CMakeCache and fail if the toolchain file differs.
                fs::remove(fs::path(buildDir) / "sdkconfig");
                try
                {
                    fs::remove_all(fs::path(buildDir) / "build");
                }
                catch (...)
                { /* best effort: a stale build dir is rebuilt anyway, and a failed remove is not fatal */
                }
                if (outputCallback)
                {
                    outputCallback("Target changed (" + currentTarget + " -> " + expectedTarget +
                                       "), cleaning stale config...",
                                   false);
                }
            }
            else
            {
                if (outputCallback)
                {
                    outputCallback("Reconfiguring CMake...", false);
                }
            }
            buildCommand = "idf.py reconfigure build";
        }
        else
        {
            if (outputCallback)
            {
                outputCallback("Build config up to date, skipping reconfigure.", false);
            }
        }
    }

    // idf.py checks the build folder and then runs ninja, and takes about
    // 2.5 seconds to start, on every build: a third of one with nothing to do.
    // When the folder is as idf.py would leave it, ninja is run directly.
    if (buildCommand == "idf.py build")
    {
        const std::string direct = DirectBuildCommand(buildDir, m_Toolchain.GetIDFPath());
        if (!direct.empty())
        {
            buildCommand = direct;
        }
    }

    // The firmware this build must leave. Checked as well as the exit code: a
    // build that ran nothing can still exit 0, and the editor must never call
    // that a success.
    const fs::path firmware = fs::path(buildDir) / "build" / (std::string(kFirmwareProjectName) + ".bin");
    std::error_code firmwareEc;
    const bool firmwareExisted = fs::exists(firmware, firmwareEc);
    const auto firmwareBefore = firmwareExisted ? fs::last_write_time(firmware, firmwareEc) : fs::file_time_type::min();

    int exitCode = m_Toolchain.ExecuteIDF(buildCommand, buildDir, enginePath, outputCallback, MakeExecContext());

    const bool firmwareThere = fs::exists(firmware, firmwareEc);
    const bool firmwareWritten = firmwareThere && fs::last_write_time(firmware, firmwareEc) > firmwareBefore;

    if (m_CancelRequested)
    {
        SetProgress(BuildState::Idle, "Build cancelled", 0.0f);
        if (outputCallback)
        {
            outputCallback("Build cancelled by user.", true);
        }
    }
    else if (exitCode == 0 && firmwareThere)
    {
        SetProgress(BuildState::Completed, "Build successful!", 1.0f);
        if (outputCallback)
        {
            // Not written this time: ninja found nothing to rebuild.
            outputCallback(firmwareWritten ? "Build completed successfully!"
                                           : "Build completed successfully! The firmware was already up to date.",
                           false);
            outputCallback("Firmware: " + firmware.string(), false);
        }
    }
    else if (exitCode == 0)
    {
        SetError("ESP-IDF exited without an error but left no firmware (" + firmware.string() +
                 " is missing), so the build did not run. Its output above shows how far it got.");
        if (outputCallback)
        {
            outputCallback("Build failed: ESP-IDF reported no error but left no firmware.", true);
        }
    }
    else
    {
        SetError("Build failed with exit code " + std::to_string(exitCode));
        if (outputCallback)
        {
            outputCallback("Build failed!", true);
        }
    }

    if (progressCallback)
    {
        progressCallback(GetProgress());
    }
}

// Makes QEMU's flash and efuse images for the build and runs QEMU with a
// window, passing its serial output on, until the window is closed (Cancel
// stops it too: the editor's job ends QEMU with the script). Python because
// it runs in the ESP-IDF environment, where esptool and QEMU are on the path,
// and it works the same on Windows and Linux. The efuse image comes from
// ESP-IDF's own QEMU support, so it matches the installed ESP-IDF. PSRAM:
// QEMU takes 2..16 MB here (idf.py qemu's 32 MB leaves no room to map the
// flash). The SD card is made fresh from the build's simulation/sd_card as
// FAT16, written here because ESP-IDF's fatfsgen sizes its FAT as if every
// sector were a cluster and stops at 16 MB.
static const char* const kRunQemuScript = R"PY(import os, shutil, struct, subprocess, sys, time
chip, flash_size, psram_mb, card_dir = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]

# The simulated SD card: a FAT16 image of card_dir (long names, 512-byte
# sectors), a power of two in size as QEMU wants, 64 MB to 2 GB.
def make_card(card_dir, out_path):
    SS = 512
    entries_of = {}
    content = 0
    for root, dirs, files in os.walk(card_dir):
        dirs.sort()
        entries_of[root] = sorted(dirs) + sorted(files)
        content += sum(os.path.getsize(os.path.join(root, f)) for f in files)
    size = 64 << 20
    while size < 2 * content + (8 << 20):
        size *= 2
    if size > 2 << 30:
        sys.exit("The simulated SD card holds up to 1 GB; these assets are %d MB" % (content >> 20))
    total = size // SS
    reserved, fats, root_entries = 4, 2, 512
    root_secs = root_entries * 32 // SS
    spc = 1
    while True:
        fat_secs = ((total // spc + 2) * 2 + SS - 1) // SS
        clusters = (total - reserved - fats * fat_secs - root_secs) // spc
        if clusters <= 65524:
            break
        spc *= 2
    cs = spc * SS
    fat_start = reserved * SS
    root_start = (reserved + fats * fat_secs) * SS
    data_start = root_start + root_secs * SS
    fat = [0] * (clusters + 2)
    fat[0], fat[1] = 0xFFF8, 0xFFFF
    state = {"next": 2, "serial": 0}

    out = open(out_path, "wb")
    out.truncate(size)

    def alloc(nbytes):
        n = max(1, (nbytes + cs - 1) // cs)
        first = state["next"]
        if first + n > clusters + 2:
            sys.exit("The simulated SD card is full")
        for c in range(first, first + n - 1):
            fat[c] = c + 1
        fat[first + n - 1] = 0xFFFF
        state["next"] += n
        return first

    def at(cluster):
        return data_start + (cluster - 2) * cs

    def short_name():
        state["serial"] += 1
        return ("DK%06X" % state["serial"]).encode("ascii") + b"   "

    def dirent(name11, attr, cluster, fsize):
        return struct.pack("<11sBBBHHHHHHHI", name11, attr, 0, 0, 0, 0x21, 0x21, 0, 0, 0x21, cluster, fsize)

    def named(name, attr, cluster, fsize):
        sfn = short_name()
        check = 0
        for b in sfn:
            check = (((check & 1) << 7) + (check >> 1) + b) & 0xFF
        chars = [ord(c) for c in name] + [0]
        count = (len(chars) + 12) // 13
        chars += [0xFFFF] * (count * 13 - len(chars))
        raw = b""
        for i in range(count, 0, -1):
            part = chars[(i - 1) * 13 : i * 13]
            raw += struct.pack("<B10sBBB12sH4s", i | (0x40 if i == count else 0),
                               struct.pack("<5H", *part[0:5]), 0x0F, 0, check,
                               struct.pack("<6H", *part[5:11]), 0, struct.pack("<2H", *part[11:13]))
        return raw + dirent(sfn, attr, cluster, fsize)

    def entry_bytes(name):
        return ((len(name) + 1 + 12) // 13 + 1) * 32

    def write_dir(path, cluster, parent):
        raw = b""
        if cluster:
            raw += dirent(b".          ", 0x10, cluster, 0) + dirent(b"..         ", 0x10, parent, 0)
        for name in entries_of.get(path, []):
            full = os.path.join(path, name)
            if os.path.isdir(full):
                children = entries_of.get(full, [])
                child = alloc(64 + sum(entry_bytes(n) for n in children))
                raw += named(name, 0x10, child, 0)
                write_dir(full, child, cluster)
            else:
                fsize = os.path.getsize(full)
                first = alloc(fsize) if fsize else 0
                if fsize:
                    with open(full, "rb") as f:
                        out.seek(at(first))
                        out.write(f.read())
                raw += named(name, 0x20, first, fsize)
        if cluster:
            out.seek(at(cluster))
        else:
            if len(raw) > root_secs * SS:
                sys.exit("Too many files at the top of the simulated SD card")
            out.seek(root_start)
        out.write(raw)

    write_dir(card_dir, 0, 0)

    boot = bytearray(SS)
    boot[0:3] = b"\xEB\x3C\x90"
    boot[3:11] = b"DEKI    "
    struct.pack_into("<HBHBHHBHHHII", boot, 11, SS, spc, reserved, fats, root_entries,
                     total if total < 65536 else 0, 0xF8, fat_secs, 63, 255, 0, total if total >= 65536 else 0)
    struct.pack_into("<BBBI11s8s", boot, 36, 0x80, 0, 0x29, 0x44454B49, b"DEKI SD    ", b"FAT16   ")
    boot[510:512] = b"\x55\xAA"
    out.seek(0)
    out.write(boot)
    table = struct.pack("<%dH" % len(fat), *fat)
    for i in range(fats):
        out.seek(fat_start + i * fat_secs * SS)
        out.write(table)
    out.close()
    return size, content

if not os.path.isdir(card_dir):
    sys.exit("No simulated SD card at " + card_dir + ": build with Simulate in QEMU first")
card_size, card_content = make_card(card_dir, "qemu_sd.img")
print("SD card: %d MB, %d KB of files (%s)" % (card_size >> 20, card_content >> 10, os.path.abspath(card_dir)))
subprocess.check_call([sys.executable, "-m", "esptool", "--chip=" + chip, "merge-bin",
                       "--output=qemu_flash.bin", "--pad-to-size=" + flash_size, "@flash_args"])
if not os.path.exists("qemu_efuse.bin"):
    sys.path.insert(0, os.path.join(os.environ["IDF_PATH"], "tools"))
    from idf_py_actions.qemu_ext import QEMU_TARGETS
    with open("qemu_efuse.bin", "wb") as f:
        f.write(QEMU_TARGETS[chip].default_efuse)
qemu = shutil.which("qemu-system-xtensa")
if not qemu:
    print("QEMU is not installed. Install ESP-IDF's qemu-xtensa tool: "
          "idf_tools.py install qemu-xtensa", file=sys.stderr)
    sys.exit(2)
args = [qemu, "-M", chip]
if psram_mb:
    args += ["-m", str(psram_mb) + "M"]
args += ["-drive", "file=qemu_flash.bin,if=mtd,format=raw",
         "-drive", "file=qemu_efuse.bin,if=none,format=raw,id=efuse",
         "-global", "driver=nvram." + chip + ".efuse,property=drive,value=efuse",
         "-global", "driver=timer." + chip + ".timg,property=wdt_disable,value=true",
         "-drive", "file=qemu_sd.img,if=sd,format=raw",
         "-nic", "user,model=open_eth", "-display", "sdl",
         "-serial", "file:qemu.log", "-monitor", "tcp:127.0.0.1:4555,server,nowait"]
if os.path.exists("qemu.log"):
    os.remove("qemu.log")
qemu_proc = subprocess.Popen(args, stdin=subprocess.DEVNULL)
print("QEMU started: " + " ".join(args))
print("Monitor on 127.0.0.1:4555 (screendump <file>.ppm). Close the QEMU window to stop.", flush=True)
# The serial output, as it comes, until QEMU closes.
pos = 0
while True:
    done = qemu_proc.poll() is not None
    if os.path.exists("qemu.log"):
        with open("qemu.log", "rb") as log:
            log.seek(pos)
            data = log.read()
        pos += len(data)
        if data:
            sys.stdout.write(data.decode("utf-8", "replace"))
            sys.stdout.flush()
    if done:
        break
    time.sleep(0.2)
sys.exit(qemu_proc.returncode)
)PY";

void ESPIDFBuilder::DoRunQemu(const std::string& projectPath, BuildOutputCallback outputCallback,
                              BuildProgressCallback progressCallback)
{
    SetProgress(BuildState::Deploying, "Starting QEMU...", 0.0f);
    if (progressCallback)
    {
        progressCallback(GetProgress());
    }

    if (!IsToolchainInstalled())
    {
        SetError("ESP-IDF is not installed. Please download and install it first.");
        if (progressCallback)
        {
            progressCallback(GetProgress());
        }
        return;
    }

    const fs::path imageDir = fs::path(GetBuildDirectory(projectPath)) / "build";
    std::error_code ec;
    if (!fs::exists(imageDir / "flash_args", ec))
    {
        SetError("No simulated build to run: build with Simulate in QEMU first");
        if (outputCallback)
        {
            outputCallback("No simulated build in " + imageDir.string(), true);
        }
        if (progressCallback)
        {
            progressCallback(GetProgress());
        }
        return;
    }

    const std::string chip = !m_PlatformConfig.Option("idfTarget").empty() ? m_PlatformConfig.Option("idfTarget")
                                                                           : m_PlatformConfig.Option("mcuChip");
    const uint32_t flashMB = std::max<uint32_t>(4, m_PlatformConfig.OptionU32("flashSize") / (1024 * 1024));
    const uint32_t configuredFlash = flashMB >= 16 ? 16 : (flashMB >= 8 ? 8 : 4);
    const uint32_t psramMB = m_PlatformConfig.externalMemorySize / (1024 * 1024);
    if (psramMB != 0 && psramMB != 2 && psramMB != 4 && psramMB != 8 && psramMB != 16)
    {
        SetError("QEMU simulates 2, 4, 8 or 16 MB of PSRAM; this board has " + std::to_string(psramMB) + " MB");
        if (progressCallback)
        {
            progressCallback(GetProgress());
        }
        return;
    }

    {
        std::ofstream script(imageDir / "run_qemu.py", std::ios::binary | std::ios::trunc);
        script << kRunQemuScript;
    }
    const std::string cardDir =
        (fs::path(GetBuildDirectory(projectPath)) / kSimulationSceneDir / kSimulationCardDir).generic_string();
    const std::string command = "python run_qemu.py " + chip + " " + std::to_string(configuredFlash) + "MB " +
                                std::to_string(psramMB) + " \"" + cardDir + "\"";
    SetProgress(BuildState::Deploying, "Running in QEMU", 0.5f);
    if (progressCallback)
    {
        progressCallback(GetProgress());
    }
    const int exitCode = m_Toolchain.ExecuteIDF(command, imageDir.string(), GetEnginePath(projectPath), outputCallback,
                                                MakeExecContext());
    if (exitCode == 0)
    {
        SetProgress(BuildState::Completed, "QEMU closed", 1.0f);
        if (outputCallback)
        {
            outputCallback("QEMU closed.", false);
        }
    }
    else
    {
        SetError("QEMU stopped with exit code " + std::to_string(exitCode));
        if (outputCallback)
        {
            outputCallback("QEMU stopped with exit code " + std::to_string(exitCode) + ".", true);
        }
    }
    if (progressCallback)
    {
        progressCallback(GetProgress());
    }
}

void ESPIDFBuilder::DoFlash(const std::string& projectPath, const std::string& port, BuildOutputCallback outputCallback,
                            BuildProgressCallback progressCallback)
{
    SetProgress(BuildState::Deploying, "Flashing firmware...", 0.0f);
    if (progressCallback)
    {
        progressCallback(GetProgress());
    }

    if (!IsToolchainInstalled())
    {
        SetError("ESP-IDF is not installed. Please download and install it first.");
        if (progressCallback)
        {
            progressCallback(GetProgress());
        }
        return;
    }

    std::string buildDir = GetBuildDirectory(projectPath);
    std::string enginePath = GetEnginePath(projectPath);
    // Every way out below sets the result: a flash that returned without one
    // was left "Flashing firmware..." for good, and the reason never reached a
    // caller polling the build status (MCP, the CLI).
    auto fail = [&](const std::string& why)
    {
        SetError(why);
        if (outputCallback)
        {
            outputCallback(why, true);
        }
        if (progressCallback)
        {
            progressCallback(GetProgress());
        }
    };

    // No port named (an MCP call or the CLI leaves the choice to the backend):
    // the only serial port there is, or, with several, esptool tries each and
    // flashes the first that answers as an ESP32. No port at all is most often
    // a board that is not plugged in, switched off, or on a charge-only cable.
    std::string chosenPort = port;
    if (chosenPort.empty())
    {
        const std::vector<std::string> ports = EnumerateSerialPorts();
        if (ports.empty())
        {
            fail("No board found on a serial port. Connect it with a USB data cable and switch it on, then flash "
                 "again.");
            return;
        }
        if (ports.size() == 1)
        {
            chosenPort = ports.front();
        }
    }
    // The port is user input (a text field, the CLI, an MCP call) that lands in
    // a shell line beside idf.py; COM<n> or /dev/<name> only.
    if (!chosenPort.empty())
    {
        std::string reason;
        if (!SafeNames::IsSafeSerialPort(chosenPort, reason))
        {
            fail("Refusing to flash: " + reason + " ('" + chosenPort + "')");
            return;
        }
    }
    const std::string command =
        FlashCommand(chosenPort, m_HasPlatformConfig ? m_PlatformConfig.OptionU32("flashBaud") : 0);
    if (outputCallback)
    {
        outputCallback(chosenPort.empty() ? "Flashing to the first serial port with an ESP32 on it..."
                                          : "Flashing to " + chosenPort + "...",
                       false);
    }

    int exitCode = m_Toolchain.ExecuteIDF(command, buildDir, enginePath, outputCallback, MakeExecContext());

    if (m_CancelRequested)
    {
        SetProgress(BuildState::Idle, "Flash cancelled", 0.0f);
        if (outputCallback)
        {
            outputCallback("Flash cancelled by user.", true);
        }
    }
    else if (exitCode == 0)
    {
        SetProgress(BuildState::Completed, "Flash successful!", 1.0f);
        if (outputCallback)
        {
            outputCallback("Flash completed successfully!", false);
        }
    }
    else
    {
        SetError("Flash failed with exit code " + std::to_string(exitCode));
        if (outputCallback)
        {
            outputCallback("Flash failed!", true);
        }
    }

    if (progressCallback)
    {
        progressCallback(GetProgress());
    }
}

void ESPIDFBuilder::DoClean(const std::string& projectPath, BuildOutputCallback outputCallback,
                            BuildProgressCallback progressCallback)
{
    SetProgress(BuildState::Building, "Cleaning build...", 0.0f);
    if (progressCallback)
    {
        progressCallback(GetProgress());
    }

    if (!IsToolchainInstalled())
    {
        SetError("ESP-IDF is not installed. Please download and install it first.");
        if (progressCallback)
        {
            progressCallback(GetProgress());
        }
        return;
    }

    std::string buildDir = GetBuildDirectory(projectPath);
    std::string enginePath = GetEnginePath(projectPath);
    if (outputCallback)
    {
        outputCallback("Cleaning build directory...", false);
    }

    int exitCode = m_Toolchain.ExecuteIDF("idf.py fullclean", buildDir, enginePath, outputCallback, MakeExecContext());

    if (exitCode == 0)
    {
        SetProgress(BuildState::Completed, "Clean successful!", 1.0f);
        if (outputCallback)
        {
            outputCallback("Clean completed!", false);
        }
    }
    else
    {
        SetError("Clean failed with exit code " + std::to_string(exitCode));
        if (outputCallback)
        {
            outputCallback("Clean failed!", true);
        }
    }

    if (progressCallback)
    {
        progressCallback(GetProgress());
    }
}

std::string ESPIDFBuilder::DirectBuildCommand(const std::string& buildDir, const std::string& idfPath)
{
    std::ifstream in(fs::path(buildDir) / "build" / "CMakeCache.txt");
    if (!in.is_open() || idfPath.empty())
    {
        return "";
    }
    // NAME:TYPE=VALUE lines; comments start with # or //.
    std::map<std::string, std::string> cache;
    std::string line;
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        const size_t colon = line.find(':');
        const size_t equals = line.find('=');
        if (line.empty() || line[0] == '#' || line[0] == '/' || colon == std::string::npos ||
            equals == std::string::npos || colon > equals)
        {
            continue;
        }
        cache[line.substr(0, colon)] = line.substr(equals + 1);
    }

    std::error_code ec;
    auto isFile = [&](const std::string& path) { return !path.empty() && fs::is_regular_file(path, ec); };
    auto same = [&](const fs::path& a, const fs::path& b) { return !a.empty() && fs::equivalent(a, b, ec); };

    // What idf.py checks before it runs ninja: the generator, the project the
    // folder belongs to and the Python it was configured with. The target is
    // checked by Build. A compiler cache turned on or off by hand makes idf.py
    // configure again, so that is left to it.
    const std::string ninja = cache["CMAKE_MAKE_PROGRAM"];
    if (cache["CMAKE_GENERATOR"] != "Ninja" || !isFile(ninja) || ninja.find('"') != std::string::npos ||
        !same(cache["CMAKE_HOME_DIRECTORY"], buildDir) || !isFile(cache["PYTHON"]) ||
        std::getenv("IDF_CCACHE_ENABLE") != nullptr)
    {
        return "";
    }
    // Configured by this ESP-IDF: its toolchain file is <IDF_PATH>/tools/cmake/toolchain-<chip>.cmake.
    const fs::path toolchainFile = cache["CMAKE_TOOLCHAIN_FILE"];
    if (!isFile(toolchainFile.string()) || !same(toolchainFile.parent_path().parent_path().parent_path(), idfPath))
    {
        return "";
    }

    // The job count idf.py gives ninja, from the same variable, which the
    // editor sets for every build (PrepareBuildJobs).
#ifdef _WIN32
    return "\"" + ninja + "\" -C build -j %IDF_PY_BUILD_JOBS% all";
#else
    return "\"" + ninja + "\" -C build ${IDF_PY_BUILD_JOBS:+-j $IDF_PY_BUILD_JOBS} all";
#endif
}

// ============================================================================
// Build file generation
// ============================================================================

// The flash size the generated sdkconfig selects: 16, 8 or 4 MB.
static uint32_t ConfiguredFlashBytes(const PlatformConfig& config)
{
    const uint32_t mb = config.OptionU32("flashSize") / (1024 * 1024);
    return (mb >= 16 ? 16u : mb >= 8 ? 8u : 4u) * 1024u * 1024u;
}

// The default table's data partition (F:/, the game's data) starts after the
// app and runs up to the user data partition.
static constexpr uint32_t kDataPartitionOffset = 0x310000;

// The partitions F:/ is made of, as ESP32FileSystem finds them: the game's
// data, flashed with the firmware and never written, and what the game
// writes, which no flashing touches.
static constexpr const char* kGameDataPartition = "gamedata";
static constexpr const char* kUserDataPartition = "userdata";

// The user data partition: the end of the flash, the same size for every game
// on a flash size, so it stays where it is however the game's data grows.
static uint32_t UserDataBytes(uint32_t flashBytes)
{
    const uint32_t mb = flashBytes / (1024 * 1024);
    return (mb >= 16 ? 1024u : mb >= 8 ? 512u : 128u) * 1024u;
}

// Packs every file under `dir` (the boot payload, and the assets when they
// are kept inside) into a read-only file image, named by their paths under
// it ("boot.scene", "assets/<guid>"). The device maps it and finds a file by
// binary search; a filesystem on flash spent 6 to 13 ms on every open.
static bool MakeGameDataImage(const fs::path& dir, std::vector<uint8_t>& image, std::string& error)
{
    std::vector<Deki::FileImage::File> files;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
    {
        if (!it->is_regular_file(ec))
        {
            continue;
        }
        Deki::FileImage::File file;
        file.name = fs::relative(it->path(), dir, ec).generic_string();
        std::ifstream in(it->path(), std::ios::binary);
        if (ec || !in)
        {
            error = "cannot read " + it->path().string();
            return false;
        }
        file.bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        files.push_back(std::move(file));
    }
    if (ec)
    {
        error = "cannot list " + dir.string() + ": " + ec.message();
        return false;
    }
    return Deki::FileImage::Write(std::move(files), image, error);
}

// Writes `bytes` to `path` unless it already holds them, so an unchanged
// image is not flashed as new.
static bool WriteFileIfChanged(const fs::path& path, const std::vector<uint8_t>& bytes)
{
    {
        std::ifstream in(path, std::ios::binary);
        if (in)
        {
            const std::vector<uint8_t> old((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (old == bytes)
            {
                return true;
            }
        }
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

bool ESPIDFBuilder::GenerateBuildFiles(const std::string& projectPath, const PlatformConfig& config,
                                       const std::vector<std::string>& packageDefines)
{
    fs::path buildersPath = fs::path(GetBuildDirectory(projectPath));
    fs::path mainPath = buildersPath / "main";
    fs::path boardPath = buildersPath / config.id;

    try
    {
        fs::create_directories(mainPath);
        fs::create_directories(boardPath);
    }
    catch (const std::exception&)
    {
        return false;
    }

    // Always overwritten: the editor manages these files.
    if (!GenerateRootCMakeLists(buildersPath.string(), config))
    {
        return false;
    }

    if (!GenerateMainCMakeLists(mainPath.string(), projectPath, config, packageDefines))
    {
        return false;
    }

    // Keep sdkconfig.defaults from before regeneration, to detect changes.
    fs::path sdkDefaultsPath = fs::path(boardPath) / "sdkconfig.defaults";
    std::string oldDefaults;
    if (fs::exists(sdkDefaultsPath))
    {
        std::ifstream f(sdkDefaultsPath, std::ios::binary);
        oldDefaults.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }

    if (!GenerateSdkConfigDefaults(boardPath.string(), config))
    {
        return false;
    }

    // ESP-IDF ignores sdkconfig.defaults once sdkconfig exists, so when the
    // defaults changed, delete the stale sdkconfig to regenerate it.
    {
        std::string newDefaults;
        if (fs::exists(sdkDefaultsPath))
        {
            std::ifstream f(sdkDefaultsPath, std::ios::binary);
            newDefaults.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        }
        if (newDefaults != oldDefaults)
        {
            fs::path sdkconfigPath = buildersPath / "sdkconfig";
            if (fs::exists(sdkconfigPath))
            {
                fs::remove(sdkconfigPath);
            }
        }
    }

    if (!GeneratePartitionsCsv(boardPath.string(), config))
    {
        return false;
    }

    // The game's data: the boot payload, and on internal storage every asset,
    // packed into the image that is flashed into the data partition. It has
    // to fit it. A board with its own partitionTable is checked by the flash
    // tool instead, but must still have the partition.
    const fs::path payloadDir = GetBootPayloadDirectory(projectPath);
    const fs::path imagePath = buildersPath / "gamedata.bin";
    if (fs::is_directory(payloadDir))
    {
        std::vector<uint8_t> image;
        std::string why;
        if (!MakeGameDataImage(payloadDir, image, why))
        {
            DEKI_LOG_ERROR("Cannot pack the game's data for '%s': %s", config.id.c_str(), why.c_str());
            return false;
        }
        const std::string& ownTable = config.Option("partitionTable");
        if (ownTable.empty())
        {
            const uint32_t flashBytes = ConfiguredFlashBytes(config);
            const uint64_t have = flashBytes - UserDataBytes(flashBytes) - kDataPartitionOffset;
            if (image.size() > have)
            {
                DEKI_LOG_ERROR("The game needs %.1f MB of internal storage and '%s' has %.1f MB. "
                               "Keep its assets on external storage, or use a board with more flash.",
                               image.size() / (1024.0 * 1024.0), config.id.c_str(), have / (1024.0 * 1024.0));
                return false;
            }
        }
        else if (ownTable.find(std::string(kGameDataPartition) + ",") == std::string::npos)
        {
            DEKI_LOG_ERROR("The partition table of '%s' has no '%s' data partition for the game's data.",
                           config.id.c_str(), kGameDataPartition);
            return false;
        }
        if (!WriteFileIfChanged(imagePath, image))
        {
            DEKI_LOG_ERROR("Cannot write %s", imagePath.string().c_str());
            return false;
        }
    }

    // Dependency version pins from deki-packages.json
    std::map<std::string, std::string> depOverrides;
    {
        fs::path packagesJson = fs::path(projectPath) / GetPackageManifestFileName();
        if (fs::exists(packagesJson))
        {
            try
            {
                std::ifstream f(packagesJson);
                nlohmann::json jd;
                f >> jd;
                if (jd.contains("dependencies") && jd["dependencies"].is_object())
                {
                    for (auto& [n, v] : jd["dependencies"].items())
                    {
                        depOverrides[n] = v.get<std::string>();
                    }
                }
            }
            catch (const std::exception& e)
            {
                // Lost overrides would build against the wrong package versions.
                DEKI_LOG_WARNING("ESPIDFBuilder: could not parse dependency overrides (%s); "
                                 "building with the manifest versions",
                                 e.what());
            }
        }
    }

    // Always regenerate idf_component.yml so it lists the package dependencies.
    {
        std::ostringstream file;
        file << "# Deki Game - Component Dependencies\n";
        file << "dependencies:\n";
        // What the game writes on F:/, in the user data partition.
        file << "  joltwallet/littlefs:\n";
        file << "    version: \"*\"\n";
        if (m_HostedWifi)
        {
            const auto pinned = depOverrides.find(kEspHosted);
            file << "  " << kEspHosted << ":\n";
            file << "    version: \"" << (pinned != depOverrides.end() ? pinned->second : kEspHostedVersion)
                 << "\"\n";
        }
        if (m_UsbHid)
        {
            for (const auto& [name, version] :
                 { std::pair(kUsbHost, kUsbHostVersion), std::pair(kUsbHidHost, kUsbHidHostVersion) })
            {
                const auto pinned = depOverrides.find(name);
                file << "  " << name << ":\n";
                file << "    version: \"" << (pinned != depOverrides.end() ? pinned->second : version) << "\"\n";
            }
        }
        for (const auto& dep : EditorSettings::GetPlatformDependencies("espidf", depOverrides))
        {
            file << "  " << dep.name << ":\n";
            if (!dep.gitUrl.empty())
            {
                file << "    git: " << dep.gitUrl << "\n";
            }
            if (!dep.version.empty())
            {
                file << "    version: \"" << dep.version << "\"\n";
            }
        }

        const fs::path manifest = mainPath / "idf_component.yml";
        std::string previous;
        {
            std::ifstream in(manifest, std::ios::binary);
            previous.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        if (previous != file.str())
        {
            std::ofstream out(manifest, std::ios::binary | std::ios::trunc);
            if (!out.is_open())
            {
                return false;
            }
            out << file.str();

            // A changed manifest invalidates the component manager's lock,
            // which it does not notice on its own: a git dependency stays at
            // the commit the lock recorded even when the manifest asks for
            // another version. The lock is generated output in this build
            // directory, nothing the user wrote. An unchanged manifest keeps
            // it, so an ordinary rebuild resolves nothing again.
            std::error_code ec;
            fs::remove(buildersPath / "dependencies.lock", ec);
        }
    }

    // Apply version overrides to the existing idf_component.yml through MergeDeps.
    if (!depOverrides.empty())
    {
        ESPIDFInstaller installer;
        std::vector<DependencyInfo> overrideDeps;
        for (const auto& dep : EditorSettings::GetPlatformDependencies("espidf", depOverrides))
        {
            if (depOverrides.count(dep.name))
            {
                DependencyInfo d;
                d.name = dep.name;
                d.version = dep.version;
                d.gitUrl = dep.gitUrl;
                d.source = dep.gitUrl.empty() ? PackageSourceType::FrameworkRegistry : PackageSourceType::Custom;
                overrideDeps.push_back(d);
            }
        }
        if (!overrideDeps.empty())
        {
            installer.MergeDeps(projectPath, overrideDeps);
        }
    }

    return true;
}

bool ESPIDFBuilder::GenerateRootCMakeLists(const std::string& espIdfPath, const PlatformConfig& config)
{
    std::string idfTarget = GetIdfTarget(config);
    std::ostringstream file;

    file << "# Generated by Deki Editor — do not edit\n";
    file << "# Platform: " << config.displayName << "\n";
    file << "cmake_minimum_required(VERSION 3.16)\n";
    file << "\n";
    file << "# Set target and sdkconfig defaults before including ESP-IDF\n";
    file << "set(IDF_TARGET \"" << idfTarget << "\")\n";
    file << "set(SDKCONFIG_DEFAULTS \"${CMAKE_CURRENT_SOURCE_DIR}/" << config.id << "/sdkconfig.defaults\")\n";
    file << "\n";
    file << "# Include ESP-IDF CMake functions\n";
    file << "include($ENV{IDF_PATH}/tools/cmake/project.cmake)\n";
    file << "\n";
    // ESP-IDF names its linker script generator's command inside this function
    // of its own. Defining it again leaves the original under the name with
    // one more underscore, so the helper goes in front of the generator for
    // that command only, and nothing in ESP-IDF changes. An ESP-IDF without
    // the function builds as it always did.
    file << "# The linker script generator runs through a helper that skips work which cannot change its result\n";
    file << "if(COMMAND __ldgen_create_target)\n"
            "    function(__ldgen_create_target exe_target)\n"
            "        idf_build_get_property(_deki_python PYTHON)\n"
            "        idf_build_set_property(PYTHON \"${_deki_python};${CMAKE_SOURCE_DIR}/"
         << kLdgenHelperFile
         << "\")\n"
            "        ___ldgen_create_target(${exe_target})\n"
            "        idf_build_set_property(PYTHON \"${_deki_python}\")\n"
            "    endfunction()\n"
            "endif()\n";
    file << "\n";
    file << "project(" << kFirmwareProjectName << ")\n";
    file << "\n";
    // esp_app_desc.c holds the date and time of the build. Compiled after the
    // game's sources, and again whenever one of them was, it says when this
    // program was built, while a build with nothing new leaves the firmware
    // as it was. Through a stamp on the compiled sources, not on the game's
    // library: ESP-IDF's libraries depend on each other in a ring.
    file << "# The program's build time is taken again whenever something of the game was compiled\n";
    file << "if(TARGET __idf_esp_app_format AND TARGET __idf_main)\n"
            "    set(_deki_compiled \"${CMAKE_BINARY_DIR}/deki_compiled.stamp\")\n"
            "    add_custom_command(OUTPUT \"${_deki_compiled}\"\n"
            "        COMMAND \"${CMAKE_COMMAND}\" -E touch \"${_deki_compiled}\"\n"
            "        DEPENDS \"$<TARGET_OBJECTS:__idf_main>\" VERBATIM)\n"
            "    add_custom_target(deki_compiled DEPENDS \"${_deki_compiled}\")\n"
            "    idf_component_get_property(_deki_app_format_dir esp_app_format COMPONENT_DIR)\n"
            "    set_property(SOURCE \"${_deki_app_format_dir}/esp_app_desc.c\" TARGET_DIRECTORY __idf_esp_app_format\n"
            "        APPEND PROPERTY OBJECT_DEPENDS \"${_deki_compiled}\")\n"
            "endif()\n";

    return CMakeGen::WriteIfChanged(fs::path(espIdfPath) / kLdgenHelperFile, kLdgenHelperScript) &&
           CMakeGen::WriteIfChanged(fs::path(espIdfPath) / "CMakeLists.txt", file.str());
}

// True when any source or header of the game or its packages asks the compiler
// for the date or time. The compiler cache must then not answer for those.
static bool NamesTheBuildTime(const std::string& projectPath)
{
    for (const char* dir : { "src", "packages" })
    {
        std::error_code ec;
        fs::recursive_directory_iterator it(fs::path(projectPath) / dir, fs::directory_options::skip_permission_denied,
                                            ec);
        for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        {
            const std::string name = it->path().filename().string();
            if (it->is_directory(ec))
            {
                // Not part of the firmware.
                if (name == "editor" || name == "tests" || name == ".git")
                {
                    it.disable_recursion_pending();
                }
                continue;
            }
            const std::string ext = it->path().extension().string();
            if (ext != ".cpp" && ext != ".h" && ext != ".hpp" && ext != ".c" && ext != ".inl")
            {
                continue;
            }
            std::ifstream in(it->path(), std::ios::binary);
            const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            for (const char* macro : { "__DATE__", "__TIME__", "__TIMESTAMP__" })
            {
                if (text.find(macro) != std::string::npos)
                {
                    return true;
                }
            }
        }
    }
    return false;
}

// The standard library headers most sources of the engine, the packages and
// the game include, compiled once. Reading them was two thirds of the time of
// an ordinary source. Only the standard library: those headers change with
// ESP-IDF and nothing else, so no edit makes every source compile again.
//
// Made by a target of its own with the game's options, instead of by
// target_precompile_headers() on the game itself. The compiler takes a
// precompiled header only as the first thing included, and CMake puts its own
// after every other -include of the target, which ESP-IDF components add
// (esp_hosted does). A header that does not match a source's options costs
// time, never correctness: the compiler reads the same headers as text instead.
//
// Only with a compiler that can be trusted to load it. On Windows that leaves
// out the one for the ESP32, S2 and S3, whose builds failed at random
// (DekiPrecompiledHeader.cmake in the engine says why). An editor from before
// that file builds without, as it always did.
static void EmitPrecompiledHeader(std::ostringstream& file, const std::string& mainPath, bool namesTheBuildTime)
{
    // A target needs a source; this one has nothing in it.
    CMakeGen::WriteIfChanged(fs::path(mainPath) / "deki_std.cpp", "// Compiled for its precompiled header only.\n");

    file << "\n";
    file << "# =============================================================================\n";
    file << "# The standard library, compiled once for all C++ sources\n";
    file << "# =============================================================================\n";
    file << "include(\"${DEKI_ENGINE_PATH}/cmake/DekiPrecompiledHeader.cmake\" OPTIONAL)\n";
    file << "set(_deki_pch_works FALSE)\n";
    file << "if(COMMAND deki_precompiled_header_works AND CMAKE_CXX_COMPILER_ID STREQUAL \"GNU\")\n";
    file << "    deki_precompiled_header_works(_deki_pch_works)\n";
    file << "endif()\n";
    file << "if(_deki_pch_works)\n";
    file << "add_library(deki_std OBJECT deki_std.cpp)\n";
    file
        << "target_include_directories(deki_std PRIVATE \"$<TARGET_PROPERTY:${COMPONENT_LIB},INCLUDE_DIRECTORIES>\")\n";
    file
        << "target_compile_definitions(deki_std PRIVATE \"$<TARGET_PROPERTY:${COMPONENT_LIB},COMPILE_DEFINITIONS>\")\n";
    file << "target_compile_options(deki_std PRIVATE\n"
            "    \"$<FILTER:$<TARGET_PROPERTY:${COMPONENT_LIB},COMPILE_OPTIONS>,EXCLUDE,-include|[.]h$>\")\n";
    file << "target_precompile_headers(deki_std PRIVATE";
    for (const char* header : { "algorithm",     "array",         "atomic",  "cmath",       "cstddef",     "cstdint",
                                "cstdio",        "cstdlib",       "cstring", "functional",  "limits",      "map",
                                "memory",        "optional",      "string",  "string_view", "type_traits", "typeindex",
                                "unordered_map", "unordered_set", "utility", "vector" })
    {
        file << " <" << header << ">";
    }
    file << ")\n";
    file << "set(DEKI_STD_HEADER \"${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/deki_std.dir/cmake_pch.hxx\")\n";
    file << "target_compile_options(${COMPONENT_LIB} BEFORE PRIVATE\n"
            "    \"$<$<COMPILE_LANGUAGE:CXX>:SHELL:-fpch-preprocess -include \\\"${DEKI_STD_HEADER}\\\">\")\n";
    file << "add_dependencies(${COMPONENT_LIB} deki_std)\n";
    // The compiler does not list the precompiled header among what a source
    // read, so it is named here: a new one compiles the sources again.
    file << "get_target_property(_deki_cxx_sources ${COMPONENT_LIB} SOURCES)\n";
    file << "list(FILTER _deki_cxx_sources INCLUDE REGEX \"[.](cpp|cc|cxx)$\")\n";
    file << "set_property(SOURCE ${_deki_cxx_sources} APPEND PROPERTY OBJECT_DEPENDS \"${DEKI_STD_HEADER}.gch\")\n";

    // The compiler cache leaves a source with a precompiled header alone
    // unless told it may overlook two things: macros defined differently than
    // when the header was made (there are none, the options are the same), and
    // the date and time macros, which a kept file would answer with an old
    // date. So it is told only for a game that does not use those, and only
    // for the game's own library.
    if (!namesTheBuildTime)
    {
        file << "get_property(_deki_launcher GLOBAL PROPERTY RULE_LAUNCH_COMPILE)\n";
        file << "if(_deki_launcher STREQUAL \"ccache\")\n";
        file << "    set_target_properties(${COMPONENT_LIB} deki_std PROPERTIES RULE_LAUNCH_COMPILE\n";
        file << "        \"ccache sloppiness=pch_defines,time_macros\")\n";
        file << "endif()\n";
    }
    file << "endif()\n";
}

bool ESPIDFBuilder::GenerateMainCMakeLists(const std::string& mainPath, const std::string& projectPath,
                                           const PlatformConfig& config, const std::vector<std::string>& packageDefines)
{
    // Scan packages and work out the active set (needed before REQUIRES generation).
    std::string enginePath = GetEnginePath(projectPath);
    auto allPackages = CMakeGen::ScanPackageManifests(projectPath);

    // A firmware needs its hardware abstraction layer whether or not any
    // scene names one of its components. The platform says which package that
    // is, so a board on any framework names its own.
    std::vector<std::string> allDefines = packageDefines;
    for (const auto& id : config.requiresPackages)
    {
        std::string define;
        for (const auto& pkg : allPackages)
        {
            if (pkg.id == id || pkg.dirName == id)
            {
                define = pkg.buildDefine;
            }
        }

        if (define.empty())
        {
            DEKI_LOG_WARNING("Platform '%s' requires package '%s', which is not installed", config.id.c_str(),
                             id.c_str());
            continue;
        }
        if (std::find(allDefines.begin(), allDefines.end(), define) == allDefines.end())
        {
            allDefines.push_back(define);
        }
    }
    auto activeIds = CMakeGen::ResolveActivePackages(allPackages, allDefines, config.Capabilities());

    // A chip without WiFi of its own (the P4) reaches it through the board's
    // WiFi chip, over Espressif's esp_hosted: when the game uses WiFi and the
    // platform names that chip ("wifiCoprocessor"). A game without WiFi
    // carries none of it, and the WiFi chip is left alone.
    m_HostedWifi = !HasOwnWifi(GetIdfTarget(config)) && activeIds.count("deki-wifi") > 0 &&
                   !config.Option("wifiCoprocessor").empty();

    // The transform width: the widest any active package or the project
    // declares (CMakeGenUtils, COMPATIBILITY.md).
    std::string transformWhy;
    const std::vector<std::string> transformDefines = CMakeGen::TransformDefines(
        CMakeGen::ResolveProjectTransformWidth(allPackages, CMakeGen::ReadProjectTags(projectPath), &transformWhy));

    // Content this target needs but cannot have. Packages left out because
    // nothing here uses them are normal and silent; a scene on THIS target
    // naming a component from a package this target cannot build is a
    // mistake, reported now instead of as a compiler or linker error later.
    const auto conflicts = FindTargetContentConflicts(projectPath, config.id);
    if (!conflicts.empty())
    {
        DEKI_LOG_ERROR("Cannot build for '%s':", config.id.c_str());
        for (const auto& c : conflicts)
        {
            DEKI_LOG_ERROR("  %s", c.Describe().c_str());
        }
        DEKI_LOG_ERROR("  Remove it from this target's content, or use a platform that provides "
                       "what it needs (set_platform_provides).");
        return false;
    }

    // What this build leaves out (services/FeatureResolver).
    // A simulated build also counts its own boot scene, which holds the QEMU
    // screen (the editor writes it there; the board's is not changed).
    std::vector<std::string> simulationScenes;
    if (m_BuildOptions.simulate)
    {
        simulationScenes.push_back((fs::path(GetBuildDirectory(projectPath)) / kSimulationSceneDir).string());
    }
    const StripPlan strip = ComputeStripPlan(projectPath, config.id, simulationScenes);
    for (const auto& w : strip.warnings)
    {
        DEKI_LOG_WARNING("%s", w.c_str());
    }

    // USB keyboards and mice: Espressif's USB host library, only for a game
    // with their boot step, and only on the P4. The S2's and S3's USB port is
    // also the one their console is on.
    const FeatureDecision* usbHid = strip.Find("deki-input", "usb_keyboard_mouse");
    m_UsbHid = GetIdfTarget(config) == "esp32p4" && activeIds.count("deki-input") > 0 && usbHid && usbHid->on;

    // The REQUIRES list: platform config plus the active packages' ESP-IDF
    // deps. Not named `requires`: that is a keyword since C++20, and ESP-IDF
    // forces gnu++2b.
    std::string idfRequires = "esp_psram";
    for (const auto& lib : config.OptionList("requiredLibraries"))
    {
        if (idfRequires.find(lib) == std::string::npos)
        {
            idfRequires += " " + lib;
        }
    }
    // ESP-IDF's Ethernet driver, only for a game with an Ethernet step, and
    // only on the P4, the one chip whose driver Deki has.
    const FeatureDecision* ethernet = strip.Find("deki-ethernet", "ethernet");
    if (GetIdfTarget(config) == "esp32p4" && activeIds.count("deki-ethernet") > 0 && ethernet && ethernet->on)
    {
        idfRequires += " esp_eth";
    }
    for (const auto& pkg : allPackages)
    {
        if (activeIds.count(pkg.id) == 0)
        {
            continue;
        }
        const auto mine = pkg.frameworkDeps.find(GetFrameworkId());
        if (mine == pkg.frameworkDeps.end())
        {
            continue;
        }
        for (const auto& dep : mine->second)
        {
            if (idfRequires.find(dep.name) == std::string::npos)
            {
                idfRequires += " " + dep.name;
            }
        }
    }

    std::ostringstream file;

    file << "# Generated by Deki Editor — do not edit\n";
    file << "# Platform: " << config.displayName << "\n";
    file << "idf_component_register(\n";
    file << "    SRCS \"$ENV{DEKI_ENGINE_PATH}/entry/Main.cpp\"\n";
    file << "    INCLUDE_DIRS \".\"\n";
    file << "    REQUIRES " << idfRequires << "\n";
    file << ")\n";
    file << "\n";
    file << "# =============================================================================\n";
    file << "# Deki Engine Integration\n";
    file << "# =============================================================================\n";
    file << "\n";
    file << "# Engine path from environment (set by Deki Editor when building)\n";
    file << "set(DEKI_ENGINE_PATH $ENV{DEKI_ENGINE_PATH})\n";
    file << "if(NOT DEKI_ENGINE_PATH)\n";
    file << "    message(FATAL_ERROR \"DEKI_ENGINE_PATH not set. Build from Deki Editor.\")\n";
    file << "endif()\n";
    file << "\n";
    file << "# Project root: three levels up from generated/build/<platform>\n";
    file << "get_filename_component(DEKI_PROJECT_PATH \"${CMAKE_SOURCE_DIR}/../../..\" ABSOLUTE)\n";
    file << "\n";

    CMakeGen::EmitEngineCoreSourceCollection(file);
    // When something is stripped, the reflection tables the editor left in
    // each package's generated/ (made with every feature present) would refer
    // to components this build does not compile, so this build regenerates
    // its own with the same exclusions. When nothing is stripped, the package
    // copies are compiled as they are.
    file << "message(STATUS \"Deki stripping: " << CMakeGen::EscapeCMakeString(strip.summary) << "\")\n";
    CMakeGen::EmitActivePackageSources(file, allPackages, activeIds, strip.SourceExcludeRegexes(),
                                       strip.AnythingStripped());
    CMakeGen::EmitGeneratedFileSources(file, enginePath, allPackages, activeIds);
    if (strip.AnythingStripped())
    {
        std::string dirs, tags, prefixes, outdirs;
        for (const auto& pkg : allPackages)
        {
            if (activeIds.count(pkg.id) == 0 || pkg.packagePrefix.empty())
            {
                continue;
            }
            dirs += " \"${DEKI_PROJECT_PATH}/packages/" + pkg.dirName + "\"";
            tags += " \"" + pkg.dirName + "\"";
            prefixes += " \"" + pkg.packagePrefix + "\"";
            outdirs += " \"${CMAKE_BINARY_DIR}/refl/" + pkg.dirName + "/generated\"";
        }
        file << "\n# Reflection regenerated for this configuration (stripping is on)\n";
        // Only a non-empty environment value: an empty normal variable would
        // make the find_program below skip its search (CMP0125).
        file << "if(NOT DEKI_GXX16 AND NOT \"$ENV{DEKI_GXX16}\" STREQUAL \"\")\n"
                "    set(DEKI_GXX16 \"$ENV{DEKI_GXX16}\")\nendif()\n";
        file << "if(NOT DEKI_GXX16)\n    find_program(DEKI_GXX16 NAMES g++-16 g++)\nendif()\n";
        file << "if(NOT DEKI_GXX16)\n"
                "    message(FATAL_ERROR \"Stripping regenerates the reflection tables and needs GCC 16.1+: "
                "set DEKI_GXX16 (variable or environment), or turn stripping off in the Build panel.\")\n"
                "endif()\n";
        // The generator's compile through the compiler cache too: most of a
        // first configure's time. ESP-IDF sends the firmware's own sources
        // through ccache already, so only the generator is set up here.
        file << "include(\"${DEKI_ENGINE_PATH}/cmake/DekiCompilerCache.cmake\" OPTIONAL RESULT_VARIABLE "
                "_deki_cache_module)\n";
        file << "if(_deki_cache_module)\n";
        file << "    deki_compiler_cache(\"${DEKI_PROJECT_PATH}\""
             << (NamesTheBuildTime(projectPath) ? " TIME_MACROS_USED" : "") << " CODEGEN_ONLY)\n";
        file << "endif()\n";
        file << "include(\"${DEKI_ENGINE_PATH}/cmake/DekiReflectionCodegen.cmake\")\n";
        file << "deki_reflection_codegen(\n";
        file << "    UNIT_PREFIX \"firmware\"\n";
        file << "    PACKAGE_DIRS" << dirs << "\n";
        file << "    PACKAGE_TAGS" << tags << "\n";
        file << "    PACKAGE_PREFIXES" << prefixes << "\n";
        file << "    PACKAGE_OUTDIRS" << outdirs << "\n";
        file << "    GENERATOR_SRC \"${DEKI_ENGINE_PATH}/tools/reflection_codegen.cpp\" GXX \"${DEKI_GXX16}\"\n";
        file << "    INCLUDE_DIRS ${DEKI_PACKAGE_INCLUDE_DIRS} \"${DEKI_ENGINE_PATH}/include\" "
                "\"${DEKI_ENGINE_PATH}/third_party\" \"${DEKI_PROJECT_PATH}/packages\" \"${DEKI_PROJECT_PATH}/src\"\n";
        {
            const auto codegenExcludes = strip.CodegenExcludeRegexes();
            if (!codegenExcludes.empty())
            {
                file << "    EXCLUDE_REGEX";
                for (const auto& rx : codegenExcludes)
                {
                    file << " \"" << CMakeGen::EscapeCMakeString(rx) << "\"";
                }
                file << "\n";
            }
        }
        // The generator parses the package headers as a host program: the
        // configuration's defines, none of the ESP-IDF ones.
        file << "    DEFINES \"DEKI_FAST_ATTR=\"";
        for (const auto& define : transformDefines)
        {
            file << " " << define;
        }
        for (const auto& define : allDefines)
        {
            file << " " << define;
        }
        file << ")\n";
        file << "set(_DEKI_FW_GEN_SRCS \"\")\n";
        file << "foreach(_OUTDIR" << outdirs << ")\n";
        file << "    file(GLOB _g \"${_OUTDIR}/*.gen.cpp\")\n";
        file << "    list(APPEND _DEKI_FW_GEN_SRCS ${_g})\n";
        file << "endforeach()\n";
        file << "target_sources(${COMPONENT_LIB} PRIVATE ${_DEKI_FW_GEN_SRCS})\n";
        // Generate before compiling what is generated. Without this edge ninja
        // may compile the previous build's .gen.cpp first, and the stale
        // tables fail to compile before a changed generator gets to run. The
        // package DLL build has the same edge (BuildFileGenerator).
        file << "foreach(_TAG" << tags << ")\n";
        file << "    string(MAKE_C_IDENTIFIER \"${_TAG}\" _RC_TAGID)\n";
        file << "    add_dependencies(${COMPONENT_LIB} ${DEKI_RC_TARGETS_${_RC_TAGID}})\n";
        file << "endforeach()\n";
        file << "foreach(_OUTDIR" << outdirs << ")\n";
        file << "    get_filename_component(_REFL_DIR \"${_OUTDIR}\" DIRECTORY)\n";
        file << "    target_include_directories(${COMPONENT_LIB} PRIVATE \"${_REFL_DIR}\")\n";
        file << "endforeach()\n";
    }

    // Generate the package init file, which calls each package's
    // RegisterComponents() and registers the project's game components with
    // ComponentFactory.
    fs::path projectSrcPath = fs::path(GetSourceDirectory(projectPath));
    std::string packageInitPath = CMakeGen::GeneratePackageInitFile(mainPath, allPackages, activeIds, projectSrcPath);
    file << "\n# Package registration (calls each package's RegisterComponents for firmware builds)\n";
    file << "list(APPEND DEKI_ENGINE_SOURCES \"" << std::filesystem::path(packageInitPath).filename().string()
         << "\")\n";

    file << "\n";
    file << "target_sources(${COMPONENT_LIB} PRIVATE ${DEKI_ENGINE_SOURCES})\n";

    CMakeGen::EmitIncludePaths(file, "${COMPONENT_LIB}", "${DEKI_PROJECT_PATH}/src");

    file << "\n";
    file << "# =============================================================================\n";
    file << "# Project Sources\n";
    file << "# =============================================================================\n";
    CMakeGen::EmitProjectSourceCollection(file, "${DEKI_PROJECT_PATH}/src", true);
    file << "\n";
    file << "if(PROJECT_SOURCES)\n";
    file << "    target_sources(${COMPONENT_LIB} PRIVATE ${PROJECT_SOURCES})\n";
    file << "endif()\n";

    // Platform defines (ESP-IDF specific: IRAM_ATTR handling)
    file << "\n";
    file << "# =============================================================================\n";
    file << "# Platform Defines (" << config.displayName << ")\n";
    file << "# =============================================================================\n";
    CMakeGen::EmitPlatformDefines(file, "${COMPONENT_LIB}", config, allDefines);

    // ESP32 define, which the engine's platform guards test
    file << "\ntarget_compile_definitions(${COMPONENT_LIB} PRIVATE ESP32)\n";
    file << "message(STATUS \"Deki transform: " << CMakeGen::EscapeCMakeString(transformWhy) << "\")\n";
    for (const auto& define : transformDefines)
    {
        file << "target_compile_definitions(${COMPONENT_LIB} PRIVATE " << define << ")\n";
    }

    // Logging when the build options ask for it, and the engine's own trace
    // (verbose diagnostics) when that is asked for. Written into the file, not
    // read from the environment: CMake does not look at the environment again,
    // so switching either changed nothing until the next configure.
    if (m_BuildOptions.enableLogging)
    {
        file << "\ntarget_compile_definitions(${COMPONENT_LIB} PRIVATE DEKI_LOG_ENABLED)\n";
    }
    if (m_BuildOptions.enableInternalLogging)
    {
        file << "\ntarget_compile_definitions(${COMPONENT_LIB} PRIVATE DEKI_LOG_INTERNAL_ENABLED)\n";
    }

    // A development build keeps the Frame Debugger, which takes the board's
    // frames over its serial port (ESP32ScreenCapture.h). Written into the
    // file, not read from the environment, so switching it reconfigures.
    if (m_BuildOptions.development)
    {
        file << "\ntarget_compile_definitions(${COMPONENT_LIB} PRIVATE DEKI_DEVELOPMENT)\n";
    }

    // ESP-IDF specific: IRAM_ATTR
    if (config.OptionBool("useIramAttr", true))
    {
        file << "\n";
        file << "target_compile_definitions(${COMPONENT_LIB} PRIVATE \"DEKI_FAST_ATTR=IRAM_ATTR\")\n";
        file << "\n";
        file << "# Inject esp_attr.h to define IRAM_ATTR before engine headers expand DEKI_FAST_ATTR\n";
        file << "target_compile_options(${COMPONENT_LIB} PRIVATE -include esp_attr.h)\n";
    }

    EmitPrecompiledHeader(file, mainPath, NamesTheBuildTime(projectPath));

    // The project's own sources that are to be small rather than fast: folders
    // and files from the project's folder, and with a "!" those of them that
    // stay fast. After ESP-IDF's own -O2, and the last one counts.
    const std::vector<std::string> small = config.OptionList("sizeOptimizedSources");
    if (!small.empty())
    {
        file << "\n# For size (sizeOptimizedSources)\n";
        file << "set(_deki_small \"\")\n";
        for (const bool out : { false, true })
        {
            for (const std::string& entry : small)
            {
                if (entry.starts_with('!') != out)
                {
                    continue;
                }
                const std::string path = "${DEKI_PROJECT_PATH}/" + entry.substr(out ? 1 : 0);
                file << "file(GLOB_RECURSE _deki_found CONFIGURE_DEPENDS \"" << path << "\" \"" << path << "/*.cpp\" \""
                     << path << "/*.c\")\n";
                file << (out ? "list(REMOVE_ITEM _deki_small ${_deki_found})\n"
                             : "list(APPEND _deki_small ${_deki_found})\n");
            }
        }
        file << "set_property(SOURCE ${_deki_small} APPEND PROPERTY COMPILE_OPTIONS -Os)\n";
    }

    // The game's data: the file image GenerateBuildFiles packed, flashed into
    // its partition with the firmware (and in flash_args, so QEMU's flash
    // has it too).
    file << "\n";
    file << "# =============================================================================\n";
    file << "# Game data (boot.scene, project_data.bin, assets/): F:/ on the device\n";
    file << "# =============================================================================\n";
    file << "set(DEKI_GAME_DATA \"${CMAKE_CURRENT_SOURCE_DIR}/../gamedata.bin\")\n";
    file << "if(EXISTS ${DEKI_GAME_DATA})\n";
    file << "    esptool_py_flash_to_partition(flash " << kGameDataPartition << " ${DEKI_GAME_DATA})\n";
    file << "endif()\n";

    return CMakeGen::WriteIfChanged(fs::path(mainPath) / "CMakeLists.txt", file.str());
}

bool ESPIDFBuilder::GenerateSdkConfigDefaults(const std::string& boardPath, const PlatformConfig& config)
{
    fs::path filePath = fs::path(boardPath) / "sdkconfig.defaults";

    std::ostringstream file;

    std::string idfTarget = config.Option("idfTarget");
    if (idfTarget.empty())
    {
        idfTarget = config.Option("mcuChip");
    }

    file << "# Generated by Deki Editor — do not edit\n";
    file << "# Platform: " << config.displayName << "\n";
    file << "\n";
    file << "# Target\n";
    file << "CONFIG_IDF_TARGET=\"" << idfTarget << "\"\n";
    file << "\n";

    // PSRAM configuration. PSRAM is what this target calls the engine's
    // external memory region, so the platform's externalMemorySize is its size.
    if (config.externalMemorySize > 0)
    {
        file << "# PSRAM Configuration\n";
        file << "CONFIG_SPIRAM=y\n";

        if (idfTarget == "esp32p4")
        {
            // The P4's PSRAM is in the chip's package, on 16 lines (its only
            // mode), and runs at 200 MHz, ESP-IDF's default for it; 80 MHz
            // would leave it at less than half its speed. psramMode does not
            // apply.
            file << "CONFIG_SPIRAM_SPEED_200M=y\n";
        }
        else
        {
            // PSRAM SPI mode: "oct" for Octal SPI, otherwise Quad
            if (config.Option("psramMode", "quad") == "oct")
            {
                file << "CONFIG_SPIRAM_MODE_OCT=y\n";
            }
            file << "CONFIG_SPIRAM_SPEED_80M=y\n";
        }
        file << "CONFIG_SPIRAM_BOOT_INIT=y\n";
        // The static data ESP-IDF's libraries allow there (WiFi, lwIP, the
        // network stack's tables: 14.4 KB in a T-Deck build) goes to PSRAM,
        // leaving that much more internal RAM for DMA and drivers. Only WiFi
        // touches it.
        file << "CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y\n";
        file << "\n";
    }

    // CPU frequency
    uint32_t cpuMhz = config.OptionU32("cpuFreqHz") / 1000000;
    if (cpuMhz == 0)
    {
        cpuMhz = 240;  // default
    }

    file << "# CPU Configuration\n";
    if (idfTarget == "esp32p4")
    {
        // A P4 with no speed set runs at ESP-IDF's default for the chip
        // revisions the build is for (400 MHz, 360 before revision 3).
        // ValidatePlatform refuses any other speed.
        const uint32_t p4Mhz = config.OptionU32("cpuFreqHz") / 1000000;
        if (IsP4CpuSpeed(p4Mhz))
        {
            file << "CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_" << p4Mhz << "=y\n";
        }
    }
    else if (cpuMhz >= 240)
    {
        file << "CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y\n";
    }
    else if (cpuMhz >= 160)
    {
        file << "CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_160=y\n";
    }
    else if (cpuMhz >= 80)
    {
        file << "CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_80=y\n";
    }
    file << "\n";

    // FreeRTOS
    file << "# FreeRTOS\n";
    file << "CONFIG_FREERTOS_HZ=1000\n";
    file << "\n";

    // Flash size
    uint32_t flashMB = config.OptionU32("flashSize") / (1024 * 1024);
    if (flashMB == 0)
    {
        flashMB = 4;  // default
    }

    file << "# Flash Configuration\n";
    if (flashMB >= 16)
    {
        file << "CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y\n";
        file << "CONFIG_ESPTOOLPY_FLASHMODE_QIO=y\n";
    }
    else if (flashMB >= 8)
    {
        file << "CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y\n";
    }
    else
    {
        file << "CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y\n";
    }
    file << "\n";

    // Custom partition table
    file << "# Partition Table\n";
    file << "CONFIG_PARTITION_TABLE_CUSTOM=y\n";
    file << "CONFIG_PARTITION_TABLE_CUSTOM_FILENAME=\"" << config.id << "/partitions.csv\"\n";
    file << "CONFIG_PARTITION_TABLE_FILENAME=\"" << config.id << "/partitions.csv\"\n";
    // The P4's bootloader starts at 0x2000, not 0x0, so before a table at
    // ESP-IDF's 0x8000 it has 24 KB, and with QIO flash it is 24.3 KB. The
    // table goes 4 KB later; the default table below starts after it.
    if (idfTarget == "esp32p4")
    {
        file << "CONFIG_PARTITION_TABLE_OFFSET=0x9000\n";
    }
    file << "\n";

    // Stack sizes
    file << "# Stack Sizes\n";
    file << "CONFIG_ESP_MAIN_TASK_STACK_SIZE=16384\n";
    file << "\n";

    // FAT filesystem: SD card assets need long filenames. Asset files have
    // GUID names (36 chars) and asset_table.bin (15 chars), both past the 8.3
    // DOS limit.
    file << "# FAT Filesystem (SD card)\n";
    file << "CONFIG_FATFS_LFN_HEAP=y\n";
    file << "CONFIG_FATFS_MAX_LFN=255\n";
    file << "\n";

    // Optimised for speed (-O2). ESP-IDF's default is for debugging (-Og),
    // which left the engine's per-pixel work several times slower: a menu
    // took 42 ms to draw on an ESP32-S3.
    file << "# Compiler\n";
    file << "CONFIG_COMPILER_OPTIMIZATION_PERF=y\n";

    // The WiFi driver's code in flash, not internal RAM: 18.5 KB more for the
    // game, the display and the radio's buffers, whether WiFi is on or not.
    // On a T-Deck Plus, downloads over a phone hotspot averaged 140 KB/s
    // against 149 KB/s (the ranges overlapped), and frames cost the same
    // while WiFi was busy. A board that wants it back says so in its own
    // "sdkconfig", which comes last.
    // The ESP32-P4 has no radio, so it has none of these options.
    const bool hasRadio = idfTarget != "esp32p4";
    if (hasRadio)
    {
        file << "\n# WiFi\n";
        file << "CONFIG_ESP_WIFI_IRAM_OPT=n\n";
        file << "CONFIG_ESP_WIFI_RX_IRAM_OPT=n\n";
    }

    // The radio's PHY code and libc's locks in flash too: 1 KB more internal
    // RAM, and on a T-Deck Plus frames cost the same (19.7 ms against 19.6
    // with the farm, 32.9 against 32.9 with 16 villagers). The heap's own
    // functions stay in internal RAM: in flash they made every frame about
    // 5.5 ms slower, for 7.4 KB.
    if (hasRadio)
    {
        file << "CONFIG_ESP_PHY_IRAM_OPT=n\n";
    }
    file << "CONFIG_LIBC_LOCKS_PLACE_IN_IRAM=n\n";

    // TLS 1.3 as well as 1.2, which is all ESP-IDF turns on by default: a
    // server that takes only TLS 1.3 (dekiengine.com and the store may) is
    // otherwise out of reach. The client offers both and the server picks.
    // On every chip, the P4 too: its WiFi goes through a coprocessor, but
    // TLS runs on the P4.
    file << "\n# TLS\n";
    file << "CONFIG_MBEDTLS_SSL_PROTO_TLS1_2=y\n";
    file << "CONFIG_MBEDTLS_SSL_PROTO_TLS1_3=y\n";

    // ESP32-S3: 64-byte data cache lines. A game reads and writes external
    // memory (PSRAM) a frame at a time, and ESP-IDF's 32-byte lines leave that
    // slower. The cache stays 32 KB: 64 KB takes another 32 KB of internal
    // RAM, which a scene with many sprites ran out of.
    //
    // The instruction cache is 32 KB, not ESP-IDF's 16: a frame runs more
    // code than 16 KB holds, so it kept missing, and how much depended on
    // where a build happened to place the code (the same scene moved by a
    // millisecond between unrelated builds). The other 16 KB comes out of
    // internal RAM.
    if (idfTarget == "esp32s3")
    {
        file << "\n# Cache (ESP32-S3)\n";
        file << "CONFIG_ESP32S3_DATA_CACHE_LINE_64B=y\n";
        file << "CONFIG_ESP32S3_INSTRUCTION_CACHE_32KB=y\n";
    }

    // WiFi through the board's WiFi chip (esp_hosted, see
    // GenerateMainCMakeLists). None of Espressif's own boards: the pins are
    // the platform's, from its "wifiCoprocessorSdkconfig", written only into
    // builds that have esp_hosted (elsewhere ESP-IDF would not know them).
    if (m_HostedWifi)
    {
        std::string chip = config.Option("wifiCoprocessor");
        std::transform(chip.begin(), chip.end(), chip.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        file << "\n# WiFi through the board's " << config.Option("wifiCoprocessor") << " (esp_hosted)\n";
        file << "CONFIG_SLAVE_IDF_TARGET_" << chip << "=y\n";
        file << "CONFIG_ESP_HOSTED_P4_DEV_BOARD_NONE=y\n";
        for (const auto& line : config.OptionList("wifiCoprocessorSdkconfig"))
        {
            file << line << "\n";
        }
    }

    // USB keyboards and mice (see GenerateMainCMakeLists), hubs included.
    if (m_UsbHid)
    {
        file << "\n# USB host\n";
        file << "CONFIG_USB_HOST_HUBS_SUPPORTED=y\n";
    }

    // The board's own options, last so they override anything chosen above.
    // This file is rewritten on every build, so this is how a board says
    // what the generator does not know; boards differ in ways it should not
    // have to list.
    const std::vector<std::string> extraSdkconfig = config.OptionList("sdkconfig");

    // A display whose interrupt runs while flash is written shares its DMA
    // with the camera, and that then takes nothing from PSRAM. Without its own
    // option ESP-IDF's camera driver puts its data there and does not start.
    // Not on its own: it would ask the same of a display without the option.
    if (std::find(extraSdkconfig.begin(), extraSdkconfig.end(), "CONFIG_LCD_DSI_ISR_CACHE_SAFE=y") !=
        extraSdkconfig.end())
    {
        file << "\n# Camera beside a cache-safe MIPI-DSI display\n";
        file << "CONFIG_CAM_CTLR_MIPI_CSI_ISR_CACHE_SAFE=y\n";
    }

    if (!extraSdkconfig.empty())
    {
        file << "\n# From the platform's \"sdkconfig\"\n";
        for (const auto& line : extraSdkconfig)
        {
            file << line << "\n";
        }
    }

    // A simulated build runs in QEMU, which reads the flash in DIO at 40 MHz:
    // a board's QIO build boots there but cannot read its data partition.
    // Its PSRAM is quad: QEMU (esp_develop_9.2.2) crashes booting an octal
    // PSRAM build with 8 MB. The game sees the same PSRAM size. Its console is
    // UART0, the serial port QEMU has (a board's may be USB).
    // Last, so it wins over the board's own lines. The board's build is not
    // affected; this one has its own directory.
    if (m_BuildOptions.simulate)
    {
        file << "\n# Simulated in QEMU\n";
        file << "CONFIG_ESPTOOLPY_FLASHMODE_DIO=y\n";
        file << "CONFIG_ESPTOOLPY_FLASHFREQ_40M=y\n";
        file << "CONFIG_ESP_CONSOLE_UART_DEFAULT=y\n";
        if (config.externalMemorySize > 0)
        {
            file << "CONFIG_SPIRAM_MODE_QUAD=y\n";
        }
    }

    return CMakeGen::WriteIfChanged(filePath, file.str());
}

bool ESPIDFBuilder::GeneratePartitionsCsv(const std::string& boardPath, const PlatformConfig& config)
{
    fs::path filePath = fs::path(boardPath) / "partitions.csv";

    std::ostringstream file;

    const std::string partitionTable = config.Option("partitionTable");
    if (!partitionTable.empty())
    {
        // The platform config's own partition table
        file << partitionTable;
    }
    else
    {
        // Default partition table. The game's data (F:/: the boot payload,
        // and the assets when they are kept inside) takes the rest of the
        // flash but the user data at its end, so a 16 MB board has about
        // 12 MB for it and 1 MB for what the game writes. The game data's
        // subtype is one of the range ESP-IDF leaves to applications.
        const uint32_t flashBytes = ConfiguredFlashBytes(config);
        const uint32_t userSize = UserDataBytes(flashBytes);
        const uint32_t userOffset = flashBytes - userSize;
        const uint32_t dataSize = userOffset - kDataPartitionOffset;
        file << "# Deki Game Partition Table\n";
        file << "# Name,   Type, SubType, Offset,   Size,     Flags\n";
        // On the P4 the table itself is at 0x9000 (see the sdkconfig), so
        // its NVS starts after it and is 16 KB instead of 20.
        if (GetIdfTarget(config) == "esp32p4")
        {
            file << "nvs,      data, nvs,     0xa000,   0x4000,\n";
        }
        else
        {
            file << "nvs,      data, nvs,     0x9000,   0x5000,\n";
        }
        file << "otadata,  data, ota,     0xe000,   0x2000,\n";
        file << "app0,     app,  ota_0,   0x10000,  0x300000,\n";
        file << std::hex;
        file << kGameDataPartition << ", data, 0x40,    0x" << kDataPartitionOffset << ", 0x" << dataSize << ",\n";
        file << kUserDataPartition << ", data, littlefs, 0x" << userOffset << ", 0x" << userSize << ",\n";
        file << std::dec;
    }

    return CMakeGen::WriteIfChanged(filePath, file.str());
}

// ============================================================================
// ESP-IDF Platform Editor UI
// ============================================================================

class ESPIDFEditorUI : public IPlatformEditorUI
{
public:
    ESPIDFEditorUI(const PlatformConfig& config, const std::vector<std::string>& targets)
        : m_Targets(targets)
    {
        // Chip
        const std::string chip = config.Option("mcuChip");
        strncpy(m_McuChip, chip.c_str(), sizeof(m_McuChip) - 1);
        m_ChipIndex = 0;
        for (int i = 0; i < static_cast<int>(m_Targets.size()); i++)
        {
            if (m_Targets[i] == chip)
            {
                m_ChipIndex = i;
                break;
            }
        }

        // Display
        m_ScreenWidth = config.screenWidth > 0 ? config.screenWidth : 320;
        m_ScreenHeight = config.screenHeight > 0 ? config.screenHeight : 240;

        // Memory
        m_FlashSizeMB = static_cast<int>(config.OptionU32("flashSize") / (1024 * 1024));
        m_PsramSizeMB = static_cast<int>(config.externalMemorySize / (1024 * 1024));
        m_PsramModeIndex = (config.Option("psramMode", "quad") == "oct") ? 1 : 0;
        m_CpuFreqMHz = static_cast<int>(config.OptionU32("cpuFreqHz") / 1000000);

        // Compiler
        m_Defines = config.defines;
        m_RequiredLibraries = config.OptionList("requiredLibraries");
        m_UseIramAttr = config.OptionBool("useIramAttr", true);
    }

    void Draw() override
    {
        auto& ui = DekiEditor::EditorUI::Get();

        // --- Chip ---
        if (!m_Targets.empty() && DekiEditor::SchematicSectionBegin("Chip"))
        {
            DekiEditor::BeginPropertyContext();
            ui.PropertyRow("MCU Chip");
            std::vector<const char*> chips;
            for (const std::string& t : m_Targets)
            {
                chips.push_back(t.c_str());
            }
            int chip = m_ChipIndex;
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (DekiEditor::SchematicCombo("##McuChip", &chip, chips.data(), static_cast<int>(chips.size())) &&
                chip >= 0 && chip < static_cast<int>(m_Targets.size()))
            {
                m_ChipIndex = chip;
                strncpy(m_McuChip, m_Targets[chip].c_str(), sizeof(m_McuChip) - 1);
            }
            DekiEditor::EndPropertyContext();
            DekiEditor::SchematicSectionEnd();
        }

        // --- Display ---
        if (DekiEditor::SchematicSectionBegin("Display"))
        {
            DekiEditor::BeginPropertyContext();
            ui.PropertyRow("Resolution");
            const float gap = ImGui::GetStyle().ItemSpacing.x;
            const float fieldW = (ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize("x").x - gap * 2.0f) * 0.5f;
            ImGui::SetNextItemWidth(fieldW);
            DekiEditor::SchematicDragInt("##ScreenWidth", &m_ScreenWidth, 1.0f, 1, 16384);
            ImGui::SameLine(0.0f, gap);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(DekiEditor::Palette::Dim, "x");
            ImGui::SameLine(0.0f, gap);
            ImGui::SetNextItemWidth(fieldW);
            DekiEditor::SchematicDragInt("##ScreenHeight", &m_ScreenHeight, 1.0f, 1, 16384);
            if (m_ScreenWidth < 1)
            {
                m_ScreenWidth = 1;
            }
            if (m_ScreenHeight < 1)
            {
                m_ScreenHeight = 1;
            }
            DekiEditor::EndPropertyContext();
            DekiEditor::SchematicSectionEnd();
        }

        // --- Memory ---
        if (DekiEditor::SchematicSectionBegin("Memory", 0))
        {
            DekiEditor::BeginPropertyContext();
            // A number field with the common values as presets beside it.
            auto presetRow = [&ui](const char* label, const char* id, int* v, std::initializer_list<int> presets)
            {
                ui.PropertyRow(label);
                ImGui::PushID(id);
                const float gap = ImGui::GetStyle().ItemSpacing.x * 0.5f;
                float presetsW = 0.0f;
                for (int p : presets)
                {
                    presetsW += ImGui::CalcTextSize(std::to_string(p).c_str()).x +
                                ImGui::GetStyle().FramePadding.x * 2.0f + gap;
                }
                ImGui::SetNextItemWidth(
                    std::max(ImGui::GetFrameHeight() * 2.0f, ImGui::GetContentRegionAvail().x - presetsW));
                DekiEditor::SchematicDragInt("##v", v, 0.1f, 0, 4096);
                if (*v < 0)
                {
                    *v = 0;
                }
                for (int p : presets)
                {
                    ImGui::SameLine(0.0f, gap);
                    const std::string text = std::to_string(p);
                    if (ImGui::Button(text.c_str()))
                    {
                        *v = p;
                    }
                }
                ImGui::PopID();
            };
            presetRow(TrMark("Flash (MB)"), "flash", &m_FlashSizeMB, { 4, 8, 16 });
            const bool p4 = std::string(m_McuChip) == "esp32p4";
            presetRow("PSRAM (MB)", "psram", &m_PsramSizeMB, { 0, 2, 8 });
            // The P4's PSRAM has one mode, so there is nothing to pick.
            if (m_PsramSizeMB > 0 && !p4)
            {
                ui.PropertyRow("PSRAM Mode");
                static const char* s_PsramModes[] = { "Quad SPI", "Octal SPI" };
                ImGui::SetNextItemWidth(-FLT_MIN);
                DekiEditor::SchematicCombo("##PsramMode", &m_PsramModeIndex, s_PsramModes, 2);
            }
            if (p4)
            {
                presetRow("CPU (MHz)", "cpu", &m_CpuFreqMHz, { 360, 400 });
            }
            else
            {
                presetRow("CPU (MHz)", "cpu", &m_CpuFreqMHz, { 80, 160, 240 });
            }
            DekiEditor::EndPropertyContext();
            DekiEditor::SchematicSectionEnd();
        }

        // --- Compiler ---
        if (DekiEditor::SchematicSectionBegin("Compiler & Build", 0))
        {
            DekiEditor::SchematicCheckbox(TrLabel("Use IRAM for fast functions (IRAM_ATTR)"), &m_UseIramAttr);
            DrawStringListEditor(TrMark("Preprocessor Defines"), m_Defines, m_NewItemBuf, sizeof(m_NewItemBuf));
            DrawStringListEditor(TrMark("Required Libraries"), m_RequiredLibraries, m_NewItemBuf2,
                                 sizeof(m_NewItemBuf2));
            DekiEditor::SchematicSectionEnd();
        }
    }

    void ApplyToConfig(PlatformConfig& config) const override
    {
        config.SetOption("mcuChip", m_McuChip);
        config.SetOption("idfTarget", m_McuChip);  // the ESP-IDF target is the chip
        config.framework = "espidf";

        config.screenWidth = m_ScreenWidth;
        config.screenHeight = m_ScreenHeight;

        config.SetOptionU32("flashSize", static_cast<uint32_t>(m_FlashSizeMB) * 1024 * 1024);
        config.externalMemorySize = static_cast<uint32_t>(m_PsramSizeMB) * 1024 * 1024;
        if (std::string(m_McuChip) != "esp32p4")
        {
            config.SetOption("psramMode", (m_PsramModeIndex == 1) ? "oct" : "quad");
        }
        config.SetOptionU32("cpuFreqHz", static_cast<uint32_t>(m_CpuFreqMHz) * 1000000);

        config.defines = m_Defines;
        config.SetOptionList("requiredLibraries", m_RequiredLibraries);
        config.SetOptionBool("useIramAttr", m_UseIramAttr);
    }

private:
    std::vector<std::string> m_Targets;
    int m_ChipIndex = 0;
    char m_McuChip[64] = "";

    int m_ScreenWidth = 320;
    int m_ScreenHeight = 240;

    int m_FlashSizeMB = 0;
    int m_PsramSizeMB = 0;
    int m_PsramModeIndex = 0;  // 0=Quad, 1=Octal
    int m_CpuFreqMHz = 0;

    std::vector<std::string> m_Defines;
    std::vector<std::string> m_RequiredLibraries;
    char m_NewItemBuf[256] = "";
    char m_NewItemBuf2[256] = "";
    bool m_UseIramAttr = true;
};

std::unique_ptr<IPlatformEditorUI> ESPIDFBuilder::CreateEditorUI(const PlatformConfig& config) const
{
    return std::make_unique<ESPIDFEditorUI>(config, SupportedIdfTargets());
}

}  // namespace DekiEditor

// ---------------------------------------------------------------------------
// Builder plugin entry points
//
// This backend lives in the package for the target it serves and reaches the
// editor through the same plugin ABI a third-party or NDA'd backend uses, so
// that path is tested on every build.
//
// In editor/ so the editor-side package DLL picks it up and firmware builds,
// which filter editor/ out, do not.
// ---------------------------------------------------------------------------

#include <deki-editor/build/BuilderPlugin.h>

extern "C"
{
    DEKI_BUILDER_API const DekiBuilderAbi* DekiBuilderGetAbi(void)
    {
        static const DekiBuilderAbi kAbi =
            DekiBuilderThisAbi(static_cast<uint32_t>(sizeof(DekiEditor::PlatformConfig)),
                               static_cast<uint32_t>(sizeof(DekiEditor::CMakeGen::PackageEntry)));
        return &kAbi;
    }

    DEKI_BUILDER_API const char* DekiBuilderGetName(void)
    {
        return "ESP-IDF Builder";
    }
    DEKI_BUILDER_API const char* DekiBuilderGetVersion(void)
    {
        return "1.0.0";
    }
    DEKI_BUILDER_API int DekiBuilderGetBuilderCount(void)
    {
        return 1;
    }

    DEKI_BUILDER_API DekiEditor::ITargetBuilder* DekiBuilderCreateBuilder(int index)
    {
        return index == 0 ? new DekiEditor::ESPIDFBuilder() : nullptr;
    }

    DEKI_BUILDER_API void DekiBuilderDestroyBuilder(DekiEditor::ITargetBuilder* builder)
    {
        delete builder;  // in THIS module: its vtable and operator delete live here
    }

}  // extern "C"

// This package calls ImGui directly, which runs on this DLL's own copy of it. The
// editor hands that copy its context here; without these the first call writes
// through a null context.
extern "C"
{
    DEKI_PLUGIN_API void DekiPluginSetImGuiContext(void* context)
    {
        ImGui::SetCurrentContext(static_cast<ImGuiContext*>(context));
        if (context != nullptr)
        {
            ImTextInitClassifiers();
        }
    }

    DEKI_PLUGIN_API unsigned int DekiPluginGetImGuiContextSize(void)
    {
        return sizeof(ImGuiContext);
    }
}
