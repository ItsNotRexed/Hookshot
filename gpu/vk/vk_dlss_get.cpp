// The Insert menu's "Download DLSS runtimes" (vk_dlss_get.h): NVIDIA's newest DLSS runtimes from github.com/NVIDIA/DLSS into
// the user's folder for them. No Vulkan and no menu here: tests/test_dlss_get.py compiles this file alone.
#include "vk_dlss_get.h"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <system_error>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#undef min
#undef max
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace mkwvk::dlss_get {
namespace fs = std::filesystem;

namespace {

constexpr const char* kLatest = "https://api.github.com/repos/NVIDIA/DLSS/releases/latest";
constexpr const char* kContents = "https://api.github.com/repos/NVIDIA/DLSS/contents/lib/";
constexpr const char* kRaw = "https://raw.githubusercontent.com/NVIDIA/DLSS/";
// (the release that is here: its tag on the first line, then the files it put in the folder, a line each)
constexpr const char* kMark = "hookshot_dlss_release.txt";
constexpr const char* kWork = ".download";   // (the files as they come in: a folder of its own, where NGX does not look)

/// A UTF-8 path as the system takes it
fs::path path_of(const std::string& utf8) {
#ifdef _WIN32
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0), L'\0');
    if (!w.empty()) MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, w.data(), (int)w.size());
    w.resize(wcslen(w.c_str()));
    return fs::path(w);
#else
    return fs::path(utf8);
#endif
}
/// A path as UTF-8
std::string text_of(const fs::path& p) {
#ifdef _WIN32
    const std::wstring& w = p.native();
    std::string s(WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr), '\0');
    if (!s.empty()) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), (int)s.size(), nullptr, nullptr);
    s.resize(strlen(s.c_str()));
    return s;
#else
    return p.native();
#endif
}
std::string read_file(const fs::path& p, size_t most = 4 << 20) {
    std::ifstream f(p, std::ios::binary);
    std::string s;
    if (!f) return s;
    s.resize(most);
    f.read(s.data(), (std::streamsize)most);
    s.resize((size_t)f.gcount());
    return s;
}

/// The string after "key": at or after at, in a JSON text without escapes in it ("" and false when there is none, or an
/// escape: no name or URL of NVIDIA's has one). end: just after its closing quote
bool json_string(const std::string& j, const char* key, size_t at, size_t until, std::string* out, size_t* end = nullptr) {
    const std::string k = std::string("\"") + key + "\"";
    size_t i = j.find(k, at);
    if (i == std::string::npos || i >= until) return false;
    i += k.size();
    while (i < j.size() && isspace((unsigned char)j[i])) i++;
    if (i >= j.size() || j[i] != ':') return false;
    i++;
    while (i < j.size() && isspace((unsigned char)j[i])) i++;
    if (i >= j.size() || j[i] != '"') return false;
    const size_t close = j.find('"', i + 1);
    if (close == std::string::npos || close > until) return false;
    out->assign(j, i + 1, close - i - 1);
    if (out->find('\\') != std::string::npos) return false;
    if (end) *end = close + 1;
    return true;
}
/// Numbers joined by dots, two to four of them: "310.9.16"
bool version_shape(const std::string& v) {
    int parts = 0, digits = 0;
    for (char ch : v) {
        if (isdigit((unsigned char)ch)) {
            if (++digits > 6) return false;
        } else if (ch == '.' && digits) {
            parts++, digits = 0;
        } else {
            return false;
        }
    }
    return digits && parts >= 1 && parts <= 3;
}
bool exists_file(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}
long long size_of_file(const fs::path& p) {
    std::error_code ec;
    const auto n = fs::file_size(p, ec);
    return ec ? -1 : (long long)n;
}
/// The work folder emptied, and the runtimes an earlier press set aside (Windows: a runtime in use is renamed, not replaced)
void tidy(const fs::path& dir) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir / kWork, ec)) {
        std::error_code gone;
        fs::remove(e.path(), gone);
    }
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string n = text_of(e.path().filename());
        if (n.size() > 4 && !n.compare(n.size() - 4, 4, ".old")) {
            std::error_code gone;
            fs::remove(e.path(), gone);   // (still loaded by this game: left for the next press)
        }
    }
}
std::string megabytes(long long n) { return std::to_string((n + (1 << 19)) >> 20) + " MB"; }

}  // namespace

std::string release_tag(const std::string& json) {
    std::string tag;
    if (!json_string(json, "tag_name", 0, json.size(), &tag)) return "";
    return tag.size() > 1 && tag[0] == 'v' && version_shape(tag.substr(1)) ? tag : "";
}

std::vector<Listed> listing(const std::string& json) {
    std::vector<Listed> out;
    size_t at = 0;
    for (;;) {
        Listed f;
        size_t after = 0;
        if (!json_string(json, "name", at, json.size(), &f.name, &after)) break;
        // (this file's fields: up to the next file's name)
        size_t next = json.find("\"name\"", after);
        if (next == std::string::npos) next = json.size();
        json_string(json, "download_url", after, next, &f.url);
        const size_t s = json.find("\"size\"", after);
        if (s != std::string::npos && s < next) {
            size_t i = s + 6;
            while (i < next && (isspace((unsigned char)json[i]) || json[i] == ':')) i++;
            long long n = 0;
            int digits = 0;
            while (i < next && isdigit((unsigned char)json[i]) && digits < 15) n = n * 10 + (json[i++] - '0'), digits++;
            if (digits) f.size = n;
        }
        out.push_back(f);
        at = after;
    }
    return out;
}

std::vector<Listed> wanted(const std::vector<Listed>& all, const std::string& tag, bool windows) {
    if (tag.size() < 2 || tag[0] != 'v' || !version_shape(tag.substr(1))) return {};
    const std::string base = kRaw + tag + "/lib/" + (windows ? "Windows_x86_64" : "Linux_x86_64") + "/rel/";
    const char* const names[2][2] = {{"libnvidia-ngx-dlss.so.", "libnvidia-ngx-dlssg.so."}, {"nvngx_dlss.dll", "nvngx_dlssg.dll"}};
    std::vector<Listed> out;
    for (const char* want : names[windows]) {
        const Listed* found = nullptr;
        for (const Listed& f : all) {
            const bool match = windows ? f.name == want
                                       : !f.name.compare(0, strlen(want), want) && version_shape(f.name.substr(strlen(want)));
            if (!match) continue;
            if (found) return {};   // (two of it: not the layout this knows)
            found = &f;
        }
        if (!found || found->url != base + found->name || found->size <= 0) return {};
        out.push_back(*found);
    }
    return out;
}

std::string user_dir() {
#ifdef _WIN32
    const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
    if (!local || !*local) return "";
    return text_of(fs::path(local) / L"Hookshot" / L"ngx");
#else
    const char* x = getenv("XDG_DATA_HOME");
    if (x && *x) return (fs::path(x) / "hookshot" / "ngx").native();
    const char* h = getenv("HOME");
    if (h && *h) return (fs::path(h) / ".local" / "share" / "hookshot" / "ngx").native();
    return "";
#endif
}

Said run(const std::string& dir_text, bool windows, const Ways& ways, const std::function<void(const std::string&)>& progress) {
    auto failed = [](std::string line) { return Said{kFailed, std::move(line)}; };
    if (dir_text.empty()) return failed(windows ? "Not downloaded: LOCALAPPDATA is not set." : "Not downloaded: HOME is not set.");
    const fs::path dir = path_of(dir_text), work = dir / kWork;
    std::error_code ec;
    fs::create_directories(work, ec);
    if (ec) return failed("Not downloaded: the folder for DLSS's runtimes could not be made.");
    tidy(dir);
    auto fetched = [&](const std::string& url, const fs::path& file) -> std::string {
        const int r = ways.fetch(url, text_of(file));
        if (r == 0) return "";
        if (r < 0) return windows ? "Not downloaded: Windows' curl.exe could not be started."
                                  : "Not downloaded: curl could not be started. Install curl and press again.";
        return "Not downloaded: github.com could not be reached (curl's error " + std::to_string(r) + ").";
    };

    progress("Asking NVIDIA's DLSS repository on GitHub for its newest release...");
    const fs::path latest = work / "latest.json";
    if (std::string why = fetched(kLatest, latest); !why.empty()) return failed(why);
    const std::string tag = release_tag(read_file(latest));
    if (tag.empty()) return failed("Not downloaded: GitHub's answer named no release.");

    // (the release that is here, with each of its files still there: nothing to do)
    const std::string mark = read_file(dir / kMark, 4096);
    if (!mark.compare(0, tag.size() + 1, tag + "\n")) {
        bool all = true;
        int files = 0;
        for (size_t at = tag.size() + 1; at < mark.size();) {
            size_t nl = mark.find('\n', at);
            if (nl == std::string::npos) nl = mark.size();
            const std::string name = mark.substr(at, nl - at);
            if (!name.empty()) all &= exists_file(dir / path_of(name)), files++;
            at = nl + 1;
        }
        if (all && files == 2) return {kUpToDate, "DLSS " + tag.substr(1) + ", NVIDIA's newest, is here already."};
    }

    const fs::path list = work / "listing.json";
    const std::string folder = std::string(windows ? "Windows_x86_64" : "Linux_x86_64") + "/rel?ref=" + tag;
    if (std::string why = fetched(kContents + folder, list); !why.empty()) return failed(why);
    const std::vector<Listed> files = wanted(listing(read_file(list)), tag, windows);
    if (files.empty()) return failed("Not downloaded: NVIDIA's release " + tag.substr(1) + " has no runtimes for this system in the "
                                     "folder they were in.");
    for (size_t i = 0; i < files.size(); i++) {
        const Listed& f = files[i];
        progress("Downloading " + f.name + " (" + std::to_string(i + 1) + " of " + std::to_string(files.size()) + ", " +
                 megabytes(f.size) + ")...");
        const fs::path part = work / path_of(f.name);
        if (std::string why = fetched(f.url, part); !why.empty()) return failed(why);
        if (size_of_file(part) != f.size) return failed("Not downloaded: " + f.name + " did not arrive whole.");
        if (!ways.check(text_of(part), windows))
            return failed(windows ? "Not downloaded: " + f.name + " is not signed by NVIDIA Corporation."
                                  : "Not downloaded: " + f.name + " is not a Linux library.");
    }

    // (into place: on Windows a runtime this game loaded cannot be replaced, but it can be renamed (tidy removes it later); on
    // Linux the release's files are named by their version, and the other versions of them go)
    std::string marked = tag + "\n";
    for (const Listed& f : files) {
        const fs::path to = dir / path_of(f.name);
        std::error_code e;
        if (exists_file(to) && !fs::remove(to, e)) {
            for (int n = 0;; n++) {
                const fs::path aside = dir / path_of(f.name + "." + std::to_string(n) + ".old");
                if (exists_file(aside)) continue;
                std::error_code moved;
                fs::rename(to, aside, moved);
                if (moved) return failed("Not downloaded: " + f.name + " could not be replaced.");
                break;
            }
        }
        fs::rename(work / path_of(f.name), to, e);
        if (e) return failed("Not downloaded: " + f.name + " could not be put in its folder.");
        marked += f.name + "\n";
    }
    if (!windows) {
        std::error_code e;
        for (const auto& entry : fs::directory_iterator(dir, e)) {
            const std::string n = text_of(entry.path().filename());
            for (const char* stem : {"libnvidia-ngx-dlss.so.", "libnvidia-ngx-dlssg.so."})
                if (!n.compare(0, strlen(stem), stem) && version_shape(n.substr(strlen(stem))) &&
                    n != files[0].name && n != files[1].name) {
                    std::error_code gone;
                    fs::remove(entry.path(), gone);
                }
        }
    }
    {
        std::ofstream m(dir / kMark, std::ios::binary | std::ios::trunc);
        m << marked;
    }
    return {kDownloaded, "DLSS " + tag.substr(1) + ", NVIDIA's newest, is downloaded. It is used after a restart."};
}

namespace {

#ifdef _WIN32
std::wstring wide(const std::string& s) { return path_of(s).native(); }
FARPROC system_proc(const wchar_t* dll, const char* name) {
    HMODULE m = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return m ? GetProcAddress(m, name) : nullptr;
}
/// Whether the file's Authenticode signature holds (WinVerifyTrust, no revocation check over the network: the download came
/// over HTTPS) and is NVIDIA Corporation's
bool signed_by_nvidia(const std::wstring& file) {
    using VerifyFn = LONG(WINAPI*)(HWND, GUID*, LPVOID);
    using QueryFn = BOOL(WINAPI*)(DWORD, const void*, DWORD, DWORD, DWORD, DWORD*, DWORD*, DWORD*, HCERTSTORE*, HCRYPTMSG*,
                                  const void**);
    using ParamFn = BOOL(WINAPI*)(HCRYPTMSG, DWORD, DWORD, void*, DWORD*);
    using FindFn = PCCERT_CONTEXT(WINAPI*)(HCERTSTORE, DWORD, DWORD, DWORD, const void*, PCCERT_CONTEXT);
    using NameFn = DWORD(WINAPI*)(PCCERT_CONTEXT, DWORD, DWORD, void*, LPWSTR, DWORD);
    using FreeCertFn = BOOL(WINAPI*)(PCCERT_CONTEXT);
    using CloseStoreFn = BOOL(WINAPI*)(HCERTSTORE, DWORD);
    using CloseMsgFn = BOOL(WINAPI*)(HCRYPTMSG);
    static const auto verify = (VerifyFn)(void*)system_proc(L"wintrust.dll", "WinVerifyTrust");
    static const auto query = (QueryFn)(void*)system_proc(L"crypt32.dll", "CryptQueryObject");
    static const auto param = (ParamFn)(void*)system_proc(L"crypt32.dll", "CryptMsgGetParam");
    static const auto find = (FindFn)(void*)system_proc(L"crypt32.dll", "CertFindCertificateInStore");
    static const auto name_of = (NameFn)(void*)system_proc(L"crypt32.dll", "CertGetNameStringW");
    static const auto free_cert = (FreeCertFn)(void*)system_proc(L"crypt32.dll", "CertFreeCertificateContext");
    static const auto close_store = (CloseStoreFn)(void*)system_proc(L"crypt32.dll", "CertCloseStore");
    static const auto close_msg = (CloseMsgFn)(void*)system_proc(L"crypt32.dll", "CryptMsgClose");
    if (!verify || !query || !param || !find || !name_of || !free_cert || !close_store || !close_msg) return false;

    WINTRUST_FILE_INFO info{};
    info.cbStruct = sizeof info;
    info.pcwszFilePath = file.c_str();
    WINTRUST_DATA data{};
    data.cbStruct = sizeof data;
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &info;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG trusted = verify((HWND)INVALID_HANDLE_VALUE, &action, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    verify((HWND)INVALID_HANDLE_VALUE, &action, &data);
    if (trusted != 0) return false;

    HCERTSTORE store = nullptr;
    HCRYPTMSG msg = nullptr;
    DWORD encoding = 0, content = 0, format = 0;
    if (!query(CERT_QUERY_OBJECT_FILE, file.c_str(), CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED, CERT_QUERY_FORMAT_FLAG_BINARY, 0,
               &encoding, &content, &format, &store, &msg, nullptr))
        return false;
    bool nvidia = false;
    DWORD n = 0;
    if (param(msg, CMSG_SIGNER_INFO_PARAM, 0, nullptr, &n) && n) {
        std::vector<unsigned char> b(n);
        if (param(msg, CMSG_SIGNER_INFO_PARAM, 0, b.data(), &n)) {
            const auto* signer = (const CMSG_SIGNER_INFO*)b.data();
            CERT_INFO want{};
            want.Issuer = signer->Issuer;
            want.SerialNumber = signer->SerialNumber;
            if (PCCERT_CONTEXT cert = find(store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, CERT_FIND_SUBJECT_CERT, &want, nullptr)) {
                wchar_t name[256] = {};
                name_of(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, 256);
                nvidia = !wcscmp(name, L"NVIDIA Corporation");
                free_cert(cert);
            }
        }
    }
    close_msg(msg);
    close_store(store, 0);
    return nvidia;
}
#endif

int curl_fetch(const std::string& url, const std::string& file) {
#ifdef _WIN32
    wchar_t sys[MAX_PATH];
    const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n >= MAX_PATH) return -1;
    const std::wstring exe = std::wstring(sys) + L"\\curl.exe";
    // (no quote can be in a Windows path, nor in these URLs: release_tag and wanted let none through)
    std::wstring cmd = L"\"" + exe + L"\" -fsSL --proto =https --proto-redir =https --connect-timeout 20 --max-time 1800 "
                       L"--retry 2 -o \"" + wide(file) + L"\" \"" + wide(url) + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
#else
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclosefrom_np(&fa, 3);   // (curl keeps none of the game's files)
    std::string a[] = {"curl", "-fsSL", "--proto", "=https", "--proto-redir", "=https", "--connect-timeout", "20", "--max-time",
                       "1800", "--retry", "2", "-o", file, url};
    std::vector<char*> args;
    for (std::string& s : a) args.push_back(s.data());
    args.push_back(nullptr);
    pid_t pid = 0;
    const int err = posix_spawnp(&pid, "curl", &fa, nullptr, args.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (err) return -1;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status)) return WEXITSTATUS(status) == 127 ? -1 : WEXITSTATUS(status);
    return 1;
#endif
}

bool runtime_check(const std::string& file, bool windows) {
    std::ifstream f(path_of(file), std::ios::binary);
    char head[4] = {};
    if (!f.read(head, 4)) return false;
    f.close();
    if (!windows) return !memcmp(head, "\x7f" "ELF", 4);
#ifdef _WIN32
    return head[0] == 'M' && head[1] == 'Z' && signed_by_nvidia(wide(file));
#else
    return false;
#endif
}

std::mutex said_mu;
Said said_now;
unsigned said_seq = 0, said_taken = 0;
std::atomic<bool> running{false};
void say(Said s) {
    std::lock_guard lk(said_mu);
    said_now = std::move(s);
    said_seq++;
}

}  // namespace

Ways real_ways() { return {curl_fetch, runtime_check}; }

void start() {
    if (running.exchange(true)) return;
    say({kWorking, "Asking NVIDIA's DLSS repository on GitHub for its newest release..."});
#ifdef _WIN32
    constexpr bool windows = true;
#else
    constexpr bool windows = false;
#endif
    try {
        std::thread([] {
            Said r;
            try {
                r = run(user_dir(), windows, real_ways(), [](const std::string& line) { say({kWorking, line}); });
            } catch (const std::exception&) {
                r = {kFailed, "Not downloaded: the files could not be written."};
            }
            say(std::move(r));
            running.store(false);
        }).detach();
    } catch (const std::system_error&) {
        say({kFailed, "Not downloaded: no thread could be started for it."});
        running.store(false);
    }
}

bool take(Said* out) {
    std::lock_guard lk(said_mu);
    if (said_taken == said_seq) return false;
    said_taken = said_seq;
    *out = said_now;
    return true;
}

}  // namespace mkwvk::dlss_get
