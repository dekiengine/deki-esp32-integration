// What the ESP-IDF builder checks and writes before idf.py runs: the platform
// values that reach a shell line, the sdkconfig defaults each board option
// turns into, and the partition table.
//
// None of it needs ESP-IDF installed. A mistake here shows up on a board as a
// build that ignores a setting, a partition table that does not fit the
// flash, or a stale sdkconfig that silently wins, so it is worth pinning.

#include <gtest/gtest.h>

#include "editor/ESPIDFBuilder.h"

#include <deki/FileImage.h>

#include <deki-editor/build/PlatformConfig.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace DekiEditor;
namespace fs = std::filesystem;

namespace
{

PlatformConfig Board(const std::string& target = "esp32s3")
{
    PlatformConfig config;
    config.id = "test_board";
    config.displayName = "Test Board";
    config.framework = "espidf";
    config.SetOption("idfTarget", target);
    return config;
}

bool HasProblemMentioning(const std::vector<std::string>& problems, const std::string& word)
{
    for (const auto& p : problems)
    {
        if (p.find(word) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

std::string ReadFile(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

bool Contains(const std::string& text, const std::string& line)
{
    return text.find(line) != std::string::npos;
}

}  // namespace

// --- Validation ---

TEST(ESPIDFBuilder, AKnownTargetIsValid)
{
    ESPIDFBuilder builder;
    for (const char* t : { "esp32", "esp32s2", "esp32s3", "esp32c3", "esp32c6", "esp32h2", "esp32p4" })
    {
        EXPECT_TRUE(builder.ValidatePlatform(Board(t)).empty()) << t;
    }
}

// The P4 has two speeds; one it does not have is refused rather than left to
// ESP-IDF, which would drop it with a warning and run at another.
TEST(ESPIDFBuilder, AP4RunsAt360Or400MHz)
{
    ESPIDFBuilder builder;
    for (uint32_t mhz : { 360u, 400u })
    {
        PlatformConfig c = Board("esp32p4");
        c.SetOptionU32("cpuFreqHz", mhz * 1000000);
        EXPECT_TRUE(builder.ValidatePlatform(c).empty()) << mhz;
    }
    PlatformConfig c = Board("esp32p4");
    c.SetOptionU32("cpuFreqHz", 240u * 1000000);
    EXPECT_TRUE(HasProblemMentioning(builder.ValidatePlatform(c), "cpuFreqHz"));
}

TEST(ESPIDFBuilder, AMissingOrUnknownTargetIsRefused)
{
    // idfTarget reaches the line that runs idf.py, and a platform can come in
    // a board pack, so it is checked against the chips ESP-IDF knows.
    ESPIDFBuilder builder;
    PlatformConfig none = Board();
    none.SetOption("idfTarget", "");
    EXPECT_TRUE(HasProblemMentioning(builder.ValidatePlatform(none), "idfTarget"));
    EXPECT_TRUE(HasProblemMentioning(builder.ValidatePlatform(Board("esp32s3; rm -rf ~")), "idfTarget"));
    EXPECT_TRUE(HasProblemMentioning(builder.ValidatePlatform(Board("esp8266")), "idfTarget"));
}

TEST(ESPIDFBuilder, DisplayBusMustBeAnIdentifier)
{
    ESPIDFBuilder builder;
    for (const char* ok : { "SPI", "PARALLEL_8BIT", "SOFTWARE" })
    {
        PlatformConfig c = Board();
        c.SetOption("displayBus", ok);
        EXPECT_TRUE(builder.ValidatePlatform(c).empty()) << ok;
    }
    for (const char* bad : { "spi", "SPI BUS", "SPI;echo", "$(X)", std::string(33, 'A').c_str() })
    {
        PlatformConfig c = Board();
        c.SetOption("displayBus", bad);
        EXPECT_TRUE(HasProblemMentioning(builder.ValidatePlatform(c), "displayBus")) << bad;
    }
}

// --- Generated files ---

namespace
{

class ESPIDFBuildFilesTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Project = fs::temp_directory_path() /
                    ("deki-espidf-" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
        fs::remove_all(m_Project);
        fs::create_directories(m_Project / "assets");
        fs::create_directories(m_Project / "src");
        std::ofstream(m_Project / "deki.json") << R"({"name":"t","engine":"deki"})";
        std::ofstream(m_Project / "deki-packages.json") << R"({"packages":{}})";
    }

    void TearDown() override
    {
        std::error_code ec;
        fs::remove_all(m_Project, ec);
    }

    // Generates and returns the board's directory under the build directory.
    fs::path Generate(const PlatformConfig& config)
    {
        EXPECT_TRUE(builder.GenerateBuildFiles(m_Project.string(), config, {}));
        return fs::path(builder.GetBuildDirectory(m_Project.string())) / config.id;
    }

    std::string Sdkconfig(const PlatformConfig& config) { return ReadFile(Generate(config) / "sdkconfig.defaults"); }

    ESPIDFBuilder builder;
    fs::path m_Project;
};

}  // namespace

TEST_F(ESPIDFBuildFilesTest, SdkconfigNamesTheTargetAndThePartitionTable)
{
    const std::string s = Sdkconfig(Board("esp32c3"));
    EXPECT_TRUE(Contains(s, "CONFIG_IDF_TARGET=\"esp32c3\"\n"));
    EXPECT_TRUE(Contains(s, "CONFIG_PARTITION_TABLE_CUSTOM_FILENAME=\"test_board/partitions.csv\"\n"));
    EXPECT_FALSE(Contains(s, "CONFIG_ESP32S3_DATA_CACHE_LINE_64B"));  // S3 only
    EXPECT_FALSE(Contains(s, "CONFIG_ESP32S3_INSTRUCTION_CACHE_32KB"));
}

// An ESP32-S3 gets the 32 KB instruction cache, and a board's own "sdkconfig"
// lines, written after, can take it back to 16 KB.
TEST_F(ESPIDFBuildFilesTest, AnS3HasTheLargerInstructionCacheUnlessTheBoardSaysOtherwise)
{
    const std::string s = Sdkconfig(Board("esp32s3"));
    EXPECT_TRUE(Contains(s, "CONFIG_ESP32S3_INSTRUCTION_CACHE_32KB=y\n"));

    PlatformConfig c = Board("esp32s3");
    c.SetOptionList("sdkconfig", { "CONFIG_ESP32S3_INSTRUCTION_CACHE_16KB=y" });
    const std::string own = Sdkconfig(c);
    EXPECT_GT(own.find("CONFIG_ESP32S3_INSTRUCTION_CACHE_16KB=y"), own.find("CONFIG_ESP32S3_INSTRUCTION_CACHE_32KB=y"));
}

// The WiFi driver's code stays in flash on every board, and a board's own
// "sdkconfig" lines, written after, can bring it back into internal RAM.
TEST_F(ESPIDFBuildFilesTest, TheWifiDriversCodeStaysInFlashUnlessTheBoardSaysOtherwise)
{
    const std::string s = Sdkconfig(Board("esp32s3"));
    EXPECT_TRUE(Contains(s, "CONFIG_ESP_WIFI_IRAM_OPT=n\n"));
    EXPECT_TRUE(Contains(s, "CONFIG_ESP_WIFI_RX_IRAM_OPT=n\n"));
    EXPECT_TRUE(Contains(s, "CONFIG_ESP_PHY_IRAM_OPT=n\n"));
    EXPECT_TRUE(Contains(s, "CONFIG_LIBC_LOCKS_PLACE_IN_IRAM=n\n"));
    EXPECT_FALSE(Contains(s, "HEAP_PLACE_FUNCTION_INTO_FLASH"));  // slows every frame

    PlatformConfig c = Board("esp32s3");
    c.SetOptionList("sdkconfig", { "CONFIG_ESP_WIFI_IRAM_OPT=y" });
    const std::string own = Sdkconfig(c);
    EXPECT_GT(own.find("CONFIG_ESP_WIFI_IRAM_OPT=y"), own.find("CONFIG_ESP_WIFI_IRAM_OPT=n"));
}

// TLS 1.3 is on beside 1.2 on every chip, the P4 too, so a TLS 1.3-only
// server is reachable; a board's own "sdkconfig" lines can still turn it off.
TEST_F(ESPIDFBuildFilesTest, TLS13IsOnBesideTLS12UnlessTheBoardSaysOtherwise)
{
    for (const char* chip : { "esp32", "esp32s3", "esp32c3", "esp32p4" })
    {
        const std::string s = Sdkconfig(Board(chip));
        EXPECT_TRUE(Contains(s, "CONFIG_MBEDTLS_SSL_PROTO_TLS1_2=y\n")) << chip;
        EXPECT_TRUE(Contains(s, "CONFIG_MBEDTLS_SSL_PROTO_TLS1_3=y\n")) << chip;
    }

    PlatformConfig c = Board("esp32s3");
    c.SetOptionList("sdkconfig", { "CONFIG_MBEDTLS_SSL_PROTO_TLS1_3=n" });
    const std::string own = Sdkconfig(c);
    EXPECT_GT(own.find("CONFIG_MBEDTLS_SSL_PROTO_TLS1_3=n"), own.find("CONFIG_MBEDTLS_SSL_PROTO_TLS1_3=y"));
}

TEST_F(ESPIDFBuildFilesTest, FlashSizeRoundsDownToWhatESPIDFOffers)
{
    PlatformConfig c = Board();
    c.SetOptionU32("flashSize", 16u * 1024 * 1024);
    EXPECT_TRUE(Contains(Sdkconfig(c), "CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y"));
    c.SetOptionU32("flashSize", 12u * 1024 * 1024);
    EXPECT_TRUE(Contains(Sdkconfig(c), "CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y"));
    c.SetOptionU32("flashSize", 0);
    EXPECT_TRUE(Contains(Sdkconfig(c), "CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y"));
}

TEST_F(ESPIDFBuildFilesTest, PsramFollowsExternalMemory)
{
    PlatformConfig c = Board();
    EXPECT_FALSE(Contains(Sdkconfig(c), "CONFIG_SPIRAM=y"));
    EXPECT_FALSE(Contains(Sdkconfig(c), "CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY"));
    c.externalMemorySize = 8u * 1024 * 1024;
    c.SetOption("psramMode", "oct");
    const std::string s = Sdkconfig(c);
    EXPECT_TRUE(Contains(s, "CONFIG_SPIRAM=y"));
    EXPECT_TRUE(Contains(s, "CONFIG_SPIRAM_MODE_OCT=y"));
    // The libraries' static data that may live in PSRAM goes there.
    EXPECT_TRUE(Contains(s, "CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y\n"));
}

// The P4's PSRAM has one mode, at 200 MHz; the S3's octal mode and 80 MHz
// are not written for it, whatever psramMode says.
TEST_F(ESPIDFBuildFilesTest, AP4sPsramRunsAt200MHz)
{
    PlatformConfig c = Board("esp32p4");
    c.externalMemorySize = 32u * 1024 * 1024;
    c.SetOption("psramMode", "oct");
    const std::string s = Sdkconfig(c);
    EXPECT_TRUE(Contains(s, "CONFIG_SPIRAM=y\n"));
    EXPECT_TRUE(Contains(s, "CONFIG_SPIRAM_SPEED_200M=y\n"));
    EXPECT_FALSE(Contains(s, "CONFIG_SPIRAM_MODE_OCT"));
    EXPECT_FALSE(Contains(s, "CONFIG_SPIRAM_SPEED_80M"));
}

// A P4 gets its own speed line, or none (ESP-IDF's default for the chip
// revision), never the other chips' 240 MHz. It has no radio options.
TEST_F(ESPIDFBuildFilesTest, AP4HasItsOwnCpuSpeedAndNoRadioOptions)
{
    PlatformConfig c = Board("esp32p4");
    std::string s = Sdkconfig(c);
    EXPECT_FALSE(Contains(s, "CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_"));
    EXPECT_FALSE(Contains(s, "CONFIG_ESP_WIFI_IRAM_OPT"));
    EXPECT_FALSE(Contains(s, "CONFIG_ESP_PHY_IRAM_OPT"));
    EXPECT_TRUE(Contains(s, "CONFIG_LIBC_LOCKS_PLACE_IN_IRAM=n\n"));
    EXPECT_FALSE(Contains(s, "CONFIG_ESP32S3_"));

    c.SetOptionU32("cpuFreqHz", 360u * 1000000);
    s = Sdkconfig(c);
    EXPECT_TRUE(Contains(s, "CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_360=y\n"));
    EXPECT_FALSE(Contains(s, "CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240"));
}

// A display with a cache-safe interrupt needs the camera's to be so too, or the
// camera does not start. Only then, and the board can still say otherwise.
TEST_F(ESPIDFBuildFilesTest, ACacheSafeDisplayMakesTheCameraCacheSafe)
{
    const std::string kCamera = "CONFIG_CAM_CTLR_MIPI_CSI_ISR_CACHE_SAFE=y\n";
    PlatformConfig c = Board("esp32p4");
    EXPECT_FALSE(Contains(Sdkconfig(c), kCamera));

    c.SetOptionList("sdkconfig", { "CONFIG_LCD_DSI_ISR_CACHE_SAFE=y" });
    EXPECT_TRUE(Contains(Sdkconfig(c), kCamera));

    c.SetOptionList("sdkconfig", { "CONFIG_LCD_DSI_ISR_CACHE_SAFE=y", "CONFIG_CAM_CTLR_MIPI_CSI_ISR_CACHE_SAFE=n" });
    const std::string own = Sdkconfig(c);
    EXPECT_GT(own.find("CONFIG_CAM_CTLR_MIPI_CSI_ISR_CACHE_SAFE=n"), own.find(kCamera));
}

TEST_F(ESPIDFBuildFilesTest, TheBoardsOwnLinesComeLastAndWin)
{
    PlatformConfig c = Board();
    c.SetOptionList("sdkconfig", { "CONFIG_FREERTOS_HZ=100" });
    const std::string s = Sdkconfig(c);
    const size_t generated = s.find("CONFIG_FREERTOS_HZ=1000");
    const size_t boards = s.find("CONFIG_FREERTOS_HZ=100\n");
    ASSERT_NE(generated, std::string::npos);
    ASSERT_NE(boards, std::string::npos);
    EXPECT_GT(boards, generated);
}

TEST_F(ESPIDFBuildFilesTest, TheDefaultPartitionTableFillsTheFlash)
{
    // The data partition starts where the 3 MB app ends and runs to the end
    // of the flash, on every size the sdkconfig can select.
    for (uint32_t mb : { 4u, 8u, 16u })
    {
        PlatformConfig c = Board();
        c.SetOptionU32("flashSize", mb * 1024 * 1024);
        const std::string csv = ReadFile(Generate(c) / "partitions.csv");
        EXPECT_TRUE(Contains(csv, "app0,     app,  ota_0,   0x10000,  0x300000,")) << csv;
        std::ostringstream data;
        data << "gamedata, data, 0x40,    0x310000, 0x" << std::hex
             << (mb * 1024 * 1024 - 0x310000 -
                 (mb >= 16  ? 0x100000
                  : mb >= 8 ? 0x80000
                            : 0x20000))
             << ",";
        EXPECT_TRUE(Contains(csv, data.str())) << mb << " MB:\n" << csv;
    }
}

// The P4's bootloader starts at 0x2000 and does not fit before a table at
// 0x8000, so its table is at 0x9000 and NVS starts after it.
TEST_F(ESPIDFBuildFilesTest, AP4sPartitionTableStartsAfterItsBootloader)
{
    PlatformConfig c = Board("esp32p4");
    c.SetOptionU32("flashSize", 16u * 1024 * 1024);
    EXPECT_TRUE(Contains(Sdkconfig(c), "CONFIG_PARTITION_TABLE_OFFSET=0x9000\n"));
    const std::string csv = ReadFile(Generate(c) / "partitions.csv");
    EXPECT_TRUE(Contains(csv, "nvs,      data, nvs,     0xa000,   0x4000,")) << csv;
    EXPECT_TRUE(Contains(csv, "otadata,  data, ota,     0xe000,   0x2000,")) << csv;

    PlatformConfig s3 = Board("esp32s3");
    EXPECT_FALSE(Contains(Sdkconfig(s3), "CONFIG_PARTITION_TABLE_OFFSET"));
    EXPECT_TRUE(Contains(ReadFile(Generate(s3) / "partitions.csv"), "nvs,      data, nvs,     0x9000,   0x5000,"));
}

TEST_F(ESPIDFBuildFilesTest, ABoardsOwnPartitionTableIsUsedAsIs)
{
    PlatformConfig c = Board();
    c.SetOption("partitionTable", "nvs, data, nvs, 0x9000, 0x6000,\n");
    EXPECT_EQ(ReadFile(Generate(c) / "partitions.csv"), "nvs, data, nvs, 0x9000, 0x6000,\n");
}

// Some of the project's own code for size: the folders named, less what is
// named with a "!". Without the option the build file says nothing of it.
TEST_F(ESPIDFBuildFilesTest, NamedSourcesAreCompiledForSize)
{
    PlatformConfig c = Board();
    const std::string without = ReadFile(Generate(c).parent_path() / "main" / "CMakeLists.txt");
    ASSERT_FALSE(without.empty());
    EXPECT_EQ(without.find("-Os"), std::string::npos);

    c.SetOptionList("sizeOptimizedSources", { "!src/cards/Board.cpp", "src/cards" });
    const std::string text = ReadFile(Generate(c).parent_path() / "main" / "CMakeLists.txt");
    const size_t added = text.find("list(APPEND _deki_small");
    const size_t taken = text.find("list(REMOVE_ITEM _deki_small");
    const size_t set = text.find("set_property(SOURCE ${_deki_small} APPEND PROPERTY COMPILE_OPTIONS -Os)");
    EXPECT_NE(text.find("\"${DEKI_PROJECT_PATH}/src/cards/*.cpp\""), std::string::npos);
    EXPECT_NE(text.find("\"${DEKI_PROJECT_PATH}/src/cards/Board.cpp\""), std::string::npos);
    ASSERT_NE(set, std::string::npos);
    EXPECT_LT(added, taken);
    EXPECT_LT(taken, set);
}

TEST_F(ESPIDFBuildFilesTest, AChangedDefaultRemovesTheStaleSdkconfig)
{
    // ESP-IDF ignores sdkconfig.defaults once an sdkconfig exists, so a
    // changed setting would never reach the build without this.
    PlatformConfig c = Board();
    Generate(c);
    const fs::path sdkconfig = fs::path(builder.GetBuildDirectory(m_Project.string())) / "sdkconfig";
    std::ofstream(sdkconfig) << "CONFIG_FROM_LAST_BUILD=y\n";

    Generate(c);  // nothing changed: the build's sdkconfig stays
    EXPECT_TRUE(fs::exists(sdkconfig));

    c.SetOptionU32("flashSize", 16u * 1024 * 1024);
    Generate(c);
    EXPECT_FALSE(fs::exists(sdkconfig));
}

// The game's data (the exported boot payload and assets) is packed into the
// file image the device maps as F:/, every file under its own path.
TEST_F(ESPIDFBuildFilesTest, TheGamesDataIsPackedIntoTheImage)
{
    const fs::path payload = builder.GetBootPayloadDirectory(m_Project.string());
    fs::create_directories(payload / "assets");
    std::ofstream(payload / "boot.scene", std::ios::binary) << "boot";
    std::ofstream(payload / "assets" / "5a7800eb", std::ios::binary) << "meadow";

    const fs::path board = Generate(Board());
    const std::string image = ReadFile(board.parent_path() / "gamedata.bin");
    Deki::FileImage reader;
    ASSERT_TRUE(reader.Open(reinterpret_cast<const uint8_t*>(image.data()), image.size()));
    EXPECT_EQ(reader.GetFileCount(), 2u);
    const uint8_t* data = nullptr;
    size_t size = 0;
    ASSERT_TRUE(reader.Find("assets/5a7800eb", 15, data, size));
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(data), size), "meadow");
    ASSERT_TRUE(reader.Find("boot.scene", 10, data, size));
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(data), size), "boot");

    // Flashed into its partition with the firmware.
    const std::string cmake = ReadFile(board.parent_path() / "main" / "CMakeLists.txt");
    EXPECT_TRUE(Contains(cmake, "esptool_py_flash_to_partition(flash gamedata ${DEKI_GAME_DATA})")) << cmake;
}

TEST_F(ESPIDFBuildFilesTest, ABoardsOwnPartitionTableNeedsTheGameDataPartition)
{
    fs::create_directories(builder.GetBootPayloadDirectory(m_Project.string()));
    PlatformConfig c = Board();
    c.SetOption("partitionTable", "nvs, data, nvs, 0x9000, 0x6000,\n");
    EXPECT_FALSE(builder.GenerateBuildFiles(m_Project.string(), c, {}));
    c.SetOption("partitionTable", "nvs, data, nvs, 0x9000, 0x6000,\ngamedata, data, 0x40, 0x310000, 0x100000,\n");
    EXPECT_TRUE(builder.GenerateBuildFiles(m_Project.string(), c, {}));
}

// A P4 has no WiFi of its own. When its board names a WiFi chip and the game
// uses deki-wifi, the build gets Espressif's esp_hosted and the board's lines
// for the link; a game without WiFi gets neither, so its WiFi chip is left
// alone and ESP-IDF never sees options it does not know.
TEST_F(ESPIDFBuildFilesTest, AP4ReachesWifiThroughTheBoardsWifiChipOnlyWhenTheGameUsesIt)
{
    fs::create_directories(m_Project / "packages" / "deki-wifi");
    std::ofstream(m_Project / "packages" / "deki-wifi" / "package.json")
        << R"({"id":"deki-wifi","buildDefine":"DEKI_PACKAGE_WIFI","deviceNeeds":["wifi"],"requires":[]})";

    PlatformConfig c = Board("esp32p4");
    c.provides = { "wifi" };
    c.SetOption("wifiCoprocessor", "esp32c6");
    c.SetOptionList("wifiCoprocessorSdkconfig", { "CONFIG_ESP_HOSTED_HOST_RESET_GPIO=32" });
    const fs::path build = builder.GetBuildDirectory(m_Project.string());

    ASSERT_TRUE(builder.GenerateBuildFiles(m_Project.string(), c, { "DEKI_PACKAGE_WIFI" }));
    EXPECT_TRUE(Contains(ReadFile(build / "main" / "idf_component.yml"), "espressif/esp_hosted:"));
    std::string s = ReadFile(build / c.id / "sdkconfig.defaults");
    EXPECT_TRUE(Contains(s, "CONFIG_SLAVE_IDF_TARGET_ESP32C6=y\n"));
    EXPECT_TRUE(Contains(s, "CONFIG_ESP_HOSTED_P4_DEV_BOARD_NONE=y\n"));
    EXPECT_TRUE(Contains(s, "CONFIG_ESP_HOSTED_HOST_RESET_GPIO=32\n"));

    // No WiFi in the game.
    ASSERT_TRUE(builder.GenerateBuildFiles(m_Project.string(), c, {}));
    EXPECT_FALSE(Contains(ReadFile(build / "main" / "idf_component.yml"), "esp_hosted"));
    s = ReadFile(build / c.id / "sdkconfig.defaults");
    EXPECT_FALSE(Contains(s, "ESP_HOSTED"));
    EXPECT_FALSE(Contains(s, "SLAVE_IDF_TARGET"));

    // A chip with WiFi of its own needs none of it.
    PlatformConfig s3 = Board("esp32s3");
    s3.provides = { "wifi" };
    s3.SetOption("wifiCoprocessor", "esp32c6");
    ASSERT_TRUE(builder.GenerateBuildFiles(m_Project.string(), s3, { "DEKI_PACKAGE_WIFI" }));
    EXPECT_FALSE(Contains(ReadFile(build / "main" / "idf_component.yml"), "esp_hosted"));
}

// A P4 game with the USB keyboard and mouse step gets Espressif's USB host
// library; any other game, and any other chip, carries none of it.
TEST_F(ESPIDFBuildFilesTest, TheUsbHostComesInOnlyForAP4GameThatUsesIt)
{
    const fs::path input = m_Project / "packages" / "deki-input";
    fs::create_directories(input);
    std::ofstream(input / "package.json")
        << R"({"id":"deki-input","buildDefine":"DEKI_PACKAGE_INPUT","requires":[],"features":[)"
           R"({"id":"usb_keyboard_mouse","displayName":"USB","buildDefine":"DEKI_FEATURE_INPUT_USB_KEYBOARD_MOUSE",)"
           R"("defaultEnabled":true,"componentTypes":["UsbKeyboardMouseComponent"]}]})";
    const fs::path build = builder.GetBuildDirectory(m_Project.string());
    const PlatformConfig p4 = Board("esp32p4");

    // No scene has the step.
    ASSERT_TRUE(builder.GenerateBuildFiles(m_Project.string(), p4, { "DEKI_PACKAGE_INPUT" }));
    EXPECT_FALSE(Contains(ReadFile(build / "main" / "idf_component.yml"), "espressif/usb"));

    fs::create_directories(m_Project / "assets");
    std::ofstream(m_Project / "assets" / "usb.scene")
        << R"({"formatVersion":1,"objects":[{"id":1,"name":"USB","children":[],"components":[)"
           R"({"type":"DekiInput::UsbKeyboardMouseComponent","properties":{}}]}]})";
    ASSERT_TRUE(builder.GenerateBuildFiles(m_Project.string(), p4, { "DEKI_PACKAGE_INPUT" }));
    const std::string manifest = ReadFile(build / "main" / "idf_component.yml");
    EXPECT_TRUE(Contains(manifest, "espressif/usb:")) << manifest;
    EXPECT_TRUE(Contains(manifest, "espressif/usb_host_hid:")) << manifest;
    EXPECT_TRUE(Contains(ReadFile(build / p4.id / "sdkconfig.defaults"), "CONFIG_USB_HOST_HUBS_SUPPORTED=y\n"));

    // Without deki-input in the game.
    ASSERT_TRUE(builder.GenerateBuildFiles(m_Project.string(), p4, {}));
    EXPECT_FALSE(Contains(ReadFile(build / "main" / "idf_component.yml"), "espressif/usb"));
    EXPECT_FALSE(Contains(ReadFile(build / p4.id / "sdkconfig.defaults"), "USB_HOST"));

    // On a chip whose USB port is its console's.
    ASSERT_TRUE(builder.GenerateBuildFiles(m_Project.string(), Board("esp32s3"), { "DEKI_PACKAGE_INPUT" }));
    EXPECT_FALSE(Contains(ReadFile(build / "main" / "idf_component.yml"), "espressif/usb"));
}

// The same for ESP-IDF's Ethernet driver and the Ethernet step.
TEST_F(ESPIDFBuildFilesTest, TheEthernetDriverComesInOnlyForAP4GameThatUsesIt)
{
    const fs::path ethernet = m_Project / "packages" / "deki-ethernet";
    fs::create_directories(ethernet);
    std::ofstream(ethernet / "package.json")
        << R"({"id":"deki-ethernet","buildDefine":"DEKI_PACKAGE_ETHERNET","requires":[],"features":[)"
           R"({"id":"ethernet","displayName":"Ethernet","buildDefine":"DEKI_FEATURE_ETHERNET",)"
           R"("defaultEnabled":true,"componentTypes":["EthernetComponent"]}]})";
    const fs::path cmake = builder.GetBuildDirectory(m_Project.string()) / fs::path("main") / "CMakeLists.txt";
    const PlatformConfig p4 = Board("esp32p4");

    // No scene has the step.
    ASSERT_TRUE(builder.GenerateBuildFiles(m_Project.string(), p4, { "DEKI_PACKAGE_ETHERNET" }));
    EXPECT_FALSE(Contains(ReadFile(cmake), "esp_eth"));

    fs::create_directories(m_Project / "assets");
    std::ofstream(m_Project / "assets" / "net.scene")
        << R"({"formatVersion":1,"objects":[{"id":1,"name":"Net","children":[],"components":[)"
           R"({"type":"DekiEthernet::EthernetComponent","properties":{}}]}]})";
    ASSERT_TRUE(builder.GenerateBuildFiles(m_Project.string(), p4, { "DEKI_PACKAGE_ETHERNET" }));
    EXPECT_TRUE(Contains(ReadFile(cmake), " esp_eth\n") || Contains(ReadFile(cmake), " esp_eth "));

    // Without deki-ethernet in the game, and on a chip without the driver.
    ASSERT_TRUE(builder.GenerateBuildFiles(m_Project.string(), p4, {}));
    EXPECT_FALSE(Contains(ReadFile(cmake), "esp_eth"));
    ASSERT_TRUE(builder.GenerateBuildFiles(m_Project.string(), Board("esp32s3"), { "DEKI_PACKAGE_ETHERNET" }));
    EXPECT_FALSE(Contains(ReadFile(cmake), "esp_eth"));
}

// --- What triggers a rebuild, and what does not ---

TEST_F(ESPIDFBuildFilesTest, GeneratingAgainWithNothingNewWritesNothing)
{
    // CMake configures again when one of these is newer than the last time.
    const PlatformConfig c = Board();
    const fs::path build = Generate(c).parent_path();
    const std::vector<fs::path> files = { build / "CMakeLists.txt",
                                          build / "deki_ldgen.py",
                                          build / "main" / "CMakeLists.txt",
                                          build / "main" / "idf_component.yml",
                                          build / c.id / "sdkconfig.defaults",
                                          build / c.id / "partitions.csv" };
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(1);
    for (const fs::path& f : files)
    {
        ASSERT_TRUE(fs::exists(f)) << f;
        fs::last_write_time(f, old);
    }
    std::vector<fs::file_time_type> before;
    for (const fs::path& f : files)
    {
        before.push_back(fs::last_write_time(f));
    }
    Generate(c);
    for (size_t i = 0; i < files.size(); ++i)
    {
        EXPECT_EQ(fs::last_write_time(files[i]), before[i]) << files[i];
    }
}

TEST_F(ESPIDFBuildFilesTest, SwitchingLoggingChangesTheBuildFiles)
{
    // Read from the environment, a switched option compiled nothing again:
    // CMake looks at the environment only while it configures.
    const std::string on = "PRIVATE DEKI_LOG_ENABLED)";
    const std::string trace = "PRIVATE DEKI_LOG_INTERNAL_ENABLED)";
    auto generated = [&](bool logging, bool internal)
    {
        BuildOptions options;
        options.enableLogging = logging;
        options.enableInternalLogging = internal;
        builder.SetBuildOptions(options);
        return ReadFile(Generate(Board()).parent_path() / "main" / "CMakeLists.txt");
    };

    std::string s = generated(true, false);
    EXPECT_TRUE(Contains(s, on));
    EXPECT_FALSE(Contains(s, trace));
    s = generated(false, true);
    EXPECT_FALSE(Contains(s, on));
    EXPECT_TRUE(Contains(s, trace));
    EXPECT_FALSE(Contains(s, "ENV{DEKI_LOG"));
}

TEST_F(ESPIDFBuildFilesTest, TheBuildTimeIsTakenAgainOnlyWhenTheGameWasCompiled)
{
    const std::string s = ReadFile(Generate(Board()).parent_path() / "CMakeLists.txt");
    EXPECT_TRUE(Contains(s, "DEPENDS \"$<TARGET_OBJECTS:__idf_main>\"")) << s;
    EXPECT_TRUE(Contains(s, "APPEND PROPERTY OBJECT_DEPENDS \"${_deki_compiled}\""));
}

TEST_F(ESPIDFBuildFilesTest, TheLinkerScriptHelperGoesInBeforeTheProject)
{
    const fs::path build = Generate(Board()).parent_path();
    const std::string s = ReadFile(build / "CMakeLists.txt");
    const size_t include = s.find("/tools/cmake/project.cmake)");
    const size_t helper = s.find("${CMAKE_SOURCE_DIR}/deki_ldgen.py");
    const size_t project = s.find("\nproject(DekiGame)");
    ASSERT_NE(helper, std::string::npos) << s;
    EXPECT_LT(include, helper);
    EXPECT_LT(helper, project);
    EXPECT_TRUE(Contains(ReadFile(build / "deki_ldgen.py"), "runpy.run_path(script"));
}

TEST_F(ESPIDFBuildFilesTest, TheStandardLibraryIsCompiledOnceForTheGame)
{
    const std::string s = ReadFile(Generate(Board()).parent_path() / "main" / "CMakeLists.txt");
    EXPECT_TRUE(Contains(s, "target_precompile_headers(deki_std PRIVATE")) << s;
    // Not with a compiler that may fail to load it, and not with an editor
    // that cannot tell.
    const size_t asked = s.find("if(COMMAND deki_precompiled_header_works");
    ASSERT_NE(asked, std::string::npos);
    EXPECT_LT(asked, s.find("if(_deki_pch_works)"));
    EXPECT_LT(s.find("if(_deki_pch_works)"), s.find("add_library(deki_std"));
    // The compiler uses a precompiled header only when nothing comes before it.
    EXPECT_TRUE(Contains(s, "target_compile_options(${COMPONENT_LIB} BEFORE PRIVATE"));
    // Nor does it say which sources read one, so a new header must be named as
    // a reason to compile them again, after the last source was added.
    const size_t depends = s.find("OBJECT_DEPENDS \"${DEKI_STD_HEADER}.gch\"");
    ASSERT_NE(depends, std::string::npos);
    EXPECT_EQ(s.find("target_sources(", depends), std::string::npos);
}

TEST_F(ESPIDFBuildFilesTest, AGameThatShowsItsBuildTimeIsNotAnsweredFromTheCompilerCache)
{
    const std::string overlook = "time_macros";
    auto generated = [&] { return ReadFile(Generate(Board()).parent_path() / "main" / "CMakeLists.txt"); };
    EXPECT_TRUE(Contains(generated(), overlook));

    fs::create_directories(m_Project / "src" / "ui");
    std::ofstream(m_Project / "src" / "ui" / "About.h") << "inline const char* kBuilt = __DATE__;\n";
    EXPECT_FALSE(Contains(generated(), overlook));

    // Editor code is not part of the firmware.
    fs::remove(m_Project / "src" / "ui" / "About.h");
    fs::create_directories(m_Project / "packages" / "some" / "editor");
    std::ofstream(m_Project / "packages" / "some" / "editor" / "About.cpp") << "__TIME__";
    EXPECT_TRUE(Contains(generated(), overlook));
}

// --- Building without idf.py ---

namespace
{

// A build folder as ESP-IDF configures one, with stand-ins for ninja, Python
// and ESP-IDF's toolchain file.
struct ConfiguredBuild
{
    fs::path root = fs::temp_directory_path() / "deki direct build";
    fs::path project = root / "project";
    fs::path idf = root / "esp-idf";
    fs::path ninja = root / "tools" / "ninja.exe";
    fs::path python = root / "python" / "python.exe";

    ConfiguredBuild()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(project / "build");
        fs::create_directories(idf / "tools" / "cmake");
        fs::create_directories(ninja.parent_path());
        fs::create_directories(python.parent_path());
        std::ofstream(ninja) << "MZ";
        std::ofstream(python) << "MZ";
        std::ofstream(idf / "tools" / "cmake" / "toolchain-esp32p4.cmake") << "# toolchain";
        WriteCache("Ninja", project);
    }
    ~ConfiguredBuild()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void WriteCache(const std::string& generator, const fs::path& home)
    {
        std::ofstream(project / "build" / "CMakeCache.txt")
            << "# This is the CMakeCache file.\n"
            << "CMAKE_MAKE_PROGRAM:FILEPATH=" << ninja.generic_string() << "\n"
            << "CMAKE_TOOLCHAIN_FILE:FILEPATH=" << (idf / "tools/cmake/toolchain-esp32p4.cmake").generic_string()
            << "\n"
            << "PYTHON:UNINITIALIZED=" << python.string() << "\n"
            << "CMAKE_GENERATOR:INTERNAL=" << generator << "\n"
            << "CMAKE_HOME_DIRECTORY:INTERNAL=" << home.generic_string() << "\n";
    }

    std::string Command() const { return ESPIDFBuilder::DirectBuildCommand(project.string(), idf.string()); }
};

}  // namespace

TEST(ESPIDFDirectBuild, AFolderAsIdfPyLeavesItIsBuiltByItsOwnNinja)
{
    ConfiguredBuild b;
    const std::string command = b.Command();
    EXPECT_TRUE(Contains(command, "\"" + b.ninja.generic_string() + "\" -C build ")) << command;
    EXPECT_TRUE(Contains(command, "IDF_PY_BUILD_JOBS")) << command;
    EXPECT_TRUE(command.ends_with(" all")) << command;
}

TEST(ESPIDFDirectBuild, AnUnconfiguredFolderGoesThroughIdfPy)
{
    ConfiguredBuild b;
    fs::remove(b.project / "build" / "CMakeCache.txt");
    EXPECT_EQ(b.Command(), "");
}

TEST(ESPIDFDirectBuild, AnotherGeneratorOrProjectGoesThroughIdfPy)
{
    ConfiguredBuild b;
    b.WriteCache("Unix Makefiles", b.project);
    EXPECT_EQ(b.Command(), "");
    b.WriteCache("Ninja", b.root / "elsewhere");
    EXPECT_EQ(b.Command(), "");
}

TEST(ESPIDFDirectBuild, AnotherEspIdfGoesThroughIdfPy)
{
    ConfiguredBuild b;
    fs::create_directories(b.root / "other-idf");
    EXPECT_EQ(ESPIDFBuilder::DirectBuildCommand(b.project.string(), (b.root / "other-idf").string()), "");
}

TEST(ESPIDFDirectBuild, AMissingPythonOrNinjaGoesThroughIdfPy)
{
    {
        ConfiguredBuild b;
        fs::remove(b.python);
        EXPECT_EQ(b.Command(), "");
    }
    {
        ConfiguredBuild b;
        fs::remove(b.ninja);
        EXPECT_EQ(b.Command(), "");
    }
}

// --- Flashing ---

TEST(ESPIDFFlash, ABoardsFlashSpeedReachesIdfPy)
{
    EXPECT_EQ(ESPIDFBuilder::FlashCommand("COM7", 921600), "idf.py -p COM7 -b 921600 flash");
    EXPECT_EQ(ESPIDFBuilder::FlashCommand("", 921600), "idf.py -b 921600 flash");
}

TEST(ESPIDFFlash, NoFlashSpeedKeepsEspIdfsOwn)
{
    EXPECT_EQ(ESPIDFBuilder::FlashCommand("COM7", 0), "idf.py -p COM7 flash");
    EXPECT_EQ(ESPIDFBuilder::FlashCommand("", 0), "idf.py flash");
}

TEST(ESPIDFFlash, AFlashSpeedNoBoardTakesIsAProblem)
{
    ESPIDFBuilder builder;
    PlatformConfig config = Board("esp32p4");
    config.SetOptionU32("flashBaud", 921600);
    EXPECT_FALSE(HasProblemMentioning(builder.ValidatePlatform(config), "flashBaud"));
    config.SetOptionU32("flashBaud", 50);
    EXPECT_TRUE(HasProblemMentioning(builder.ValidatePlatform(config), "flashBaud"));
}
