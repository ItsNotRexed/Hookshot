// (hookshot) DLSS Frame Generation through NGX's D3D12 API, for a Vulkan renderer (vk_dlss.cpp's DLSS-G on GPUs whose NGX
// says no to it on Vulkan). A D3D12 device of its own on the Vulkan device's adapter makes the frames; the inputs and the
// made frames go between the two through shared images, and one shared fence orders the two queues. Windows only, and only
// in a build with NVIDIA's NGX SDK (HOOKSHOT_NGX). Included by vk_dlss.cpp and vk_dlssg_d3d12.cpp alone (NVIDIA's headers).
//
// What it is for: an enabler that serves NGX's D3D12 frame generation on GPUs NVIDIA's runtime turns down (an RTX 30's,
// through a proxy DLL beside the game) does not serve its Vulkan one. RX_VK_DLSS_FG_D3D12=1 / 0 turns the route on or off;
// unset, it is on where the Vulkan answer is no and a dlssg_sm86.ini is in the game folder.
#pragma once

#if defined(HOOKSHOT_NGX) && defined(_WIN32)

#include <string>
#include <vector>

#include "vk_internal.h"
#include "nvsdk_ngx_defs.h"
#include "nvsdk_ngx_params_dlssg.h"

namespace mkwvk::dlssg12 {

/// Whether the D3D12 route is asked for: RX_VK_DLSS_FG_D3D12 (1 on, 0 off), else a dlssg_sm86.ini in game
bool wanted(const std::wstring& game);
/// The device extensions the shared images and fence need (before the device exists)
void device_extensions(std::vector<const char*>& want, const std::vector<VkExtensionProperties>& all);
/// Its D3D12 device on the Vulkan device's adapter, NGX's D3D12 side started with the same project and folders, and NGX's
/// answer for frame generation there. most: the frames it makes between two of the game's (MultiFrameCountMax). why: the
/// reason when not
bool start(const char* project_id, const wchar_t* data_path, const NVSDK_NGX_FeatureCommonInfo* info, unsigned& most,
           std::string& why);

struct Inputs {
    VkImage color;       // (the window's picture, R8G8B8A8_UNORM, w x h, GENERAL)
    uint32_t w, h;
    VkImage depth;       // (R32_SFLOAT, rw x rh, GENERAL)
    VkImage motion;      // (R16G16_SFLOAT, rw x rh, GENERAL)
    uint32_t rw, rh;
    // (the picture before the game's HUD, as color where there is none (vk_framegen.cpp's hud.hudless), or null: a set
    // without one. Only read when hudless_wanted())
    VkImage hudless = VK_NULL_HANDLE;
};
/// Whether a set's HUD-less picture is given to NGX (RX_VK_DLSS_FG_HUDLESS, unset: yes): it then makes the frames from the
/// scene without the HUD and keeps the HUD where the window's picture has it, instead of moving the HUD with the scene behind
/// it. A set without one (Inputs::hudless null) gives the window's picture as both, so what NGX makes its frames from
/// does not change kind from one set to the next
bool hudless_wanted();
/// One set of count made frames: the inputs copied into the shared images in cmd (the frame generation recording), NGX's
/// evaluations recorded on the D3D12 side for submitted() to send, and out[] (GENERAL) written by the copies back that
/// submitted() sends after them. Returns count, or 0 when NGX refused (why says so)
int frames(VkCommandBuffer cmd, const Inputs& in, int count, const VkImage* out, NVSDK_NGX_DLSSG_Opt_Eval_Params& o,
           uint64_t frame_id, std::string& why);
/// The recording frames() recorded into has been submitted (vk_replay.cpp, its queue): the shared fence signalled after it,
/// the D3D12 work sent behind that, and the copies back on the Vulkan queue behind the D3D12 work. A wait past 5 s or a
/// submit that fails drops the set and gives the route up (frames() says no after it, so vk_dlss.cpp turns it off).
/// RX_VK_SHOT_MADE's capture is recorded before this sends the copies back: on this route it shows an earlier set's frame
void submitted();
/// Its feature and shared images let go (both queues idle first), the D3D12 device kept for the next set
void release();
/// Everything let go, for the exit. A set recorded but not yet submitted (the replay is not stopped at the exit) leaves it
/// all to the process's end, as a queue still busy does
void close();
/// Whether its feature or its shared images are made (their memory held)
bool held();
/// Whether a set is recorded and not yet sent: read without a lock, each present (vk_dlss.cpp's dlss_fg_submitted)
bool pending();

}  // namespace mkwvk::dlssg12

#endif
