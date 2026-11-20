"""What DLSS Frame Generation on NGX's D3D12 side costs the replay's thread, said in the log
(gpu/vk/vk_dlssg_d3d12.cpp frames, submitted), game-free.

The game's frame rate with DLSS-G on is the replay thread's: a set is recorded and sent on it, after the game frame's own
submit. Its line, every 600 sets, says the CPU time a set took there: its recording, NGX's evaluations within that, and
its sending. Measured with it (RTX 3060 Ti, 1920x1080, the Market): 0.59 to 0.74 ms to record at 2x, 0.53 to 0.66 ms of
it NGX's own call, 0.11 to 0.13 ms to send; 0.74 to 0.89 ms to record at 3x. The bridge's own part is the difference.

Checked here, by the source's text:
- frames() times the whole recording from before its first work to after the set is left pending, and NGX's evaluations
  (every made frame's) within it;
- submitted() times the sending of a set it does send;
- the line is written every 600 sets with the three sums over 600 sets in ms (and how many of the sets had the
  picture before the HUD, tests/test_dlssg_hudless.py), and the sums start again.

    python -I -B tests/test_dlssg_cost_line.py
"""
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]


def fail(why):
    raise SystemExit("FAIL: " + why)


def function(text, marker):
    start = text.index(marker)
    depth, at = 0, text.index("{", start)
    while True:
        depth += text[at] == "{"
        depth -= text[at] == "}"
        at += 1
        if depth == 0:
            return text[start:at]


def in_order(text, marks, what):
    at = -1
    for m in marks:
        nxt = text.find(m, at + 1)
        if nxt < 0:
            fail("%s: %r is missing, or not after what comes before it" % (what, m))
        at = nxt


def main():
    src = (ROOT / "gpu" / "vk" / "vk_dlssg_d3d12.cpp").read_text(encoding="utf-8")
    frames = function(src, "int frames(VkCommandBuffer cmd, const Inputs& in, int count, const VkImage* out,")
    in_order(frames, [
        "const int64_t t0 = clock_ns();",
        "if (s.pending) {",
        "const int64_t t_ngx = clock_ns();",
        "for (int k = 1; k <= count; k++) {",
        "NGX_D3D12_EVALUATE_DLSSG",
        "s.ngx_ns += clock_ns() - t_ngx;",
        "s.pending = true;",
        "s.record_ns += clock_ns() - t0;",
        "if (++s.counted == 600) {",
        "return count;",
    ], "frames")
    if frames.count("clock_ns()") != 4:
        fail("frames: its clock is read other than at the recording's and the evaluations' start and end")
    line = frames[frames.index("if (++s.counted == 600) {"):]
    for part in ("of the last 600 sets %llu had the picture before the HUD; a set took %.3f ms of the \"",
                 "\"replay's CPU to record (NGX's evaluations %.3f ms of it) and %.3f ms to send\"",
                 "(unsigned long long)s.with_hudless, (double)s.record_ns / 6e8, (double)s.ngx_ns / 6e8, (double)s.send_ns / 6e8",
                 "s.counted = s.with_hudless = 0, s.record_ns = s.ngx_ns = s.send_ns = 0;"):
        if part not in line:
            fail("frames: the 600-set line does not say %r" % part)
    sent = function(src, "void submitted() {")
    in_order(sent, [
        'if (!s.ok) return drop_set("given up while the set was recorded", 0);',
        "const int64_t t0 = clock_ns();",
        "s.send_ns += clock_ns() - t0;",
    ], "submitted")
    if sent.rstrip().splitlines()[-2].strip() != "s.send_ns += clock_ns() - t0;":
        fail("submitted: the sending's time is not taken at its end")
    print("DLSS-G on NGX's D3D12 side: a set's cost on the replay's thread (record, NGX's part, send) in its 600-set line")


if __name__ == "__main__":
    sys.exit(main())
