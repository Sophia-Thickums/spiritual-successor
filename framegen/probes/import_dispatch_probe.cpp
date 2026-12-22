#include <cstdlib>
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstring>
#include <vector>
static PFN_vkGetDeviceProcAddr gdpa_direct;
static VkDevice make_dev(VkInstance inst, VkPhysicalDevice p, const char* tag){
    uint32_t nf=0; vkGetPhysicalDeviceQueueFamilyProperties(p,&nf,nullptr);
    std::vector<VkQueueFamilyProperties> f(nf); vkGetPhysicalDeviceQueueFamilyProperties(p,&nf,f.data());
    uint32_t q=UINT32_MAX; for(uint32_t i=0;i<nf;i++) if(f[i].queueFlags & VK_QUEUE_COMPUTE_BIT){q=i;break;}
    float pr=1.f; VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qi.queueFamilyIndex=q; qi.queueCount=1; qi.pQueuePriorities=&pr;
    const char* ext[]={"VK_KHR_external_memory_fd","VK_EXT_external_memory_dma_buf"};
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; di.queueCreateInfoCount=1; di.pQueueCreateInfos=&qi;
    di.enabledExtensionCount=2; di.ppEnabledExtensionNames=ext;
    VkDevice d; VkResult r=vkCreateDevice(p,&di,nullptr,&d); printf("%s createDevice r=%d\n",tag,r); return d;
}
int main(){
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion=VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo=&app;
    VkInstance inst; vkCreateInstance(&ici,nullptr,&inst);
    uint32_t n=0; vkEnumeratePhysicalDevices(inst,&n,nullptr); std::vector<VkPhysicalDevice> p(n); vkEnumeratePhysicalDevices(inst,&n,p.data());
    VkPhysicalDevice amd=0, intel=0;
    for(auto d:p){ VkPhysicalDeviceProperties pr{}; vkGetPhysicalDeviceProperties(d,&pr);
        if(pr.vendorID==0x1002 && strstr(pr.deviceName,"9070")) amd=d;
        if(pr.vendorID==0x8086) intel=d; }
    if(!amd||!intel){ printf("missing devices\n"); return 1; }
    VkDevice da=make_dev(inst,amd,"amd"), di=make_dev(inst,intel,"intel");
    PFN_vkGetDeviceProcAddr gda=(PFN_vkGetDeviceProcAddr)vkGetInstanceProcAddr(inst,"vkGetDeviceProcAddr");
    auto cb=(PFN_vkCreateBuffer)gda(da,"vkCreateBuffer");
    auto gr=(PFN_vkGetBufferMemoryRequirements)gda(da,"vkGetBufferMemoryRequirements");
    auto al=(PFN_vkAllocateMemory)gda(da,"vkAllocateMemory");
    auto bd=(PFN_vkBindBufferMemory)gda(da,"vkBindBufferMemory");
    auto gfd=(PFN_vkGetMemoryFdKHR)gda(da,"vkGetMemoryFdKHR");
    auto cb2=(PFN_vkCreateBuffer)gda(di,"vkCreateBuffer");
    auto gr2=(PFN_vkGetBufferMemoryRequirements)gda(di,"vkGetBufferMemoryRequirements");
    auto al2=(PFN_vkAllocateMemory)gda(di,"vkAllocateMemory");
    auto bd2=(PFN_vkBindBufferMemory)gda(di,"vkBindBufferMemory");
    VkDeviceSize size=2560ull*1440*4;
    VkExternalMemoryBufferCreateInfo ex{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO}; ex.handleTypes=VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bi.pNext=&ex; bi.size=size; bi.usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT; bi.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer bufA; VkResult r=cb(da,&bi,nullptr,&bufA); printf("amd createBuffer r=%d\n",r);
    VkMemoryRequirements req; gr(da,bufA,&req);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(amd,&mp);
    uint32_t mt=UINT32_MAX; for(uint32_t i=0;i<mp.memoryTypeCount;i++) if((req.memoryTypeBits&(1u<<i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)){mt=i;break;}
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO}; ded.buffer=bufA;
    VkExportMemoryAllocateInfo exp{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO}; exp.handleTypes=VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT; exp.pNext=&ded;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; mai.pNext=&exp; mai.allocationSize=req.size; mai.memoryTypeIndex=mt;
    VkDeviceMemory memA; r=al(da,&mai,nullptr,&memA); printf("amd alloc r=%d (req %llu mt %u)\n",r,(unsigned long long)req.size,mt);
    r=bd(da,bufA,memA,0); printf("amd bind r=%d\n",r);
    VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR}; gi.memory=memA; gi.handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int fd=-1; r=gfd(da,&gi,&fd); printf("get fd r=%d fd=%d\n",r,fd);

    PFN_vkGetMemoryFdPropertiesKHR gfdp=(PFN_vkGetMemoryFdPropertiesKHR)gda(di,"vkGetMemoryFdPropertiesKHR");
    if(gfdp){ VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR}; VkResult rr=gfdp(di,VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,fd,&fp); printf("fd props r=%d bits=0x%x\n",rr,fp.memoryTypeBits); }
    VkPhysicalDeviceProperties ppi{}; vkGetPhysicalDeviceProperties(intel,&ppi); printf("maxStorageBufferRange=%u maxMemoryAllocationSize=%llu\n",ppi.limits.maxStorageBufferRange,0ull);
    VkBuffer bufI; r=cb2(di,&bi,nullptr,&bufI); printf("intel createBuffer r=%d\n",r);
    VkMemoryRequirements req2; gr2(di,bufI,&req2); printf("intel req size=%llu bits=0x%x\n",(unsigned long long)req2.size,req2.memoryTypeBits);
    VkPhysicalDeviceMemoryProperties mp2; vkGetPhysicalDeviceMemoryProperties(intel,&mp2);
    for(uint32_t i=0;i<mp2.memoryTypeCount;i++) if(req2.memoryTypeBits&(1u<<i)) printf("  type %u flags=0x%x\n",i,mp2.memoryTypes[i].propertyFlags);
    // try each compatible memory type, with dedicated info
    VkDeviceMemory memI_last=VK_NULL_HANDLE; int oktype=-1;
    for (uint32_t i=0;i<mp2.memoryTypeCount;i++){ if(!(req2.memoryTypeBits&(1u<<i))) continue;
      VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR}; imp.handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT; imp.fd=fd;
      VkMemoryDedicatedAllocateInfo ded2{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO}; ded2.buffer=bufI; imp.pNext=&ded2;
      VkMemoryAllocateInfo m2{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; m2.pNext=&imp; m2.allocationSize=req2.size; m2.memoryTypeIndex=i;
      VkDeviceMemory memI; VkResult rr=al2(di,&m2,nullptr,&memI); printf("intel alloc type %u -> %d\n",i,rr);
      if(rr==VK_SUCCESS){ printf("bind -> %d\n",bd2(di,bufI,memI,0)); if(rr==VK_SUCCESS && memI){ memI_last=memI; oktype=i; } }
    }
    if (!memI_last) return 1;
    // ---- compute dispatch over the imported buffer
    auto mk=(PFN_vkGetDeviceProcAddr)gda(di,"");
    #define F(n,t) t n=(t)gda(di,#n)
    F(vkCreateShaderModule,PFN_vkCreateShaderModule); F(vkCreateDescriptorSetLayout,PFN_vkCreateDescriptorSetLayout); F(vkCreatePipelineLayout,PFN_vkCreatePipelineLayout); F(vkCreateComputePipelines,PFN_vkCreateComputePipelines);
    F(vkCreateDescriptorPool,PFN_vkCreateDescriptorPool); F(vkAllocateDescriptorSets,PFN_vkAllocateDescriptorSets); F(vkUpdateDescriptorSets,PFN_vkUpdateDescriptorSets);
    F(vkCreateCommandPool,PFN_vkCreateCommandPool); F(vkAllocateCommandBuffers,PFN_vkAllocateCommandBuffers); F(vkCreateFence,PFN_vkCreateFence); F(vkBeginCommandBuffer,PFN_vkBeginCommandBuffer); F(vkEndCommandBuffer,PFN_vkEndCommandBuffer);
    F(vkCmdBindPipeline,PFN_vkCmdBindPipeline); F(vkCmdBindDescriptorSets,PFN_vkCmdBindDescriptorSets); F(vkCmdDispatch,PFN_vkCmdDispatch); F(vkQueueSubmit,PFN_vkQueueSubmit); F(vkWaitForFences,PFN_vkWaitForFences);
    uint32_t nq2=0; vkGetPhysicalDeviceQueueFamilyProperties(intel,&nq2,nullptr); std::vector<VkQueueFamilyProperties> q2(nq2); vkGetPhysicalDeviceQueueFamilyProperties(intel,&nq2,q2.data());
    uint32_t qf2=0; for(uint32_t i=0;i<nq2;i++) if(q2[i].queueFlags&VK_QUEUE_COMPUTE_BIT){qf2=i;break;}
    VkQueue que; vkGetDeviceQueue(di,qf2,0,&que);
    VkBufferCreateInfo obci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; obci.size=size/4; obci.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT; obci.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer outb; cb2(di,&obci,nullptr,&outb); VkMemoryRequirements oreq; gr2(di,outb,&oreq);
    VkMemoryAllocateInfo omai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; omai.allocationSize=oreq.size; omai.memoryTypeIndex=1; VkDeviceMemory omem; al2(di,&omai,nullptr,&omem); bd2(di,outb,omem,0);
    FILE* f=fopen("/tmp/t2.spv","rb"); fseek(f,0,SEEK_END); long len=ftell(f); fseek(f,0,SEEK_SET); std::vector<uint32_t> code(len/4); fread(code.data(),1,len,f); fclose(f);
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; smi.codeSize=len; smi.pCode=code.data(); VkShaderModule sm; vkCreateShaderModule(di,&smi,nullptr,&sm);
    VkDescriptorSetLayoutBinding b[2]{}; b[0].binding=0;b[0].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;b[0].descriptorCount=1;b[0].stageFlags=VK_SHADER_STAGE_COMPUTE_BIT;
    b[1].binding=1;b[1].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;b[1].descriptorCount=1;b[1].stageFlags=VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; dlci.bindingCount=2; dlci.pBindings=b; VkDescriptorSetLayout dsl; vkCreateDescriptorSetLayout(di,&dlci,nullptr,&dsl);
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; plci.setLayoutCount=1; plci.pSetLayouts=&dsl; VkPipelineLayout pl; vkCreatePipelineLayout(di,&plci,nullptr,&pl);
    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO}; pci.stage.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; pci.stage.stage=VK_SHADER_STAGE_COMPUTE_BIT; pci.stage.module=sm; pci.stage.pName="main"; pci.layout=pl;
    VkPipeline pipe; VkResult prr=vkCreateComputePipelines(di,VK_NULL_HANDLE,1,&pci,nullptr,&pipe); printf("pipeline r=%d\n",prr);
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,2}; VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO}; dpci.maxSets=1; dpci.poolSizeCount=1; dpci.pPoolSizes=&ps; VkDescriptorPool dp; vkCreateDescriptorPool(di,&dpci,nullptr,&dp);
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO}; dsai.descriptorPool=dp; dsai.descriptorSetCount=1; dsai.pSetLayouts=&dsl; VkDescriptorSet ds; vkAllocateDescriptorSets(di,&dsai,&ds);
    VkDescriptorBufferInfo dbi[2]{}; dbi[0].buffer=bufI; dbi[0].range=size; dbi[1].buffer=outb; dbi[1].range=size/4;
    VkWriteDescriptorSet w[2]{}; for(int i=0;i<2;i++){w[i].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[i].dstSet=ds; w[i].dstBinding=i; w[i].descriptorCount=1; w[i].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[i].pBufferInfo=&dbi[i];}
    vkUpdateDescriptorSets(di,2,w,0,nullptr);
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; cpci.queueFamilyIndex=qf2; VkCommandPool cp; vkCreateCommandPool(di,&cpci,nullptr,&cp);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; cai.commandPool=cp; cai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount=1; VkCommandBuffer cbv; vkAllocateCommandBuffers(di,&cai,&cbv);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence fence; vkCreateFence(di,&fci,nullptr,&fence);
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; cbi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT; vkBeginCommandBuffer(cbv,&cbi);
    if (getenv("PROBE_COPY")) {
        auto cbc=(PFN_vkCmdCopyBuffer)gda(di,"vkCmdCopyBuffer");
        VkBufferCopy rc{}; rc.size=size/4;
        cbc(cbv,bufI,outb,1,&rc);
    } else {
        vkCmdBindPipeline(cbv,VK_PIPELINE_BIND_POINT_COMPUTE,pipe); vkCmdBindDescriptorSets(cbv,VK_PIPELINE_BIND_POINT_COMPUTE,pl,0,1,&ds,0,nullptr);
        vkCmdDispatch(cbv,(uint32_t)((size/16)/256),1,1);
    }
    vkEndCommandBuffer(cbv);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount=1; si.pCommandBuffers=&cbv;
    VkResult sr=vkQueueSubmit(que,1,&si,fence); printf("submit over imported buffer r=%d\n",sr);
    VkResult wr=vkWaitForFences(di,1,&fence,VK_TRUE,5000000000ull); printf("wait r=%d\n",wr);
    return 0;
}
