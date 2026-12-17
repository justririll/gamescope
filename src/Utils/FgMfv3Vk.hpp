#pragma once
#include "FgNpuBridge.hpp"
#include <vulkan/vulkan.h>
#include <cstring>

namespace gamescope::fg::mvk {
using GpuDeadline = std::chrono::steady_clock::time_point;
inline constexpr uint32_t kPackedGroupX=4, kPackedGroupY=34;
inline constexpr VkDescriptorSetLayoutBinding kPackLayout[] = {
    {0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr},
    {1,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr},
};
inline constexpr VkDescriptorSetLayoutBinding kWarpLayout[] = {
    {0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr},
    {1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr},
    {2,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr},
    {3,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr},
    {4,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr},
};
struct WarpPush { int32_t mode=4; float phase=.5f; int32_t first=1; }; // first bit 1 enables diag split
static_assert(sizeof(WarpPush)==12);
inline constexpr VkPushConstantRange kWarpPush{VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(WarpPush)};
struct Pipeline { VkPipeline pipeline; VkPipelineLayout layout; VkDescriptorSet set; };
inline VkWriteDescriptorSet imageWrite(VkDescriptorSet s,uint32_t binding,VkDescriptorType t,const VkDescriptorImageInfo* i) {
    VkWriteDescriptorSet w{}; w.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w.dstSet=s; w.dstBinding=binding;
    w.descriptorCount=1; w.descriptorType=t; w.pImageInfo=i; return w;
}
inline VkWriteDescriptorSet bufferWrite(VkDescriptorSet s,uint32_t binding,const VkDescriptorBufferInfo* b) {
    VkWriteDescriptorSet w{}; w.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w.dstSet=s; w.dstBinding=binding;
    w.descriptorCount=1; w.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w.pBufferInfo=b; return w;
}
// The sampler must be VK_FILTER_LINEAR, CLAMP_TO_EDGE; binds an already acquired UNORM (not SRGB) view.
inline void packSet(VkDevice d,VkDescriptorSet set,VkSampler sampler,VkImageView source,VkImageLayout sourceLayout,VkBuffer packed) {
    const VkDescriptorImageInfo im{sampler,source,sourceLayout};
    const VkDescriptorBufferInfo b{packed,0,kMfV3PackedInput};
    const VkWriteDescriptorSet writes[]{imageWrite(set,0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,&im),bufferWrite(set,1,&b)};
    vkUpdateDescriptorSets(d,2,writes,0,nullptr);
}
// A/B must come from the same A/B sequence as flow. Warp output is rgba8; age is r32ui.
inline void warpSet(VkDevice d,VkDescriptorSet set,VkSampler sampler,VkImageView a,VkImageView b,VkImageLayout abLayout,VkImageView output,VkBuffer flow,VkImageView age) {
    const VkDescriptorImageInfo ia{sampler,a,abLayout},ib{sampler,b,abLayout};
    const VkDescriptorImageInfo io{VK_NULL_HANDLE,output,VK_IMAGE_LAYOUT_GENERAL},ih{VK_NULL_HANDLE,age,VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorBufferInfo fb{flow,0,kMfV3Output};
    const VkWriteDescriptorSet writes[]{imageWrite(set,0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,&ia),
        imageWrite(set,1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,&ib),imageWrite(set,2,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,&io),
        bufferWrite(set,3,&fb),imageWrite(set,4,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,&ih)};
    vkUpdateDescriptorSets(d,5,writes,0,nullptr);
}
inline void bufferBarrier(VkCommandBuffer c,VkBuffer b,VkDeviceSize size,VkPipelineStageFlags src,VkAccessFlags from,VkPipelineStageFlags dst,VkAccessFlags to) {
    VkBufferMemoryBarrier p{};p.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    p.srcAccessMask=from; p.dstAccessMask=to; p.srcQueueFamilyIndex=p.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    p.buffer=b; p.offset=0; p.size=size;
    vkCmdPipelineBarrier(c,src,dst,0,0,nullptr,1,&p,0,nullptr);
}
inline void imageBarrier(VkCommandBuffer c,VkImage image,VkImageLayout oldLayout,VkImageLayout newLayout,
        VkPipelineStageFlags src,VkAccessFlags from,VkPipelineStageFlags dst,VkAccessFlags to) {
    VkImageMemoryBarrier p{};p.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    p.srcAccessMask=from; p.dstAccessMask=to; p.srcQueueFamilyIndex=p.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    p.image=image; p.oldLayout=oldLayout; p.newLayout=newLayout;
    p.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    vkCmdPipelineBarrier(c,src,dst,0,0,nullptr,0,nullptr,1,&p);
}
inline void bind(VkCommandBuffer c,Pipeline p) {
    vkCmdBindPipeline(c,VK_PIPELINE_BIND_POINT_COMPUTE,p.pipeline);
    vkCmdBindDescriptorSets(c,VK_PIPELINE_BIND_POINT_COMPUTE,p.layout,0,1,&p.set,0,nullptr);
}
// One dispatch writes only this source's 1,114,112 HMX bytes; device-local storage and readback
// must belong to this recycled fence slot. No vkQueueWaitIdle/wait on presentation path.
inline void recordPack(VkCommandBuffer c,Pipeline p,VkBuffer devicePacked,VkBuffer hostReadback) {
    bind(c,p);vkCmdDispatch(c,kPackedGroupX,kPackedGroupY,1);
    bufferBarrier(c,devicePacked,kMfV3PackedInput,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferCopy copy{0,0,kMfV3PackedInput};vkCmdCopyBuffer(c,devicePacked,hostReadback,1,&copy);
    bufferBarrier(c,hostReadback,kMfV3PackedInput,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
}
// This helper uses a dedicated allocation bound to hostReadback at memory offset 0. No work submitted.
inline VkResult tryReadPacked(VkDevice d,VkFence fence,VkDeviceMemory memory,bool coherent,
        uint64_t seq,GpuDeadline deadline,PackedFrame& frame) {
    const auto status=vkGetFenceStatus(d,fence);if(status!=VK_SUCCESS)return status;
    PackedFrame result{seq,deadline,std::vector<uint8_t>(kMfV3PackedInput)};
    void *view=nullptr;const auto mapped=vkMapMemory(d,memory,0,VK_WHOLE_SIZE,0,&view);
    if(mapped!=VK_SUCCESS)return mapped;
    VkResult invalid=VK_SUCCESS;
    if(!coherent){VkMappedMemoryRange r{};r.sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;r.memory=memory;
        r.offset=0;r.size=VK_WHOLE_SIZE;invalid=vkInvalidateMappedMemoryRanges(d,1,&r);}
    if(invalid==VK_SUCCESS)std::memcpy(result.bytes.data(),view,result.bytes.size());
    vkUnmapMemory(d,memory);
    if(invalid==VK_SUCCESS)frame=std::move(result);
    return invalid;
}
// Dedicated offset-zero mapped host upload allocation; caller must own slot (previous fence).
inline VkResult putFlow(VkDevice d,VkDeviceMemory memory,bool coherent,const MotionResult& flow) {
    if(flow.bytes.size()!=kMfV3Output)return VK_ERROR_INITIALIZATION_FAILED;
    void *view=nullptr;const VkResult mapped=vkMapMemory(d,memory,0,VK_WHOLE_SIZE,0,&view);if(mapped!=VK_SUCCESS)return mapped;
    std::memcpy(view,flow.bytes.data(),flow.bytes.size());
    VkResult flush=VK_SUCCESS;
    if(!coherent){VkMappedMemoryRange r{};r.sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;r.memory=memory;
        r.offset=0;r.size=VK_WHOLE_SIZE;flush=vkFlushMappedMemoryRanges(d,1,&r);}
    vkUnmapMemory(d,memory);return flush;
}
// A/B layouts and visibility must be established, output/age GENERAL on this compute queue.
// Caller must order prior uses of the same age image, clear it at epoch/extent change,
// and barrier output shader writes to its concrete next consumer after dispatch.
inline void recordWarp(VkCommandBuffer c,Pipeline p,VkBuffer hostUpload,VkBuffer deviceFlow,
        uint32_t width,uint32_t height,const WarpPush& push=WarpPush{}) {
    const VkBufferCopy copy{0,0,kMfV3Output};vkCmdCopyBuffer(c,hostUpload,deviceFlow,1,&copy);
    bufferBarrier(c,deviceFlow,kMfV3Output,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
    bind(c,p);vkCmdPushConstants(c,p.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),&push);
    vkCmdDispatch(c,(width+7)/8,(height+7)/8,1);
}
}
