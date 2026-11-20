"""The Insert menu's "Download DLSS runtimes" takes NVIDIA's newest DLSS runtimes from NVIDIA's own repository, and only them.

gpu/vk/vk_dlss_get.cpp is compiled alone with a driver that stands in for curl (a table of URLs and their bodies, written
as GitHub's API answers are shaped) and for the file check. Checked:

- release_tag takes only a tag of a v and dotted numbers (nothing a command line could carry), listing reads a contents
  answer, and wanted takes DLSS's and frame generation's runtimes for the system only when each is there once and its URL is
  that file in github.com/NVIDIA/DLSS at the tag;
- a press downloads both into the folder (a UTF-8 name), writes the release's mark, and says it is used after a restart; a
  second press asks GitHub once and says it is up to date; a newer release replaces them, and on Linux the older versions'
  files go;
- nothing is put in place when a file arrives short, when the check refuses it, or when GitHub's answers are not what they
  should be; curl that cannot start and curl's own errors are said apart;
- the wiring: the Graphics tab's row, shown only in a build with DLSS on an NVIDIA GPU, its press, its cell and its line, and
  the readme saying what the game connects to.

Authored placeholders only: no NVIDIA runtime is downloaded or used.

python -I -B tests/test_dlss_get.py [--cxx g++]
"""
import argparse
import os
import re
import subprocess
import tempfile
from pathlib import Path

RUN_ALL_ARGS = ["--cxx", "{cxx}"]

ROOT = Path(__file__).resolve().parents[1]

DRIVER = r'''#include "vk_dlss_get.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
using namespace mkwvk::dlss_get;
namespace fs = std::filesystem;
static int fails;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); fails++; } } while (0)

static const std::string RAW = "https://raw.githubusercontent.com/NVIDIA/DLSS/";
static const std::string API = "https://api.github.com/repos/NVIDIA/DLSS/";
static std::map<std::string, std::string> served;   // (URL: body; one missing is curl's error 22, as -f gives)
static std::map<std::string, std::string> short_by;   // (URL: the body written instead, shorter than listed)
static int fetches, curl_code;
static bool refuse;
static int fetch(const std::string& url, const std::string& file) {
    fetches++;
    if (curl_code) return curl_code;
    auto it = served.find(url);
    if (it == served.end()) return 22;
    const auto cut = short_by.find(url);
    std::ofstream(fs::u8path(file), std::ios::binary) << (cut != short_by.end() ? cut->second : it->second);
    return 0;
}
static bool check(const std::string& file, bool) { return !refuse && fs::exists(fs::u8path(file)); }
static Ways ways() { return {fetch, check}; }
static std::string lines;
static void progress(const std::string& l) { lines += l + "\n"; }

static std::string latest(const std::string& tag) {
    return "{\n  \"url\": \"" + API + "releases/1\",\n  \"tag_name\": \"" + tag + "\",\n  \"name\": \"DLSS " + tag + "\"\n}\n";
}
struct F { std::string name, body; };
static std::string contents(const std::string& tag, const std::string& sys, const std::vector<F>& files) {
    std::string j = "[\n";
    for (size_t i = 0; i < files.size(); i++) {
        const std::string url = RAW + tag + "/lib/" + sys + "/rel/" + files[i].name;
        j += "  {\n    \"name\": \"" + files[i].name + "\",\n    \"path\": \"lib/" + sys + "/rel/" + files[i].name +
             "\",\n    \"sha\": \"0\",\n    \"size\": " + std::to_string(files[i].body.size()) + ",\n    \"download_url\": \"" + url +
             "\",\n    \"type\": \"file\",\n    \"_links\": {\n      \"self\": \"x\"\n    }\n  }" + (i + 1 < files.size() ? "," : "") + "\n";
    }
    return j + "]\n";
}
static void serve(const std::string& tag, const std::string& sys, const std::vector<F>& files) {
    served[API + "releases/latest"] = latest(tag);
    served[API + "contents/lib/" + sys + "/rel?ref=" + tag] = contents(tag, sys, files);
    for (const F& f : files) served[RAW + tag + "/lib/" + sys + "/rel/" + f.name] = f.body;
}
static std::string read(const fs::path& p) { std::ifstream f(p, std::ios::binary); std::stringstream s; s << f.rdbuf(); return s.str(); }

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    // release_tag
    CHECK(release_tag(latest("v310.9.16")) == "v310.9.16");
    CHECK(release_tag("{\"tag_name\" :   \"v311.0\"}") == "v311.0");
    for (const char* bad : {"310.9.16", "v310", "v310.9.16\\\" & x", "v310..9", "v.310", "v310.9.16-rc", "v1.2.3.4.5", ""})
        CHECK(release_tag("{\"tag_name\": \"" + std::string(bad) + "\"}").empty());
    CHECK(release_tag("{\"name\": \"v310.9.16\"}").empty());

    // listing and wanted
    const std::vector<F> win = {{"nvngx_dlss.dll", std::string(3000, 'a')}, {"nvngx_dlssd.dll", "d"}, {"nvngx_dlssg.dll", std::string(1000, 'g')}};
    const std::vector<F> lin = {{"libnvidia-ngx-dlss.so.310.9.16", std::string(3000, 'a')}, {"libnvidia-ngx-dlssd.so.310.9.16", "d"},
                                {"libnvidia-ngx-dlssg.so.310.9.16", std::string(1000, 'g')}};
    const auto lw = listing(contents("v310.9.16", "Windows_x86_64", win));
    CHECK(lw.size() == 3 && lw[0].name == "nvngx_dlss.dll" && lw[0].size == 3000 &&
          lw[0].url == RAW + "v310.9.16/lib/Windows_x86_64/rel/nvngx_dlss.dll");
    auto w = wanted(lw, "v310.9.16", true);
    CHECK(w.size() == 2 && w[0].name == "nvngx_dlss.dll" && w[1].name == "nvngx_dlssg.dll");
    CHECK(wanted(lw, "v310.9.16", false).empty());   // (Windows' files are not Linux's)
    CHECK(wanted(lw, "v310.9.17", true).empty());    // (another tag's URL)
    CHECK(wanted(lw, "v310.9.16\" x", true).empty());
    auto other = lw;
    other[2].url = "https://raw.githubusercontent.com/someone/DLSS/v310.9.16/lib/Windows_x86_64/rel/nvngx_dlssg.dll";
    CHECK(wanted(other, "v310.9.16", true).empty());   // (not NVIDIA's repository)
    other = lw, other[0].size = 0;
    CHECK(wanted(other, "v310.9.16", true).empty());
    other = lw, other.push_back(lw[2]);
    CHECK(wanted(other, "v310.9.16", true).empty());   // (named twice)
    other = lw, other.pop_back();
    CHECK(wanted(other, "v310.9.16", true).empty());   // (no frame generation)
    const auto ll = listing(contents("v310.9.16", "Linux_x86_64", lin));
    w = wanted(ll, "v310.9.16", false);
    CHECK(w.size() == 2 && w[0].name == "libnvidia-ngx-dlss.so.310.9.16" && w[1].name == "libnvidia-ngx-dlssg.so.310.9.16");
    other = ll, other[0].name = "libnvidia-ngx-dlss.so.310.9.16.evil", other[0].url = RAW + "v310.9.16/lib/Linux_x86_64/rel/" + other[0].name;
    CHECK(wanted(other, "v310.9.16", false).empty());

    // a press, Windows' files: into a folder named in UTF-8
    const fs::path root = fs::u8path(argv[1]);
    const fs::path dir = root / fs::u8path("Us\xc3\xa9r") / "ngx";
    const std::string dir_text = (const char*)dir.u8string().c_str();
    serve("v310.9.16", "Windows_x86_64", win);
    Said s = run(dir_text, true, ways(), progress);
    CHECK(s.outcome == kDownloaded && s.line.find("310.9.16") != std::string::npos && s.line.find("after a restart") != std::string::npos);
    CHECK(read(dir / "nvngx_dlss.dll") == win[0].body && read(dir / "nvngx_dlssg.dll") == win[2].body);
    CHECK(!fs::exists(dir / "nvngx_dlssd.dll"));
    CHECK(read(dir / "hookshot_dlss_release.txt") == "v310.9.16\nnvngx_dlss.dll\nnvngx_dlssg.dll\n");
    CHECK(lines.find("Downloading nvngx_dlss.dll (1 of 2") != std::string::npos);
    fetches = 0;
    s = run(dir_text, true, ways(), progress);
    CHECK(s.outcome == kUpToDate && fetches == 1);   // (only the release asked for)
    fs::remove(dir / "nvngx_dlssg.dll");
    s = run(dir_text, true, ways(), progress);
    CHECK(s.outcome == kDownloaded && fs::exists(dir / "nvngx_dlssg.dll"));   // (a file gone: taken again)

    // a newer release replaces them
    const std::vector<F> win2 = {{"nvngx_dlss.dll", std::string(4000, 'b')}, {"nvngx_dlssg.dll", std::string(1200, 'h')}};
    served.clear(), serve("v311.0.1", "Windows_x86_64", win2);
    s = run(dir_text, true, ways(), progress);
    CHECK(s.outcome == kDownloaded && read(dir / "nvngx_dlss.dll") == win2[0].body);
    CHECK(read(dir / "hookshot_dlss_release.txt").rfind("v311.0.1\n", 0) == 0);

    // nothing put in place: short, refused, a bad answer, no curl, curl's error
    const std::vector<F> win3 = {{"nvngx_dlss.dll", std::string(5000, 'c')}, {"nvngx_dlssg.dll", std::string(1300, 'i')}};
    served.clear(), serve("v312.0", "Windows_x86_64", win3);
    short_by[RAW + "v312.0/lib/Windows_x86_64/rel/nvngx_dlssg.dll"] = "cut";
    s = run(dir_text, true, ways(), progress);
    CHECK(s.outcome == kFailed && s.line.find("did not arrive whole") != std::string::npos);
    CHECK(read(dir / "nvngx_dlss.dll") == win2[0].body);   // (the first, whole, was not put in alone)
    short_by.clear(), refuse = true;
    s = run(dir_text, true, ways(), progress);
    CHECK(s.outcome == kFailed && s.line.find("not signed by NVIDIA Corporation") != std::string::npos);
    CHECK(read(dir / "nvngx_dlss.dll") == win2[0].body);
    refuse = false;
    served[API + "releases/latest"] = "{\"tag_name\": \"v312.0 & calc\"}";
    s = run(dir_text, true, ways(), progress);
    CHECK(s.outcome == kFailed && s.line.find("named no release") != std::string::npos);
    served.clear(), serve("v312.0", "Windows_x86_64", win3);
    served[API + "contents/lib/Windows_x86_64/rel?ref=v312.0"] = contents("v312.0", "Windows_x86_64", {win3[0]});
    s = run(dir_text, true, ways(), progress);
    CHECK(s.outcome == kFailed && s.line.find("no runtimes for this system") != std::string::npos);
    curl_code = -1;
    s = run(dir_text, true, ways(), progress);
    CHECK(s.outcome == kFailed && s.line.find("curl.exe could not be started") != std::string::npos);
    curl_code = 6;
    s = run(dir_text, false, ways(), progress);
    CHECK(s.outcome == kFailed && s.line.find("curl's error 6") != std::string::npos);
    curl_code = 0;
    CHECK(run("", true, ways(), progress).outcome == kFailed);
    CHECK(read(dir / "nvngx_dlss.dll") == win2[0].body);

    // Linux: the files named by version, the older ones removed
    const fs::path ldir = root / "linux" / "ngx";
    const std::string ldir_text = (const char*)ldir.u8string().c_str();
    served.clear(), serve("v310.9.16", "Linux_x86_64", lin);
    s = run(ldir_text, false, ways(), progress);
    CHECK(s.outcome == kDownloaded && fs::exists(ldir / "libnvidia-ngx-dlss.so.310.9.16"));
    std::ofstream(ldir / "libnvidia-ngx-dlss.so.notaversion") << "kept";
    const std::vector<F> lin2 = {{"libnvidia-ngx-dlss.so.311.0", std::string(3100, 'a')}, {"libnvidia-ngx-dlssg.so.311.0", std::string(900, 'g')}};
    served.clear(), serve("v311.0", "Linux_x86_64", lin2);
    s = run(ldir_text, false, ways(), progress);
    CHECK(s.outcome == kDownloaded && fs::exists(ldir / "libnvidia-ngx-dlss.so.311.0") && fs::exists(ldir / "libnvidia-ngx-dlssg.so.311.0"));
    CHECK(!fs::exists(ldir / "libnvidia-ngx-dlss.so.310.9.16") && !fs::exists(ldir / "libnvidia-ngx-dlssg.so.310.9.16"));
    CHECK(fs::exists(ldir / "libnvidia-ngx-dlss.so.notaversion"));
    curl_code = -1;
    s = run(ldir_text, false, ways(), progress);
    CHECK(s.outcome == kFailed && s.line.find("Install curl") != std::string::npos);

    if (fails) return 1;
    std::printf("ok\n");
    return 0;
}
'''


def check(ok, why):
    if not ok:
        raise SystemExit("FAIL: " + why)


def wiring():
    menu = (ROOT / "gpu/vk/vk_menu.cpp").read_text(encoding="utf-8")
    get = (ROOT / "gpu/vk/vk_dlss_get.cpp").read_text(encoding="utf-8")
    readme = (ROOT / "readme.md").read_text(encoding="utf-8")
    check('{TAB_GRAPHICS, "Download DLSS runtimes", nullptr' in menu, "the Graphics tab's row")
    check('!strcmp(r.name, "Download DLSS runtimes")' in menu, "is_dlss_get_row names the row")
    shown = menu[menu.index("bool row_shown(int i)"):]
    shown = shown[:shown.index("\n}")]
    check("(!is_dlss_get_row(rows[i]) || dlss_get_row())" in shown, "row_shown gates the row")
    gate = menu[menu.index("bool dlss_get_row()"):]
    gate = gate[:gate.index("\n")]
    check("dlss_built()" in gate and "0x10DE" in gate, "shown only in a build with DLSS, on an NVIDIA GPU")
    check("press[7] && is_dlss_get_row(r)) dlss_get::start()" in menu, "the press starts the download")
    tick = menu[menu.index("void menu_tick() {"):]
    check("dlss_get_finish();" in tick[:tick.index("fullscreen_tick();")], "menu_tick takes the worker's line")
    check("is_dlss_get_row(r)) choice_cell(c, va, vb, dlss_get_cell()" in menu, "the row's cell")
    check("is_dlss_get_row(selr) && !dlss_get_now.line.empty()) hint = dlss_get_now.line.c_str()" in menu, "the help box's line")
    check("help_said_dlss != dlss_get_now.line" in menu, "the help box measured again when the line changes")
    check(len(re.findall(r'is_dlss_get_row\((?:selr|r)\) \? "Download"', menu)) == 2, "the prompts say Download")
    check("kDlssGetLongest" in menu[menu.index("float measure_help("):], "measure_help keeps the room for the longest line")
    # (the requests: NVIDIA's repository, over HTTPS only)
    for url in re.findall(r'"(https://[^"]+)"', get):
        check(url.startswith(("https://api.github.com/repos/NVIDIA/DLSS/", "https://raw.githubusercontent.com/NVIDIA/DLSS/")),
              "the download asks only NVIDIA's DLSS repository: " + url)
    check("--proto =https --proto-redir =https" in get and '"--proto", "=https", "--proto-redir", "=https"' in get,
          "curl follows HTTPS only, on both systems")
    check('L"NVIDIA Corporation"' in get and "WINTRUST_ACTION_GENERIC_VERIFY_V2" in get, "Windows keeps only NVIDIA's signed files")
    check("Download DLSS runtimes" in readme and "github.com/NVIDIA/DLSS" in readme, "the readme says what the row connects to")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--cxx", default="g++")
    a = p.parse_args()
    wiring()
    windows = os.name == "nt"
    with tempfile.TemporaryDirectory(prefix="dlss-get-") as tmp:
        tmp = Path(tmp)
        cpp = tmp / "driver.cpp"
        exe = tmp / ("driver.exe" if windows else "driver")
        cpp.write_text(DRIVER, encoding="utf-8")
        subprocess.run([a.cxx, "-std=c++20", "-O1", *([] if windows else ["-pthread"]), "-Wall", "-Wextra", "-Werror",
                        "-Wno-deprecated-declarations",   # (fs::u8path, the driver's: the module itself takes UTF-8 by hand)
                        "-D_CRT_SECURE_NO_WARNINGS", "-I", str(ROOT / "gpu" / "vk"), str(cpp),
                        str(ROOT / "gpu" / "vk" / "vk_dlss_get.cpp"), "-o", str(exe)], check=True)
        work = tmp / "work"
        work.mkdir()
        r = subprocess.run([str(exe), str(work)], capture_output=True, text=True, encoding="utf-8", errors="replace")
        check(r.returncode == 0 and r.stdout.strip() == "ok", "the driver's checks:\n" + r.stdout + r.stderr)
    print("dlss get: ok")


if __name__ == "__main__":
    main()
