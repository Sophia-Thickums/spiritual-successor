// dual_host_probe — the transfer measurement for the frame-offload experiment (2026-12-22).
// One process, two GPUs (RX 9070 XT + Arc B580), ONE posix_memalign buffer imported into both
// as VK_EXT_external_memory_host memory. Measures:
//   * AMD writes the whole 1440p frame into the shared buffer (vkCmdFillBuffer) -> PCIe write time
//   * Intel runs its dummy compute over the same buffer            -> PCIe read + compute time
// Build: g++ -std=c++17 -O2 -o dual_host_probe dual_host_probe.cpp -lvulkan
// Run:   ./dual_host_probe /path/worker.spv

#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <ctime>
#include <vector>
#include <unistd.h>
#include <sys/mman.h>

static double now_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) * 1000.0 + double(ts.tv_nsec) / 1e6;
}

struct Gpu {
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t qf = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
};

static bool make_device(VkInstance inst, Gpu& g, const char* want, uint32_t vendor) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> ps(n);
    vkEnumeratePhysicalDevices(inst, &n, ps.data());
    for (auto p : ps) {
        VkPhysicalDeviceProperties pr{};
        vkGetPhysicalDeviceProperties(p, &pr);
        if (pr.vendorID == vendor && std::strstr(pr.deviceName, want)) { g.phys = p; break; }
    }
    if (!g.phys) { std::fprintf(stderr, "no device %s\n", want); return false; }
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &nq, qf.data());
    g.qf = UINT32_MAX;
    for (uint32_t i = 0; i < nq; ++i)
        if ((qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && (qf[i].queueFlags & VK_QUEUE_TRANSFER_BIT)) { g.qf = i; break; }
    if (g.qf == UINT32_MAX) return false;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = g.qf; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    const char* exts[] = {"VK_EXT_external_memory_host"};
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = 1; di.ppEnabledExtensionNames = exts;
    VkResult r = vkCreateDevice(g.phys, &di, nullptr, &g.dev);
    if (r != VK_SUCCESS) { std::fprintf(stderr, "vkCreateDevice(%s) failed %d\n", want, (int)r); return false; }
    vkGetDeviceQueue(g.dev, g.qf, 0, &g.queue);
    return true;
}

static bool make_shared_buffer(Gpu& g, void* ptr, VkDeviceSize size, VkBufferUsageFlags usage, const char* tag) {
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkGetDeviceProcAddr");
    (void)gdpa;
    // The device-level entry points of the loader work directly when the device is not layered
    // differently per device: use vkGetDeviceProcAddr from the instance the device came from via
    // the global loader symbol table (linked libvulkan).
    auto gdev = [](VkDevice d, const char* n) { return vkGetDeviceProcAddr(d, n); };
    auto create_buffer = (PFN_vkCreateBuffer)gdev(g.dev, "vkCreateBuffer");
    auto get_reqs = (PFN_vkGetBufferMemoryRequirements)gdev(g.dev, "vkGetBufferMemoryRequirements");
    auto allocate = (PFN_vkAllocateMemory)gdev(g.dev, "vkAllocateMemory");
    auto bind = (PFN_vkBindBufferMemory)gdev(g.dev, "vkBindBufferMemory");
    auto ghp = (PFN_vkGetMemoryHostPointerPropertiesEXT)gdev(g.dev, "vkGetMemoryHostPointerPropertiesEXT");
    if (!create_buffer || !get_reqs || !allocate || !bind || !ghp) { std::fprintf(stderr, "%s missing fns\n", tag); return false; }

    VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkResult hr = ghp(g.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hpp);
    if (hr != VK_SUCCESS) { std::fprintf(stderr, "%s ghp failed %d\n", tag, (int)hr); return false; }
    VkExternalMemoryBufferCreateInfo exti{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    exti.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.pNext = &exti; bci.size = size; bci.usage = usage; bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (create_buffer(g.dev, &bci, nullptr, &g.buf) != VK_SUCCESS) { std::fprintf(stderr, "%s createBuffer failed\n", tag); return false; }
    VkMemoryRequirements req{};
    get_reqs(g.dev, g.buf, &req);
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(g.phys, &mp);
    uint32_t mt = UINT32_MAX;
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) || !(hpp.memoryTypeBits & (1u << i))) continue;
        VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        imp.pHostPointer = ptr;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &imp; mai.allocationSize = req.size; mai.memoryTypeIndex = i;
        r = allocate(g.dev, &mai, nullptr, &g.mem);
        if (r == VK_SUCCESS) { mt = i; break; }
    }
    if (mt == UINT32_MAX) { std::fprintf(stderr, "%s host import failed (%d)\n", tag, (int)r); return false; }
    if (bind(g.dev, g.buf, g.mem, 0) != VK_SUCCESS) { std::fprintf(stderr, "%s bind failed\n", tag); return false; }
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; cpci.queueFamilyIndex = g.qf;
    vkCreateCommandPool(g.dev, &cpci, nullptr, &g.pool);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = g.pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
    vkAllocateCommandBuffers(g.dev, &cai, &g.cmd);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(g.dev, &fci, nullptr, &g.fence);
    std::printf("%s: host import ok, mem type %u (bits 0x%x)\n", tag, mt, hpp.memoryTypeBits);
    return true;
}

static double time_fill(Gpu& g, VkDeviceSize size) {
    auto begin = (PFN_vkBeginCommandBuffer)vkGetDeviceProcAddr(g.dev, "vkBeginCommandBuffer");
    auto end = (PFN_vkEndCommandBuffer)vkGetDeviceProcAddr(g.dev, "vkEndCommandBuffer");
    auto fill = (PFN_vkCmdFillBuffer)vkGetDeviceProcAddr(g.dev, "vkCmdFillBuffer");
    auto submit = (PFN_vkQueueSubmit)vkGetDeviceProcAddr(g.dev, "vkQueueSubmit");
    auto wait = (PFN_vkWaitForFences)vkGetDeviceProcAddr(g.dev, "vkWaitForFences");
    auto reset_cmd = (PFN_vkResetCommandBuffer)vkGetDeviceProcAddr(g.dev, "vkResetCommandBuffer");
    auto reset_f = (PFN_vkResetFences)vkGetDeviceProcAddr(g.dev, "vkResetFences");
    reset_cmd(g.cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    begin(g.cmd, &bi);
    fill(g.cmd, g.buf, 0, size, 0x12345678u);
    end(g.cmd);
    reset_f(g.dev, 1, &g.fence);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &g.cmd;
    double t0 = now_ms();
    VkResult r = submit(g.queue, 1, &si, g.fence);
    if (r != VK_SUCCESS) { std::printf("amd submit r=%d\n", (int)r); return -1.0; }
    r = wait(g.dev, 1, &g.fence, VK_TRUE, 5000000000ull);
    double t1 = now_ms();
    if (r != VK_SUCCESS) { std::printf("amd wait r=%d\n", (int)r); return -1.0; }
    return t1 - t0;
}

static double time_dispatch(Gpu& g, const char* spv, uint32_t groups) {
    auto create_shader = (PFN_vkCreateShaderModule)vkGetDeviceProcAddr(g.dev, "vkCreateShaderModule");
    auto create_dsl = (PFN_vkCreateDescriptorSetLayout)vkGetDeviceProcAddr(g.dev, "vkCreateDescriptorSetLayout");
    auto create_pl = (PFN_vkCreatePipelineLayout)vkGetDeviceProcAddr(g.dev, "vkCreatePipelineLayout");
    auto create_pipe = (PFN_vkCreateComputePipelines)vkGetDeviceProcAddr(g.dev, "vkCreateComputePipelines");
    auto create_dpool = (PFN_vkCreateDescriptorPool)vkGetDeviceProcAddr(g.dev, "vkCreateDescriptorPool");
    auto alloc_ds = (PFN_vkAllocateDescriptorSets)vkGetDeviceProcAddr(g.dev, "vkAllocateDescriptorSets");
    auto update_ds = (PFN_vkUpdateDescriptorSets)vkGetDeviceProcAddr(g.dev, "vkUpdateDescriptorSets");
    auto begin = (PFN_vkBeginCommandBuffer)vkGetDeviceProcAddr(g.dev, "vkBeginCommandBuffer");
    auto end = (PFN_vkEndCommandBuffer)vkGetDeviceProcAddr(g.dev, "vkEndCommandBuffer");
    auto bind_pipe = (PFN_vkCmdBindPipeline)vkGetDeviceProcAddr(g.dev, "vkCmdBindPipeline");
    auto bind_ds = (PFN_vkCmdBindDescriptorSets)vkGetDeviceProcAddr(g.dev, "vkCmdBindDescriptorSets");
    auto dispatch = (PFN_vkCmdDispatch)vkGetDeviceProcAddr(g.dev, "vkCmdDispatch");
    auto submit = (PFN_vkQueueSubmit)vkGetDeviceProcAddr(g.dev, "vkQueueSubmit");
    auto wait = (PFN_vkWaitForFences)vkGetDeviceProcAddr(g.dev, "vkWaitForFences");
    auto reset_cmd = (PFN_vkResetCommandBuffer)vkGetDeviceProcAddr(g.dev, "vkResetCommandBuffer");
    auto reset_f = (PFN_vkResetFences)vkGetDeviceProcAddr(g.dev, "vkResetFences");

    FILE* f = std::fopen(spv, "rb");
    if (!f) { std::printf("no spv %s\n", spv); return -1.0; }
    std::fseek(f, 0, SEEK_END); long len = std::ftell(f); std::fseek(f, 0, SEEK_SET);
    std::vector<uint32_t> code((size_t)len / 4);
    if (std::fread(code.data(), 1, (size_t)len, f) != (size_t)len) { std::fclose(f); return -1.0; }
    std::fclose(f);
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = (size_t)len; smi.pCode = code.data();
    VkShaderModule sm; create_shader(g.dev, &smi, nullptr, &sm);
    VkDescriptorSetLayoutBinding b[2]{};
    for (int i = 0; i < 2; ++i) {
        b[i].binding = i; b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1; b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci.bindingCount = 2; dlci.pBindings = b;
    VkDescriptorSetLayout dsl; create_dsl(g.dev, &dlci, nullptr, &dsl);
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1; plci.pSetLayouts = &dsl;
    VkPipelineLayout pl; create_pl(g.dev, &plci, nullptr, &pl);
    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; pci.stage.module = sm; pci.stage.pName = "main";
    pci.layout = pl;
    VkPipeline pipe; VkResult pr = create_pipe(g.dev, VK_NULL_HANDLE, 1, &pci, nullptr, &pipe);
    if (pr != VK_SUCCESS) { std::printf("pipeline r=%d\n", (int)pr); return -1.0; }

    // small output buffer (device-local)
    VkBufferCreateInfo obci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    obci.size = 4u << 20; obci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT; obci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer outb; auto cb = (PFN_vkCreateBuffer)vkGetDeviceProcAddr(g.dev, "vkCreateBuffer");
    cb(g.dev, &obci, nullptr, &outb);
    VkMemoryRequirements oreq;
    auto gr = (PFN_vkGetBufferMemoryRequirements)vkGetDeviceProcAddr(g.dev, "vkGetBufferMemoryRequirements");
    gr(g.dev, outb, &oreq);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(g.phys, &mp);
    uint32_t omt = 0; for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) if ((oreq.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { omt = i; break; }
    VkMemoryAllocateInfo omai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; omai.allocationSize = oreq.size; omai.memoryTypeIndex = omt;
    auto al = (PFN_vkAllocateMemory)vkGetDeviceProcAddr(g.dev, "vkAllocateMemory");
    auto bd = (PFN_vkBindBufferMemory)vkGetDeviceProcAddr(g.dev, "vkBindBufferMemory");
    VkDeviceMemory omem; al(g.dev, &omai, nullptr, &omem); bd(g.dev, outb, omem, 0);

    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1; dpci.poolSizeCount = 1; dpci.pPoolSizes = &ps;
    VkDescriptorPool dp; create_dpool(g.dev, &dpci, nullptr, &dp);
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = dp; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &dsl;
    VkDescriptorSet ds; alloc_ds(g.dev, &dsai, &ds);
    VkDescriptorBufferInfo dbi[2]{};
    dbi[0].buffer = g.buf; dbi[0].range = VK_WHOLE_SIZE;
    dbi[1].buffer = outb; dbi[1].range = VK_WHOLE_SIZE;
    VkWriteDescriptorSet wds[2]{};
    for (int i = 0; i < 2; ++i) {
        wds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds[i].dstSet = ds; wds[i].dstBinding = i; wds[i].descriptorCount = 1;
        wds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wds[i].pBufferInfo = &dbi[i];
    }
    update_ds(g.dev, 2, wds, 0, nullptr);

    reset_cmd(g.cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    begin(g.cmd, &bi);
    bind_pipe(g.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    bind_ds(g.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, nullptr);
    dispatch(g.cmd, groups, 1, 1);
    end(g.cmd);
    reset_f(g.dev, 1, &g.fence);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &g.cmd;
    double t0 = now_ms();
    VkResult r = submit(g.queue, 1, &si, g.fence);
    if (r != VK_SUCCESS) { std::printf("intel submit r=%d\n", (int)r); return -1.0; }
    r = wait(g.dev, 1, &g.fence, VK_TRUE, 5000000000ull);
    double t1 = now_ms();
    if (r != VK_SUCCESS) { std::printf("intel wait r=%d\n", (int)r); return -1.0; }
    return t1 - t0;
}

int main(int argc, char** argv) {
    const char* spv = argc > 1 ? argv[1] : "/tmp/t2.spv";
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &app;
    VkInstance inst; vkCreateInstance(&ici, nullptr, &inst);

    Gpu amd, intel;
    if (!make_device(inst, amd, "9070", 0x1002)) return 1;
    if (!make_device(inst, intel, "Intel", 0x8086)) return 1;

    const VkDeviceSize size = 2560ull * 1440 * 4;   // the 1440p frame
    void* ptr = nullptr;
    if (posix_memalign(&ptr, 4096, (size_t)size) != 0) return 1;
    std::memset(ptr, 0, (size_t)size);
    std::printf("shared buffer %llu bytes at %p\n", (unsigned long long)size, ptr);

    if (!make_shared_buffer(amd, ptr, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, "amd"))
        return 1;
    if (!make_shared_buffer(intel, ptr, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, "intel"))
        return 1;

    for (int i = 0; i < 5; ++i) {
        double f = time_fill(amd, size);
        std::printf("amd fill 1440p frame into host buffer: %.3f ms\n", f);
    }
    uint32_t groups = (uint32_t)((size / 16) / 256);
    for (int i = 0; i < 5; ++i) {
        double d = time_dispatch(intel, spv, groups);
        std::printf("intel dummy compute over the same buffer: %.3f ms\n", d);
    }
    return 0;
}
