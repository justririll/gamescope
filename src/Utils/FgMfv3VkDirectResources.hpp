#pragma once
#include "FgMfv3VkDmaBuf.hpp"
#include <array>
#include <span>

namespace gamescope::fg::mvk::dmabuf {
// Render-thread only. Caller ensures descriptor reuse and teardown happen
// after exact queue sequence retirement, and bridge/CDSP has released the slot.
class DirectResources final {
public:
    DirectResources(VkPhysicalDevice phys,VkDevice dev,uint32_t queue,uint32_t width,uint32_t height,
                    std::span<const uint32_t> packSPV,std::span<const uint32_t> warpSPV,const std::array<int,3>& fds)
        :m_device(dev),m_queue(queue),m_w(width),m_h(height) {
        if(!phys||!dev||!width||!height)return;
        vkGetPhysicalDeviceMemoryProperties(phys,&m_mem);
        VkFormatProperties format{};
        vkGetPhysicalDeviceFormatProperties(phys,VK_FORMAT_R8G8B8A8_UNORM,&format);
        const auto color=VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if((format.optimalTilingFeatures&color)!=color)return;
        vkGetPhysicalDeviceFormatProperties(phys,VK_FORMAT_R32_UINT,&format);
        if(!(format.optimalTilingFeatures&VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))return;
        for(size_t i=0;i<3;++i)
            if(m_storage[i].init(phys,dev,fds[i],i<2?kMfV3PackedInput:kMfV3Output)!=VK_SUCCESS)return;
        auto si=info<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
        si.magFilter=si.minFilter=VK_FILTER_LINEAR;
        si.addressModeU=si.addressModeV=si.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if(vkCreateSampler(m_device,&si,nullptr,&m_sampler)!=VK_SUCCESS)return;
        const VkDescriptorPoolSize sizes[]={{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,4},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,3},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,2}};
        auto p=info<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        p.maxSets=3;p.poolSizeCount=3;p.pPoolSizes=sizes;
        if(vkCreateDescriptorPool(m_device,&p,nullptr,&m_pool)!=VK_SUCCESS||
           !build(m_pack,kPackLayout,packSPV,false)||!build(m_warp,kWarpLayout,warpSPV,true))return;
        m_valid=makeAge();
    }
    bool valid() const { return m_valid; }
    DirectResources(const DirectResources&)=delete;
    DirectResources& operator=(const DirectResources&)=delete;
    ~DirectResources(){
        if(!m_device)return;
        vkDestroyDescriptorPool(m_device,m_pool,nullptr);
        for(auto* g:{&m_pack,&m_warp}) {
            vkDestroyPipeline(m_device,g->pipeline,nullptr);
            vkDestroyPipelineLayout(m_device,g->layout,nullptr);
            vkDestroyDescriptorSetLayout(m_device,g->desc,nullptr);
        }
        vkDestroyImageView(m_device,m_ageView,nullptr);
        vkDestroyImage(m_device,m_age,nullptr);
        vkFreeMemory(m_device,m_ageMem,nullptr);
        vkDestroySampler(m_device,m_sampler,nullptr);
    }
    [[nodiscard]] bool recordPack(unsigned slot,VkCommandBuffer cmd,VkImageView source,VkImageLayout layout) {
        if(!m_valid||slot>=2||!cmd||!source)return false;
        const auto b=m_storage[slot].buffer();
        const auto set=m_pack.sets[slot];
        packSet(m_device,set,m_sampler,source,layout,b);
        recordPackDirect(cmd,{m_pack.pipeline,m_pack.layout,set},b,m_queue);
        return true;
    }
    [[nodiscard]] bool recordWarp(VkCommandBuffer cmd,VkImageView a,VkImageView b,VkImageLayout layout,VkImageView output,
                                 const WarpPush& push=WarpPush{}) {
        if(!m_valid||!cmd||!a||!b||!output||push.mode!=4||!(push.phase>=0.f&&push.phase<=1.f))return false;
        constexpr auto general=VK_IMAGE_LAYOUT_GENERAL;
        constexpr auto c=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        constexpr auto t=VK_PIPELINE_STAGE_TRANSFER_BIT;
        constexpr auto rw=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT;
        if(m_resetAge){
            imageBarrier(cmd,m_age,m_ageReady?general:VK_IMAGE_LAYOUT_UNDEFINED,general,
                m_ageReady?c:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,m_ageReady?rw:0,t,VK_ACCESS_TRANSFER_WRITE_BIT);
            const VkClearColorValue zero{}; const VkImageSubresourceRange rs{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
            vkCmdClearColorImage(cmd,m_age,general,&zero,1,&rs);
            imageBarrier(cmd,m_age,general,general,t,VK_ACCESS_TRANSFER_WRITE_BIT,c,rw);
        } else {
            imageBarrier(cmd,m_age,general,general,c,rw,c,rw);
        }
        const auto fb=m_storage[2].buffer();
        const auto set=m_warp.sets[0];
        warpSet(m_device,set,m_sampler,a,b,layout,output,fb,m_ageView);
        recordWarpDirect(cmd,{m_warp.pipeline,m_warp.layout,set},fb,m_queue,m_w,m_h,push);
        return true;
    }
    // Call only after a recorded warp is really submitted. A discarded command
    // must not change age layout or clear state. resetAge requests next-epoch clear.
    void warpSubmitted(){m_ageReady=true;m_resetAge=false;}
    void resetAge(){m_resetAge=true;}
private:
    struct Group {VkDescriptorSetLayout desc{};VkPipelineLayout layout{};VkPipeline pipeline{};std::array<VkDescriptorSet,2> sets{};};
    VkDevice m_device{};uint32_t m_queue{},m_w{},m_h{};VkPhysicalDeviceMemoryProperties m_mem{};
    VkDescriptorPool m_pool{};VkSampler m_sampler{};
    VkImage m_age{};VkImageView m_ageView{};VkDeviceMemory m_ageMem{};
    bool m_valid=false,m_ageReady=false,m_resetAge=true;
    Group m_pack,m_warp;
    std::array<ImportedStorage,3> m_storage;
    template<class T> static T info(VkStructureType type){T out{};out.sType=type;return out;}
    bool build(Group& g,std::span<const VkDescriptorSetLayoutBinding> bindings,std::span<const uint32_t> spirv,bool warp) {
        if(spirv.empty()||spirv.front()!=0x07230203u)return false;
        auto ds=info<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        ds.bindingCount=uint32_t(bindings.size());ds.pBindings=bindings.data();
        if(vkCreateDescriptorSetLayout(m_device,&ds,nullptr,&g.desc)!=VK_SUCCESS)return false;
        auto da=info<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        da.descriptorPool=m_pool;da.descriptorSetCount=1;da.pSetLayouts=&g.desc;
        for(auto& set:std::span(g.sets).first(warp?1:2))if(vkAllocateDescriptorSets(m_device,&da,&set)!=VK_SUCCESS)return false;
        auto pl=info<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        pl.setLayoutCount=1;pl.pSetLayouts=&g.desc;
        if(warp){pl.pushConstantRangeCount=1;pl.pPushConstantRanges=&kWarpPush;}
        if(vkCreatePipelineLayout(m_device,&pl,nullptr,&g.layout)!=VK_SUCCESS)return false;
        auto mi=info<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        mi.pCode=spirv.data();mi.codeSize=spirv.size_bytes();
        VkShaderModule mod{};if(vkCreateShaderModule(m_device,&mi,nullptr,&mod)!=VK_SUCCESS)return false;
        auto st=info<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        st.stage=VK_SHADER_STAGE_COMPUTE_BIT;st.module=mod;st.pName="main";
        auto pc=info<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
        pc.stage=st;pc.layout=g.layout;
        auto status=vkCreateComputePipelines(m_device,VK_NULL_HANDLE,1,&pc,nullptr,&g.pipeline);
        vkDestroyShaderModule(m_device,mod,nullptr);return status==VK_SUCCESS;
    }
    uint32_t memType(uint32_t bits,VkMemoryPropertyFlags req) const {
        for(uint32_t i=0;i<m_mem.memoryTypeCount;++i)
            if((bits&(1u<<i))&&(m_mem.memoryTypes[i].propertyFlags&req)==req)return i;
        return UINT32_MAX;
    }
    bool allocate(VkDeviceMemory& out,const VkMemoryRequirements& mr,uint32_t ty){
        auto x=info<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        x.allocationSize=mr.size;x.memoryTypeIndex=ty;return ty!=UINT32_MAX&&vkAllocateMemory(m_device,&x,nullptr,&out)==VK_SUCCESS;
    }
    bool makeAge(){
        auto x=info<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        x.imageType=VK_IMAGE_TYPE_2D;x.format=VK_FORMAT_R32_UINT;x.extent={m_w,m_h,1};x.mipLevels=x.arrayLayers=1;
        x.samples=VK_SAMPLE_COUNT_1_BIT;x.tiling=VK_IMAGE_TILING_OPTIMAL;x.usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if(vkCreateImage(m_device,&x,nullptr,&m_age)!=VK_SUCCESS)return false;
        VkMemoryRequirements mr{};vkGetImageMemoryRequirements(m_device,m_age,&mr);
        if(!allocate(m_ageMem,mr,memType(mr.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))||
           vkBindImageMemory(m_device,m_age,m_ageMem,0)!=VK_SUCCESS)return false;
        auto v=info<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        v.image=m_age;v.viewType=VK_IMAGE_VIEW_TYPE_2D;v.format=VK_FORMAT_R32_UINT;v.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        return vkCreateImageView(m_device,&v,nullptr,&m_ageView)==VK_SUCCESS;
    }
};
}
