#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace DekiEditor
{

/// Environment variables, NAME and value, in UTF-8.
using IdfVariables = std::vector<std::pair<std::string, std::string>>;

/// What export.bat changed in the environment, kept between builds. Running
/// it takes about seven seconds (it checks every installed tool and Python
/// package) and its answer is the same until ESP-IDF or the environment it
/// starts from changes, so every build and every flash paid for nothing.
///
/// The answer is used again only when all of this is as it was:
///   - the ESP-IDF directory,
///   - the variables export.bat starts from (PATH and those ESP-IDF or
///     Python read),
///   - the size and date of the files its answer comes from (its own scripts,
///     the list of tools, the record of what is installed, the Python
///     environment),
///   - every directory it put on PATH, which must still exist.
class IdfEnvironment
{
public:
    /// The variables export.bat set last time, when they still hold for an
    /// environment like `before`. False when export.bat has to run.
    static bool Load(const std::filesystem::path& file, const std::string& idfPath, const IdfVariables& before,
                     IdfVariables& changed);

    /// Keeps what export.bat made of `before`. Nothing is kept when `after`
    /// does not look like an ESP-IDF environment.
    static bool Save(const std::filesystem::path& file, const std::string& idfPath, const IdfVariables& before,
                     const IdfVariables& after);

    static void Forget(const std::filesystem::path& file);

    /// Reads what `cmd /u /c set` wrote: NAME=value lines in UTF-16.
    static IdfVariables ReadSetOutput(const std::filesystem::path& file);
};

}  // namespace DekiEditor
