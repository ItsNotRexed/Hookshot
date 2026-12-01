"""The renderer's 128 MB commit reserve and its new_handler at Windows' commit limit. mkwvk_init installs new_refused
(gpu/vk/vk_main.cpp): a refused C++ allocation waits up to 5 s for memory, then stops the game through the host's
out-of-memory line and notice. The first texture frame then installed the reserve's handler (gpu/vk/vk_texture.cpp
oom_reserve_tend, oom_handler) in its place: it gave the reserve back once and after that threw std::bad_alloc at once, so in
play new_refused never ran. At the commit limit the renderer threw with no wait and no notice, nothing caught it, and the game
ended with exception 0x20474343 ("An unexpected error"), its log with "vk: C++ exception in the renderer, not caught:
std::bad_alloc" and no "a C++ allocation refused" line (ItsNotRexed/Hookshot#22's crash).

Compiles the real new_refused (cut out of gpu/vk/vk_main.cpp, as tests/test_renderer_new_handler.py does) and the real reserve,
oom_handler and oom_reserve_tend (cut out of gpu/vk/vk_texture.cpp), with tests/renderer_oom_reserve_test.cpp's clock, log and
host, installs them in the game's order and runs each case in its own process. The refusals are real (1 PB asked of operator
new) and so is the reserve (VirtualAlloc):

- reserve: with the reserve held, a refusal gives it back, and then waits 5 s and stops through the host's out_of_memory;
- no-reserve: with too little headroom to hold it, the 5 s wait and the stop;
- tended: oom_reserve_tend run every frame leaves the reserve's handler in place, still ending in new_refused (not in
  itself: a handler that calls itself never ends, reported as such);
- nothrow: in a NewNothrow scope (gpu/vk/vk_new.h) the reserve is given back, then the null at once, no wait, no stop;
- off: a reserve of 0 (RX_VK_COMMIT_RESERVE_MB=0) leaves new_refused the handler;
- small: an allocation that is given runs neither handler.

Windows only: the reserve and its handler are (#if defined(_WIN32); Linux overcommits).

python -I -B tests/test_renderer_oom_reserve.py [--cxx g++]
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))   # (python -I leaves the check's own folder off the path)
from srccut import between, block  # noqa: E402

RUN_ALL_ARGS = ["--cxx", "{cxx}"]
RUN_ALL_SKIP = {"linux": "the renderer's commit reserve and its new_handler are Windows only (Linux overcommits)"}

ROOT = Path(__file__).resolve().parents[1]
CASES = ("reserve", "no-reserve", "tended", "nothrow", "off", "small")
NEW_HEAD = "// (hookshot) The renderer's C++ allocations at Windows' commit limit"
RESERVE_START = "namespace {\nconstexpr size_t kOomReserve"
RESERVE_END = "static uint64_t linux_avail_reserve()"


def read(path):
    return (ROOT / path).read_text(encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    if os.name != "nt":
        raise SystemExit("test_renderer_oom_reserve: Windows only (the reserve is VirtualAlloc'd, as in the game)")
    main_text = read("gpu/vk/vk_main.cpp")
    head = between(main_text, NEW_HEAD, "static void new_sleep_ms(int ms)")
    body = block(main_text, "void new_refused() {")
    reserve = between(read("gpu/vk/vk_texture.cpp"), RESERVE_START, RESERVE_END)
    cxx = shutil.which(args.cxx)
    if not cxx:
        raise SystemExit("test_renderer_oom_reserve: no C++ compiler %r (pass --cxx)" % args.cxx)
    flags = subprocess.CREATE_NO_WINDOW | subprocess.BELOW_NORMAL_PRIORITY_CLASS
    with tempfile.TemporaryDirectory(prefix="renderer-oom-reserve-") as temporary:
        folder = Path(temporary)
        (folder / "renderer_new_handler_head.inc").write_text(head + "\n", encoding="utf-8")
        (folder / "renderer_new_handler_body.inc").write_text(body + "\n", encoding="utf-8")
        (folder / "renderer_oom_reserve.inc").write_text(reserve + "\n", encoding="utf-8")
        executable = folder / "fixture.exe"
        subprocess.run([cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT), "-I", str(folder),
                        str(ROOT / "tests/renderer_oom_reserve_test.cpp"), "-o", str(executable)],
                       check=True, creationflags=flags)
        failed = []
        for case in CASES:
            try:
                result = subprocess.run([str(executable), case], capture_output=True, text=True, encoding="utf-8",
                                        errors="replace", timeout=30, creationflags=flags)
            except subprocess.TimeoutExpired:   # (a handler that calls itself: the case never ends)
                failed.append("%s (no end in 30 s: a handler that loops?)" % case)
                continue
            print(result.stdout, end="")
            if result.returncode:
                print(result.stderr, end="", file=sys.stderr)
                failed.append("%s (exit %d)" % (case, result.returncode))
        if failed:
            raise SystemExit("FAIL: " + ", ".join(failed))
    print("PASS: with the renderer's commit reserve, a refused C++ allocation gives it back, then waits for memory and says "
          "out of memory through the host")


if __name__ == "__main__":
    main()
