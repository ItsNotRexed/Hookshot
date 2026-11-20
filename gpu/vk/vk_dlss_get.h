// The Insert menu's "Download DLSS runtimes" (vk_menu.cpp, the Graphics tab, in a build with DLSS): one press asks NVIDIA's
// DLSS repository on GitHub (github.com/NVIDIA/DLSS) for its newest release and, unless that one is here already, downloads
// its DLSS and DLSS Frame Generation runtimes into the user's folder for them, the last of vk_dlss.cpp runtime_dirs'. NGX
// takes the newest runtime it finds, so a newer release than the one the game was built with is used after a restart. No
// pinned hashes: the release is NVIDIA's newest. A file is kept only when its size is the one GitHub lists and, on Windows,
// it is signed by NVIDIA Corporation. curl downloads (Windows' own in System32; Linux's from the PATH); nothing is sent
// but the requests. No Vulkan and no menu here: tests/test_dlss_get.py compiles this file alone.
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace mkwvk::dlss_get {

/// A file in a folder's listing (GitHub's contents API): its name, where it downloads from, and its size in bytes
struct Listed {
    std::string name, url;
    long long size = -1;
};

/// The tag of GitHub's releases/latest answer, such as "v310.9.16"; "" when it has none of that shape (a v, then numbers
/// joined by dots)
std::string release_tag(const std::string& json);
/// The files of GitHub's contents answer for a folder
std::vector<Listed> listing(const std::string& json);
/// The runtimes to take from the listing of the release's lib/<system>/rel folder: DLSS's and its frame generation's
/// (Windows: nvngx_dlss.dll and nvngx_dlssg.dll; Linux: libnvidia-ngx-dlss.so.<version> and libnvidia-ngx-dlssg.so.<version>).
/// Empty when one is missing or named twice, or when a URL is not that file in NVIDIA's repository at the tag
std::vector<Listed> wanted(const std::vector<Listed>& all, const std::string& tag, bool windows);
/// The folder they go in: %LOCALAPPDATA%\Hookshot\ngx, $XDG_DATA_HOME/hookshot/ngx or ~/.local/share/hookshot/ngx (as
/// vk_dlss.cpp runtime_dirs has it); "" when there is none
std::string user_dir();

enum Outcome { kNone, kWorking, kUpToDate, kDownloaded, kFailed };
/// Where a press stands: the outcome, and the line the menu's help box shows for it
struct Said {
    Outcome outcome = kNone;
    std::string line;
};

/// The steps that reach out, so the tests can stand in for them. fetch(url, file): the URL's body written to file, 0 when it
/// was, -1 when no curl could be started, else curl's exit code. check(file, windows): whether a downloaded runtime is one
/// (an executable of the system's kind; on Windows, signed by NVIDIA Corporation)
struct Ways {
    std::function<int(const std::string& url, const std::string& file)> fetch;
    std::function<bool(const std::string& file, bool windows)> check;
};
/// One press, on the calling thread: asks for the newest release, and downloads its runtimes into dir (UTF-8) unless they are
/// there already. progress(line) along the way
Said run(const std::string& dir, bool windows, const Ways& ways, const std::function<void(const std::string&)>& progress);
/// The real ways: curl, and the checks above
Ways real_ways();

/// The menu's press: run() on a worker thread of its own, into user_dir(). Nothing while one is running
void start();
/// What a press says now, when it changed since the last call: true and out set
bool take(Said* out);

}  // namespace mkwvk::dlss_get
