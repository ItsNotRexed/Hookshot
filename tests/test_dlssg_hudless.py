"""NVIDIA DLSS Frame Generation given the picture before the game's HUD on NGX's D3D12 side (gpu/vk/vk_dlssg_d3d12.cpp,
vk_dlss.cpp, vk_framegen.cpp), game-free.

Given the window's picture alone, DLSS-G makes the HUD's pixels with the scene's motion behind them. NGX takes a second
picture, the scene's colour before the HUD and the same as the backbuffer wherever there is none
(nvsdk_ngx_defs_dlssg.h, HUDLess), makes the frames from that and keeps the HUD where the backbuffer has it. The
renderer already makes that picture for AMD FSR 3.1's interpolation (hud.hudless, tests/test_fsr3fi_hud_mask.py runs
it).

Measured (RTX 3060 Ti through dlssg_for_sm86 0.4.2, 1920x1080, the Market with the camera turning): of the HUD's 67,000
pixels, those a made frame has more than 16 levels off both game frames beside it. With the proxy's Preset C (FG Lite):
37 a frame at 2x and 24 at 3x without the picture, 0.8 and 2.4 with it. With its Preset A, the default: 83 and 73 at 2x
(no difference), 76 and 26 at 3x. The frame rate, the GPU's time and the made frames' times are the same either way.

Checked here, by the source's text:
- the bridge shares one more image, the backbuffer's size and format, only when RX_VK_DLSS_FG_HUDLESS has it on, and the
  images are made again when that changes (never: it is read once);
- frames() hands it to D3D12 and back with the other inputs, gives it as pHudless, and copies the set's own HUD-less
  picture into it, or the window's picture when the set has none (so what NGX makes its frames from does not change
  kind from one set to the next: the runtime takes that as a reset);
- vk_dlss.cpp says DLSS-G takes it only on the D3D12 route (dlss_fg_hudless), and gives the set's to the bridge;
- vk_framegen.cpp copies the picture before the HUD for DLSS-G as for FSR 3.1 (hud_wanted) and gives DLSS-G this
  present's HUD-less picture only when hud_source made one (hud.ready);
- the switch is in gpu/vk/switches.def.

    python -I -B tests/test_dlssg_hudless.py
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
    bridge = (vk / "vk_dlssg_d3d12.cpp").read_text(encoding="utf-8")
    header = (vk / "vk_dlssg_d3d12.h").read_text(encoding="utf-8")
    dlss = (vk / "vk_dlss.cpp").read_text(encoding="utf-8")
    fg = (vk / "vk_framegen.cpp").read_text(encoding="utf-8")
    switches = (vk / "switches.def").read_text(encoding="utf-8")

    # (the switch: on unless set to 0, read once, and in the table)
    wanted = function(bridge, "bool hudless_wanted() {")
    if 'getenv("RX_VK_DLSS_FG_HUDLESS")' not in wanted or "static const bool on" not in wanted \
            or "return !(e && *e && atoi(e) == 0);" not in wanted:
        fail("hudless_wanted: not RX_VK_DLSS_FG_HUDLESS read once, on unless it is 0")
    if "bool hudless_wanted();" not in header or not re.search(r"\n    VkImage hudless = VK_NULL_HANDLE;\n};", header):
        fail("vk_dlssg_d3d12.h: no hudless_wanted, or Inputs has no HUD-less picture (null: a set without one)")
    if not re.search(r"^SW\(RX_VK_DLSS_FG_HUDLESS, kill, bool, ", switches, re.M):
        fail("switches.def: no RX_VK_DLSS_FG_HUDLESS row")

    # (its shared image: as the backbuffer's, made only when wanted, freed with the others)
    images = function(bridge, "bool images(State& s,")
    if "(s.hudless.res != nullptr) == hudless_wanted()" not in images[:images.index("return true;")]:
        fail("images: images made without the HUD-less one (or with it) are kept when the switch says otherwise")
    made = re.search(r"if \(ok && hudless_wanted\(\)\) ok = make_shared\(s, s\.hudless, (\w+), (\w+), w, h, why\);", images)
    color = re.search(r"make_shared\(s, s\.color, (\w+), (\w+), w, h, why\)", images)
    if not made or not color or made.groups() != color.groups():
        fail("images: the HUD-less image is not made as the backbuffer's (its size and formats), only when wanted")
    if "free_shared(s.hudless)" not in function(bridge, "void free_images(State& s) {"):
        fail("free_images: the HUD-less image is not freed with the others")
    hand = function(bridge, "void vk_hand(VkCommandBuffer cmd,")
    if "VkImageMemoryBarrier2 b[kMaxOut + 4];" not in hand:
        fail("vk_hand: no room for four inputs' barriers beside the outputs'")

    # (a set: handed to D3D12 with the other inputs, given as pHudless before the evaluations, written by Vulkan between
    # its acquire and its release, from the set's own picture or the window's)
    frames = function(bridge, "int frames(VkCommandBuffer cmd, const Inputs& in,")
    barrier = frames.find("if (s.hudless.res) d3d12_barrier(s.hudless.res, D3D12_RESOURCE_STATE_COMMON, read, bs);")
    given = frames.find("ep.pHudless = s.hudless.res;")
    evaluate = frames.find("NGX_D3D12_EVALUATE_DLSSG(")
    if evaluate < 0:
        evaluate = frames.find("ep.pOutputInterpFrame = ")
    if not 0 <= barrier < given < evaluate:
        fail("frames: the HUD-less image is not made readable on D3D12 and given as pHudless before NGX's evaluations")
    ins = frames.find("Shared* ins[4] = {&s.color, &s.depth, &s.motion, &s.hudless};")
    count = frames.find("const int ni = s.hudless.res ? 4 : 3;")
    acquire = frames.find("vk_hand(cmd, ins, ni, Hand::Acquire);")
    copy = frames.find("if (s.hudless.res) copy(cmd, in.hudless ? in.hudless : in.color, s.hudless.image, in.w, in.h);")
    release = frames.find("vk_hand(cmd, ins, ni, Hand::Release);")
    if not 0 <= ins < count < acquire < copy < release:
        fail("frames: the HUD-less image is not acquired, written (the set's picture, or the window's when it has none) "
             "and released with the other inputs")
    if "vk_hand(cmd, ins, 3, " in frames:
        fail("frames: a hand-over of the inputs leaves the HUD-less image out")

    # (vk_dlss.cpp: taken only on the D3D12 route, and the set's given to the bridge)
    start = function(dlss, "bool fg_start(Fg& g) {")
    route = start.find("g.d3d12 = true;")
    if route < 0 or "g.hudless = dlssg12::hudless_wanted();" not in start[route:route + 200] \
            or start.count("g.hudless = ") != 1:
        fail("fg_start: the HUD-less picture is not said to be taken on the D3D12 route alone")
    takes = function(dlss, "bool dlss_fg_hudless() {")
    if "fgs().hudless.load(" not in takes or "fg_asked()" not in takes:
        fail("dlss_fg_hudless: not the D3D12 route's answer while DLSS-G is asked for")
    frames_vk = function(dlss, "int dlss_fg_frames(VkCommandBuffer cmd,")
    if "VkImage hudless) {" not in frames_vk[:frames_vk.index("{") + 1]:
        fail("dlss_fg_frames: no HUD-less picture among its arguments")
    branch = function(frames_vk[frames_vk.index("if (g.d3d12) {"):], "if (g.d3d12) {")
    if not re.search(r"dlssg12::frames\(cmd, \{color, w, h, g\.depth\.image, g\.motion\.image, g\.rw, g\.rh, hudless\},", branch):
        fail("dlss_fg_frames: the D3D12 route's set is not given the HUD-less picture")
    if dlss.count("bool dlss_fg_hudless() { return false; }") != 1:
        fail("vk_dlss.cpp: a build without the NGX SDK has no dlss_fg_hudless (false)")

    # (vk_framegen.cpp: the picture copied for DLSS-G as for FSR 3.1, and this present's HUD-less picture or none)
    hud_wanted = function(fg, "bool hud_wanted() {")
    if "fsr3fi::frames_wanted() || dlss_fg_hudless()" not in hud_wanted:
        fail("hud_wanted: not FSR 3.1's interpolation or DLSS-G where it takes the picture before the HUD")
    for name in ("bool hud_source(", "void framegen_hud_before("):
        body = function(fg, name)
        if "!hud_wanted()" not in body or "fsr3fi::frames_wanted()" in body:
            fail("%s is not gated on hud_wanted" % name.strip("("))
    record = function(fg, "bool framegen_record(")
    call = re.search(r"set->made = dlss_fg_frames\(cmd, fg\.frames\[cur\]\.image, fg\.frames\[cur\]\.view, uw, uh, m - 1, "
                     r"outs, views, blend, sequence,\s*hud\.ready \? hud\.hudless\.image : VK_NULL_HANDLE\);", record)
    if not call or not 0 <= record.find("hud_source(cmd, cur, sw, sh, x0, y0, uw, uh, native_pq);") < call.start():
        fail("framegen_record: DLSS-G is not given this present's HUD-less picture (hud_source's, only when it made one)")
    print("DLSS Frame Generation (D3D12): the picture before the HUD shared, given as pHudless and written each set; "
          "RX_VK_DLSS_FG_HUDLESS=0 leaves it out")


if __name__ == "__main__":
    sys.exit(main())
