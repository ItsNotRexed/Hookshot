"""RX_VK_SHOT_MADE's picture of a made frame where NVIDIA DLSS Frame Generation runs on NGX's D3D12 side
(gpu/vk/vk_framegen.cpp framegen_made_image, vk_replay.cpp, vk_dlss.cpp), game-free.

On that route a set's made frames are written by the copies back, a submit after the recording the set was asked in
(vk_dlssg_d3d12.h). The shot's copy is in that recording: it read what the set's image held from its last use, and every
vk_N_made.png was the game's own frame of three presents before, to the pixel (measured: a mean difference of 0.0 from
vk_(N-3).png in a run of shots, none from a made frame). The set before's frames are written by then, so those are read
and the file is named for the present they were shown before.

Checked here, by the source's text:
- vk_dlss.cpp says when a set's frames come later (dlss_fg_later: the D3D12 route, while DLSS-G is asked), false in a
  build without the NGX SDK;
- framegen_record keeps the sets of its last two calls, forgotten with the frame history (new images, a new size);
- framegen_made_image reads the set before's on that route and says so (behind), and reads no set's count but the one
  it returns a frame of;
- vk_replay.cpp names the file for the present less behind.

    python -I -B tests/test_dlssg_made_shot.py
"""
from pathlib import Path
import re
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


def main():
    vk = ROOT / "gpu" / "vk"
    dlss = (vk / "vk_dlss.cpp").read_text(encoding="utf-8")
    fg = (vk / "vk_framegen.cpp").read_text(encoding="utf-8")
    header = (vk / "vk_framegen.h").read_text(encoding="utf-8")
    replay = (vk / "vk_replay.cpp").read_text(encoding="utf-8")

    start = function(dlss, "bool fg_start(Fg& g) {")
    route = start.find("g.d3d12 = true;")
    if route < 0 or "g.later = true;" not in start[route:route + 120] or start.count("g.later = ") != 1:
        fail("fg_start: a set's frames are not said to come later on the D3D12 route alone")
    later = function(dlss, "bool dlss_fg_later() {")
    if "fgs().later.load(" not in later or "fg_asked()" not in later:
        fail("dlss_fg_later: not the D3D12 route's answer while DLSS-G is asked for")
    if dlss.count("bool dlss_fg_later() { return false; }") != 1:
        fail("vk_dlss.cpp: a build without the NGX SDK has no dlss_fg_later (false)")

    record = function(fg, "bool framegen_record(")
    kept = re.findall(r"fg\.recorded = set;\n\s+fg\.before = fg\.last, fg\.last = set;", record)
    if len(kept) != record.count("fg.recorded = set;") or not kept:
        fail("framegen_record: a set recorded is not kept with the one before it (every place it returns a set)")
    if fg.count("fg.before = fg.last = nullptr;") != fg.count("fg.have_prev = false;"):
        fail("vk_framegen.cpp: the sets kept for the made frame's shot are not forgotten with the frame history")

    made = function(fg, "VkImage framegen_made_image(")
    takes = made.find("if (set && dlss_fg_later()) {")
    if takes < 0 or "set = fg.before;" not in made[takes:takes + 120] or "*behind = 1;" not in made[takes:takes + 160]:
        fail("framegen_made_image: on the D3D12 route the set before's frames are not the ones read, or it is not said")
    if not 0 <= made.find("if (behind) *behind = 0;") < takes < made.find("if (!set || !set->made) return VK_NULL_HANDLE;"):
        fail("framegen_made_image: behind is not 0 first, or a set without made frames (or none) still gives an image")
    if "fg.recorded->" in made:
        fail("framegen_made_image: reads the last set's count or frames for a picture of the set before's")
    if "int* index = nullptr, int* behind = nullptr);" not in header:
        fail("vk_framegen.h: framegen_made_image does not say how far behind its frames are")

    if "framegen_made_image(&mw, &mh, &made_index, &made_behind)" not in replay:
        fail("vk_replay.cpp: the shot does not ask how far behind the made frame is")
    name = replay.find("const long long made_at = (long long)presents - made_behind;")
    if name < 0 or replay.count('_made.png", shots, made_at);') != 1 or replay.count('_made%d.png", shots, made_at, made_index);') != 1:
        fail("vk_replay.cpp: the made frame's file is not named for the present it was shown before")
    print("RX_VK_SHOT_MADE on DLSS-G's D3D12 route: the set before's made frames (written by then), named for their present")


if __name__ == "__main__":
    sys.exit(main())
