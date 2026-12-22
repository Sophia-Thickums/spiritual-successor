#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include <cstdlib>
#include <sys/mman.h>
#include <unistd.h>
#include <cstdint>
int main(int argc, char** argv){
    const char* spv=argv[1];
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion=VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo=&app;
    VkInstance inst; vkCreateInstance(&ici,nullptr,&inst);
    uint32_t n=0; vkEnumeratePhysicalDevices(inst,&n,nullptr); std::vector<VkPhysicalDevice> p(n); vkEnumeratePhysicalDevices(inst,&n,p.data());
    VkPhysicalDevice intel=0; for(auto d:p){ VkPhysicalDeviceProperties pr{}; vkGetPhysicalDeviceProperties(d,&pr); if(pr.vendorID==0x1002 && strstr(pr.deviceName,"9070")) intel=d; }
    uint32_t nq=0; vkGetPhysicalDeviceQueueFamilyProperties(intel,&nq,nullptr); std::vector<VkQueueFamilyProperties> qf(nq); vkGetPhysicalDeviceQueueFamilyProperties(intel,&nq,qf.data());
    uint32_t qfi=UINT32_MAX; for(uint32_t i=0;i<nq;i++) if(qf[i].queueFlags&VK_QUEUE_COMPUTE_BIT){qfi=i;break;}
    float pr=1.f; VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qi.queueFamilyIndex=qfi; qi.queueCount=1; qi.pQueuePriorities=&pr;
    const char* ext[]={"VK_KHR_external_memory_fd","VK_EXT_external_memory_dma_buf","VK_EXT_external_memory_host"};
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; di.queueCreateInfoCount=1; di.pQueueCreateInfos=&qi; di.enabledExtensionCount=3; di.ppEnabledExtensionNames=ext;
    VkDevice dev; vkCreateDevice(intel,&di,nullptr,&dev); VkQueue queue; vkGetDeviceQueue(dev,qfi,0,&queue);
    PFN_vkGetDeviceProcAddr gd=(PFN_vkGetDeviceProcAddr)vkGetInstanceProcAddr(inst,"vkGetDeviceProcAddr");
    #define F(n,t) t n=(t)gd(dev,#n)
    F(vkCreateBuffer,PFN_vkCreateBuffer); F(vkGetBufferMemoryRequirements,PFN_vkGetBufferMemoryRequirements); F(vkAllocateMemory,PFN_vkAllocateMemory); F(vkBindBufferMemory,PFN_vkBindBufferMemory);
    F(vkCreateShaderModule,PFN_vkCreateShaderModule); F(vkCreateDescriptorSetLayout,PFN_vkCreateDescriptorSetLayout); F(vkCreatePipelineLayout,PFN_vkCreatePipelineLayout); F(vkCreateComputePipelines,PFN_vkCreateComputePipelines);
    F(vkCreateDescriptorPool,PFN_vkCreateDescriptorPool); F(vkAllocateDescriptorSets,PFN_vkAllocateDescriptorSets); F(vkUpdateDescriptorSets,PFN_vkUpdateDescriptorSets);
    F(vkCreateCommandPool,PFN_vkCreateCommandPool); F(vkAllocateCommandBuffers,PFN_vkAllocateCommandBuffers); F(vkCreateFence,PFN_vkCreateFence); F(vkBeginCommandBuffer,PFN_vkBeginCommandBuffer); F(vkEndCommandBuffer,PFN_vkEndCommandBuffer);
    F(vkCmdBindPipeline,PFN_vkCmdBindPipeline); F(vkCmdBindDescriptorSets,PFN_vkCmdBindDescriptorSets); F(vkCmdDispatch,PFN_vkCmdDispatch); F(vkQueueSubmit,PFN_vkQueueSubmit); F(vkWaitForFences,PFN_vkWaitForFences); F(vkResetFences,PFN_vkResetFences); F(vkResetCommandBuffer,PFN_vkResetCommandBuffer);
    VkDeviceSize size=2560ull*1440*4;
    int mfd=memfd_create("frame",0); ftruncate(mfd,(off_t)size); void* ptr=mmap(nullptr,size,PROT_READ|PROT_WRITE,MAP_SHARED,mfd,0);
    printf("memfd=%d ptr=%p\n",mfd,ptr);
    auto ghp=(PFN_vkGetMemoryHostPointerPropertiesEXT)gd(dev,"vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkResult hr=ghp(dev,VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,ptr,&hpp);
    printf("host ptr props r=%d bits=0x%x\n",hr,hpp.memoryTypeBits);
    VkExternalMemoryBufferCreateInfo hxi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO}; hxi.handleTypes=VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bci.pNext=&hxi; bci.size=size; bci.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT; bci.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buf; VkResult r=vkCreateBuffer(dev,&bci,nullptr,&buf);
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(dev,buf,&req);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(intel,&mp);
    VkDeviceMemory mem=VK_NULL_HANDLE; uint32_t mt=UINT32_MAX; VkResult ar=VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for(uint32_t i=0;i<mp.memoryTypeCount;i++){ if(!(req.memoryTypeBits&(1u<<i))) continue; if(!(hpp.memoryTypeBits&(1u<<i))) continue;
        VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT}; imp.handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT; imp.pHostPointer=ptr;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; mai.pNext=&imp; mai.allocationSize=req.size; mai.memoryTypeIndex=i;
        ar=vkAllocateMemory(dev,&mai,nullptr,&mem); printf("host import type %u r=%d\n",i,ar); if(ar==VK_SUCCESS){mt=i;break;} }
    if(mt==UINT32_MAX){ return 1; }
    printf("bound=%d\n", (int)vkBindBufferMemory(dev,buf,mem,0));
    VkBufferCreateInfo ob{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; ob.size=size/4; ob.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT; ob.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer out; vkCreateBuffer(dev,&ob,nullptr,&out); VkMemoryRequirements oreq; vkGetBufferMemoryRequirements(dev,out,&oreq);
    VkMemoryAllocateInfo omai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; omai.allocationSize=oreq.size; omai.memoryTypeIndex=mt; VkDeviceMemory omem; vkAllocateMemory(dev,&omai,nullptr,&omem); vkBindBufferMemory(dev,out,omem,0);
    FILE* f=fopen(spv,"rb"); fseek(f,0,SEEK_END); long len=ftell(f); fseek(f,0,SEEK_SET); std::vector<uint32_t> code(len/4); fread(code.data(),1,len,f); fclose(f);
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; smi.codeSize=len; smi.pCode=code.data(); VkShaderModule sm; vkCreateShaderModule(dev,&smi,nullptr,&sm);
    VkDescriptorSetLayoutBinding b[2]{}; b[0].binding=0;b[0].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;b[0].descriptorCount=1;b[0].stageFlags=VK_SHADER_STAGE_COMPUTE_BIT;
    b[1].binding=1;b[1].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;b[1].descriptorCount=1;b[1].stageFlags=VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; dlci.bindingCount=2; dlci.pBindings=b; VkDescriptorSetLayout dsl; vkCreateDescriptorSetLayout(dev,&dlci,nullptr,&dsl);
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; plci.setLayoutCount=1; plci.pSetLayouts=&dsl; VkPipelineLayout pl; vkCreatePipelineLayout(dev,&plci,nullptr,&pl);
    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO}; pci.stage.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; pci.stage.stage=VK_SHADER_STAGE_COMPUTE_BIT; pci.stage.module=sm; pci.stage.pName="main"; pci.layout=pl;
    VkPipeline pipe; r=vkCreateComputePipelines(dev,VK_NULL_HANDLE,1,&pci,nullptr,&pipe); printf("pipeline r=%d\n",r);
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,2}; VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO}; dpci.maxSets=1; dpci.poolSizeCount=1; dpci.pPoolSizes=&ps; VkDescriptorPool dp; vkCreateDescriptorPool(dev,&dpci,nullptr,&dp);
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO}; dsai.descriptorPool=dp; dsai.descriptorSetCount=1; dsai.pSetLayouts=&dsl; VkDescriptorSet ds; vkAllocateDescriptorSets(dev,&dsai,&ds);
    VkDescriptorBufferInfo bi[2]{}; bi[0].buffer=buf; bi[0].range=size; bi[1].buffer=out; bi[1].range=size/4;
    VkWriteDescriptorSet w[2]{}; for(int i=0;i<2;i++){w[i].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[i].dstSet=ds; w[i].dstBinding=i; w[i].descriptorCount=1; w[i].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[i].pBufferInfo=&bi[i];}
    vkUpdateDescriptorSets(dev,2,w,0,nullptr);
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; cpci.queueFamilyIndex=qfi; cpci.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; VkCommandPool cp; vkCreateCommandPool(dev,&cpci,nullptr,&cp);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; cai.commandPool=cp; cai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount=1; VkCommandBuffer cb; vkAllocateCommandBuffers(dev,&cai,&cb);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence fence; vkCreateFence(dev,&fci,nullptr,&fence);
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; cbi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT; vkBeginCommandBuffer(cb,&cbi);
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pipe); vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pl,0,1,&ds,0,nullptr);
    uint32_t groups=(uint32_t)((size/16)/256); vkCmdDispatch(cb,groups,1,1); vkEndCommandBuffer(cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount=1; si.pCommandBuffers=&cb;
    r=vkQueueSubmit(queue,1,&si,fence); printf("submit r=%d\n",r);
    r=vkWaitForFences(dev,1,&fence,VK_TRUE,5000000000ull); printf("wait r=%d\n",r);
    return 0;
}
