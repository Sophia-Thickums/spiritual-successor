// spirit_offload_worker — the Arc B580 side of the frame-offload experiment (2026-12-22).
//
// Runs as its own process with its own Vulkan instance (no pin, no MESA_VK_DEVICE_SELECT), picks
// the Intel GPU, listens on a Unix socket, and for every frame the layer hands it:
//   * imports the dma-buf fd of the exported buffer (first time only)
//   * runs the dummy compute pass (worker.spv) over the whole frame
//   * replies with the wall-clock time it took (submit -> fence signalled)
//
// Usage: spirit_offload_worker <socket-path> <shader.spv>
// Protocol (little-endian structs):
//   Msg { magic=0x534F4646, type, a, b, c }   type 1 = attach (a=w, b=h, c=bytes; fd via SCM_RIGHTS)
//                                             type 2 = frame  (a=seq)
//   Reply { magic, seq, ok, pad, ms }

#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/un.h>
#include <unistd.h>
#include <cerrno>

namespace {

const uint32_t MAGIC = 0x534F4646u;

struct Msg {
    uint32_t magic;
    uint32_t type;
    uint32_t a;
    uint32_t b;
    uint64_t c;
};

struct Reply {
    uint32_t magic;
    uint32_t seq;
    uint32_t ok;
    uint32_t pad;
    double ms;
};

double now_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) * 1000.0 + double(ts.tv_nsec) / 1e6;
}

ssize_t recv_msg(int fd, Msg* m, int* out_fd) {
    *out_fd = -1;
    struct iovec iov{m, sizeof(*m)};
    char cbuf[CMSG_SPACE(sizeof(int))];
    std::memset(cbuf, 0, sizeof(cbuf));
    struct msghdr hdr{};
    hdr.msg_iov = &iov;
    hdr.msg_iovlen = 1;
    hdr.msg_control = cbuf;
    hdr.msg_controllen = sizeof(cbuf);
    ssize_t n = recvmsg(fd, &hdr, 0);
    if (n <= 0) return n;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&hdr); c; c = CMSG_NXTHDR(&hdr, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
            std::memcpy(out_fd, CMSG_DATA(c), sizeof(int));
    return n;
}

bool send_reply(int fd, const Reply& r) {
    ssize_t n = send(fd, &r, sizeof(r), MSG_NOSIGNAL);
    return n == (ssize_t)sizeof(r);
}

struct Vk {
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;

    VkBuffer frame_buf = VK_NULL_HANDLE;
    VkDeviceMemory frame_mem = VK_NULL_HANDLE;
    VkDeviceSize frame_size = 0;

    VkBuffer out_buf = VK_NULL_HANDLE;
    VkDeviceMemory out_mem = VK_NULL_HANDLE;

    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet dset = VK_NULL_HANDLE;

    VkCommandPool cmdpool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkQueryPool qpool = VK_NULL_HANDLE;
    float ts_period = 0.0f;
    bool ready = false;
};

template <typename T> T fn(Vk& v, const char* name) {
    return reinterpret_cast<T>(v.gdpa(v.dev, name));
}

uint32_t find_mem_type(VkInstance inst, VkPhysicalDevice phys, VkMemoryRequirements req, bool device_local) {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (1u << i))) continue;
        if (!device_local || (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            return i;
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if (req.memoryTypeBits & (1u << i)) return i;
    return UINT32_MAX;
}

bool build_pipeline(Vk& v, VkInstance inst, VkPhysicalDevice phys, const char* spv_path) {
    auto create_shader = fn<PFN_vkCreateShaderModule>(v, "vkCreateShaderModule");
    auto create_dsl = fn<PFN_vkCreateDescriptorSetLayout>(v, "vkCreateDescriptorSetLayout");
    auto create_pl = fn<PFN_vkCreatePipelineLayout>(v, "vkCreatePipelineLayout");
    auto create_pipe = fn<PFN_vkCreateComputePipelines>(v, "vkCreateComputePipelines");
    auto create_dpool = fn<PFN_vkCreateDescriptorPool>(v, "vkCreateDescriptorPool");
    auto alloc_ds = fn<PFN_vkAllocateDescriptorSets>(v, "vkAllocateDescriptorSets");
    auto update_ds = fn<PFN_vkUpdateDescriptorSets>(v, "vkUpdateDescriptorSets");
    auto create_pool = fn<PFN_vkCreateCommandPool>(v, "vkCreateCommandPool");
    auto alloc_cmd = fn<PFN_vkAllocateCommandBuffers>(v, "vkAllocateCommandBuffers");
    auto create_fence = fn<PFN_vkCreateFence>(v, "vkCreateFence");
    auto create_q = fn<PFN_vkCreateQueryPool>(v, "vkCreateQueryPool");
    if (!create_shader || !create_dsl || !create_pl || !create_pipe || !create_dpool || !alloc_ds ||
        !update_ds || !create_pool || !alloc_cmd || !create_fence || !create_q)
        return false;

    FILE* f = std::fopen(spv_path, "rb");
    if (!f) { std::fprintf(stderr, "worker: cannot open shader %s\n", spv_path); return false; }
    std::fseek(f, 0, SEEK_END);
    long len = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint32_t> code((size_t)len / 4);
    if (std::fread(code.data(), 1, (size_t)len, f) != (size_t)len) { std::fclose(f); return false; }
    std::fclose(f);

    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = (size_t)len;
    smci.pCode = code.data();
    VkShaderModule sm = VK_NULL_HANDLE;
    if (create_shader(v.dev, &smci, nullptr, &sm) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding binds[2]{};
    binds[0].binding = 0; binds[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    binds[0].descriptorCount = 1; binds[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    binds[1].binding = 1; binds[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    binds[1].descriptorCount = 1; binds[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 2; dslci.pBindings = binds;
    if (create_dsl(v.dev, &dslci, nullptr, &v.dsl) != VK_SUCCESS) return false;

    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1; plci.pSetLayouts = &v.dsl;
    if (create_pl(v.dev, &plci, nullptr, &v.pl) != VK_SUCCESS) return false;

    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pci.stage.module = sm;
    pci.stage.pName = "main";
    pci.layout = v.pl;
    if (create_pipe(v.dev, VK_NULL_HANDLE, 1, &pci, nullptr, &v.pipe) != VK_SUCCESS) return false;

    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1; dpci.poolSizeCount = 1; dpci.pPoolSizes = &ps;
    if (create_dpool(v.dev, &dpci, nullptr, &v.dpool) != VK_SUCCESS) return false;
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = v.dpool; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &v.dsl;
    if (alloc_ds(v.dev, &dsai, &v.dset) != VK_SUCCESS) return false;

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    // The pool family index: we only have one queue family that takes compute; find it again.
    VkQueueFamilyProperties qp[8]; uint32_t nq = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qp);
    for (uint32_t i = 0; i < nq; ++i)
        if (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { cpci.queueFamilyIndex = i; break; }
    if (create_pool(v.dev, &cpci, nullptr, &v.cmdpool) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = v.cmdpool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
    if (alloc_cmd(v.dev, &cbai, &v.cmd) != VK_SUCCESS) return false;

    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (create_fence(v.dev, &fci, nullptr, &v.fence) != VK_SUCCESS) return false;

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(phys, &props);
    v.ts_period = props.limits.timestampPeriod;
    VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qci.queryType = VK_QUERY_TYPE_TIMESTAMP; qci.queryCount = 2;
    create_q(v.dev, &qci, nullptr, &v.qpool);

    v.ready = true;
    return true;
}

bool import_frame(Vk& v, VkInstance inst, VkPhysicalDevice phys, int fd, uint32_t w, uint32_t h,
                  uint64_t bytes) {
    auto create_buffer = fn<PFN_vkCreateBuffer>(v, "vkCreateBuffer");
    auto get_reqs = fn<PFN_vkGetBufferMemoryRequirements>(v, "vkGetBufferMemoryRequirements");
    auto allocate = fn<PFN_vkAllocateMemory>(v, "vkAllocateMemory");
    auto bind = fn<PFN_vkBindBufferMemory>(v, "vkBindBufferMemory");
    auto update_ds = fn<PFN_vkUpdateDescriptorSets>(v, "vkUpdateDescriptorSets");
    auto ghp = fn<PFN_vkGetMemoryHostPointerPropertiesEXT>(v, "vkGetMemoryHostPointerPropertiesEXT");
    if (!create_buffer || !get_reqs || !allocate || !bind || !update_ds || !ghp) return false;

    // Host-memory path: the fd is a memfd; mmap it here and import the pointer as host memory.
    void* ptr = mmap(nullptr, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        std::fprintf(stderr, "worker: mmap(memfd) failed: %s\n", std::strerror(errno));
        return false;
    }
    VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkResult hr = ghp(v.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hpp);
    if (hr != VK_SUCCESS) {
        std::fprintf(stderr, "worker: vkGetMemoryHostPointerPropertiesEXT failed (%d)\n", (int)hr);
        return false;
    }

    VkExternalMemoryBufferCreateInfo exti{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    exti.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.pNext = &exti;
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (create_buffer(v.dev, &bci, nullptr, &v.frame_buf) != VK_SUCCESS) {
        std::fprintf(stderr, "worker: vkCreateBuffer(host import) failed\n"); return false;
    }
    VkMemoryRequirements req{};
    get_reqs(v.dev, v.frame_buf, &req);

    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint32_t mt = UINT32_MAX;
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
        r = allocate(v.dev, &mai, nullptr, &mem);
        if (r == VK_SUCCESS) { mt = i; break; }
    }
    if (mt == UINT32_MAX) {
        std::fprintf(stderr, "worker: host-pointer import failed on every type (last r=%d)\n", (int)r);
        return false;
    }
    v.frame_mem = mem;
    if (bind(v.dev, v.frame_buf, v.frame_mem, 0) != VK_SUCCESS) {
        std::fprintf(stderr, "worker: bind(host import) failed\n");
        return false;
    }

    // Output buffer (4 uints in -> 1 uint out).
    VkDeviceSize out_bytes = (bytes / 4) < 4 ? 4 : bytes / 4;
    VkBufferCreateInfo obci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    obci.size = out_bytes;
    obci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    obci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (create_buffer(v.dev, &obci, nullptr, &v.out_buf) != VK_SUCCESS) return false;
    VkMemoryRequirements oreq{};
    get_reqs(v.dev, v.out_buf, &oreq);
    uint32_t omt = find_mem_type(inst, phys, oreq, true);
    VkMemoryAllocateInfo omai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    omai.allocationSize = oreq.size;
    omai.memoryTypeIndex = omt;
    if (allocate(v.dev, &omai, nullptr, &v.out_mem) != VK_SUCCESS) return false;
    if (bind(v.dev, v.out_buf, v.out_mem, 0) != VK_SUCCESS) return false;

    VkDescriptorBufferInfo bi[2]{};
    bi[0].buffer = v.frame_buf; bi[0].offset = 0; bi[0].range = bytes;
    bi[1].buffer = v.out_buf;   bi[1].offset = 0; bi[1].range = out_bytes;
    VkWriteDescriptorSet wds[2]{};
    wds[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wds[0].dstSet = v.dset; wds[0].dstBinding = 0; wds[0].descriptorCount = 1;
    wds[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wds[0].pBufferInfo = &bi[0];
    wds[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wds[1].dstSet = v.dset; wds[1].dstBinding = 1; wds[1].descriptorCount = 1;
    wds[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wds[1].pBufferInfo = &bi[1];
    update_ds(v.dev, 2, wds, 0, nullptr);

    v.frame_size = bytes;
    std::fprintf(stderr, "worker: imported dma-buf %ux%u %llu bytes (mem type %u, req %llu)\n", w, h,
                 (unsigned long long)bytes, mt, (unsigned long long)req.size);
    return true;
}

double run_frame(Vk& v) {
    auto begin = fn<PFN_vkBeginCommandBuffer>(v, "vkBeginCommandBuffer");
    auto end = fn<PFN_vkEndCommandBuffer>(v, "vkEndCommandBuffer");
    auto bind_pipe = fn<PFN_vkCmdBindPipeline>(v, "vkCmdBindPipeline");
    auto bind_ds = fn<PFN_vkCmdBindDescriptorSets>(v, "vkCmdBindDescriptorSets");
    auto dispatch = fn<PFN_vkCmdDispatch>(v, "vkCmdDispatch");
    auto reset_cmd = fn<PFN_vkResetCommandBuffer>(v, "vkResetCommandBuffer");
    auto reset_fence = fn<PFN_vkResetFences>(v, "vkResetFences");
    auto submit = fn<PFN_vkQueueSubmit>(v, "vkQueueSubmit");
    auto wait = fn<PFN_vkWaitForFences>(v, "vkWaitForFences");
    auto cmd_ts = fn<PFN_vkCmdWriteTimestamp>(v, "vkCmdWriteTimestamp");
    auto cmd_reset_q = fn<PFN_vkCmdResetQueryPool>(v, "vkCmdResetQueryPool");
    auto get_q = fn<PFN_vkGetQueryPoolResults>(v, "vkGetQueryPoolResults");
    if (!begin || !end || !bind_pipe || !bind_ds || !dispatch || !reset_cmd || !reset_fence || !submit || !wait)
        return -1.0;

    if (reset_cmd(v.cmd, 0) != VK_SUCCESS) { std::fprintf(stderr, "worker: reset_cmd failed\n"); return -1.0; }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (begin(v.cmd, &bi) != VK_SUCCESS) { std::fprintf(stderr, "worker: begin failed\n"); return -1.0; }
    if (cmd_reset_q && cmd_ts && v.qpool) {
        cmd_reset_q(v.cmd, v.qpool, 0, 2);
        cmd_ts(v.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, v.qpool, 0);
    }
    bind_pipe(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.pipe);
    bind_ds(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.pl, 0, 1, &v.dset, 0, nullptr);
    uint32_t groups = (uint32_t)((v.frame_size / 16) / 256);
    if (groups < 1) groups = 1;
    dispatch(v.cmd, groups, 1, 1);
    if (cmd_ts && v.qpool) cmd_ts(v.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, v.qpool, 1);
    if (end(v.cmd) != VK_SUCCESS) { std::fprintf(stderr, "worker: end failed\n"); return -1.0; }

    reset_fence(v.dev, 1, &v.fence);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &v.cmd;
    double t0 = now_ms();
    VkResult sr = submit(v.queue, 1, &si, v.fence);
    if (sr != VK_SUCCESS) { std::fprintf(stderr, "worker: submit failed (%d)\n", (int)sr); return -1.0; }
    VkResult wr = wait(v.dev, 1, &v.fence, VK_TRUE, 5000000000ull);
    if (wr != VK_SUCCESS) { std::fprintf(stderr, "worker: fence wait failed (%d)\n", (int)wr); return -1.0; }
    double t1 = now_ms();
    double gpu_ms = -1.0;
    if (get_q && v.qpool) {
        uint64_t ts[2] = {0, 0};
        if (get_q(v.dev, v.qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
            gpu_ms = double(ts[1] - ts[0]) * double(v.ts_period) / 1e6;
    }
    (void)gpu_ms;
    return t1 - t0;
}

}  // namespace

int main(int argc, char** argv) {
    const char* sockpath = argc > 1 ? argv[1] : "/tmp/spirit-offload.sock";
    const char* spv = argc > 2 ? argv[2] : "worker.spv";

    // The worker must NOT inherit the game's pin or its layer list.
    unsetenv("VK_INSTANCE_LAYERS");
    unsetenv("VK_LOADER_LAYERS_ENABLE");
    unsetenv("MESA_VK_DEVICE_SELECT");
    unsetenv("VK_DRIVER_FILES");
    unsetenv("VK_ICD_FILENAMES");

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "spirit-offload-worker";
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = vkCreateInstance(&ici, nullptr, &inst);
    if (r != VK_SUCCESS) { std::fprintf(stderr, "worker: vkCreateInstance failed (%d)\n", (int)r); return 1; }

    uint32_t nd = 0;
    vkEnumeratePhysicalDevices(inst, &nd, nullptr);
    std::vector<VkPhysicalDevice> pds(nd);
    vkEnumeratePhysicalDevices(inst, &nd, pds.data());
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    for (auto p : pds) {
        VkPhysicalDeviceProperties pr{};
        vkGetPhysicalDeviceProperties(p, &pr);
        std::fprintf(stderr, "worker: sees %s\n", pr.deviceName);
        if (pr.vendorID == 0x8086) phys = p;
    }
    if (!phys) { std::fprintf(stderr, "worker: no Intel GPU found\n"); return 1; }

    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf.data());
    uint32_t qfi = UINT32_MAX;
    for (uint32_t i = 0; i < nq; ++i) if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { qfi = i; break; }
    if (qfi == UINT32_MAX) { std::fprintf(stderr, "worker: no compute queue\n"); return 1; }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = qfi; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    const char* exts[] = {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_external_memory_host"};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 3; dci.ppEnabledExtensionNames = exts;
    VkDevice dev = VK_NULL_HANDLE;
    r = vkCreateDevice(phys, &dci, nullptr, &dev);
    if (r != VK_SUCCESS) { std::fprintf(stderr, "worker: vkCreateDevice failed (%d)\n", (int)r); return 1; }

    Vk v;
    v.dev = dev;
    v.gdpa = vkGetDeviceProcAddr;
    vkGetDeviceQueue(dev, qfi, 0, &v.queue);
    if (!build_pipeline(v, inst, phys, spv)) { std::fprintf(stderr, "worker: pipeline build failed\n"); return 1; }

    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    std::strncpy(sa.sun_path, sockpath, sizeof(sa.sun_path) - 1);
    unlink(sockpath);
    if (bind(srv, (struct sockaddr*)&sa, sizeof(sa)) != 0) {
        std::fprintf(stderr, "worker: bind(%s) failed: %s\n", sockpath, std::strerror(errno));
        return 1;
    }
    if (listen(srv, 1) != 0) { std::fprintf(stderr, "worker: listen failed\n"); return 1; }
    std::fprintf(stderr, "worker: listening on %s\n", sockpath);
    std::fflush(stderr);

    int conn = accept(srv, nullptr, nullptr);
    if (conn < 0) { std::fprintf(stderr, "worker: accept failed\n"); return 1; }
    std::fprintf(stderr, "worker: layer connected\n");
    std::fflush(stderr);

    for (;;) {
        Msg m{};
        int fd = -1;
        ssize_t n = recv_msg(conn, &m, &fd);
        if (n <= 0) break;
        if (m.magic != MAGIC) { std::fprintf(stderr, "worker: bad magic\n"); break; }
        Reply rep{};
        rep.magic = MAGIC;
        if (m.type == 1) {
            rep.seq = 0;
            rep.ok = import_frame(v, inst, phys, fd, m.a, m.b, m.c) ? 1 : 0;
            rep.ms = 0.0;
            if (fd >= 0) close(fd);
            std::fprintf(stderr, "worker: attach %ux%u -> %s\n", m.a, m.b, rep.ok ? "ok" : "FAILED");
            std::fflush(stderr);
            send_reply(conn, rep);
        } else if (m.type == 2) {
            rep.seq = m.a;
            double ms = v.ready ? run_frame(v) : -1.0;
            rep.ok = ms >= 0.0 ? 1 : 0;
            rep.ms = ms;
            send_reply(conn, rep);
        } else {
            rep.seq = 0; rep.ok = 0; rep.ms = 0.0;
            send_reply(conn, rep);
        }
    }
    std::fprintf(stderr, "worker: layer disconnected\n");
    return 0;
}
