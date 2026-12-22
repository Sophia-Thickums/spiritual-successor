#define _GNU_SOURCE
// spirit_offload — present-time Vulkan layer for the frame-offload experiment (2026-12-22).
//
// The question (Opus 5.6, 2026-12-22): can a finished frame from the game's GPU (RX 9070 XT) be
// copied to a spare card (Arc B580) cheaply enough that frame generation there is worth doing?
// The go/no-go numbers: copy cost < 0.71 ms/frame on the render card; p99 transfer + generation
// < 6.25 ms; the dma-buf import must actually work (host-memory fallback otherwise).
//
// This layer answers the first half with a measurement, not an argument:
//   * hooks vkQueuePresentKHR (below every Vulkan app: native, DXVK/vkd3d-Proton)
//   * copies the presented swapchain image into a linear, dma-buf-exportable VkBuffer on the
//     render GPU, with GPU timestamps around the copy (VK_QUERY_TYPE_TIMESTAMP)
//   * does NOT block the game: the fence is checked on the NEXT present (a frame later)
//   * writes a stats line every N presents and on exit
//
// Env:
//   SPIRIT_OFFLOAD=0          -> inert (default when the layer is loaded via VK_INSTANCE_LAYERS: active)
//   SPIRIT_OFFLOAD_REPORT=N   -> print a stats line every N presents (default 120)
//   SPIRIT_OFFLOAD_DEBUG=1    -> verbose one-off diagnostics
//   SPIRIT_OFFLOAD_LOG=path   -> also append stats to this file
//
// Enable:
//   VK_LAYER_PATH=$PWD VK_INSTANCE_LAYERS=VK_LAYER_SPIRIT_offload SPIRIT_OFFLOAD=1 <game>

#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include "worker_spv.h"
#include "interp_spv.h"
#include <sys/un.h>
#include <cerrno>

namespace {

static const char* TAG = "[spirit-offload]";

double now_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) * 1000.0 + double(ts.tv_nsec) / 1e6;
}

// ---- the Arc B580 worker (separate process) over a Unix socket ------------------------------
const uint32_t OFF_MAGIC = 0x534F4646u;
struct OffMsg { uint32_t magic, type, a, b; uint64_t c; };
struct OffReply { uint32_t magic, seq, ok, pad; double ms; };
int g_sock = -1;
bool g_sock_tried = false;
uint32_t g_seq = 0;

int worker_connect() {
    const char* path = std::getenv("SPIRIT_OFFLOAD_SOCK");
    if (!path || !*path) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    std::strncpy(sa.sun_path, path, sizeof(sa.sun_path) - 1);
    if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0) { close(fd); return -1; }
    return fd;
}

bool send_msg_fd(int sock, const OffMsg& m, int fd) {
    struct iovec iov{const_cast<OffMsg*>(&m), sizeof(m)};
    char cbuf[CMSG_SPACE(sizeof(int))];
    std::memset(cbuf, 0, sizeof(cbuf));
    struct msghdr hdr{};
    hdr.msg_iov = &iov; hdr.msg_iovlen = 1;
    hdr.msg_control = cbuf; hdr.msg_controllen = sizeof(cbuf);
    struct cmsghdr* c = CMSG_FIRSTHDR(&hdr);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(c), &fd, sizeof(int));
    return sendmsg(sock, &hdr, MSG_NOSIGNAL) == (ssize_t)sizeof(m);
}

bool send_msg(int sock, const OffMsg& m) {
    return send(sock, &m, sizeof(m), MSG_NOSIGNAL) == (ssize_t)sizeof(m);
}

bool g_active = true;   // the layer is only loaded because someone asked for it
bool g_framegen = false; // generate in-between frames on the B580 and present them
// ---------------- frame generation prototype: interp on the B580 + an own swapchain to present it ----
// Per present: copy the app's frame into host slot[cur], present the real frame, then (if there is a
// previous frame) dispatch the interpolator on the B580 (interp.comp: 8x8 block SAD -> half-motion
// blend) and present the result through a second VkSwapchainKHR on the same surface.
struct FgState {
    void* ptr[3] = {nullptr, nullptr, nullptr};
    VkBuffer abd[3] = {};
    VkDeviceMemory amem[3] = {};
    VkBuffer ib[3] = {};
    VkDeviceMemory imem[3] = {};
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet dset = VK_NULL_HANDLE;
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkImage imgs[8] = {};
    uint32_t nimgs = 0;
    VkSemaphore sem_acq = VK_NULL_HANDLE;
    VkSemaphore sem_sig = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    int cur = 0;
    bool have_prev = false;
    bool ready = false, failed = false, sc_ok = false;
    uint64_t gens = 0;
    double interp_sum = 0.0, interp_max = 0.0;
    double gpu_sum = 0.0, gpu_max = 0.0;
    float ts_period = 0.0f;
};
FgState g_fg;

uint64_t g_report_every = 120;
bool g_debug = false;
FILE* g_log = nullptr;

struct ExpBuf {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    int fd = -1;
    VkDeviceSize size = 0;
    uint32_t width = 0, height = 0;
};

struct DeviceState {
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;

    std::unordered_map<VkSwapchainKHR, VkSwapchainCreateInfoKHR> chains;
    std::unordered_map<VkSwapchainKHR, ExpBuf> bufs;

    VkQueue queue = VK_NULL_HANDLE;   // the queue our last submit went to
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkQueryPool qpool = VK_NULL_HANDLE;
    float ts_period = 0.0f;
    bool pending = false;

    uint64_t frames = 0;
    uint64_t copies = 0;
    uint64_t copy_fail = 0;
    double copy_ms_sum = 0.0, copy_ms_max = 0.0;
    std::vector<double> copy_samples;   // for p50/p99
    double frame_ms_sum = 0.0;
    double last_present = 0.0;
    uint64_t worker_n = 0;
    double worker_ms_sum = 0.0, worker_ms_max = 0.0;
    uint64_t frame_n = 0;
    bool broken = false;
    bool said_no_swapchain = false;
    bool said_bad_format = false;
};

std::mutex g_lock;
std::unordered_map<VkInstance, PFN_vkGetInstanceProcAddr> g_instance_next;
std::unordered_map<VkDevice, DeviceState*> g_devices;
std::unordered_map<VkDevice, PFN_vkQueuePresentKHR> g_present_next;
std::unordered_map<VkQueue, DeviceState*> g_queue_owner;   // which device a queue came from
std::unordered_map<VkQueue, uint32_t> g_queue_family;
std::unordered_map<VkSwapchainKHR, VkSwapchainCreateInfoKHR> g_swapchains;  // DXVK may skip the device hook
PFN_vkGetInstanceProcAddr g_next_gipa = nullptr;
VkInstance g_instance = VK_NULL_HANDLE;

VkLayerInstanceCreateInfo* instance_chain(const VkInstanceCreateInfo* ci, VkLayerFunction fn) {
    auto* info = reinterpret_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(ci->pNext));
    while (info && !(info->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && info->function == fn))
        info = reinterpret_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(info->pNext));
    return info;
}

VkLayerDeviceCreateInfo* device_chain(const VkDeviceCreateInfo* ci, VkLayerFunction fn) {
    auto* info = reinterpret_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(ci->pNext));
    while (info && !(info->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && info->function == fn))
        info = reinterpret_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(info->pNext));
    return info;
}

template <typename T> T dev_fn(DeviceState* st, const char* name) {
    return reinterpret_cast<T>(st->gdpa(st->dev, name));
}
template <typename T> T inst_fn(const char* name) {
    return reinterpret_cast<T>(g_next_gipa ? g_next_gipa(g_instance, name) : nullptr);
}

void stat_line(DeviceState* st, const char* why) {
    // Summary numbers: mean and worst copy time, and the frame interval average.
    double mean = st->copy_ms_sum / double(st->copies ? st->copies : 1);
    double p99 = 0.0, p50 = 0.0;
    if (!st->copy_samples.empty()) {
        std::vector<double> s = st->copy_samples;
        size_t i50 = s.size() * 50 / 100, i99 = s.size() * 99 / 100;
        if (i99 >= s.size()) i99 = s.size() - 1;
        std::nth_element(s.begin(), s.begin() + i50, s.end()); p50 = s[i50];
        std::nth_element(s.begin(), s.begin() + i99, s.end()); p99 = s[i99];
    }
    double favg = st->frame_n ? st->frame_ms_sum / double(st->frame_n) : 0.0;
    char line[640];
    int off = std::snprintf(line, sizeof(line),
                  "%s %s frames=%llu copies=%llu copy_ms mean=%.3f p50=%.3f p99=%.3f max=%.3f | frame_ms avg=%.2f (%.1f fps)",
                  TAG, why, (unsigned long long)st->frames, (unsigned long long)st->copies,
                  mean, p50, p99, st->copy_ms_max, favg, favg > 0.0 ? 1000.0 / favg : 0.0);
    if (g_fg.gens && off > 0 && off < (int)sizeof(line))
        off += std::snprintf(line + off, sizeof(line) - off, " | gen n=%llu interp_ms avg=%.2f max=%.2f gpu_ms avg=%.2f max=%.2f",
                             (unsigned long long)g_fg.gens, g_fg.interp_sum / double(g_fg.gens), g_fg.interp_max,
                             g_fg.gpu_sum / double(g_fg.gens), g_fg.gpu_max);
    if (st->worker_n && off > 0 && off < (int)sizeof(line))
        std::snprintf(line + off, sizeof(line) - off, " | worker_ms avg=%.3f max=%.3f n=%llu",
                      st->worker_ms_sum / double(st->worker_n), st->worker_ms_max,
                      (unsigned long long)st->worker_n);
    std::fprintf(stderr, "%s\n", line);
    if (g_log) { std::fprintf(g_log, "%s\n", line); std::fflush(g_log); }
}

void report_if_due(DeviceState* st) {
    if (g_report_every && st->frames % g_report_every == 0) stat_line(st, "report");
}

// ---- the Arc B580, in-process (2026-12-22) ---------------------------------------------------------
// dma-buf worker path: ANV import binds but GPU use -> device lost. memfd host-ptr path: RADV refuses
// shmem userptr (EPERM). Working shape (measured 3.44 ms total): one process, one posix_memalign
// buffer imported into both GPUs as VK_EXT_external_memory_host memory — no socket, no fd passing.
struct Arc {
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t qf = UINT32_MAX;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkQueryPool qpool = VK_NULL_HANDLE;
    float ts_period = 0.0f;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBuffer outb = VK_NULL_HANDLE;
    VkDeviceMemory outmem = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet dset = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    uint32_t groups = 0;
    bool have_buf = false, pending = false;
};
Arc g_arc;

template <typename T> T arc_fn(const char* name) {
    return reinterpret_cast<T>(g_arc.gdpa ? g_arc.gdpa(g_arc.dev, name) : nullptr);
}

bool arc_init() {
    if (g_arc.dev) return true;
    if (!g_next_gipa) return false;

    // Hide the app's pin and layer list from the loader while we open our own instance.
    std::string pin, layers;
    bool had_pin = false, had_layers = false;
    if (const char* v = std::getenv("MESA_VK_DEVICE_SELECT")) { had_pin = true; pin = v; unsetenv("MESA_VK_DEVICE_SELECT"); }
    if (const char* v = std::getenv("VK_INSTANCE_LAYERS")) { had_layers = true; layers = v; unsetenv("VK_INSTANCE_LAYERS"); }

    if (g_debug) std::fprintf(stderr, "%s arc: creating private instance...\n", TAG);
    // Call the loader's own vkCreateInstance (through libvulkan) — the layer-chain GIPA pointer with a
    // NULL instance aborts inside the loader on this build (2026-12-22).
    PFN_vkCreateInstance pfnCreateInstance = nullptr;
    void* vk_so = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD);
    if (!vk_so) vk_so = dlopen("libvulkan.so.1", RTLD_NOW);
    if (vk_so) pfnCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(dlsym(vk_so, "vkCreateInstance"));
    if (!pfnCreateInstance)
        pfnCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(g_next_gipa(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "spirit-offload-arc";
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkResult r = pfnCreateInstance ? pfnCreateInstance(&ici, nullptr, &g_arc.inst) : VK_ERROR_INITIALIZATION_FAILED;
    if (g_debug) std::fprintf(stderr, "%s arc: private instance r=%d\n", TAG, (int)r);

    if (had_pin) setenv("MESA_VK_DEVICE_SELECT", pin.c_str(), 1);
    if (had_layers) setenv("VK_INSTANCE_LAYERS", layers.c_str(), 1);
    if (r != VK_SUCCESS) {
        std::fprintf(stderr, "%s arc: private instance failed (%d)\n", TAG, (int)r);
        g_arc.inst = VK_NULL_HANDLE;
        return false;
    }

    auto loader_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(vk_so, "vkGetInstanceProcAddr"));
    if (!loader_gipa) loader_gipa = g_next_gipa;
    auto enum_pd = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(loader_gipa(g_arc.inst, "vkEnumeratePhysicalDevices"));
    auto get_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(loader_gipa(g_arc.inst, "vkGetPhysicalDeviceProperties"));
    auto get_qf = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(loader_gipa(g_arc.inst, "vkGetPhysicalDeviceQueueFamilyProperties"));
    auto create_dev = reinterpret_cast<PFN_vkCreateDevice>(loader_gipa(g_arc.inst, "vkCreateDevice"));
    auto get_dev_pa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(loader_gipa(g_arc.inst, "vkGetDeviceProcAddr"));
    if (!enum_pd || !get_props || !get_qf || !create_dev || !get_dev_pa) return false;

    if (g_debug) std::fprintf(stderr, "%s arc: enumerating...\n", TAG);
    uint32_t n = 0;
    enum_pd(g_arc.inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    enum_pd(g_arc.inst, &n, pds.data());
    for (auto p : pds) {
        VkPhysicalDeviceProperties pr{};
        get_props(p, &pr);
        if (pr.vendorID == 0x8086) { g_arc.phys = p; break; }
    }
    if (!g_arc.phys) { std::fprintf(stderr, "%s arc: no Intel GPU in private instance\n", TAG); return false; }

    uint32_t nq = 0;
    get_qf(g_arc.phys, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq);
    get_qf(g_arc.phys, &nq, qf.data());
    for (uint32_t i = 0; i < nq; ++i) if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { g_arc.qf = i; break; }
    if (g_arc.qf == UINT32_MAX) return false;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = g_arc.qf; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    const char* exts[] = {"VK_EXT_external_memory_host"};
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = 1; di.ppEnabledExtensionNames = exts;
    if (g_debug) std::fprintf(stderr, "%s arc: creating Intel device...\n", TAG);
    r = create_dev(g_arc.phys, &di, nullptr, &g_arc.dev);
    if (g_debug) std::fprintf(stderr, "%s arc: Intel device r=%d\n", TAG, (int)r);
    if (r != VK_SUCCESS) { std::fprintf(stderr, "%s arc: vkCreateDevice failed (%d)\n", TAG, (int)r); g_arc.dev = VK_NULL_HANDLE; return false; }

    g_arc.gdpa = get_dev_pa;
    auto getq = arc_fn<PFN_vkGetDeviceQueue>("vkGetDeviceQueue");
    if (!getq) return false;
    getq(g_arc.dev, g_arc.qf, 0, &g_arc.queue);
    if (g_debug) {
        VkPhysicalDeviceProperties pr{};
        get_props(g_arc.phys, &pr);
        std::fprintf(stderr, "%s arc ready: %s\n", TAG, pr.deviceName);
    }
    return true;
}

bool arc_bind_buffer(void* ptr, VkDeviceSize size) {
    if (!arc_init()) return false;
    if (g_arc.have_buf) return true;

    auto create_buffer = arc_fn<PFN_vkCreateBuffer>("vkCreateBuffer");
    auto get_reqs = arc_fn<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements");
    auto allocate = arc_fn<PFN_vkAllocateMemory>("vkAllocateMemory");
    auto bind = arc_fn<PFN_vkBindBufferMemory>("vkBindBufferMemory");
    auto ghp = arc_fn<PFN_vkGetMemoryHostPointerPropertiesEXT>("vkGetMemoryHostPointerPropertiesEXT");
    void* vk_so2 = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD);
    auto lgipa2 = reinterpret_cast<PFN_vkGetInstanceProcAddr>(vk_so2 ? dlsym(vk_so2, "vkGetInstanceProcAddr") : nullptr);
    if (!lgipa2) lgipa2 = g_next_gipa;
    auto get_phys_mem = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(lgipa2(g_arc.inst, "vkGetPhysicalDeviceMemoryProperties"));
    auto get_phys_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(lgipa2(g_arc.inst, "vkGetPhysicalDeviceProperties"));
    if (!create_buffer || !get_reqs || !allocate || !bind || !ghp || !get_phys_mem || !get_phys_props) return false;

    VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (ghp(g_arc.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hpp) != VK_SUCCESS) return false;

    VkExternalMemoryBufferCreateInfo exti{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    exti.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.pNext = &exti;
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (create_buffer(g_arc.dev, &bci, nullptr, &g_arc.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    get_reqs(g_arc.dev, g_arc.buf, &req);

    VkPhysicalDeviceMemoryProperties mp{};
    get_phys_mem(g_arc.phys, &mp);
    uint32_t chosen = UINT32_MAX;
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) || !(hpp.memoryTypeBits & (1u << i))) continue;
        VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        imp.pHostPointer = ptr;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &imp;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = i;
        r = allocate(g_arc.dev, &mai, nullptr, &g_arc.mem);
        if (r == VK_SUCCESS) { chosen = i; break; }
    }
    if (chosen == UINT32_MAX) {
        std::fprintf(stderr, "%s arc: host import failed on every type (%d)\n", TAG, (int)r);
        return false;
    }
    if (bind(g_arc.dev, g_arc.buf, g_arc.mem, 0) != VK_SUCCESS) return false;
    if (g_debug) std::fprintf(stderr, "%s arc: buffer imported (type %u)\n", TAG, chosen);

    // Out buffer (4 uints in -> 1 out).
    VkDeviceSize out_bytes = (size / 4) < 4 ? 4 : size / 4;
    VkBufferCreateInfo obci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    obci.size = out_bytes;
    obci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    obci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (create_buffer(g_arc.dev, &obci, nullptr, &g_arc.outb) != VK_SUCCESS) return false;
    VkMemoryRequirements oreq{};
    get_reqs(g_arc.dev, g_arc.outb, &oreq);
    uint32_t omt = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((oreq.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { omt = i; break; }
    if (omt == UINT32_MAX) return false;
    VkMemoryAllocateInfo omai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    omai.allocationSize = oreq.size; omai.memoryTypeIndex = omt;
    if (allocate(g_arc.dev, &omai, nullptr, &g_arc.outmem) != VK_SUCCESS) return false;
    if (bind(g_arc.dev, g_arc.outb, g_arc.outmem, 0) != VK_SUCCESS) return false;

    // Descriptor set layout, pipeline, descriptor set.
    auto create_shader = arc_fn<PFN_vkCreateShaderModule>("vkCreateShaderModule");
    auto create_dsl = arc_fn<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout");
    auto create_pl = arc_fn<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout");
    auto create_pipe = arc_fn<PFN_vkCreateComputePipelines>("vkCreateComputePipelines");
    auto create_dpool = arc_fn<PFN_vkCreateDescriptorPool>("vkCreateDescriptorPool");
    auto alloc_ds = arc_fn<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets");
    auto update_ds = arc_fn<PFN_vkUpdateDescriptorSets>("vkUpdateDescriptorSets");
    auto create_pool = arc_fn<PFN_vkCreateCommandPool>("vkCreateCommandPool");
    auto alloc_cmd = arc_fn<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers");
    auto create_fence = arc_fn<PFN_vkCreateFence>("vkCreateFence");
    auto create_q = arc_fn<PFN_vkCreateQueryPool>("vkCreateQueryPool");
    if (!create_shader || !create_dsl || !create_pl || !create_pipe || !create_dpool || !alloc_ds ||
        !update_ds || !create_pool || !alloc_cmd || !create_fence || !create_q) return false;

    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = worker_spv_len;
    smi.pCode = reinterpret_cast<const uint32_t*>(worker_spv);
    VkShaderModule sm = VK_NULL_HANDLE;
    if (create_shader(g_arc.dev, &smi, nullptr, &sm) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding binds[2]{};
    for (int i = 0; i < 2; ++i) {
        binds[i].binding = (uint32_t)i;
        binds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci.bindingCount = 2; dlci.pBindings = binds;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (create_dsl(g_arc.dev, &dlci, nullptr, &dsl) != VK_SUCCESS) return false;

    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1; plci.pSetLayouts = &dsl;
    if (create_pl(g_arc.dev, &plci, nullptr, &g_arc.pl) != VK_SUCCESS) return false;

    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pci.stage.module = sm;
    pci.stage.pName = "main";
    pci.layout = g_arc.pl;
    if (create_pipe(g_arc.dev, VK_NULL_HANDLE, 1, &pci, nullptr, &g_arc.pipe) != VK_SUCCESS) return false;

    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1; dpci.poolSizeCount = 1; dpci.pPoolSizes = &ps;
    if (create_dpool(g_arc.dev, &dpci, nullptr, &g_arc.dpool) != VK_SUCCESS) return false;
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = g_arc.dpool; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &dsl;
    if (alloc_ds(g_arc.dev, &dsai, &g_arc.dset) != VK_SUCCESS) return false;

    VkDescriptorBufferInfo dbi[2]{};
    dbi[0].buffer = g_arc.buf; dbi[0].range = VK_WHOLE_SIZE;
    dbi[1].buffer = g_arc.outb; dbi[1].range = VK_WHOLE_SIZE;
    VkWriteDescriptorSet wds[2]{};
    for (int i = 0; i < 2; ++i) {
        wds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds[i].dstSet = g_arc.dset; wds[i].dstBinding = (uint32_t)i; wds[i].descriptorCount = 1;
        wds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wds[i].pBufferInfo = &dbi[i];
    }
    update_ds(g_arc.dev, 2, wds, 0, nullptr);

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = g_arc.qf;
    if (create_pool(g_arc.dev, &cpci, nullptr, &g_arc.pool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = g_arc.pool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
    if (alloc_cmd(g_arc.dev, &cbai, &g_arc.cmd) != VK_SUCCESS) return false;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (create_fence(g_arc.dev, &fci, nullptr, &g_arc.fence) != VK_SUCCESS) return false;

    VkPhysicalDeviceProperties pr{};
    get_phys_props(g_arc.phys, &pr);
    g_arc.ts_period = pr.limits.timestampPeriod;
    VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qci.queryType = VK_QUERY_TYPE_TIMESTAMP; qci.queryCount = 2;
    if (create_q(g_arc.dev, &qci, nullptr, &g_arc.qpool) != VK_SUCCESS) return false;

    g_arc.size = size;
    g_arc.groups = (uint32_t)((size / 16) / 256);
    if (g_arc.groups < 1) g_arc.groups = 1;
    g_arc.have_buf = true;
    if (g_debug) std::fprintf(stderr, "%s arc: buffer %llu bytes bound (type %u), groups %u\n", TAG,
                             (unsigned long long)size, chosen, g_arc.groups);
    return true;
}

bool arc_start_dispatch() {
    if (!g_arc.have_buf || g_arc.pending) return false;
    auto begin = arc_fn<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer");
    auto end = arc_fn<PFN_vkEndCommandBuffer>("vkEndCommandBuffer");
    auto bind_pipe = arc_fn<PFN_vkCmdBindPipeline>("vkCmdBindPipeline");
    auto bind_ds = arc_fn<PFN_vkCmdBindDescriptorSets>("vkCmdBindDescriptorSets");
    auto dispatch = arc_fn<PFN_vkCmdDispatch>("vkCmdDispatch");
    auto reset_cmd = arc_fn<PFN_vkResetCommandBuffer>("vkResetCommandBuffer");
    auto reset_f = arc_fn<PFN_vkResetFences>("vkResetFences");
    auto submit = arc_fn<PFN_vkQueueSubmit>("vkQueueSubmit");
    auto cmd_ts = arc_fn<PFN_vkCmdWriteTimestamp>("vkCmdWriteTimestamp");
    auto cmd_rq = arc_fn<PFN_vkCmdResetQueryPool>("vkCmdResetQueryPool");
    if (!begin || !end || !bind_pipe || !bind_ds || !dispatch || !reset_cmd || !reset_f || !submit || !cmd_ts || !cmd_rq)
        return false;
    if (reset_cmd(g_arc.cmd, 0) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (begin(g_arc.cmd, &bi) != VK_SUCCESS) return false;
    cmd_rq(g_arc.cmd, g_arc.qpool, 0, 2);
    cmd_ts(g_arc.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_arc.qpool, 0);
    bind_pipe(g_arc.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_arc.pipe);
    bind_ds(g_arc.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_arc.pl, 0, 1, &g_arc.dset, 0, nullptr);
    dispatch(g_arc.cmd, g_arc.groups, 1, 1);
    cmd_ts(g_arc.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_arc.qpool, 1);
    if (end(g_arc.cmd) != VK_SUCCESS) return false;
    reset_f(g_arc.dev, 1, &g_arc.fence);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &g_arc.cmd;
    if (submit(g_arc.queue, 1, &si, g_arc.fence) != VK_SUCCESS) return false;
    g_arc.pending = true;
    return true;
}

void arc_read_result(DeviceState* st) {
    auto get_q = arc_fn<PFN_vkGetQueryPoolResults>("vkGetQueryPoolResults");
    if (!get_q) return;
    uint64_t ts[2] = {0, 0};
    if (get_q(g_arc.dev, g_arc.qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) return;
    double ms = double(ts[1] - ts[0]) * double(g_arc.ts_period) / 1e6;
    st->worker_n++;
    st->worker_ms_sum += ms;
    if (ms > st->worker_ms_max) st->worker_ms_max = ms;
}


bool amd_host_import(DeviceState* st, void* ptr, VkDeviceSize size, VkBuffer* out_buf, VkDeviceMemory* out_mem) {
    auto create_buffer = dev_fn<PFN_vkCreateBuffer>(st, "vkCreateBuffer");
    auto get_reqs = dev_fn<PFN_vkGetBufferMemoryRequirements>(st, "vkGetBufferMemoryRequirements");
    auto allocate = dev_fn<PFN_vkAllocateMemory>(st, "vkAllocateMemory");
    auto bind = dev_fn<PFN_vkBindBufferMemory>(st, "vkBindBufferMemory");
    auto ghp = dev_fn<PFN_vkGetMemoryHostPointerPropertiesEXT>(st, "vkGetMemoryHostPointerPropertiesEXT");
    auto gpdmp = inst_fn<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties");
    if (!create_buffer || !get_reqs || !allocate || !bind || !ghp || !gpdmp) return false;
    VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (ghp(st->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hpp) != VK_SUCCESS) return false;
    VkExternalMemoryBufferCreateInfo exti{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    exti.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.pNext = &exti;
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (create_buffer(st->dev, &bci, nullptr, out_buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    get_reqs(st->dev, *out_buf, &req);
    VkPhysicalDeviceMemoryProperties mp{};
    gpdmp(st->phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) || !(hpp.memoryTypeBits & (1u << i))) continue;
        VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        imp.pHostPointer = ptr;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &imp;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = i;
        if (allocate(st->dev, &mai, nullptr, out_mem) == VK_SUCCESS) {
            if (bind(st->dev, *out_buf, *out_mem, 0) != VK_SUCCESS) return false;
            return true;
        }
    }
    return false;
}

bool arc_import_host_buf(void* ptr, VkDeviceSize size, VkBuffer* out_buf, VkDeviceMemory* out_mem, VkBufferUsageFlags usage) {
    auto create_buffer = arc_fn<PFN_vkCreateBuffer>("vkCreateBuffer");
    auto get_reqs = arc_fn<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements");
    auto allocate = arc_fn<PFN_vkAllocateMemory>("vkAllocateMemory");
    auto bind = arc_fn<PFN_vkBindBufferMemory>("vkBindBufferMemory");
    auto ghp = arc_fn<PFN_vkGetMemoryHostPointerPropertiesEXT>("vkGetMemoryHostPointerPropertiesEXT");
    if (!create_buffer || !get_reqs || !allocate || !bind || !ghp) return false;
    VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (ghp(g_arc.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hpp) != VK_SUCCESS) return false;
    VkExternalMemoryBufferCreateInfo exti{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    exti.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.pNext = &exti;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (create_buffer(g_arc.dev, &bci, nullptr, out_buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    get_reqs(g_arc.dev, *out_buf, &req);
    // memory properties of the Intel physical device
    void* vk_so = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD);
    auto lgipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(vk_so ? dlsym(vk_so, "vkGetInstanceProcAddr") : nullptr);
    if (!lgipa) return false;
    auto gpdm = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(lgipa(g_arc.inst, "vkGetPhysicalDeviceMemoryProperties"));
    if (!gpdm) return false;
    VkPhysicalDeviceMemoryProperties mp{};
    gpdm(g_arc.phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) || !(hpp.memoryTypeBits & (1u << i))) continue;
        VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        imp.pHostPointer = ptr;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &imp;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = i;
        if (allocate(g_arc.dev, &mai, nullptr, out_mem) == VK_SUCCESS) {
            if (bind(g_arc.dev, *out_buf, *out_mem, 0) != VK_SUCCESS) return false;
            return true;
        }
    }
    return false;
}

bool fg_setup(DeviceState* st, const VkSwapchainCreateInfoKHR& ci) {
    if (g_fg.ready) return true;
    if (g_fg.failed) return false;
    if (!arc_init()) { g_fg.failed = true; return false; }
    if (g_arc.cmd == VK_NULL_HANDLE) {
        // the framegen path skips arc_bind_buffer, so make the Arc command pool / cmd / fence here
        auto create_pool = arc_fn<PFN_vkCreateCommandPool>("vkCreateCommandPool");
        auto alloc_cmd = arc_fn<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers");
        auto create_fence = arc_fn<PFN_vkCreateFence>("vkCreateFence");
        if (!create_pool || !alloc_cmd || !create_fence) { g_fg.failed = true; return false; }
        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = g_arc.qf;
        if (create_pool(g_arc.dev, &cpci, nullptr, &g_arc.pool) != VK_SUCCESS) { g_fg.failed = true; return false; }
        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = g_arc.pool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
        if (alloc_cmd(g_arc.dev, &cbai, &g_arc.cmd) != VK_SUCCESS) { g_fg.failed = true; return false; }
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (create_fence(g_arc.dev, &fci, nullptr, &g_arc.fence) != VK_SUCCESS) { g_fg.failed = true; return false; }
        auto create_q = arc_fn<PFN_vkCreateQueryPool>("vkCreateQueryPool");
        if (create_q) {
            VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qci.queryType = VK_QUERY_TYPE_TIMESTAMP; qci.queryCount = 2;
            create_q(g_arc.dev, &qci, nullptr, &g_arc.qpool);
        }
        void* vk_so3 = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD);
        auto lg3 = reinterpret_cast<PFN_vkGetInstanceProcAddr>(vk_so3 ? dlsym(vk_so3, "vkGetInstanceProcAddr") : nullptr);
        auto gpp3 = lg3 ? reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(lg3(g_arc.inst, "vkGetPhysicalDeviceProperties")) : nullptr;
        if (gpp3) { VkPhysicalDeviceProperties pr{}; gpp3(g_arc.phys, &pr); g_fg.ts_period = pr.limits.timestampPeriod; }
    }
    g_fg.w = ci.imageExtent.width;
    g_fg.h = ci.imageExtent.height;
    const VkDeviceSize size = VkDeviceSize(g_fg.w) * g_fg.h * 4;

    for (int i = 0; i < 3; ++i) {
        void* ptr = nullptr;
        if (posix_memalign(&ptr, 4096, (size_t)size) != 0 || !ptr) { g_fg.failed = true; return false; }
        std::memset(ptr, 0, (size_t)size);
        g_fg.ptr[i] = ptr;
        if (!amd_host_import(st, ptr, size, &g_fg.abd[i], &g_fg.amem[i])) {
            std::fprintf(stderr, "%s fg: AMD import %d failed\n", TAG, i); g_fg.failed = true; return false;
        }
        if (!arc_import_host_buf(ptr, size, &g_fg.ib[i], &g_fg.imem[i],
                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            std::fprintf(stderr, "%s fg: Arc import %d failed\n", TAG, i); g_fg.failed = true; return false;
        }
    }

    // interp pipeline on the B580: 3 storage buffers + push constants (w, h, R)
    auto create_shader = arc_fn<PFN_vkCreateShaderModule>("vkCreateShaderModule");
    auto create_dsl = arc_fn<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout");
    auto create_pl = arc_fn<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout");
    auto create_pipe = arc_fn<PFN_vkCreateComputePipelines>("vkCreateComputePipelines");
    auto create_dpool = arc_fn<PFN_vkCreateDescriptorPool>("vkCreateDescriptorPool");
    auto alloc_ds = arc_fn<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets");
    auto update_ds = arc_fn<PFN_vkUpdateDescriptorSets>("vkUpdateDescriptorSets");
    if (!create_shader || !create_dsl || !create_pl || !create_pipe || !create_dpool || !alloc_ds || !update_ds) {
        g_fg.failed = true; return false;
    }
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = interp_spv_len;
    smi.pCode = reinterpret_cast<const uint32_t*>(interp_spv);
    VkShaderModule sm = VK_NULL_HANDLE;
    if (create_shader(g_arc.dev, &smi, nullptr, &sm) != VK_SUCCESS) { g_fg.failed = true; return false; }
    VkDescriptorSetLayoutBinding binds[3]{};
    for (int i = 0; i < 3; ++i) {
        binds[i].binding = (uint32_t)i;
        binds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci.bindingCount = 3; dlci.pBindings = binds;
    if (create_dsl(g_arc.dev, &dlci, nullptr, &g_fg.dsl) != VK_SUCCESS) { g_fg.failed = true; return false; }
    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT; pcr.offset = 0; pcr.size = 12;
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1; plci.pSetLayouts = &g_fg.dsl;
    plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
    if (create_pl(g_arc.dev, &plci, nullptr, &g_fg.pl) != VK_SUCCESS) { g_fg.failed = true; return false; }
    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pci.stage.module = sm;
    pci.stage.pName = "main";
    pci.layout = g_fg.pl;
    if (create_pipe(g_arc.dev, VK_NULL_HANDLE, 1, &pci, nullptr, &g_fg.pipe) != VK_SUCCESS) { g_fg.failed = true; return false; }
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1; dpci.poolSizeCount = 1; dpci.pPoolSizes = &ps;
    if (create_dpool(g_arc.dev, &dpci, nullptr, &g_fg.dpool) != VK_SUCCESS) { g_fg.failed = true; return false; }
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = g_fg.dpool; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &g_fg.dsl;
    if (alloc_ds(g_arc.dev, &dsai, &g_fg.dset) != VK_SUCCESS) { g_fg.failed = true; return false; }

    // no second swapchain on the same surface (VK_ERROR_NATIVE_WINDOW_IN_USE_KHR): the generated frame is
    // presented through an extra image of the application's own swapchain (acquired like any other image).
    auto create_sem = dev_fn<PFN_vkCreateSemaphore>(st, "vkCreateSemaphore");
    if (!create_sem) { g_fg.failed = true; return false; }
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    create_sem(st->dev, &sci, nullptr, &g_fg.sem_acq);
    create_sem(st->dev, &sci, nullptr, &g_fg.sem_sig);
    g_fg.sc_ok = (g_fg.sem_acq && g_fg.sem_sig);
    if (g_debug) std::fprintf(stderr, "%s fg: ready (semaphores %s), %ux%u\n", TAG, g_fg.sc_ok ? "ok" : "FAILED", g_fg.w, g_fg.h);
    g_fg.ready = true;
    return true;
}

bool fg_copy_frame(DeviceState* st, VkSwapchainKHR sc, uint32_t idx, VkBuffer dst) {
    auto begin = dev_fn<PFN_vkBeginCommandBuffer>(st, "vkBeginCommandBuffer");
    auto end = dev_fn<PFN_vkEndCommandBuffer>(st, "vkEndCommandBuffer");
    auto barrier = dev_fn<PFN_vkCmdPipelineBarrier>(st, "vkCmdPipelineBarrier");
    auto copy_img = dev_fn<PFN_vkCmdCopyImageToBuffer>(st, "vkCmdCopyImageToBuffer");
    auto get_images = dev_fn<PFN_vkGetSwapchainImagesKHR>(st, "vkGetSwapchainImagesKHR");
    auto reset_cmd = dev_fn<PFN_vkResetCommandBuffer>(st, "vkResetCommandBuffer");
    auto reset_fence = dev_fn<PFN_vkResetFences>(st, "vkResetFences");
    auto submit = dev_fn<PFN_vkQueueSubmit>(st, "vkQueueSubmit");
    auto wait = dev_fn<PFN_vkWaitForFences>(st, "vkWaitForFences");
    if (!begin || !end || !barrier || !copy_img || !get_images || !reset_cmd || !reset_fence || !submit || !wait)
        return false;
    uint32_t n = 0;
    if (get_images(st->dev, sc, &n, nullptr) != VK_SUCCESS || idx >= n) return false;
    std::vector<VkImage> images(n);
    if (get_images(st->dev, sc, &n, images.data()) != VK_SUCCESS) return false;
    if (reset_cmd(st->cmd, 0) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (begin(st->cmd, &bi) != VK_SUCCESS) return false;
    VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b1{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b1.srcAccessMask = 0; b1.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b1.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.image = images[idx]; b1.subresourceRange = rng;
    barrier(st->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b1);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {g_fg.w, g_fg.h, 1};
    copy_img(st->cmd, images[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, 1, &region);
    VkImageMemoryBarrier b2{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b2.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b2.dstAccessMask = 0;
    b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b2.image = images[idx]; b2.subresourceRange = rng;
    barrier(st->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b2);
    if (end(st->cmd) != VK_SUCCESS) return false;
    reset_fence(st->dev, 1, &st->fence);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &st->cmd;
    if (submit(st->queue, 1, &si, st->fence) != VK_SUCCESS) return false;
    return wait(st->dev, 1, &st->fence, VK_TRUE, 2000000000ull) == VK_SUCCESS;
}

bool fg_interp(int prev_slot, int cur_slot) {
    auto update_ds = arc_fn<PFN_vkUpdateDescriptorSets>("vkUpdateDescriptorSets");
    auto begin = arc_fn<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer");
    auto end = arc_fn<PFN_vkEndCommandBuffer>("vkEndCommandBuffer");
    auto bind_pipe = arc_fn<PFN_vkCmdBindPipeline>("vkCmdBindPipeline");
    auto bind_ds = arc_fn<PFN_vkCmdBindDescriptorSets>("vkCmdBindDescriptorSets");
    auto push_const = arc_fn<PFN_vkCmdPushConstants>("vkCmdPushConstants");
    auto dispatch = arc_fn<PFN_vkCmdDispatch>("vkCmdDispatch");
    auto reset_cmd = arc_fn<PFN_vkResetCommandBuffer>("vkResetCommandBuffer");
    auto reset_f = arc_fn<PFN_vkResetFences>("vkResetFences");
    auto submit = arc_fn<PFN_vkQueueSubmit>("vkQueueSubmit");
    auto wait = arc_fn<PFN_vkWaitForFences>("vkWaitForFences");
    if (!update_ds || !begin || !end || !bind_pipe || !bind_ds || !push_const || !dispatch || !reset_cmd ||
        !reset_f || !submit || !wait) return false;

    VkDescriptorBufferInfo dbi[3]{};
    dbi[0].buffer = g_fg.ib[prev_slot]; dbi[0].range = VK_WHOLE_SIZE;
    dbi[1].buffer = g_fg.ib[cur_slot];  dbi[1].range = VK_WHOLE_SIZE;
    dbi[2].buffer = g_fg.ib[2];         dbi[2].range = VK_WHOLE_SIZE;
    VkWriteDescriptorSet wds[3]{};
    for (int i = 0; i < 3; ++i) {
        wds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds[i].dstSet = g_fg.dset; wds[i].dstBinding = (uint32_t)i; wds[i].descriptorCount = 1;
        wds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wds[i].pBufferInfo = &dbi[i];
    }
    update_ds(g_arc.dev, 3, wds, 0, nullptr);

    if (reset_cmd(g_arc.cmd, 0) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (begin(g_arc.cmd, &bi) != VK_SUCCESS) return false;
    auto cmd_ts = arc_fn<PFN_vkCmdWriteTimestamp>("vkCmdWriteTimestamp");
    auto cmd_rq = arc_fn<PFN_vkCmdResetQueryPool>("vkCmdResetQueryPool");
    auto get_q = arc_fn<PFN_vkGetQueryPoolResults>("vkGetQueryPoolResults");
    if (cmd_ts && cmd_rq && g_arc.qpool) { cmd_rq(g_arc.cmd, g_arc.qpool, 0, 2); cmd_ts(g_arc.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_arc.qpool, 0); }
    bind_pipe(g_arc.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fg.pipe);
    bind_ds(g_arc.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fg.pl, 0, 1, &g_fg.dset, 0, nullptr);
    struct PC { uint32_t w, h; int32_t r; } pc{g_fg.w, g_fg.h, 2};
    push_const(g_arc.cmd, g_fg.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    uint32_t groups = (uint32_t)(((g_fg.w / 8u) * (g_fg.h / 8u) + 63u) / 64u);
    dispatch(g_arc.cmd, groups, 1, 1);
    if (cmd_ts && g_arc.qpool) cmd_ts(g_arc.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_arc.qpool, 1);
    if (end(g_arc.cmd) != VK_SUCCESS) return false;
    reset_f(g_arc.dev, 1, &g_arc.fence);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &g_arc.cmd;
    if (submit(g_arc.queue, 1, &si, g_arc.fence) != VK_SUCCESS) return false;
    if (wait(g_arc.dev, 1, &g_arc.fence, VK_TRUE, 5000000000ull) != VK_SUCCESS) return false;
    if (get_q && g_arc.qpool) {
        uint64_t ts[2] = {0, 0};
        if (get_q(g_arc.dev, g_arc.qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
            double gms = double(ts[1] - ts[0]) * double(g_fg.ts_period) / 1e6;
            g_fg.gpu_sum += gms; if (gms > g_fg.gpu_max) g_fg.gpu_max = gms;
        }
    }
    return true;
}

bool fg_present_gen(DeviceState* st, VkQueue queue, PFN_vkQueuePresentKHR next, VkSwapchainKHR sc) {
    if (!g_fg.sc_ok) return false;
    auto acq = dev_fn<PFN_vkAcquireNextImageKHR>(st, "vkAcquireNextImageKHR");
    auto begin = dev_fn<PFN_vkBeginCommandBuffer>(st, "vkBeginCommandBuffer");
    auto end = dev_fn<PFN_vkEndCommandBuffer>(st, "vkEndCommandBuffer");
    auto barrier = dev_fn<PFN_vkCmdPipelineBarrier>(st, "vkCmdPipelineBarrier");
    auto copy_b2i = dev_fn<PFN_vkCmdCopyBufferToImage>(st, "vkCmdCopyBufferToImage");
    auto reset_cmd = dev_fn<PFN_vkResetCommandBuffer>(st, "vkResetCommandBuffer");
    auto submit = dev_fn<PFN_vkQueueSubmit>(st, "vkQueueSubmit");
    if (!acq || !begin || !end || !barrier || !copy_b2i || !reset_cmd || !submit) return false;
    uint32_t gi = 0;
    if (acq(st->dev, sc, ~0ull, g_fg.sem_acq, VK_NULL_HANDLE, &gi) != VK_SUCCESS) return false;
    auto get_images = dev_fn<PFN_vkGetSwapchainImagesKHR>(st, "vkGetSwapchainImagesKHR");
    if (!get_images) return false;
    uint32_t nimg = 0;
    if (get_images(st->dev, sc, &nimg, nullptr) != VK_SUCCESS || gi >= nimg) return false;
    std::vector<VkImage> simgs(nimg);
    if (get_images(st->dev, sc, &nimg, simgs.data()) != VK_SUCCESS) return false;
    VkImage gen_img = simgs[gi];
    if (reset_cmd(st->cmd, 0) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (begin(st->cmd, &bi) != VK_SUCCESS) return false;
    VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b1{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b1.srcAccessMask = 0; b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b1.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.image = gen_img; b1.subresourceRange = rng;
    barrier(st->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b1);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {g_fg.w, g_fg.h, 1};
    copy_b2i(st->cmd, g_fg.abd[2], gen_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    VkImageMemoryBarrier b2{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b2.dstAccessMask = 0;
    b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b2.image = gen_img; b2.subresourceRange = rng;
    barrier(st->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b2);
    if (end(st->cmd) != VK_SUCCESS) return false;
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &st->cmd;
    si.waitSemaphoreCount = 1; si.pWaitSemaphores = &g_fg.sem_acq; si.pWaitDstStageMask = &waitStage;
    si.signalSemaphoreCount = 1; si.pSignalSemaphores = &g_fg.sem_sig;
    if (submit(queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS) return false;
    VkPresentInfoKHR pres{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pres.waitSemaphoreCount = 1; pres.pWaitSemaphores = &g_fg.sem_sig;
    pres.swapchainCount = 1; pres.pSwapchains = &sc; pres.pImageIndices = &gi;
    return next(queue, &pres) == VK_SUCCESS;
}

void fg_run(DeviceState* st, VkQueue queue, PFN_vkQueuePresentKHR next, const VkPresentInfoKHR* pi) {
    const VkSwapchainKHR sc = pi->pSwapchains[0];
    const uint32_t idx = pi->pImageIndices ? pi->pImageIndices[0] : 0;
    auto it = st->chains.find(sc);
    if (it == st->chains.end()) { next(queue, pi); return; }
    if (!fg_setup(st, it->second)) { next(queue, pi); return; }

    const int cur = g_fg.cur, prev = 1 - g_fg.cur;
    // 1) copy the presented frame into host slot[cur]
    if (!fg_copy_frame(st, sc, idx, g_fg.abd[cur])) st->copy_fail++;
    // 2) the real frame goes to the display
    next(queue, pi);
    // 3) generate + present the in-between (only once there is a previous frame)
    if (g_fg.have_prev) {
        const double t0 = now_ms();
        bool ok = fg_interp(prev, cur);
        double ms = now_ms() - t0;
        if (ok) {
            g_fg.gens++; g_fg.interp_sum += ms; if (ms > g_fg.interp_max) g_fg.interp_max = ms;
            fg_present_gen(st, queue, next, sc);
        }
    }
    g_fg.cur = prev;          // the slot that was cur becomes prev; the other is the new cur
    g_fg.have_prev = true;
}

// Host-memory path (2026-12-22): the dma-buf export/import path imports and binds on ANV but any GPU
// work touching the imported BO gives VK_ERROR_DEVICE_LOST, so the fallback Opus named is used instead:
// a memfd mmap'd in both processes, imported as VK_EXT_external_memory_host memory on each GPU.
bool ensure_buf(DeviceState* st, VkSwapchainKHR sc, const VkSwapchainCreateInfoKHR& ci) {
    auto it = st->bufs.find(sc);
    if (it != st->bufs.end() && it->second.buffer != VK_NULL_HANDLE) return true;

    auto create_buffer = dev_fn<PFN_vkCreateBuffer>(st, "vkCreateBuffer");
    auto get_reqs = dev_fn<PFN_vkGetBufferMemoryRequirements>(st, "vkGetBufferMemoryRequirements");
    auto allocate = dev_fn<PFN_vkAllocateMemory>(st, "vkAllocateMemory");
    auto bind = dev_fn<PFN_vkBindBufferMemory>(st, "vkBindBufferMemory");
    auto ghp = dev_fn<PFN_vkGetMemoryHostPointerPropertiesEXT>(st, "vkGetMemoryHostPointerPropertiesEXT");
    auto gpdmp = inst_fn<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties");
    auto gpdprops = inst_fn<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties");
    if (!create_buffer || !get_reqs || !allocate || !bind || !ghp || !gpdmp) {
        std::fprintf(stderr, "%s missing entry points for host buffer\n", TAG);
        return false;
    }
    if (gpdprops) {
        VkPhysicalDeviceProperties pr{};
        gpdprops(st->phys, &pr);
        std::fprintf(stderr, "%s host-import on %s\n", TAG, pr.deviceName);
    }

    ExpBuf b;
    b.width = ci.imageExtent.width;
    b.height = ci.imageExtent.height;
    b.size = VkDeviceSize(b.width) * VkDeviceSize(b.height) * 4;

    // Anonymous, page-aligned memory: RADV's userptr refuses memfd/shmem (EPERM) but accepts this.
    void* ptr = nullptr;
    if (posix_memalign(&ptr, 4096, (size_t)b.size) != 0 || !ptr) {
        std::fprintf(stderr, "%s posix_memalign failed\n", TAG); return false;
    }
    std::memset(ptr, 0, (size_t)b.size);
    int mfd = -1;   // no fd any more: the B580 device lives in this process now

    VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkResult hr = ghp(st->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hpp);
    if (hr != VK_SUCCESS) {
        std::fprintf(stderr, "%s vkGetMemoryHostPointerPropertiesEXT failed (%d)\n", TAG, (int)hr);
        close(mfd); return false;
    }

    VkExternalMemoryBufferCreateInfo exti{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    exti.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.pNext = &exti;
    bci.size = b.size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (create_buffer(st->dev, &bci, nullptr, &b.buffer) != VK_SUCCESS) {
        std::fprintf(stderr, "%s vkCreateBuffer(host) failed\n", TAG); close(mfd); return false;
    }

    VkMemoryRequirements req{};
    get_reqs(st->dev, b.buffer, &req);
    VkPhysicalDeviceMemoryProperties mp{};
    gpdmp(st->phys, &mp);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint32_t chosen = UINT32_MAX;
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) || !(hpp.memoryTypeBits & (1u << i))) continue;
        VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        imp.pHostPointer = ptr;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &imp;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = i;
        r = allocate(st->dev, &mai, nullptr, &mem);
        if (r == VK_SUCCESS) { chosen = i; break; }
    }
    if (chosen == UINT32_MAX) {
        std::fprintf(stderr, "%s host-pointer import failed on every type (last %d)\n", TAG, (int)r);
        close(mfd); return false;
    }
    if (bind(st->dev, b.buffer, mem, 0) != VK_SUCCESS) {
        std::fprintf(stderr, "%s vkBindBufferMemory(host) failed\n", TAG); close(mfd); return false;
    }
    b.memory = mem;
    b.fd = mfd;
    // Same buffer on the B580, in this process.
    if (!arc_bind_buffer(ptr, b.size))
        std::fprintf(stderr, "%s arc: buffer/pipeline unavailable — B580 not in the loop\n", TAG);
    st->bufs[sc] = b;
    if (g_debug)
        std::fprintf(stderr, "%s export buffer %ux%u %llu bytes memfd=%d type=%u\n", TAG, b.width, b.height,
                     (unsigned long long)b.size, b.fd, chosen);
    if (g_sock >= 0) {
        OffMsg m{OFF_MAGIC, 1, b.width, b.height, b.size};
        bool ok = send_msg_fd(g_sock, m, b.fd);
        if (g_debug) std::fprintf(stderr, "%s attach sent to worker: %s\n", TAG, ok ? "yes" : "NO");
        if (ok) {
            for (;;) {
                OffReply rep{};
                ssize_t n = recv(g_sock, &rep, sizeof(rep), MSG_WAITALL);
                if (n != (ssize_t)sizeof(rep)) {
                    std::fprintf(stderr, "%s worker attach reply: FAILED (n=%zd errno=%d)\n", TAG, n, errno);
                    break;
                }
                if (rep.seq == 0) {
                    std::fprintf(stderr, "%s worker attach reply: %s (ok=%u ms=%.3f)\n", TAG,
                                 rep.ok ? "imported" : "FAILED", rep.ok, rep.ms);
                    break;
                }
                if (rep.ok) {
                    st->worker_n++;
                    st->worker_ms_sum += rep.ms;
                    if (rep.ms > st->worker_ms_max) st->worker_ms_max = rep.ms;
                }
            }
        }
    }
    return true;
}

// The queue family of the queue a present happened on — we must build our command pool for it.
uint32_t family_of_queue(DeviceState* st, VkQueue queue, PFN_vkGetDeviceQueue get_queue) {
    auto gpq = inst_fn<PFN_vkGetPhysicalDeviceQueueFamilyProperties>("vkGetPhysicalDeviceQueueFamilyProperties");
    if (!gpq || !get_queue) return UINT32_MAX;
    uint32_t n = 0;
    gpq(st->phys, &n, nullptr);
    std::vector<VkQueueFamilyProperties> fams(n);
    gpq(st->phys, &n, fams.data());
    for (uint32_t f = 0; f < n; ++f)
        for (uint32_t q = 0; q < fams[f].queueCount && q < 16; ++q) {
            VkQueue qq = VK_NULL_HANDLE;
            get_queue(st->dev, f, q, &qq);
            if (qq == queue) return f;
        }
    return UINT32_MAX;
}

bool create_resources(DeviceState* st, VkQueue queue) {
    auto get_queue = dev_fn<PFN_vkGetDeviceQueue>(st, "vkGetDeviceQueue");
    auto create_pool = dev_fn<PFN_vkCreateCommandPool>(st, "vkCreateCommandPool");
    auto alloc_cmd = dev_fn<PFN_vkAllocateCommandBuffers>(st, "vkAllocateCommandBuffers");
    auto create_fence = dev_fn<PFN_vkCreateFence>(st, "vkCreateFence");
    auto create_queries = dev_fn<PFN_vkCreateQueryPool>(st, "vkCreateQueryPool");
    auto get_props = inst_fn<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties");
    if (!get_queue || !create_pool || !alloc_cmd || !create_fence || !create_queries) return false;

    uint32_t fam = UINT32_MAX;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = g_queue_family.find(queue);
        if (it != g_queue_family.end()) fam = it->second;
    }
    if (fam == UINT32_MAX) fam = family_of_queue(st, queue, get_queue);
    if (fam == UINT32_MAX) { std::fprintf(stderr, "%s cannot find the present queue family\n", TAG); return false; }
    st->queue = queue;

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = fam;
    if (create_pool(st->dev, &pci, nullptr, &st->pool) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = st->pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    if (alloc_cmd(st->dev, &ai, &st->cmd) != VK_SUCCESS) return false;

    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (create_fence(st->dev, &fci, nullptr, &st->fence) != VK_SUCCESS) return false;

    VkPhysicalDeviceProperties props{};
    if (get_props) { get_props(st->phys, &props); st->ts_period = props.limits.timestampPeriod; }
    VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qci.queryCount = 2;
    if (create_queries(st->dev, &qci, nullptr, &st->qpool) != VK_SUCCESS) return false;
    return true;
}

// Read the timestamps of the completed copy (fence already signalled).
void read_copy_time(DeviceState* st) {
    auto get_results = dev_fn<PFN_vkGetQueryPoolResults>(st, "vkGetQueryPoolResults");
    if (!get_results || !st->qpool) return;
    uint64_t ts[2] = {0, 0};
    VkResult r = get_results(st->dev, st->qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                             VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    if (r != VK_SUCCESS) return;
    double ms = double(ts[1] - ts[0]) * double(st->ts_period) / 1e6;
    st->copies++;
    st->copy_ms_sum += ms;
    if (ms > st->copy_ms_max) st->copy_ms_max = ms;
    st->copy_samples.push_back(ms);
    if (g_arc.have_buf && !g_arc.pending) arc_start_dispatch();
    if (g_sock >= 0) {
        OffMsg m{OFF_MAGIC, 2, ++g_seq, 0, 0};
        send_msg(g_sock, m);
    }
}

bool record_and_submit(DeviceState* st, VkSwapchainKHR sc, uint32_t index) {
    auto it = st->chains.find(sc);
    if (it == st->chains.end()) return false;
    const VkSwapchainCreateInfoKHR& ci = it->second;
    if (!ensure_buf(st, sc, ci)) return false;
    ExpBuf& b = st->bufs[sc];

    auto begin = dev_fn<PFN_vkBeginCommandBuffer>(st, "vkBeginCommandBuffer");
    auto end = dev_fn<PFN_vkEndCommandBuffer>(st, "vkEndCommandBuffer");
    auto barrier = dev_fn<PFN_vkCmdPipelineBarrier>(st, "vkCmdPipelineBarrier");
    auto copy_img = dev_fn<PFN_vkCmdCopyImageToBuffer>(st, "vkCmdCopyImageToBuffer");
    auto get_images = dev_fn<PFN_vkGetSwapchainImagesKHR>(st, "vkGetSwapchainImagesKHR");
    auto reset_cmd = dev_fn<PFN_vkResetCommandBuffer>(st, "vkResetCommandBuffer");
    auto reset_fence = dev_fn<PFN_vkResetFences>(st, "vkResetFences");
    auto submit = dev_fn<PFN_vkQueueSubmit>(st, "vkQueueSubmit");
    auto cmd_ts = dev_fn<PFN_vkCmdWriteTimestamp>(st, "vkCmdWriteTimestamp");
    auto cmd_reset_q = dev_fn<PFN_vkCmdResetQueryPool>(st, "vkCmdResetQueryPool");
    if (!begin || !end || !barrier || !copy_img || !get_images || !reset_cmd || !reset_fence || !submit ||
        !cmd_ts || !cmd_reset_q)
        return false;

    uint32_t n = 0;
    if (get_images(st->dev, sc, &n, nullptr) != VK_SUCCESS || index >= n) return false;
    std::vector<VkImage> images(n);
    if (get_images(st->dev, sc, &n, images.data()) != VK_SUCCESS) return false;
    VkImage dst = images[index];

    if (reset_cmd(st->cmd, 0) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (begin(st->cmd, &bi) != VK_SUCCESS) return false;

    cmd_reset_q(st->cmd, st->qpool, 0, 2);
    cmd_ts(st->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, st->qpool, 0);

    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b1{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b1.srcAccessMask = 0;
    b1.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b1.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.image = dst;
    b1.subresourceRange = range;
    barrier(st->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
            nullptr, 1, &b1);

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {b.width, b.height, 1};
    copy_img(st->cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.buffer, 1, &region);

    VkImageMemoryBarrier b2{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b2.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b2.dstAccessMask = 0;
    b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b2.image = dst;
    b2.subresourceRange = range;
    barrier(st->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
            nullptr, 1, &b2);

    cmd_ts(st->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, st->qpool, 1);

    if (end(st->cmd) != VK_SUCCESS) return false;

    reset_fence(st->dev, 1, &st->fence);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &st->cmd;
    if (submit(st->queue, 1, &si, st->fence) != VK_SUCCESS) return false;
    st->pending = true;
    return true;
}

VKAPI_ATTR VkResult VKAPI_CALL sp_CreateInstance(const VkInstanceCreateInfo* ci,
                                                 const VkAllocationCallbacks* alloc, VkInstance* out) {
    auto* link = instance_chain(ci, VK_LAYER_LINK_INFO);
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr next = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    auto create = reinterpret_cast<PFN_vkCreateInstance>(next(nullptr, "vkCreateInstance"));
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = create(ci, alloc, out);
    if (r == VK_SUCCESS) {
        std::lock_guard<std::mutex> lock(g_lock);
        g_instance_next[*out] = next;
        g_instance = *out;
        g_next_gipa = next;
    }
    if (const char* v = std::getenv("SPIRIT_OFFLOAD_FRAMEGEN")) g_framegen = std::strcmp(v, "0") != 0;
    else {
        const char* h = std::getenv("HOME"); g_framegen = false;
        if (h) { std::string f = std::string(h) + "/.config/spirit_offload/framegen"; if (std::FILE* fp = std::fopen(f.c_str(), "r")) { g_framegen = true; std::fclose(fp); } }
    }
    if (const char* v = std::getenv("SPIRIT_OFFLOAD")) g_active = std::strcmp(v, "0") != 0;
    else {
        // Implicit-layer mode: the manifest is installed system-wide, so the layer is loaded into
        // every Vulkan app. It only acts while the flag file is present (touch it to arm, rm to disarm).
        const char* h = std::getenv("HOME");
        g_active = false;
        if (h) { std::string f = std::string(h) + "/.config/spirit_offload/on"; if (std::FILE* fp = std::fopen(f.c_str(), "r")) { g_active = true; std::fclose(fp); } }
    }
    if (const char* v = std::getenv("SPIRIT_OFFLOAD_REPORT")) g_report_every = std::strtoull(v, nullptr, 10);
    if (std::getenv("SPIRIT_OFFLOAD_DEBUG")) g_debug = true;
    if (const char* v = std::getenv("SPIRIT_OFFLOAD_LOG")) g_log = std::fopen(v, "a");
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL sp_CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci,
                                               const VkAllocationCallbacks* alloc, VkDevice* out) {
    auto* link = device_chain(ci, VK_LAYER_LINK_INFO);
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetDeviceProcAddr next_gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    auto create = reinterpret_cast<PFN_vkCreateDevice>(next_gipa(g_instance, "vkCreateDevice"));
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;

    // Add the two device extensions the export path needs (only if the physical device has them).
    std::vector<const char*> exts;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i) exts.push_back(ci->ppEnabledExtensionNames[i]);
    auto has_ext = [&](const char* name) { return std::find(exts.begin(), exts.end(), name) != exts.end(); };
    auto enum_ext = inst_fn<PFN_vkEnumerateDeviceExtensionProperties>("vkEnumerateDeviceExtensionProperties");
    std::vector<VkExtensionProperties> avail;
    if (enum_ext) {
        uint32_t n = 0;
        enum_ext(phys, nullptr, &n, nullptr);
        avail.resize(n);
        enum_ext(phys, nullptr, &n, avail.data());
    }
    auto supported = [&](const char* name) {
        for (auto& e : avail) if (!std::strcmp(e.extensionName, name)) return true;
        return false;
    };
    for (const char* need : {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_external_memory_host"})
        if (supported(need) && !has_ext(need)) exts.push_back(need);

    VkDeviceCreateInfo mod = *ci;
    mod.enabledExtensionCount = (uint32_t)exts.size();
    mod.ppEnabledExtensionNames = exts.empty() ? nullptr : exts.data();

    VkResult r = create(phys, &mod, alloc, out);
    if (r != VK_SUCCESS) {
        std::fprintf(stderr, "%s vkCreateDevice failed (%d) with export extensions — retrying without\n", TAG, (int)r);
        r = create(phys, ci, alloc, out);
        if (r != VK_SUCCESS) return r;
    }

    auto* st = new DeviceState();
    st->gdpa = next_gdpa;
    st->phys = phys;
    st->dev = *out;
    st->instance = g_instance;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_devices[*out] = st;
        g_present_next[*out] = reinterpret_cast<PFN_vkQueuePresentKHR>(next_gdpa(*out, "vkQueuePresentKHR"));
    }
    if (g_debug) std::fprintf(stderr, "%s vkCreateDevice pid=%d\n", TAG, (int)getpid());
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL sp_GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* pQueue) {
    DeviceState* st = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) st = it->second;
    }
    if (!st) return;
    auto next = reinterpret_cast<PFN_vkGetDeviceQueue>(st->gdpa(device, "vkGetDeviceQueue"));
    if (!next) return;
    next(device, family, index, pQueue);
    if (pQueue && *pQueue) {
        std::lock_guard<std::mutex> lock(g_lock);
        g_queue_owner[*pQueue] = st;
        g_queue_family[*pQueue] = family;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL sp_CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* ci,
                                                     const VkAllocationCallbacks* alloc, VkSwapchainKHR* out) {
    DeviceState* st = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) st = it->second;
    }
    if (!st)
        return VK_ERROR_INITIALIZATION_FAILED;
    auto create = reinterpret_cast<PFN_vkCreateSwapchainKHR>(st->gdpa(device, "vkCreateSwapchainKHR"));
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = create(device, ci, alloc, out);
    if (r == VK_SUCCESS) {
        std::lock_guard<std::mutex> lock(g_lock);
        st->chains[*out] = *ci;
        g_swapchains[*out] = *ci;
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL sp_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR sc,
                                                  const VkAllocationCallbacks* alloc) {
    DeviceState* st = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) st = it->second;
    }
    if (st) {
        auto it = st->bufs.find(sc);
        if (it != st->bufs.end()) {
            if (it->second.fd >= 0) close(it->second.fd);
            auto destroy_buffer = dev_fn<PFN_vkDestroyBuffer>(st, "vkDestroyBuffer");
            auto free_memory = dev_fn<PFN_vkFreeMemory>(st, "vkFreeMemory");
            if (it->second.buffer && destroy_buffer) destroy_buffer(device, it->second.buffer, nullptr);
            if (it->second.memory && free_memory) free_memory(device, it->second.memory, nullptr);
            st->bufs.erase(it);
        }
        st->chains.erase(sc);
    }
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_swapchains.erase(sc);
    }
    auto destroy = reinterpret_cast<PFN_vkDestroySwapchainKHR>(st ? st->gdpa(device, "vkDestroySwapchainKHR") : nullptr);
    if (destroy) destroy(device, sc, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL sp_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pi) {
    DeviceState* st = nullptr;
    PFN_vkQueuePresentKHR next = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto qit = g_queue_owner.find(queue);
        if (qit != g_queue_owner.end()) st = qit->second;
        if (!st && !g_devices.empty()) st = g_devices.begin()->second;
        if (st) {
            auto pit = g_present_next.find(st->dev);
            if (pit != g_present_next.end()) next = pit->second;
        }
        if (!next && !g_present_next.empty()) next = g_present_next.begin()->second;
    }
    if (!next) return VK_SUCCESS;
    if (!st || st->broken || !pi || pi->swapchainCount == 0) return next(queue, pi);

    if (!g_sock_tried) { g_sock_tried = true; g_sock = worker_connect(); }

    const double t = now_ms();
    if (st->last_present > 0.0) { st->frame_ms_sum += t - st->last_present; st->frame_n++; }
    st->last_present = t;
    st->frames++;

    // Resolve the previous frame's copy result first: its fence should be long signalled by now.
    if (st->pending) {
        auto get_status = dev_fn<PFN_vkGetFenceStatus>(st, "vkGetFenceStatus");
        if (get_status && get_status(st->dev, st->fence) == VK_SUCCESS) {
            read_copy_time(st);
            st->pending = false;
        }
    }
    if (g_sock >= 0) {
        for (;;) {
            OffReply rep{};
            ssize_t n = recv(g_sock, &rep, sizeof(rep), MSG_DONTWAIT);
            if (n != (ssize_t)sizeof(rep)) break;
            if (rep.magic == OFF_MAGIC && rep.ok) {
                st->worker_n++;
                st->worker_ms_sum += rep.ms;
                if (rep.ms > st->worker_ms_max) st->worker_ms_max = rep.ms;
            }
        }
    }
    if (g_arc.pending) {
        auto gs = arc_fn<PFN_vkGetFenceStatus>("vkGetFenceStatus");
        if (gs && gs(g_arc.dev, g_arc.fence) == VK_SUCCESS) {
            arc_read_result(st);
            g_arc.pending = false;
        }
    }

    const VkSwapchainKHR sc = pi->pSwapchains[0];
    const uint32_t idx = pi->pImageIndices ? pi->pImageIndices[0] : 0;
    if (!st->chains.count(sc)) {
        std::lock_guard<std::mutex> lock(g_lock);
        auto g = g_swapchains.find(sc);
        if (g != g_swapchains.end()) st->chains[sc] = g->second;
    }
    if (g_framegen && st->chains.count(sc)) {
        if (!st->pool) {
            if (!create_resources(st, queue)) { st->broken = true; next(queue, pi); return VK_SUCCESS; }
        }
        fg_run(st, queue, next, pi);
        return VK_SUCCESS;
    }
    if (!st->chains.count(sc)) {
        if (!st->said_no_swapchain) { std::fprintf(stderr, "%s no swapchain record for %p\n", TAG, (void*)sc); st->said_no_swapchain = true; }
    } else {
        if (!st->pool) {
            if (!create_resources(st, queue)) {
                std::fprintf(stderr, "%s create_resources failed — layer inert\n", TAG);
                st->broken = true;
                return next(queue, pi);
            }
        }
        if (!st->pending) {
            if (record_and_submit(st, sc, idx)) { /* submitted */ }
            else st->copy_fail++;
        }
    }

    report_if_due(st);
    return next(queue, pi);
}

VKAPI_ATTR void VKAPI_CALL sp_DestroyDevice(VkDevice device, const VkAllocationCallbacks* alloc) {
    DeviceState* st = nullptr;
    PFN_vkDestroyDevice next = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) { st = it->second; g_devices.erase(it); }
        g_present_next.erase(device);
    }
    if (st) {
        if (st->frames) stat_line(st, "final");
        auto destroy_buffer = dev_fn<PFN_vkDestroyBuffer>(st, "vkDestroyBuffer");
        auto free_memory = dev_fn<PFN_vkFreeMemory>(st, "vkFreeMemory");
        auto destroy_pool = dev_fn<PFN_vkDestroyCommandPool>(st, "vkDestroyCommandPool");
        auto destroy_fence = dev_fn<PFN_vkDestroyFence>(st, "vkDestroyFence");
        auto destroy_qpool = dev_fn<PFN_vkDestroyQueryPool>(st, "vkDestroyQueryPool");
        next = reinterpret_cast<PFN_vkDestroyDevice>(st->gdpa(device, "vkDestroyDevice"));
        for (auto& kv : st->bufs) {
            if (kv.second.fd >= 0) close(kv.second.fd);
            if (kv.second.buffer && destroy_buffer) destroy_buffer(device, kv.second.buffer, nullptr);
            if (kv.second.memory && free_memory) free_memory(device, kv.second.memory, nullptr);
        }
        if (st->pool && destroy_pool) destroy_pool(device, st->pool, nullptr);
        if (st->fence && destroy_fence) destroy_fence(device, st->fence, nullptr);
        if (st->qpool && destroy_qpool) destroy_qpool(device, st->qpool, nullptr);
    }
    delete st;
    if (next) next(device, alloc);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL sp_GetDeviceProcAddr(VkDevice device, const char* name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL sp_GetInstanceProcAddr(VkInstance instance, const char* name) {
    if (!name) return nullptr;
    if (!std::strcmp(name, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(sp_GetInstanceProcAddr);
    if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(sp_GetDeviceProcAddr);
    if (!std::strcmp(name, "vkCreateInstance")) return reinterpret_cast<PFN_vkVoidFunction>(sp_CreateInstance);
    if (!std::strcmp(name, "vkCreateDevice")) return reinterpret_cast<PFN_vkVoidFunction>(sp_CreateDevice);
    if (!std::strcmp(name, "vkDestroyDevice")) return reinterpret_cast<PFN_vkVoidFunction>(sp_DestroyDevice);
    if (g_active && !std::strcmp(name, "vkQueuePresentKHR")) return reinterpret_cast<PFN_vkVoidFunction>(sp_QueuePresentKHR);
    if (g_active && !std::strcmp(name, "vkCreateSwapchainKHR")) return reinterpret_cast<PFN_vkVoidFunction>(sp_CreateSwapchainKHR);
    if (g_active && !std::strcmp(name, "vkGetDeviceQueue")) return reinterpret_cast<PFN_vkVoidFunction>(sp_GetDeviceQueue);
    if (!std::strcmp(name, "vkDestroySwapchainKHR")) return reinterpret_cast<PFN_vkVoidFunction>(sp_DestroySwapchainKHR);

    PFN_vkGetInstanceProcAddr next = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (instance) {
            auto it = g_instance_next.find(instance);
            if (it != g_instance_next.end()) next = it->second;
        }
    }
    if (!next) next = g_next_gipa;
    return next ? next(instance, name) : nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL sp_GetDeviceProcAddr(VkDevice device, const char* name) {
    if (!name) return nullptr;
    if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(sp_GetDeviceProcAddr);
    if (g_active && !std::strcmp(name, "vkQueuePresentKHR")) return reinterpret_cast<PFN_vkVoidFunction>(sp_QueuePresentKHR);
    if (g_active && !std::strcmp(name, "vkCreateSwapchainKHR")) return reinterpret_cast<PFN_vkVoidFunction>(sp_CreateSwapchainKHR);
    if (g_active && !std::strcmp(name, "vkGetDeviceQueue")) return reinterpret_cast<PFN_vkVoidFunction>(sp_GetDeviceQueue);
    if (!std::strcmp(name, "vkDestroySwapchainKHR")) return reinterpret_cast<PFN_vkVoidFunction>(sp_DestroySwapchainKHR);
    if (!std::strcmp(name, "vkDestroyDevice")) return reinterpret_cast<PFN_vkVoidFunction>(sp_DestroyDevice);

    PFN_vkGetDeviceProcAddr next = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) next = it->second->gdpa;
    }
    return next ? next(device, name) : nullptr;
}

}  // namespace

extern "C" {

VKAPI_ATTR VkResult VKAPI_CALL sp_NegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pvi) {
    if (!pvi || pvi->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (pvi->loaderLayerInterfaceVersion > 2) pvi->loaderLayerInterfaceVersion = 2;
    pvi->pfnGetInstanceProcAddr = sp_GetInstanceProcAddr;
    pvi->pfnGetDeviceProcAddr = sp_GetDeviceProcAddr;
    pvi->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* name) {
    if (name && !std::strcmp(name, "vkNegotiateLoaderLayerInterfaceVersion"))
        return reinterpret_cast<PFN_vkVoidFunction>(sp_NegotiateLoaderLayerInterfaceVersion);
    return sp_GetInstanceProcAddr(instance, name);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* name) {
    return sp_GetDeviceProcAddr(device, name);
}

VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pvi) {
    return sp_NegotiateLoaderLayerInterfaceVersion(pvi);
}

}  // extern "C"
