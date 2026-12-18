#include "ESPIDFEnvironment.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;

namespace DekiEditor
{

namespace
{

// Windows names ignore case.
std::string Upper(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

fs::path FromUtf8(const std::string& s)
{
    return fs::path(std::u8string(s.begin(), s.end()));
}

const std::string* Find(const IdfVariables& variables, const std::string& name)
{
    for (const auto& [n, value] : variables)
    {
        if (Upper(n) == name)
        {
            return &value;
        }
    }
    return nullptr;
}

// The variables that can change what export.bat answers.
bool ExportReads(const std::string& upperName)
{
    // How many compilers may run at once; it follows the free memory.
    if (upperName == "IDF_PY_BUILD_JOBS")
    {
        return false;
    }
    for (const char* prefix : { "IDF_", "ESP_", "PYTHON", "VIRTUAL_ENV", "OPENOCD_", "PIP_" })
    {
        if (upperName.rfind(prefix, 0) == 0)
        {
            return true;
        }
    }
    return upperName == "PATH" || upperName == "USERPROFILE" || upperName == "HOME";
}

// A hash of those variables, not their values: some hold what does not belong
// in a file (PIP_INDEX_URL may have a password in it).
std::string Inputs(const IdfVariables& before)
{
    nlohmann::json inputs = nlohmann::json::object();
    for (const auto& [name, value] : before)
    {
        const std::string upper = Upper(name);
        if (ExportReads(upper))
        {
            inputs[upper] = value;
        }
    }
    // FNV-1a, 64 bits.
    std::uint64_t hash = 14695981039346656037ull;
    for (const unsigned char c : inputs.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace))
    {
        hash = (hash ^ c) * 1099511628211ull;
    }
    return std::to_string(hash);
}

// The files export.bat's answer comes from. A missing one is recorded as
// missing, so it appearing counts as a change too.
std::vector<std::string> Sources(const std::string& idfPath, const IdfVariables& before, const IdfVariables& after)
{
    std::vector<std::string> files;
    for (const char* f :
         { "/export.bat", "/tools/activate.py", "/tools/export_utils/activate_venv.py", "/tools/idf_tools.py",
           "/tools/tools.json", "/tools/cmake/version.cmake", "/tools/requirements/requirements.core.txt" })
    {
        files.push_back(idfPath + f);
    }
    // The tools directory: IDF_TOOLS_PATH, else two levels above the Python
    // environment, which lives in <tools>/python_env/<name>.
    const std::string* python = Find(after, "IDF_PYTHON_ENV_PATH");
    std::string toolsDir;
    if (const std::string* dir = Find(before, "IDF_TOOLS_PATH"))
    {
        toolsDir = *dir;
    }
    if (python && !python->empty())
    {
        files.push_back(*python + "/pyvenv.cfg");
        files.push_back(*python + "/Scripts/python.exe");
        files.push_back(*python + "/Lib/site-packages");
        if (toolsDir.empty())
        {
            const std::u8string up = FromUtf8(*python).parent_path().parent_path().u8string();
            toolsDir.assign(up.begin(), up.end());
        }
    }
    if (!toolsDir.empty())
    {
        files.push_back(toolsDir + "/idf-env.json");
        if (const std::string* version = Find(after, "ESP_IDF_VERSION"))
        {
            files.push_back(toolsDir + "/espidf.constraints.v" + *version + ".txt");
        }
    }
    return files;
}

nlohmann::json Stamp(const std::string& file)
{
    std::error_code ec;
    const fs::path path = FromUtf8(file);
    const auto status = fs::status(path, ec);
    if (ec || !fs::exists(status))
    {
        return nullptr;
    }
    const auto when = fs::last_write_time(path, ec).time_since_epoch().count();
    const std::uintmax_t size = fs::is_regular_file(status) ? fs::file_size(path, ec) : 0;
    return nlohmann::json::array({ size, static_cast<std::int64_t>(when) });
}

// The directories of `path` that `before` does not have.
std::vector<std::string> AddedDirectories(const std::string& path, const std::string& before)
{
    std::vector<std::string> added;
    size_t start = 0;
    while (start < path.size())
    {
        size_t end = path.find(';', start);
        if (end == std::string::npos)
        {
            end = path.size();
        }
        const std::string entry = path.substr(start, end - start);
        if (!entry.empty() && (";" + before + ";").find(";" + entry + ";") == std::string::npos)
        {
            added.push_back(entry);
        }
        start = end + 1;
    }
    return added;
}

// Changed on every run and read by nothing here: a temporary file for undoing
// the export, and export.bat's own exit code.
bool OnlyForExport(const std::string& upperName)
{
    return upperName == "IDF_DEACTIVATE_FILE_PATH" || upperName == "SCRIPT_EXIT_CODE";
}

constexpr int kFormat = 1;

}  // namespace

bool IdfEnvironment::Load(const fs::path& file, const std::string& idfPath, const IdfVariables& before,
                          IdfVariables& changed)
{
    changed.clear();
    try
    {
        std::ifstream in(file, std::ios::binary);
        if (!in)
        {
            return false;
        }
        const nlohmann::json saved = nlohmann::json::parse(in);
        if (saved.at("format") != kFormat || saved.at("idf") != idfPath || saved.at("inputs") != Inputs(before))
        {
            return false;
        }
        for (const auto& [name, stamp] : saved.at("files").items())
        {
            if (Stamp(name) != stamp)
            {
                return false;
            }
        }
        for (const auto& dir : saved.at("directories"))
        {
            std::error_code ec;
            if (!fs::is_directory(FromUtf8(dir.get<std::string>()), ec))
            {
                return false;
            }
        }
        for (const auto& [name, value] : saved.at("variables").items())
        {
            changed.emplace_back(name, value.get<std::string>());
        }
        return !changed.empty();
    }
    catch (const std::exception&)
    {
        changed.clear();
        return false;
    }
}

bool IdfEnvironment::Save(const fs::path& file, const std::string& idfPath, const IdfVariables& before,
                          const IdfVariables& after)
{
    try
    {
        const std::string* path = Find(after, "PATH");
        const std::string* python = Find(after, "IDF_PYTHON_ENV_PATH");
        if (!path || !python || python->empty() || !Find(after, "IDF_PATH"))
        {
            return false;
        }

        nlohmann::json variables = nlohmann::json::object();
        for (const auto& [name, value] : after)
        {
            const std::string upper = Upper(name);
            const std::string* old = Find(before, upper);
            if (!OnlyForExport(upper) && (!old || *old != value))
            {
                variables[name] = value;
            }
        }

        nlohmann::json files = nlohmann::json::object();
        for (const std::string& source : Sources(idfPath, before, after))
        {
            files[source] = Stamp(source);
        }

        const std::string* oldPath = Find(before, "PATH");
        nlohmann::json saved;
        saved["format"] = kFormat;
        saved["idf"] = idfPath;
        saved["inputs"] = Inputs(before);
        saved["files"] = std::move(files);
        saved["directories"] = AddedDirectories(*path, oldPath ? *oldPath : std::string());
        saved["variables"] = std::move(variables);
        const std::string text = saved.dump(1);

        // Whole or not at all: another editor may be reading it.
        const fs::path unfinished = fs::path(file).concat(".new");
        {
            std::ofstream out(unfinished, std::ios::binary | std::ios::trunc);
            out << text;
            if (!out)
            {
                return false;
            }
        }
        std::error_code ec;
        fs::rename(unfinished, file, ec);
        return !ec;
    }
    catch (const std::exception&)
    {
        return false;
    }
}

void IdfEnvironment::Forget(const fs::path& file)
{
    std::error_code ec;
    fs::remove(file, ec);
}

IdfVariables IdfEnvironment::ReadSetOutput(const fs::path& file)
{
    IdfVariables variables;
    std::ifstream in(file, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    std::string line;
    auto finishLine = [&]
    {
        // Past a leading '=': cmd keeps each drive's directory in "=C:".
        const size_t eq = line.find('=', 1);
        if (!line.empty() && line[0] != '=' && eq != std::string::npos)
        {
            variables.emplace_back(line.substr(0, eq), line.substr(eq + 1));
        }
        line.clear();
    };
    auto append = [&line](uint32_t c)
    {
        if (c < 0x80)
        {
            line += static_cast<char>(c);
        }
        else if (c < 0x800)
        {
            line += static_cast<char>(0xC0 | (c >> 6));
            line += static_cast<char>(0x80 | (c & 0x3F));
        }
        else if (c < 0x10000)
        {
            line += static_cast<char>(0xE0 | (c >> 12));
            line += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            line += static_cast<char>(0x80 | (c & 0x3F));
        }
        else
        {
            line += static_cast<char>(0xF0 | (c >> 18));
            line += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            line += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            line += static_cast<char>(0x80 | (c & 0x3F));
        }
    };
    auto unit = [&bytes](size_t i)
    {
        return static_cast<uint32_t>(static_cast<unsigned char>(bytes[i])) |
               (static_cast<uint32_t>(static_cast<unsigned char>(bytes[i + 1])) << 8);
    };
    for (size_t i = 0; i + 1 < bytes.size(); i += 2)
    {
        uint32_t c = unit(i);
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < bytes.size())
        {
            const uint32_t low = unit(i + 2);
            if (low >= 0xDC00 && low < 0xE000)
            {
                c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                i += 2;
            }
        }
        if (c == '\n')
        {
            finishLine();
        }
        else if (c != '\r' && c != 0xFEFF)
        {
            append(c);
        }
    }
    finishLine();
    return variables;
}

}  // namespace DekiEditor
