#pragma once
#include "FgMfv3Vk.hpp"
#include <fcntl.h>
#include <unistd.h>

namespace gamescope::fg::mvk::dmabuf {
inline constexpr auto kHandle=VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
inline constexpr VkBufferUsageFlags kUsage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

// Borrowed fd remains with the caller; Vulkan consumes only its own dup on
// successful vkAllocateMemory. No map, copy, or staging allocation.
class ImportedStorage {
public:
    ImportedStorage()=default;
    ImportedStorage(const ImportedStorage&)=delete;
    ImportedStorage& operator=(const ImportedStorage&)=delete;
    ImportedStorage(ImportedStorage&& rhs) noexcept { swap(rhs); }
    ImportedStorage& operator=(ImportedStorage&& rhs) noexcept {
        if(this!=&rhs){reset();swap(rhs);}return *this;
    }
    ~ImportedStorage(){reset();}
    VkBuffer buffer() const { return buf_; }
    void reset() {
        if(buf_)vkDestroyBuffer(dev_,buf_,nullptr);
        if(mem_)vkFreeMemory(dev_,mem_,nullptr);
        buf_=VK_NULL_HANDLE;mem_=VK_NULL_HANDLE;dev_=VK_NULL_HANDLE;
    }
    VkResult init(VkPhysicalDevice phys,VkDevice dev,int borrowedFd,VkDeviceSize bytes) {
        if(buf_ || borrowedFd<0 || !bytes)return VK_ERROR_INITIALIZATION_FAILED;
        auto getFd=reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(dev,"vkGetMemoryFdPropertiesKHR"));
        if(!getFd)return VK_ERROR_EXTENSION_NOT_PRESENT;
        VkPhysicalDeviceExternalBufferInfo q{};q.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
        q.usage=kUsage;q.handleType=kHandle;
        VkExternalBufferProperties props{};props.sType=VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
        vkGetPhysicalDeviceExternalBufferProperties(phys,&q,&props);
        if(!(props.externalMemoryProperties.externalMemoryFeatures&VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        VkExternalMemoryBufferCreateInfo ext{};ext.sType=VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
        ext.handleTypes=kHandle;
        VkBufferCreateInfo info{};info.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;info.pNext=&ext;
        info.size=bytes;info.usage=kUsage;info.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
        dev_=dev;
        auto r=vkCreateBuffer(dev,&info,nullptr,&buf_);
        if(r!=VK_SUCCESS){reset();return r;}
        auto fail=[this](VkResult e){reset();return e;};
        VkMemoryDedicatedRequirements dr{};dr.sType=VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
        VkMemoryRequirements2 req{};req.sType=VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;req.pNext=&dr;
        VkBufferMemoryRequirementsInfo2 bi{};bi.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;bi.buffer=buf_;
        vkGetBufferMemoryRequirements2(dev,&bi,&req);
        // DMA-BUF seek supports size queries only (SEEK_END or SEEK_SET 0).
        const auto capacity=lseek(borrowedFd,0,SEEK_END);
        if(capacity<=0 || lseek(borrowedFd,0,SEEK_SET)<0 ||
                static_cast<VkDeviceSize>(capacity)<req.memoryRequirements.size)
            return fail(VK_ERROR_INVALID_EXTERNAL_HANDLE);
        VkMemoryFdPropertiesKHR fp{};fp.sType=VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
        r=getFd(dev,kHandle,borrowedFd,&fp);
        if(r!=VK_SUCCESS)return fail(r);
        const uint32_t compatible=req.memoryRequirements.memoryTypeBits&fp.memoryTypeBits;
        if(!compatible)return fail(VK_ERROR_INVALID_EXTERNAL_HANDLE);
        VkPhysicalDeviceMemoryProperties types{};
        vkGetPhysicalDeviceMemoryProperties(phys,&types);
        uint32_t choice=VK_MAX_MEMORY_TYPES;
        for(uint32_t i=0;i<types.memoryTypeCount;++i)if(compatible&(1u<<i)){
            if(choice==VK_MAX_MEMORY_TYPES)choice=i;
            if(types.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT){choice=i;break;}
        }
        if(choice==VK_MAX_MEMORY_TYPES)return fail(VK_ERROR_INVALID_EXTERNAL_HANDLE);
        const int fd=fcntl(borrowedFd,F_DUPFD_CLOEXEC,0);
        if(fd<0)return fail(VK_ERROR_INVALID_EXTERNAL_HANDLE);
        VkMemoryDedicatedAllocateInfo dedicated{};dedicated.sType=VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.buffer=buf_;
        VkImportMemoryFdInfoKHR imp{};imp.sType=VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
        imp.handleType=kHandle;imp.fd=fd;
        if(dr.requiresDedicatedAllocation ||
            (props.externalMemoryProperties.externalMemoryFeatures&VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT))
            imp.pNext=&dedicated;
        VkMemoryAllocateInfo ai{};ai.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;ai.pNext=&imp;
        ai.allocationSize=static_cast<VkDeviceSize>(capacity);ai.memoryTypeIndex=choice;
        r=vkAllocateMemory(dev,&ai,nullptr,&mem_);
        if(r!=VK_SUCCESS){close(fd);return fail(r);}
        r=vkBindBufferMemory(dev,buf_,mem_,0);
        return r==VK_SUCCESS?r:fail(r);
    }
private:
    void swap(ImportedStorage& o) noexcept {
        std::swap(dev_,o.dev_);std::swap(buf_,o.buf_);std::swap(mem_,o.mem_);
    }
    VkDevice dev_=VK_NULL_HANDLE;
    VkBuffer buf_=VK_NULL_HANDLE;
    VkDeviceMemory mem_=VK_NULL_HANDLE;
};

inline void acquireRelease(VkCommandBuffer c,VkBuffer b,VkDeviceSize bytes,uint32_t queue,
                           bool acquire,VkAccessFlags access) {
    // Requires VK_EXT_queue_family_foreign enabled. CDSP is not a Vulkan queue.
    VkBufferMemoryBarrier bar{};bar.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bar.srcAccessMask=acquire?0:access;bar.dstAccessMask=acquire?access:0;
    bar.srcQueueFamilyIndex=acquire?VK_QUEUE_FAMILY_FOREIGN_EXT:queue;
    bar.dstQueueFamilyIndex=acquire?queue:VK_QUEUE_FAMILY_FOREIGN_EXT;
    bar.buffer=b;bar.offset=0;bar.size=bytes;
    vkCmdPipelineBarrier(c,acquire?VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT:VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        acquire?VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT:VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        0,0,nullptr,1,&bar,0,nullptr);
}
// Caller has verified foreign owner relinquished this slot and waits for GPU
// completion before exposing packed bytes to CDSP. Never reuse an in-flight slot.
inline void recordPackDirect(VkCommandBuffer c,Pipeline p,VkBuffer hmx,uint32_t queue) {
    acquireRelease(c,hmx,kMfV3PackedInput,queue,true,VK_ACCESS_SHADER_WRITE_BIT);
    bind(c,p);vkCmdDispatch(c,kPackedGroupX,kPackedGroupY,1);
    acquireRelease(c,hmx,kMfV3PackedInput,queue,false,VK_ACCESS_SHADER_WRITE_BIT);
}
inline void recordWarpDirect(VkCommandBuffer c,Pipeline p,VkBuffer flow,uint32_t queue,
                            uint32_t width,uint32_t height,const WarpPush& push=WarpPush{}) {
    acquireRelease(c,flow,kMfV3Output,queue,true,VK_ACCESS_SHADER_READ_BIT);
    bind(c,p);vkCmdPushConstants(c,p.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),&push);
    vkCmdDispatch(c,(width+7)/8,(height+7)/8,1);
    acquireRelease(c,flow,kMfV3Output,queue,false,VK_ACCESS_SHADER_READ_BIT);
}
}
