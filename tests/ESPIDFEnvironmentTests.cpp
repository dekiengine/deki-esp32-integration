// What the builder keeps of ESP-IDF's environment between builds, and when it
// has to ask export.bat again. Keeping it too long is the dangerous side: a
// build would then run with tools that are gone or belong to another ESP-IDF.

#include <gtest/gtest.h>

#include "editor/ESPIDFEnvironment.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

using namespace DekiEditor;
namespace fs = std::filesystem;

namespace
{

class ESPIDFEnvironmentTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Dir = fs::temp_directory_path() /
                ("deki-idfenv-" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
        fs::remove_all(m_Dir);
        Write("idf/export.bat", "rem");
        Write("idf/tools/activate.py", "pass");
        Write("idf/tools/tools.json", "{}");
        Write("tools/idf-env.json", "{}");
        Write("tools/python_env/idf6/pyvenv.cfg", "home = x");
        fs::create_directories(m_Dir / "tools" / "ninja");

        m_Before = { { "Path", "C:\\Windows" }, { "USERNAME", "someone" }, { "IDF_PY_BUILD_JOBS", "7" } };
        m_After = m_Before;
        m_After[0].second = Str(m_Dir / "tools" / "ninja") + ";C:\\Windows";
        m_After.emplace_back("IDF_PATH", Str(m_Dir / "idf"));
        m_After.emplace_back("IDF_PYTHON_ENV_PATH", Str(m_Dir / "tools" / "python_env" / "idf6"));
        m_After.emplace_back("IDF_DEACTIVATE_FILE_PATH", "C:\\Temp\\idf_1234");
        m_After.emplace_back("SCRIPT_EXIT_CODE", "0");
    }

    void TearDown() override
    {
        std::error_code ec;
        fs::remove_all(m_Dir, ec);
    }

    static std::string Str(const fs::path& p)
    {
        const std::u8string u = p.u8string();
        return std::string(u.begin(), u.end());
    }

    void Write(const std::string& name, const std::string& text)
    {
        fs::create_directories((m_Dir / name).parent_path());
        std::ofstream(m_Dir / name, std::ios::binary) << text;
    }

    bool Save() { return IdfEnvironment::Save(Kept(), Str(m_Dir / "idf"), m_Before, m_After); }
    bool Load(const IdfVariables& before) { return IdfEnvironment::Load(Kept(), Str(m_Dir / "idf"), before, m_Got); }
    fs::path Kept() const { return m_Dir / "kept.json"; }

    std::string Got(const std::string& name) const
    {
        for (const auto& [n, value] : m_Got)
        {
            if (n == name)
            {
                return value;
            }
        }
        return "(none)";
    }

    fs::path m_Dir;
    IdfVariables m_Before;
    IdfVariables m_After;
    IdfVariables m_Got;
};

}  // namespace

TEST_F(ESPIDFEnvironmentTest, WhatExportSetIsGivenBack)
{
    EXPECT_FALSE(Load(m_Before));
    ASSERT_TRUE(Save());
    ASSERT_TRUE(Load(m_Before));
    EXPECT_EQ(Got("Path"), m_After[0].second);
    EXPECT_EQ(Got("IDF_PATH"), Str(m_Dir / "idf"));
    // Not changed by export.bat, so not its answer.
    EXPECT_EQ(Got("USERNAME"), "(none)");
    // Only of use while export.bat runs.
    EXPECT_EQ(Got("IDF_DEACTIVATE_FILE_PATH"), "(none)");
    EXPECT_EQ(Got("SCRIPT_EXIT_CODE"), "(none)");
}

TEST_F(ESPIDFEnvironmentTest, AnotherStartingEnvironmentAsksAgain)
{
    ASSERT_TRUE(Save());

    IdfVariables path = m_Before;
    path[0].second = "C:\\Windows;C:\\Python313";
    EXPECT_FALSE(Load(path));

    IdfVariables tools = m_Before;
    tools.emplace_back("IDF_TOOLS_PATH", "D:\\tools");
    EXPECT_FALSE(Load(tools));

    // The number of compilers to run follows the free memory and says nothing
    // about the tools; nor does a variable ESP-IDF never reads.
    IdfVariables jobs = m_Before;
    jobs[1].second = "someone else";
    jobs[2].second = "5";
    EXPECT_TRUE(Load(jobs));
}

TEST_F(ESPIDFEnvironmentTest, AnotherESPIDFOrChangedToolsAskAgain)
{
    ASSERT_TRUE(Save());
    IdfVariables got;
    EXPECT_FALSE(IdfEnvironment::Load(Kept(), Str(m_Dir / "other-idf"), m_Before, got));

    ASSERT_TRUE(Load(m_Before));
    Write("idf/tools/tools.json", "{\"tools\":[]}");
    EXPECT_FALSE(Load(m_Before));

    // The record of what is installed.
    ASSERT_TRUE(Save());
    ASSERT_TRUE(Load(m_Before));
    Write("tools/idf-env.json", "{\"idfInstalled\":1}");
    EXPECT_FALSE(Load(m_Before));

    // A file that was not there when the answer was kept.
    ASSERT_TRUE(Save());
    ASSERT_TRUE(Load(m_Before));
    Write("idf/tools/idf_tools.py", "pass");
    EXPECT_FALSE(Load(m_Before));
}

TEST_F(ESPIDFEnvironmentTest, ARemovedToolAsksAgain)
{
    ASSERT_TRUE(Save());
    fs::remove_all(m_Dir / "tools" / "ninja");
    EXPECT_FALSE(Load(m_Before));
}

TEST_F(ESPIDFEnvironmentTest, AFailedExportOrADamagedFileIsNotKept)
{
    // export.bat stopped half way: no Python environment was set.
    m_After = m_Before;
    EXPECT_FALSE(Save());
    EXPECT_FALSE(fs::exists(Kept()));

    Write("kept.json", "{\"format\":1,\"idf\":");
    EXPECT_FALSE(Load(m_Before));
    EXPECT_TRUE(m_Got.empty());
}

TEST_F(ESPIDFEnvironmentTest, ForgettingAsksAgain)
{
    ASSERT_TRUE(Save());
    IdfEnvironment::Forget(Kept());
    EXPECT_FALSE(Load(m_Before));
}

TEST_F(ESPIDFEnvironmentTest, SetOutputIsReadWithEveryCharacter)
{
    const std::u16string text = u"=C:=C:\\idf\r\nNAME=a=b\r\nHOME=C:\\Users\\Jos\u00e9\\\u6f22\U0001F600\r\nEMPTY=\r\n";
    std::string bytes;
    for (const char16_t c : text)
    {
        bytes += static_cast<char>(c & 0xFF);
        bytes += static_cast<char>(c >> 8);
    }
    Write("set.txt", bytes);

    const IdfVariables v = IdfEnvironment::ReadSetOutput(m_Dir / "set.txt");
    ASSERT_EQ(v.size(), 3u);
    EXPECT_EQ(v[0], (std::pair<std::string, std::string>("NAME", "a=b")));
    EXPECT_EQ(v[1].second, "C:\\Users\\Jos\xC3\xA9\\\xE6\xBC\xA2\xF0\x9F\x98\x80");
    EXPECT_EQ(v[2].second, "");
    EXPECT_TRUE(IdfEnvironment::ReadSetOutput(m_Dir / "missing.txt").empty());
}

TEST_F(ESPIDFEnvironmentTest, NoValueOfTheStartingEnvironmentIsWrittenDown)
{
    // pip's index may be named with a password in it.
    m_Before.emplace_back("PIP_INDEX_URL", "https://me:hunter2@example.com/simple");
    m_After.emplace_back("PIP_INDEX_URL", "https://me:hunter2@example.com/simple");
    ASSERT_TRUE(Save());
    std::ifstream in(Kept(), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_EQ(text.find("hunter2"), std::string::npos);

    // It still counts as a change.
    IdfVariables other = m_Before;
    other.back().second = "https://example.com/other";
    EXPECT_TRUE(Load(m_Before));
    EXPECT_FALSE(Load(other));
}
