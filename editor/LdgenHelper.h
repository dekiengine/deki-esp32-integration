#pragma once

namespace DekiEditor
{

// The Python helper that stands in front of ESP-IDF's linker script generator
// (ldgen.py). GenerateRootCMakeLists writes it into the build directory and
// points the generator's command at it. ESP-IDF's own files stay as they are:
// the helper runs ldgen.py from where it is, and lets it do all the work when
// anything is not as the helper expects.
inline constexpr const char* kLdgenHelperFile = "deki_ldgen.py";
inline constexpr const char* kLdgenHelperScript =
    R"PY(# Runs ESP-IDF's linker script generator (ldgen.py), unchanged, without the
# work that cannot change its result. Written by the Deki editor.
#
# ldgen.py starts objdump once for every library of the build and, when any
# section name in any of them changed, generates the linker script again. It
# reads the sections only of libraries that a linker fragment names
# ("archive: libfoo.a"); the rest only count in its check for changes. The
# game's own library is one of those, so nearly every edit of the game cost a
# full generation that wrote the same file. Here such a library is listed
# without its sections, and what objdump said of a named library is kept until
# that library changes.
import json, os, re, runpy, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

script, args = sys.argv[1], sys.argv[2:]


def option(name):
    return args[args.index(name) + 1] if name in args and args.index(name) + 1 < len(args) else ""


def archives_named(fragments):
    names = set()
    for path in fragments:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                m = re.match(r"\s*archive\s*:\s*(\S+)", line)
                if m:
                    names.add(m.group(1))
    return names


def stamp(path):
    s = os.stat(path)
    return [s.st_size, s.st_mtime_ns]


def prepare():
    objdump, libraries, output = option("--objdump"), option("--libraries-file"), option("--output")
    # Checking that every mapping exists needs every library's sections.
    if not (objdump and libraries and output and option("--fragments-list")) or "--check-mapping" in args:
        return
    named = archives_named(option("--fragments-list").split(";"))
    # A pattern instead of a name could mean any library.
    if any(c in name for name in named - {"*"} for c in "*?["):
        return
    with open(libraries, encoding="utf-8") as f:
        paths = [line.strip() for line in f if line.strip()]

    cache_path = output + ".objdump"
    cache = {}
    try:
        with open(cache_path, encoding="utf-8") as f:
            saved = json.load(f)
        if saved["objdump"] == [objdump, stamp(objdump)]:
            cache = saved["dumps"]
    except Exception:
        pass

    real = subprocess.check_output
    environment = dict(os.environ, LC_ALL="C")

    def dump(path):
        if os.path.basename(path) not in named:
            return path, [None, "In archive " + path + ":\n"]
        now = stamp(path)
        if path in cache and cache[path][0] == now:
            return path, cache[path]
        return path, [now, real([objdump, "-h", path], env=environment).decode()]

    with ThreadPoolExecutor(os.cpu_count() or 4) as pool:
        dumps = dict(pool.map(dump, paths))
    kept = {p: d for p, d in dumps.items() if d[0] is not None}
    if kept != cache:
        with open(cache_path, "w", encoding="utf-8") as f:
            json.dump({"objdump": [objdump, stamp(objdump)], "dumps": kept}, f)

    def check_output(command, *rest, **options):
        if isinstance(command, list) and command[:2] == [objdump, "-h"] and len(command) == 3 and command[2] in dumps:
            return dumps[command[2]][1].encode()
        return real(command, *rest, **options)

    subprocess.check_output = check_output


try:
    prepare()
except Exception as e:
    # ldgen.py on its own is always right, only slower.
    print("Deki: linker script generation runs without its shortcuts (" + str(e) + ")")

sys.argv = [script] + args
sys.path.insert(0, os.path.dirname(os.path.abspath(script)))
runpy.run_path(script, run_name="__main__")
)PY";

}  // namespace DekiEditor
