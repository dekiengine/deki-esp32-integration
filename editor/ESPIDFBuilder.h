#pragma once

#include <deki-editor/IconsTabler.h>
#include <deki-editor/Localization.h>

#include <deki-editor/build/FirmwareBuilderBase.h>
#include "ESPIDFToolchain.h"
#include <thread>

namespace DekiEditor
{

/// Builds firmware with Espressif's ESP-IDF and its idf.py tool, for the
/// ESP32, ESP32-S2, ESP32-S3, ESP32-C3, ESP32-C6 and ESP32-H2.
class ESPIDFBuilder : public FirmwareBuilderBase
{
public:
    ESPIDFBuilder();
    ~ESPIDFBuilder() override;

    // Core operations; they run on RunOnBuildThread().
    void Build(const std::string& projectPath, BuildOutputCallback outputCallback = nullptr,
               BuildProgressCallback progressCallback = nullptr) override;
    void Clean(const std::string& projectPath, BuildOutputCallback outputCallback = nullptr,
               BuildProgressCallback progressCallback = nullptr) override;

    // Deploy writes the image over a serial port. The target id is the port;
    // empty lets idf.py find one. A simulated build runs in QEMU instead.
    bool SupportsDeploy() const override { return true; }
    const char* GetDeployLabel() const override { return m_BuildOptions.simulate ? "Run" : "Flash"; }
    std::vector<DeployTarget> EnumerateDeployTargets() const override;
    void Deploy(const std::string& projectPath, const std::string& port, BuildOutputCallback outputCallback = nullptr,
                BuildProgressCallback progressCallback = nullptr) override;
    std::vector<std::pair<std::string, std::string>> DescribePlatform(const PlatformConfig& config) const override;

    // Simulation: the board's firmware in Espressif's QEMU (ESP32 and
    // ESP32-S3, which QEMU gives a screen). Built into <id>_qemu with the QEMU
    // screen added to the boot scene and an SPI card moved to the SD host,
    // then run in a QEMU window with a card image.
    bool SupportsSimulation() const override;
    const char* GetSimulatorName() const override { return "QEMU"; }
    bool MakeSimulationBootScene(std::string& scene, const PlatformConfig& config, std::vector<std::string>& notes,
                                 std::string& error) const override;

    // Toolchain
    bool IsToolchainInstalled() const override;
    std::string GetToolchainStatus() const override;
    // The command that builds an ESP-IDF project already configured in
    // buildDir/build without idf.py: the ninja it was configured with, run
    // the way idf.py runs it. Empty when idf.py must check the folder first:
    // configured with another generator, for another project or by another
    // ESP-IDF than idfPath, or with a Python or ninja that is gone.
    static std::string DirectBuildCommand(const std::string& buildDir, const std::string& idfPath);

    // The idf.py line that flashes a board: on port (empty lets esptool find
    // one) at baud, the platform's flashBaud (0 keeps ESP-IDF's 460800).
    static std::string FlashCommand(const std::string& port, uint32_t baud);

    // Build file generation
    bool GenerateBuildFiles(const std::string& projectPath, const PlatformConfig& config,
                            const std::vector<std::string>& packageDefines) override;

    // Identity
    const char* GetName() const override { return "ESP-IDF"; }
    // Shown in the platform editor's framework picker. Each backend
    // describes itself, so the editor needs no list of them. The editor shows
    // the description in its own language.
    const char* GetIcon() const override { return ICON_TI_CPU; }
    const char* GetDescription() const override
    {
        return TrMark("Build for ESP32, ESP32-S3 and other Espressif chips");
    }

    // The generated project packs this directory into the data partition.
    std::string GetBootPayloadDirectory(const std::string& projectPath) const override
    {
        return GetBuildDirectory(projectPath) + "/gamedata";
    }
    std::string GetFrameworkId() const override { return "espidf"; }
    // The deepest seen: ESP-IDF's mbedtls, under build/esp-idf/mbedtls/mbedtls/tf-psa-crypto/core/CMakeFiles/...
    size_t LongestBuildPath(const std::string& projectPath) const override { return projectPath.size() + 236; }
    std::vector<std::string> ValidatePlatform(const PlatformConfig& config) const override;
    std::string GetBuildDirectory(const std::string& projectPath) const override;

    // Platform editor UI
    std::unique_ptr<IPlatformEditorUI> CreateEditorUI(const PlatformConfig& config) const override;

    std::string GetIDFPath() const;

private:
    ESPIDFToolchain m_Toolchain;
    // This build's WiFi goes through the board's WiFi chip (esp_hosted), set
    // by GenerateMainCMakeLists for the files generated after it.
    bool m_HostedWifi = false;
    // This build has USB keyboards and mice, set beside it.
    bool m_UsbHid = false;

    ESPIDFExecContext MakeExecContext();

    void DoBuild(const std::string& projectPath, BuildOutputCallback outputCallback,
                 BuildProgressCallback progressCallback);
    void DoRunQemu(const std::string& projectPath, BuildOutputCallback outputCallback,
                   BuildProgressCallback progressCallback);
    void DoFlash(const std::string& projectPath, const std::string& port, BuildOutputCallback outputCallback,
                 BuildProgressCallback progressCallback);
    void DoClean(const std::string& projectPath, BuildOutputCallback outputCallback,
                 BuildProgressCallback progressCallback);

    // Build file generation helpers
    bool GenerateRootCMakeLists(const std::string& espIdfPath, const PlatformConfig& config);
    bool GenerateMainCMakeLists(const std::string& mainPath, const std::string& projectPath,
                                const PlatformConfig& config, const std::vector<std::string>& packageDefines);
    bool GenerateSdkConfigDefaults(const std::string& boardPath, const PlatformConfig& config);
    bool GeneratePartitionsCsv(const std::string& boardPath, const PlatformConfig& config);
};

}  // namespace DekiEditor
