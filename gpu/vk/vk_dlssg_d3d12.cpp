// (hookshot) DLSS Frame Generation through NGX's D3D12 API for the Vulkan renderer (vk_dlssg_d3d12.h). The order of one set:
//
//   the frame generation recording (Vulkan, dev.queue): the window's picture, depth and motion copied into the shared images
//     (and the picture before the game's HUD, hudless_wanted: what NGX makes the frames from, the HUD kept where it is)
//   an empty submit signalling the shared fence at v_in (its first scope: everything submitted before it)
//   the D3D12 queue: waits for v_in, runs NGX's evaluations (one a made frame), signals v_out
//   the copies back (Vulkan, dev.queue): wait for v_out, copy the shared outputs into the set's frames
//
// A semaphore wait's second scope is every later submission on its queue, so the display thread's blit of a made frame (on
// dev.queue, after framegen_queue) and the next frame's copies into the shared images come after the D3D12 work. The shared
// images rest in D3D12's COMMON state and Vulkan's GENERAL layout between the two.
#include "vk_dlssg_d3d12.h"

#if defined(HOOKSHOT_NGX) && defined(_WIN32)

#include <d3d12.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers_dlssg_d3d.h"
#include "vk_work.h"   // (after the others: the commands recorded into the frame generation recording are counted)

namespace mkwvk::dlssg12 {

namespace {

constexpr int kSlots = 3;     // (D3D12 command lists and Vulkan copy-back buffers in flight)
constexpr int kMaxOut = 8;    // (made frames a set: vk_framegen.cpp's kMaxMult - 1 at most)

template <class T> void drop(T*& p) {
    if (p) p->Release(), p = nullptr;
}

/// An image both APIs see: a D3D12 committed resource, shared, and the same memory imported into a Vulkan image
struct Shared {
    ID3D12Resource* res = nullptr;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    bool fresh = true;   // (its Vulkan layout still UNDEFINED: GENERAL from the first use)
};

struct State {
    bool exts = false;   // (VK_KHR_external_memory_win32 and VK_KHR_external_semaphore_win32 asked for)
    bool started = false, ok = false;
    bool ngx = false;    // (NGX's D3D12 side started on device: shut down with it)
    HMODULE d3d12_dll = nullptr, dxgi_dll = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    uint64_t fence_value = 0;
    ID3D12CommandAllocator* alloc[kSlots]{};
    ID3D12GraphicsCommandList* list[kSlots]{};
    uint64_t list_done[kSlots]{};   // (the fence value its last run signals)
    int slot = 0;
    PFN_vkImportSemaphoreWin32HandleKHR import_sem = nullptr;
    PFN_vkGetMemoryWin32HandlePropertiesKHR handle_props = nullptr;
    VkSemaphore shared_sem = VK_NULL_HANDLE;   // (the D3D12 fence, imported as a timeline semaphore)
    VkCommandPool pool[kSlots]{};
    VkCommandBuffer back[kSlots]{};
    VkSemaphore back_sem = VK_NULL_HANDLE;     // (the copies back's own timeline)
    uint64_t back_value = 0, back_done[kSlots]{};
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* feature = nullptr;
    uint32_t fw = 0, fh = 0, frw = 0, frh = 0;
    Shared color, depth, motion, out[kMaxOut];
    Shared hudless;   // (the picture before the game's HUD, as color: made when hudless_wanted())
    int outs = 0;
    // (the set frames() recorded, sent by submitted(). any_pending is read without vk_dlss.cpp's lock, each present)
    bool pending = false;
    std::atomic<bool> any_pending{false};
    int pending_slot = 0, pending_count = 0;
    VkImage pending_out[kMaxOut]{};
    uint64_t sets = 0;
    // (every 600 sets, its line: the sets given a HUD-less picture of their own, and the CPU time a set took on the
    // replay's thread: its recording, NGX's evaluations within that, and its sending)
    uint64_t counted = 0, with_hudless = 0;
    int64_t record_ns = 0, ngx_ns = 0, send_ns = 0;
};
State& st() {
    static State s;
    return s;
}

int64_t clock_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// The D3D12 queue past value (a CPU wait, 5 s at most). False when it is not: nothing it may still use is reset or freed then,
/// and the route is given up (s.ok). The fence is read again after each wake: a wait that timed out before leaves the
/// auto-reset event set when its value comes late, so a wake alone does not say this value is reached
bool d3d12_wait(State& s, uint64_t value) {
    if (!value || !s.fence || s.fence->GetCompletedValue() >= value) return true;
    const ULONGLONG until = GetTickCount64() + 5000;
    if (FAILED(s.fence->SetEventOnCompletion(value, s.event))) return s.ok = false, false;
    while (s.fence->GetCompletedValue() < value) {
        const ULONGLONG now = GetTickCount64();
        if (now >= until || WaitForSingleObject(s.event, (DWORD)(until - now)) == WAIT_FAILED) {
            if (s.fence->GetCompletedValue() >= value) break;
            logf("vk: DLSS Frame Gen (D3D12): the D3D12 queue did not reach %llu in 5 s: the route is given up",
                 (unsigned long long)value);
            return s.ok = false, false;
        }
    }
    return true;
}
/// The D3D12 queue done with everything sent to it
bool d3d12_idle(State& s) { return d3d12_wait(s, s.fence_value); }

void free_shared(Shared& im) {
    if (im.image) vkDestroyImage(dev.device, im.image, nullptr);
    if (im.mem) vkFreeMemory(dev.device, im.mem, nullptr);
    drop(im.res);
    im = {};
}

bool make_shared(State& s, Shared& im, DXGI_FORMAT dx, VkFormat vk, uint32_t w, uint32_t h, std::string& why) {
    free_shared(im);
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w, rd.Height = h;
    rd.DepthOrArraySize = 1, rd.MipLevels = 1;
    rd.Format = dx;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    HRESULT hr = s.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&im.res));
    if (FAILED(hr)) return why = "a D3D12 image was not made (" + std::to_string((unsigned)hr) + ")", false;
    HANDLE handle = nullptr;
    hr = s.device->CreateSharedHandle(im.res, nullptr, GENERIC_ALL, nullptr, &handle);
    if (FAILED(hr)) return free_shared(im), why = "a D3D12 image could not be shared", false;
    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.pNext = &ext;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = vk;
    ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(dev.device, &ci, nullptr, &im.image) != VK_SUCCESS) {
        CloseHandle(handle);
        return free_shared(im), why = "a shared image was not made on the Vulkan side", false;
    }
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(dev.device, im.image, &req);
    // (the types the handle's memory can be imported as, the driver's answer: device-local first among them)
    uint32_t bits = req.memoryTypeBits;
    if (s.handle_props) {
        VkMemoryWin32HandlePropertiesKHR hp{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        if (s.handle_props(dev.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, handle, &hp) == VK_SUCCESS &&
            (bits & hp.memoryTypeBits))
            bits &= hp.memoryTypeBits;
    }
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < dev.memory.memoryTypeCount && type == UINT32_MAX; i++)
        if ((bits & (1u << i)) && (dev.memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            type = i;
    for (uint32_t i = 0; i < dev.memory.memoryTypeCount && type == UINT32_MAX; i++)
        if (bits & (1u << i)) type = i;
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.image = im.image;
    VkImportMemoryWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
    imp.pNext = &ded;
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    imp.handle = handle;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &imp;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    const VkResult r = type == UINT32_MAX ? VK_ERROR_FEATURE_NOT_PRESENT : vkAllocateMemory(dev.device, &ai, nullptr, &im.mem);
    CloseHandle(handle);   // (an import from a Windows handle does not take it over)
    if (r != VK_SUCCESS) return free_shared(im), why = "a D3D12 image was not imported (" + std::to_string((int)r) + ")", false;
    if (vkBindImageMemory(dev.device, im.image, im.mem, 0) != VK_SUCCESS)
        return free_shared(im), why = "a shared image's memory was not bound", false;
    im.w = w, im.h = h, im.fresh = true;
    return true;
}

void free_images(State& s) {
    free_shared(s.color), free_shared(s.depth), free_shared(s.motion), free_shared(s.hudless);
    for (auto& o : s.out) free_shared(o);
    s.outs = 0;
}

/// Its images at these sizes (both queues idle before any is made again)
bool images(State& s, uint32_t w, uint32_t h, uint32_t rw, uint32_t rh, int count, std::string& why) {
    if (s.color.res && s.color.w == w && s.color.h == h && s.depth.w == rw && s.depth.h == rh && s.outs >= count &&
        (s.hudless.res != nullptr) == hudless_wanted())
        return true;
    if (s.color.res) {
        std::lock_guard qk(dev.present_mu);
        device_wait_idle_locked();
    }
    if (!d3d12_idle(s)) return why = "the D3D12 queue stayed busy", false;
    if (s.feature) NVSDK_NGX_D3D12_ReleaseFeature(s.feature), s.feature = nullptr;
    const int n = std::max(count, s.outs);
    bool ok = make_shared(s, s.color, DXGI_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, w, h, why) &&
              make_shared(s, s.depth, DXGI_FORMAT_R32_FLOAT, VK_FORMAT_R32_SFLOAT, rw, rh, why) &&
              make_shared(s, s.motion, DXGI_FORMAT_R16G16_FLOAT, VK_FORMAT_R16G16_SFLOAT, rw, rh, why);
    if (ok && hudless_wanted()) ok = make_shared(s, s.hudless, DXGI_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, w, h, why);
    for (int k = 0; ok && k < n; k++) ok = make_shared(s, s.out[k], DXGI_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, w, h, why);
    if (!ok) return free_images(s), false;
    s.outs = n;
    return true;
}

void d3d12_barrier(ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to, std::vector<D3D12_RESOURCE_BARRIER>& out) {
    if (from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    out.push_back(b);
}

void vk_full_barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier2 m{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    m.srcStageMask = m.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    m.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    m.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1, di.pMemoryBarriers = &m;
    vkCmdPipelineBarrier2(cmd, &di);
}

/// How a shared image changes hands in a Vulkan command buffer. Between the two APIs each rests in GENERAL, owned by the
/// external API (VK_QUEUE_FAMILY_EXTERNAL): Vulkan acquires it before its copies and releases it after them, so what one
/// API wrote is defined to the other. A fresh image (UNDEFINED, never shared yet) is only made GENERAL on an acquire
enum class Hand { Acquire, Release };
void vk_hand(VkCommandBuffer cmd, Shared* const* ims, int n, Hand hand) {
    VkImageMemoryBarrier2 b[kMaxOut + 4];
    uint32_t nb = 0;
    for (int i = 0; i < n; i++) {
        VkImageMemoryBarrier2& x = b[nb++];
        x = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        x.oldLayout = x.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        if (hand == Hand::Acquire) {
            // (after the semaphore wait or the earlier work: the copies read or write it next)
            x.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            x.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            x.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
            if (ims[i]->fresh) {
                x.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                x.srcQueueFamilyIndex = x.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                ims[i]->fresh = false;
            }
            else x.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL, x.dstQueueFamilyIndex = dev.queue_family;
        }
        else {
            x.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            x.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            x.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;   // (the semaphore signal after it)
            x.srcQueueFamilyIndex = dev.queue_family, x.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        }
        x.image = ims[i]->image;
        x.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    if (!nb) return;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = nb, di.pImageMemoryBarriers = b;
    vkCmdPipelineBarrier2(cmd, &di);
}

void copy(VkCommandBuffer cmd, VkImage from, VkImage to, uint32_t w, uint32_t h) {
    const VkImageCopy c{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
    vkCmdCopyImage(cmd, from, VK_IMAGE_LAYOUT_GENERAL, to, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

/// A command list of its ring, free again (its last run done), reset for recording. Null when its last run did not end
ID3D12GraphicsCommandList* next_list(State& s, int& slot) {
    slot = s.slot;
    s.slot = (s.slot + 1) % kSlots;
    if (!d3d12_wait(s, s.list_done[slot])) return nullptr;
    s.alloc[slot]->Reset();
    s.list[slot]->Reset(s.alloc[slot], nullptr);
    return s.list[slot];
}

/// A list run alone and waited for (the feature's creation)
bool run_now(State& s, int slot) {
    ID3D12CommandList* l = s.list[slot];
    s.queue->ExecuteCommandLists(1, &l);
    s.queue->Signal(s.fence, ++s.fence_value);
    s.list_done[slot] = s.fence_value;
    return d3d12_wait(s, s.fence_value);
}

/// Everything it made let go: at the exit, and when start() fails part way. The Vulkan device runs none of it then
void teardown(State& s) {
    if (s.feature) NVSDK_NGX_D3D12_ReleaseFeature(s.feature), s.feature = nullptr;
    if (s.params) NVSDK_NGX_D3D12_DestroyParameters(s.params), s.params = nullptr;
    if (s.ngx && s.device) NVSDK_NGX_D3D12_Shutdown1(s.device);
    s.ngx = false;
    free_images(s);
    for (int i = 0; i < kSlots; i++) {
        if (s.pool[i]) vkDestroyCommandPool(dev.device, s.pool[i], nullptr), s.pool[i] = VK_NULL_HANDLE;
        s.back[i] = VK_NULL_HANDLE;
        drop(s.list[i]), drop(s.alloc[i]);
    }
    if (s.shared_sem) vkDestroySemaphore(dev.device, s.shared_sem, nullptr), s.shared_sem = VK_NULL_HANDLE;
    if (s.back_sem) vkDestroySemaphore(dev.device, s.back_sem, nullptr), s.back_sem = VK_NULL_HANDLE;
    drop(s.fence), drop(s.queue), drop(s.device);
    if (s.event) CloseHandle(s.event), s.event = nullptr;
    s.ok = false;
}

bool start_on(State& s, const char* project_id, const wchar_t* data_path, const NVSDK_NGX_FeatureCommonInfo* info,
              unsigned& most, std::string& why);

}  // namespace

bool hudless_wanted() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_DLSS_FG_HUDLESS");
        return !(e && *e && atoi(e) == 0);
    }();
    return on;
}

bool wanted(const std::wstring& game) {
    static const int env = [] {
        const char* e = getenv("RX_VK_DLSS_FG_D3D12");
        return e && *e ? atoi(e) : -1;
    }();
    if (env >= 0) return env != 0;
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!game.empty() && fs::exists(fs::path(game) / L"dlssg_sm86.ini", ec)) return true;
    // (the proxy reads its INI beside itself, beside the exe: the exe's folder when it is not the game folder)
    wchar_t exe[32768];
    const DWORD n = GetModuleFileNameW(nullptr, exe, 32768);
    if (!n || n >= 32768) return false;
    return fs::exists(fs::path(std::wstring(exe, n)).parent_path() / L"dlssg_sm86.ini", ec);
}

void device_extensions(std::vector<const char*>& want, const std::vector<VkExtensionProperties>& all) {
    State& s = st();
    bool have = true;
    for (const char* name : {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME}) {
        bool found = false, listed = false;
        for (const auto& e : all) found |= !strcmp(e.extensionName, name);
        for (const char* w : want) listed |= !strcmp(w, name);
        have &= found;
        if (found && !listed) want.push_back(name);
    }
    s.exts = have;
    logf("vk: DLSS Frame Gen (D3D12): device extensions: %s", have ? "external memory and semaphores (Win32)" : "the device lacks them");
}

bool start(const char* project_id, const wchar_t* data_path, const NVSDK_NGX_FeatureCommonInfo* info, unsigned& most,
           std::string& why) {
    State& s = st();
    if (s.started) return why = "tried before", s.ok;
    s.started = true;
    if (start_on(s, project_id, data_path, info, most, why)) return s.ok = true;
    teardown(s);   // (what it made before the no: nothing of it is used)
    return false;
}

namespace {

bool start_on(State& s, const char* project_id, const wchar_t* data_path, const NVSDK_NGX_FeatureCommonInfo* info,
              unsigned& most, std::string& why) {
    if (!s.exts) return why = "the Vulkan device was made without the external memory and semaphore extensions", false;
    // the Vulkan device's adapter, by its LUID
    VkPhysicalDeviceIDProperties idp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    p2.pNext = &idp;
    vkGetPhysicalDeviceProperties2(dev.physical, &p2);
    if (!idp.deviceLUIDValid) return why = "the Vulkan device has no LUID", false;
    LUID luid;
    static_assert(sizeof luid == VK_LUID_SIZE);
    std::memcpy(&luid, idp.deviceLUID, sizeof luid);
    s.d3d12_dll = LoadLibraryW(L"d3d12.dll");
    s.dxgi_dll = LoadLibraryW(L"dxgi.dll");
    using CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
    const auto create_device = s.d3d12_dll ? (CreateDevice)(void*)GetProcAddress(s.d3d12_dll, "D3D12CreateDevice") : nullptr;
    const auto create_factory = s.dxgi_dll ? (CreateFactory)(void*)GetProcAddress(s.dxgi_dll, "CreateDXGIFactory1") : nullptr;
    if (!create_device || !create_factory) return why = "no D3D12 on this system", false;
    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    if (FAILED(create_factory(IID_PPV_ARGS(&factory)))) return why = "no DXGI factory", false;
    const HRESULT ha = factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
    drop(factory);
    if (FAILED(ha)) return why = "DXGI has no adapter with the Vulkan device's LUID", false;
    const HRESULT hd = create_device(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&s.device));
    drop(adapter);
    if (FAILED(hd)) return why = "no D3D12 device on the Vulkan device's adapter", false;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(s.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&s.queue)))) return why = "no D3D12 queue", false;
    if (FAILED(s.device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&s.fence)))) return why = "no shared D3D12 fence", false;
    s.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!s.event) return why = "no event for the fence", false;
    for (int i = 0; i < kSlots; i++) {
        if (FAILED(s.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.alloc[i]))) ||
            FAILED(s.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.alloc[i], nullptr, IID_PPV_ARGS(&s.list[i]))))
            return why = "no D3D12 command lists", false;
        s.list[i]->Close();
    }
    // the fence as a Vulkan timeline semaphore
    s.import_sem = (PFN_vkImportSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(dev.device, "vkImportSemaphoreWin32HandleKHR");
    if (!s.import_sem) return why = "no vkImportSemaphoreWin32HandleKHR", false;
    s.handle_props = (PFN_vkGetMemoryWin32HandlePropertiesKHR)vkGetDeviceProcAddr(dev.device, "vkGetMemoryWin32HandlePropertiesKHR");
    VkSemaphoreTypeCreateInfo tci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    sci.pNext = &tci;
    if (vkCreateSemaphore(dev.device, &sci, nullptr, &s.shared_sem) != VK_SUCCESS ||
        vkCreateSemaphore(dev.device, &sci, nullptr, &s.back_sem) != VK_SUCCESS)
        return why = "no Vulkan timeline semaphores", false;
    HANDLE fh = nullptr;
    if (FAILED(s.device->CreateSharedHandle(s.fence, nullptr, GENERIC_ALL, nullptr, &fh))) return why = "the fence could not be shared", false;
    VkImportSemaphoreWin32HandleInfoKHR isi{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
    isi.semaphore = s.shared_sem;
    isi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    isi.handle = fh;
    const VkResult ri = s.import_sem(dev.device, &isi);
    CloseHandle(fh);
    if (ri != VK_SUCCESS) return why = "the D3D12 fence was not imported (" + std::to_string((int)ri) + ")", false;
    for (int i = 0; i < kSlots; i++) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pci.queueFamilyIndex = dev.queue_family;
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        if (vkCreateCommandPool(dev.device, &pci, nullptr, &s.pool[i]) != VK_SUCCESS ||
            (cai.commandPool = s.pool[i], vkAllocateCommandBuffers(dev.device, &cai, &s.back[i])) != VK_SUCCESS)
            return why = "no Vulkan command buffers", false;
    }
    // NGX's D3D12 side on that device, with the Vulkan side's project and folders
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init_with_ProjectID(project_id, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", data_path, s.device,
                                                             info, NVSDK_NGX_Version_API);
    if (NVSDK_NGX_FAILED(r)) return why = "NGX's D3D12 side did not start (" + std::to_string((unsigned)r) + ")", false;
    s.ngx = true;
    NVSDK_NGX_Parameter* caps = nullptr;
    if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_GetCapabilityParameters(&caps)) || !caps) return why = "NGX's D3D12 side has no capabilities", false;
    int available = 0, init = 0;
    unsigned mfc = 0;
    NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_FrameGeneration_Available, &available);
    NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &init);
    NVSDK_NGX_Parameter_GetUI(caps, NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &mfc);
    if (!available) {
        char b[160];
        snprintf(b, sizeof b, "NGX's D3D12 side says no to frame generation (%#x): is dlssg_sm86's proxy beside the exe?", (unsigned)init);
        return why = b, false;
    }
    if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_AllocateParameters(&s.params)) || !s.params) return why = "no D3D12 parameter block", false;
    most = mfc ? std::min<unsigned>(mfc, kMaxOut) : 1;
    char adapter_name[64];
    snprintf(adapter_name, sizeof adapter_name, "%08lx:%08lx", (unsigned long)luid.HighPart, (unsigned long)luid.LowPart);
    logf("vk: DLSS Frame Gen (D3D12): a D3D12 device on the Vulkan device's adapter (LUID %s), NGX's D3D12 frame generation "
         "available, up to %u made frames between two of the game's", adapter_name, most);
    return true;
}

}  // namespace

int frames(VkCommandBuffer cmd, const Inputs& in, int count, const VkImage* out, NVSDK_NGX_DLSSG_Opt_Eval_Params& o,
           uint64_t frame_id, std::string& why) {
    State& s = st();
    if (!s.ok) return why = s.started ? "given up" : "not started", 0;
    if (count < 1 || count > kMaxOut) return why = "too many frames a set", 0;
    const int64_t t0 = clock_ns();
    if (s.pending) {   // (a set recorded and never sent: dropped, so the lists and buffers do not run twice)
        s.pending = false;
        logf("vk: DLSS Frame Gen (D3D12): a set was recorded but not sent (dropped)");
    }
    if (!images(s, in.w, in.h, in.rw, in.rh, count, why)) return 0;
    // the feature, for this size (made on a list of its own, run and waited for)
    if (s.feature && (s.fw != in.w || s.fh != in.h || s.frw != in.rw || s.frh != in.rh)) {
        if (!d3d12_idle(s)) return why = "the D3D12 queue stayed busy", 0;
        NVSDK_NGX_D3D12_ReleaseFeature(s.feature), s.feature = nullptr;
    }
    bool made = false;
    if (!s.feature) {
        int slot = 0;
        ID3D12GraphicsCommandList* l = next_list(s, slot);
        if (!l) return why = "the D3D12 queue stayed busy", 0;
        NVSDK_NGX_DLSSG_Create_Params cp{};
        cp.Width = in.w, cp.Height = in.h;
        cp.NativeBackbufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        cp.RenderWidth = in.rw, cp.RenderHeight = in.rh;
        NVSDK_NGX_Parameter_SetUI(s.params, NVSDK_NGX_DLSSG_Parameter_Width, in.w);
        NVSDK_NGX_Parameter_SetUI(s.params, NVSDK_NGX_DLSSG_Parameter_Height, in.h);
        NVSDK_NGX_Parameter_SetUI(s.params, NVSDK_NGX_DLSSG_Parameter_InternalWidth, in.rw);
        NVSDK_NGX_Parameter_SetUI(s.params, NVSDK_NGX_DLSSG_Parameter_InternalHeight, in.rh);
        NVSDK_NGX_Parameter_SetUI(s.params, NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u);
        const NVSDK_NGX_Result r = NGX_D3D12_CREATE_DLSSG(l, 1, 1, &s.feature, s.params, &cp);
        l->Close();
        if (!run_now(s, slot)) return why = "the D3D12 feature's creation did not end", 0;
        if (NVSDK_NGX_FAILED(r) || !s.feature) {
            s.feature = nullptr;
            char b[96];
            snprintf(b, sizeof b, "the D3D12 feature was not made for %ux%u (%#x)", in.w, in.h, (unsigned)r);
            return why = b, 0;
        }
        s.fw = in.w, s.fh = in.h, s.frw = in.rw, s.frh = in.rh;
        made = true;
        logf("vk: DLSS Frame Gen (D3D12): feature made for %ux%u from %ux%u inputs, %d made frame(s) a set", in.w, in.h, in.rw,
             in.rh, count);
    }
    if (made) o.reset = true;
    // the D3D12 list: NGX's evaluations, one a made frame
    int slot = 0;
    ID3D12GraphicsCommandList* l = next_list(s, slot);
    if (!l) return why = "the D3D12 queue stayed busy", 0;
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    std::vector<D3D12_RESOURCE_BARRIER> bs;
    for (Shared* im : {&s.color, &s.depth, &s.motion}) d3d12_barrier(im->res, D3D12_RESOURCE_STATE_COMMON, read, bs);
    if (s.hudless.res) d3d12_barrier(s.hudless.res, D3D12_RESOURCE_STATE_COMMON, read, bs);
    for (int k = 0; k < count; k++) d3d12_barrier(s.out[k].res, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, bs);
    l->ResourceBarrier((UINT)bs.size(), bs.data());
    NVSDK_NGX_D3D12_DLSSG_Eval_Params ep{};
    ep.pBackbuffer = s.color.res, ep.pDepth = s.depth.res, ep.pMVecs = s.motion.res;
    // (the scene's colour before the HUD, the same as the backbuffer wherever there is none (nvsdk_ngx_defs_dlssg.h): NGX
    // makes the frames from it and finds the HUD as what the backbuffer has over it. Given every set once it is given at all)
    ep.pHudless = s.hudless.res;
    NVSDK_NGX_Parameter_SetULL(s.params, NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frame_id);
    o.multiFrameCount = (unsigned)count;
    const int64_t t_ngx = clock_ns();
    for (int k = 1; k <= count; k++) {
        ep.pOutputInterpFrame = s.out[k - 1].res;
        o.multiFrameIndex = (unsigned)k;
        const NVSDK_NGX_Result r = NGX_D3D12_EVALUATE_DLSSG(l, s.feature, s.params, &ep, &o);
        if (NVSDK_NGX_FAILED(r)) {
            l->Close();   // (never run: the slot's last run is still what list_done says)
            char b[96];
            snprintf(b, sizeof b, "frame %d of %d was refused (%#x)", k, count, (unsigned)r);
            return why = b, 0;
        }
    }
    s.ngx_ns += clock_ns() - t_ngx;
    for (auto& b : bs) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    l->ResourceBarrier((UINT)bs.size(), bs.data());
    if (FAILED(l->Close())) return why = "the D3D12 list did not close", 0;
    // the Vulkan side, in the frame generation recording: the inputs into the shared images
    ::mkwvk::rec::boundary(::mkwvk::rec::B_DIRECT);
    Shared* ins[4] = {&s.color, &s.depth, &s.motion, &s.hudless};
    const int ni = s.hudless.res ? 4 : 3;
    Shared* fresh_outs[kMaxOut];   // (outputs never shared yet: made GENERAL and handed to D3D12 here, before its first write)
    int nf = 0;
    for (int k = 0; k < count; k++)
        if (s.out[k].fresh) fresh_outs[nf++] = &s.out[k];
    vk_full_barrier(cmd);
    vk_hand(cmd, ins, ni, Hand::Acquire);
    vk_hand(cmd, fresh_outs, nf, Hand::Acquire);
    copy(cmd, in.color, s.color.image, in.w, in.h);
    copy(cmd, in.depth, s.depth.image, in.rw, in.rh);
    copy(cmd, in.motion, s.motion.image, in.rw, in.rh);
    // (a set with no HUD-less picture of its own: the window's picture as both, no HUD found in it)
    if (s.hudless.res) copy(cmd, in.hudless ? in.hudless : in.color, s.hudless.image, in.w, in.h);
    vk_hand(cmd, ins, ni, Hand::Release);
    vk_hand(cmd, fresh_outs, nf, Hand::Release);
    vk_full_barrier(cmd);
    s.pending = true;
    s.any_pending.store(true, std::memory_order_relaxed);
    s.pending_slot = slot;
    s.pending_count = count;
    for (int k = 0; k < count; k++) s.pending_out[k] = out[k];
    if (!s.sets++)
        logf("vk: DLSS Frame Gen (D3D12): the first set recorded (%d made frame(s)%s)", count,
             s.hudless.res ? ", the picture before the HUD given with it" : "");
    s.with_hudless += s.hudless.res && in.hudless;
    s.record_ns += clock_ns() - t0;
    if (++s.counted == 600) {
        logf("vk: DLSS Frame Gen (D3D12): of the last 600 sets %llu had the picture before the HUD; a set took %.3f ms of the "
             "replay's CPU to record (NGX's evaluations %.3f ms of it) and %.3f ms to send",
             (unsigned long long)s.with_hudless, (double)s.record_ns / 6e8, (double)s.ngx_ns / 6e8, (double)s.send_ns / 6e8);
        s.counted = s.with_hudless = 0, s.record_ns = s.ngx_ns = s.send_ns = 0;
    }
    return count;
}

void submitted() {
    State& s = st();
    if (!s.pending) return;
    s.pending = false;
    s.any_pending.store(false, std::memory_order_relaxed);
    // (a set not sent leaves its frames as they were: the route is given up then, frames() says no from the next set)
    const auto drop_set = [&](const char* what, int r) {
        logf("vk: DLSS Frame Gen (D3D12): %s (%d): this set not made, the route is given up", what, r);
        s.ok = false;
    };
    if (!s.ok) return drop_set("given up while the set was recorded", 0);
    const int64_t t0 = clock_ns();
    const int slot = s.pending_slot;
    // the copies back, recorded first (their buffer free again: its last run done)
    if (s.back_done[slot]) {
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1, wi.pSemaphores = &s.back_sem, wi.pValues = &s.back_done[slot];
        if (const VkResult r = vkWaitSemaphores(dev.device, &wi, 5000000000ull); r != VK_SUCCESS)
            return drop_set("the copies back three sets ago did not end in 5 s", (int)r);
    }
    vkResetCommandPool(dev.device, s.pool[slot], 0);
    VkCommandBuffer cb = s.back[slot];
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    Shared* outs[kMaxOut];
    for (int k = 0; k < s.pending_count; k++) outs[k] = &s.out[k];
    vk_full_barrier(cb);   // (the set's frames: their earlier reads and writes done before the copies write them)
    vk_hand(cb, outs, s.pending_count, Hand::Acquire);
    for (int k = 0; k < s.pending_count; k++) copy(cb, s.out[k].image, s.pending_out[k], s.out[k].w, s.out[k].h);
    vk_hand(cb, outs, s.pending_count, Hand::Release);
    vk_full_barrier(cb);
    vkEndCommandBuffer(cb);
    std::lock_guard qk(dev.present_mu);
    queue_flush_locked();   // (held submits first: the signal below is after them)
    const uint64_t v_in = s.fence_value + 1;
    {
        VkSemaphoreSubmitInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        sig.semaphore = s.shared_sem, sig.value = v_in, sig.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.signalSemaphoreInfoCount = 1, si.pSignalSemaphoreInfos = &sig;
        // (not sent: D3D12 would wait for v_in for ever, and the device's idle with it)
        if (const VkResult r = vkQueueSubmit2(dev.queue, 1, &si, VK_NULL_HANDLE); r != VK_SUCCESS)
            return drop_set("the shared fence's signal was not submitted", (int)r);
    }
    s.fence_value = v_in;
    s.queue->Wait(s.fence, v_in);
    ID3D12CommandList* l = s.list[slot];
    s.queue->ExecuteCommandLists(1, &l);
    const uint64_t v_out = ++s.fence_value;
    s.queue->Signal(s.fence, v_out);
    s.list_done[slot] = v_out;
    {
        VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        wait.semaphore = s.shared_sem, wait.value = v_out, wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSemaphoreSubmitInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        sig.semaphore = s.back_sem, sig.value = ++s.back_value, sig.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbi.commandBuffer = cb;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.waitSemaphoreInfoCount = 1, si.pWaitSemaphoreInfos = &wait;
        si.commandBufferInfoCount = 1, si.pCommandBufferInfos = &cbi;
        si.signalSemaphoreInfoCount = 1, si.pSignalSemaphoreInfos = &sig;
        if (const VkResult r = vkQueueSubmit2(dev.queue, 1, &si, VK_NULL_HANDLE); r != VK_SUCCESS) {
            s.back_value--;
            return drop_set("the copies back were not submitted", (int)r);
        }
        s.back_done[slot] = s.back_value;
    }
    s.send_ns += clock_ns() - t0;
}

void release() {
    State& s = st();
    if (!s.feature && !s.color.res) return;
    if (s.pending) return;   // (a recording not yet submitted copies into its images: kept until the next release)
    if (!d3d12_idle(s)) return;   // (still in use there: kept, the route given up)
    if (s.feature) NVSDK_NGX_D3D12_ReleaseFeature(s.feature), s.feature = nullptr;
    s.fw = s.fh = s.frw = s.frh = 0;
    free_images(s);   // (the Vulkan side is idle: fg_release; made again at the next set)
}

void close() {
    State& s = st();
    if (!s.started) return;
    // (a set recorded and not yet submitted: the replay's recording, not stopped at the exit, still copies into the shared
    // images. Freed now, they would be written after; left to the process's end instead, as a busy queue is, dlss_fg_close)
    if (s.pending) return logf("vk: DLSS Frame Gen (D3D12): a set was in flight at the exit: left to the process's end");
    if (!d3d12_idle(s)) return logf("vk: DLSS Frame Gen (D3D12): its queue stayed busy at the exit: left to the process's end");
    teardown(s);   // (the Vulkan side is idle already: dlss_fg_close)
    logf("vk: DLSS Frame Gen (D3D12): let go for the exit");
}

bool held() { return st().feature != nullptr || st().color.res != nullptr; }

bool pending() { return st().any_pending.load(std::memory_order_relaxed); }

}  // namespace mkwvk::dlssg12

#endif
