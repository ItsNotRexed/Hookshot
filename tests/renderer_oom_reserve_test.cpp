// The renderer's two answers to a refused C++ allocation, installed in the game's order: mkwvk_init's new_handler
// (gpu/vk/vk_main.cpp new_refused: 5 s of tries, then the host's out-of-memory stop), then the first texture frame's 128 MB
// reserve (gpu/vk/vk_texture.cpp oom_reserve_tend and oom_handler). Both are the real functions, cut out of the source by
// tests/test_renderer_oom_reserve.py, around tests/renderer_new_handler_test.cpp's stand-ins: a clock that the sleep moves, a
// log that is kept, and a host whose out_of_memory throws GaveUp here (in the game it does not return). The refusals are real:
// 1 PB asked of the C++ library's own operator new. The reserve is real too (VirtualAlloc), so Windows only, as it is in the
// game. Each case in its own process (the handlers and the reserve are per process, the tries per thread).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>

#ifndef _Static_assert   // (gpu/render/rx_nvn.h is C: clang, the build's compiler, takes its asserts in C++ too; g++ does not)
#define _Static_assert static_assert
#endif
#include "gpu/vk/vk_api.h"
#include "gpu/vk/vk_new.h"

static const char* scenario = "";
#define CHECK(x)                                                                                    \
    do {                                                                                            \
        if (!(x)) {                                                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", scenario, __LINE__, #x);                       \
            std::exit(1);                                                                           \
        }                                                                                           \
    } while (0)

// (a std::bad_alloc, as the C++ libraries' nothrow new turn only that into their null)
struct GaveUp : std::bad_alloc {};

namespace mkwvk {
static int64_t now_ms = 1000000, slept_ms;
static int sleeps, oom_calls, logs;
static std::string oom_what, last_log;
const MkwVkHost* host;
int64_t steady_ms() { return now_ms; }
void logf(const char* fmt, ...) {
    char b[512];
    va_list a;
    va_start(a, fmt);
    std::vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    last_log = b, logs++;
}
#include "renderer_new_handler_head.inc"
static void new_sleep_ms(int ms) { sleeps++, slept_ms += ms, now_ms += ms; }
#include "renderer_new_handler_body.inc"
#include "renderer_oom_reserve.inc"
}   // namespace mkwvk

static void fake_out_of_memory(const char* what) {
    mkwvk::oom_calls++, mkwvk::oom_what = what;
    throw GaveUp();
}
static MkwVkHost host_v30;
static volatile size_t big = size_t(1) << 50;   // (1 PB: refused on any PC)
static void* volatile kept;
static constexpr uint64_t kRuleReserve = 2560ull << 20;   // (vk_texture.cpp commit_reserve's default)

// run stmt: 1 if the host's out_of_memory ran (GaveUp), 2 if std::bad_alloc came out instead, 0 if it returned
template <class F>
static int ends(F stmt) {
    try {
        stmt();
    } catch (const GaveUp&) {
        return 1;
    } catch (const std::bad_alloc&) {
        return 2;
    }
    return 0;
}

static bool gave_up_after_5s() {
    using namespace mkwvk;
    return oom_calls == 1 && oom_what == "the renderer's C++ allocations" && sleeps == 100 && slept_ms == 5000 && logs == 1 &&
           last_log.find("tried again for up to 5 s") != std::string::npos;
}

int main(int argc, char** argv) {
    using namespace mkwvk;
    scenario = argc > 1 ? argv[1] : "";
    host_v30.version = 30, host_v30.out_of_memory = fake_out_of_memory;
    host = &host_v30;
    std::set_new_handler(new_refused);   // (mkwvk_init, before any frame)
    if (!std::strcmp(scenario, "reserve")) {   // (the reserve held: given back first, then new_refused's wait and stop)
        oom_reserve_tend(true, 8ull << 30, kRuleReserve);
        CHECK(oom_block.load() != nullptr);
        const int end = ends([] { kept = ::operator new(big); });
        if (end == 2)
            std::fprintf(stderr, "FAIL %s: std::bad_alloc came out once the reserve was given back: no wait for memory and no "
                                 "out-of-memory notice (the reserve's handler took new_refused's place)\n", scenario);
        CHECK(end == 1);
        CHECK(oom_given.load() == 1 && oom_block.load() == nullptr);
        CHECK(gave_up_after_5s());
    } else if (!std::strcmp(scenario, "no-reserve")) {   // (too little headroom to hold the reserve: new_refused's wait and stop)
        oom_reserve_tend(true, kRuleReserve, kRuleReserve);
        CHECK(oom_block.load() == nullptr);
        const int end = ends([] { kept = ::operator new(big); });
        if (end == 2)
            std::fprintf(stderr, "FAIL %s: std::bad_alloc came out at once: no wait for memory and no out-of-memory notice (the "
                                 "reserve's handler took new_refused's place)\n", scenario);
        CHECK(end == 1);
        CHECK(oom_given.load() == 0);
        CHECK(gave_up_after_5s());
    } else if (!std::strcmp(scenario, "tended")) {   // (tended every frame: the reserve's handler stays, and ends in new_refused)
        for (int i = 0; i < 3; i++) oom_reserve_tend(true, kRuleReserve, kRuleReserve);
        CHECK(std::get_new_handler() == &oom_handler);
        CHECK(ends([] { kept = ::operator new(big); }) == 1);
        CHECK(gave_up_after_5s());
    } else if (!std::strcmp(scenario, "nothrow")) {   // (in a NewNothrow scope: the reserve given back, then the null at once)
        oom_reserve_tend(true, 8ull << 30, kRuleReserve);
        CHECK(oom_block.load() != nullptr);
        {
            const NewNothrow scope;
            CHECK(::operator new(big, std::align_val_t(64), std::nothrow) == nullptr);
        }
        CHECK(oom_given.load() == 1 && sleeps == 0 && oom_calls == 0);
    } else if (!std::strcmp(scenario, "off")) {   // (RX_VK_COMMIT_RESERVE_MB=0: no reserve, new_refused stays the handler)
        oom_reserve_tend(true, 8ull << 30, 0);
        CHECK(std::get_new_handler() == &new_refused);
        CHECK(ends([] { kept = ::operator new(big); }) == 1);
        CHECK(gave_up_after_5s());
    } else if (!std::strcmp(scenario, "small")) {   // (what is given is given: neither handler runs)
        oom_reserve_tend(true, 8ull << 30, kRuleReserve);
        kept = ::operator new(64);
        ::operator delete(kept);
        CHECK(oom_given.load() == 0 && oom_block.load() != nullptr && sleeps == 0 && oom_calls == 0 && logs == 0);
    } else {
        std::fprintf(stderr, "unknown scenario %s\n", scenario);
        return 2;
    }
    std::printf("PASS %s\n", scenario);
    return 0;
}
