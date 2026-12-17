#include "../src/Utils/FgMfv3VkDirectResources.hpp"
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

using namespace gamescope::fg;
namespace gpu=gamescope::fg::mvk;
namespace direct=gpu::dmabuf;
constexpr uint32_t W=1920,H=1080;
constexpr size_t rgbaSize=size_t(W)*H*4;
template<typename T> T init(VkStructureType type){T out{};out.sType=type;return out;}
void vkOk(VkResult r){if(r!=VK_SUCCESS)throw std::runtime_error("Vulkan error "+std::to_string(r));}
struct Buf {VkBuffer b{};VkDeviceMemory mem{};bool coherent=false;};
struct Img {VkImage i{};VkImageView v{};VkDeviceMemory mem{};};
struct Fixture {
 VkInstance inst{};VkPhysicalDevice pd{};VkDevice d{};VkQueue q{};uint32_t family{};VkPhysicalDeviceMemoryProperties mp{};
 std::vector<Buf> buffers;std::vector<Img> imgs;
 VkCommandPool cp{};VkCommandBuffer cmd{};VkFence fence{};
 Fixture(){
  auto ai=init<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);ai.pApplicationName="MFV3 headless parity";ai.apiVersion=VK_API_VERSION_1_2;
  auto ic=init<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);ic.pApplicationInfo=&ai;vkOk(vkCreateInstance(&ic,nullptr,&inst));
  uint32_t cnt{};vkOk(vkEnumeratePhysicalDevices(inst,&cnt,nullptr));if(!cnt)throw std::runtime_error("no Vulkan physical device");
  std::vector<VkPhysicalDevice> pds(cnt);vkOk(vkEnumeratePhysicalDevices(inst,&cnt,pds.data()));
  for(auto p:pds){
   uint32_t nq{};vkGetPhysicalDeviceQueueFamilyProperties(p,&nq,nullptr);std::vector<VkQueueFamilyProperties> f(nq);
   vkGetPhysicalDeviceQueueFamilyProperties(p,&nq,f.data());
   for(uint32_t i=0;i<nq;++i)if(f[i].queueFlags&VK_QUEUE_COMPUTE_BIT){pd=p;family=i;break;}
   if(pd)break;
  }
  if(!pd)throw std::runtime_error("no Vulkan compute queue");
  VkPhysicalDeviceProperties props{};vkGetPhysicalDeviceProperties(pd,&props);
  std::printf("Headless compute device: %s\n",props.deviceName);
  vkGetPhysicalDeviceMemoryProperties(pd,&mp);const float prio=0.25f;
  auto qi=init<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);qi.queueFamilyIndex=family;qi.queueCount=1;qi.pQueuePriorities=&prio;
  auto feature=init<VkPhysicalDeviceTimelineSemaphoreFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES);feature.timelineSemaphore=VK_TRUE;
  auto di=init<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);di.queueCreateInfoCount=1;di.pQueueCreateInfos=&qi;di.pNext=&feature;
  const char* const extensions[]{VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
  di.enabledExtensionCount=3;di.ppEnabledExtensionNames=extensions;
  vkOk(vkCreateDevice(pd,&di,nullptr,&d));vkGetDeviceQueue(d,family,0,&q);
  auto ci=init<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);ci.queueFamilyIndex=family;vkOk(vkCreateCommandPool(d,&ci,nullptr,&cp));
  auto ca=init<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
  ca.commandPool=cp;ca.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;ca.commandBufferCount=1;vkOk(vkAllocateCommandBuffers(d,&ca,&cmd));
  auto ff=init<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);vkOk(vkCreateFence(d,&ff,nullptr,&fence));
 }
 ~Fixture(){
  if(!d)return;
  vkDeviceWaitIdle(d);vkDestroyFence(d,fence,nullptr);vkDestroyCommandPool(d,cp,nullptr);
  for(Img x:imgs){vkDestroyImageView(d,x.v,nullptr);vkDestroyImage(d,x.i,nullptr);vkFreeMemory(d,x.mem,nullptr);}
  for(Buf x:buffers){vkDestroyBuffer(d,x.b,nullptr);vkFreeMemory(d,x.mem,nullptr);}
  vkDestroyDevice(d,nullptr);vkDestroyInstance(inst,nullptr);
 }
 uint32_t type(uint32_t mask,VkMemoryPropertyFlags req) const {
  for(uint32_t i=0;i<mp.memoryTypeCount;++i)if((mask&(1u<<i))&&(mp.memoryTypes[i].propertyFlags&req)==req)return i;
  throw std::runtime_error("no suitable Vulkan memory");
 }
 VkDeviceMemory alloc(const VkMemoryRequirements& mr,uint32_t ty){
  auto a=init<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);a.allocationSize=mr.size;a.memoryTypeIndex=ty;
  VkDeviceMemory out{};vkOk(vkAllocateMemory(d,&a,nullptr,&out));return out;
 }
 Buf buf(VkDeviceSize size,VkBufferUsageFlags usage,bool host=false) {
  Buf out;auto x=init<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);x.size=size;x.usage=usage;
  vkOk(vkCreateBuffer(d,&x,nullptr,&out.b));VkMemoryRequirements mr{};vkGetBufferMemoryRequirements(d,out.b,&mr);
  uint32_t t=type(mr.memoryTypeBits,host?VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT:VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  out.coherent=(mp.memoryTypes[t].propertyFlags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)!=0;
  out.mem=alloc(mr,t);vkOk(vkBindBufferMemory(d,out.b,out.mem,0));buffers.push_back(out);return out;
 }
 Img image(VkFormat fmt,VkImageUsageFlags usage) {
  Img out;auto x=init<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);x.imageType=VK_IMAGE_TYPE_2D;x.format=fmt;x.extent={W,H,1};
  x.mipLevels=x.arrayLayers=1;x.samples=VK_SAMPLE_COUNT_1_BIT;x.tiling=VK_IMAGE_TILING_OPTIMAL;x.usage=usage;
  vkOk(vkCreateImage(d,&x,nullptr,&out.i));VkMemoryRequirements mr{};vkGetImageMemoryRequirements(d,out.i,&mr);
  out.mem=alloc(mr,type(mr.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT));vkOk(vkBindImageMemory(d,out.i,out.mem,0));
  auto v=init<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);v.image=out.i;v.viewType=VK_IMAGE_VIEW_TYPE_2D;v.format=fmt;
  v.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};vkOk(vkCreateImageView(d,&v,nullptr,&out.v));imgs.push_back(out);return out;
 }
 void input(Buf b,const std::vector<uint8_t>& s){
  void *p{};vkOk(vkMapMemory(d,b.mem,0,VK_WHOLE_SIZE,0,&p));std::memcpy(p,s.data(),s.size());
  if(!b.coherent){auto r=init<VkMappedMemoryRange>(VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE);r.memory=b.mem;r.size=VK_WHOLE_SIZE;vkOk(vkFlushMappedMemoryRanges(d,1,&r));}vkUnmapMemory(d,b.mem);
 }
 std::vector<uint8_t> output(Buf b,size_t z){
  void *p{};vkOk(vkMapMemory(d,b.mem,0,VK_WHOLE_SIZE,0,&p));
  if(!b.coherent){auto r=init<VkMappedMemoryRange>(VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE);r.memory=b.mem;r.size=VK_WHOLE_SIZE;vkOk(vkInvalidateMappedMemoryRanges(d,1,&r));}
  const auto* s=reinterpret_cast<const uint8_t*>(p);std::vector<uint8_t> out(s,s+z);vkUnmapMemory(d,b.mem);return out;
 }
};
uint8_t sample(unsigned x,unsigned y,unsigned c,unsigned phase){
 if(c==3)return 255;
 return uint8_t(16+(x/4*13+y/4*17+c*29+phase*37)%175+4*((x%4)+(y%4)));
}
void check(bool yes,const char* why){if(!yes)throw std::runtime_error(why);}
// Only the fixture emulates the foreign producer/consumer by CPU access.
struct Heap {
 int fd=-1;
 size_t size=0;
 void* addr=MAP_FAILED;
 explicit Heap(size_t n):size(n) {
  const int heap=open("/dev/dma_heap/system",O_RDONLY|O_CLOEXEC);
  if(heap<0)throw std::runtime_error("system DMA heap unavailable");
  dma_heap_allocation_data a{};a.len=n;a.fd_flags=O_RDWR|O_CLOEXEC;
  const int res=ioctl(heap,DMA_HEAP_IOCTL_ALLOC,&a); close(heap);
  check(res==0,"DMA_HEAP_IOCTL_ALLOC");fd=int(a.fd);
  addr=mmap(nullptr,size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
  check(addr!=MAP_FAILED,"DMA mmap fixture required");
 }
 ~Heap(){if(addr!=MAP_FAILED)munmap(addr,size);if(fd>=0)close(fd);}
 void sync(uint64_t f) const {dma_buf_sync d{f};check(ioctl(fd,DMA_BUF_IOCTL_SYNC,&d)==0,"DMA_BUF_IOCTL_SYNC");}
};
int main(int argc,char** argv){
 try{
  check(argc==3,"usage: fg-test pack.spv warp.spv");Fixture v;
  auto code=[](const char* path){
   std::ifstream f(path,std::ios::binary|std::ios::ate);const auto n=f.tellg();check(n>0&&n%4==0,"bad SPIR-V size");
   std::vector<uint32_t> x(size_t(n)/4);f.seekg(0);check(bool(f.read(reinterpret_cast<char*>(x.data()),n)),"short SPIR-V");return x;
  };
  const auto fs=VK_BUFFER_USAGE_TRANSFER_SRC_BIT,fd=VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  Buf up[2]={v.buf(rgbaSize,fs,true),v.buf(rgbaSize,fs,true)};
  const auto imgRead=VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
  Img a[2]={v.image(VK_FORMAT_R8G8B8A8_UNORM,imgRead),v.image(VK_FORMAT_R8G8B8A8_UNORM,imgRead)};
  Img out=v.image(VK_FORMAT_R8G8B8A8_UNORM,VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
  Heap hmx(kMfV3PackedInput), hmxAlternate(kMfV3PackedInput), result(kMfV3Output);
  auto p=code(argv[1]),w=code(argv[2]);
  direct::DirectResources rr(v.pd,v.d,v.family,W,H,p,w,{hmx.fd,hmxAlternate.fd,result.fd});
  check(rr.valid(),"direct slot resources invalid");
  Buf pixels=v.buf(rgbaSize,fd,true);
  for(unsigned i=0;i<2;++i){
   std::vector<uint8_t> src(rgbaSize);
   for(unsigned y=0;y<H;++y)for(unsigned x=0;x<W;++x)for(unsigned c=0;c<4;++c)src[(size_t(y)*W+x)*4+c]=sample(x,y,c,i);
   v.input(up[i],src);
  }
  MotionResult m{};m.bytes.resize(kMfV3Output);
  for(size_t i=0;i<240u*135;++i){
   auto p=m.bytes.data()+i*16; p[0]=32; // signed +1 LR pixel => +4 full
   p[4]=224;p[5]=255; // signed -1 LR pixel => -4 full
   p[8]=i%240<120?0:255;p[10]=255;p[12]=8;p[13]=248;
  }
  result.sync(DMA_BUF_SYNC_START|DMA_BUF_SYNC_WRITE);
  std::memcpy(result.addr,m.bytes.data(),m.bytes.size());
  result.sync(DMA_BUF_SYNC_END|DMA_BUF_SYNC_WRITE);
  check(vkGetFenceStatus(v.d,v.fence)==VK_NOT_READY,"new fence must not be signaled");
  auto cb=init<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);vkOk(vkBeginCommandBuffer(v.cmd,&cb));
  const auto top=VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,c=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,t=VK_PIPELINE_STAGE_TRANSFER_BIT;
  constexpr auto r=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,g=VK_IMAGE_LAYOUT_GENERAL,u=VK_IMAGE_LAYOUT_UNDEFINED;
  const VkBufferImageCopy region{0,0,0,{VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},{0,0,0},{W,H,1}};
  for(unsigned i=0;i<2;++i){
   gpu::imageBarrier(v.cmd,a[i].i,u,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,top,0,t,VK_ACCESS_TRANSFER_WRITE_BIT);
   vkCmdCopyBufferToImage(v.cmd,up[i].b,a[i].i,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
   gpu::imageBarrier(v.cmd,a[i].i,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,r,t,VK_ACCESS_TRANSFER_WRITE_BIT,c,VK_ACCESS_SHADER_READ_BIT);
  }
  gpu::imageBarrier(v.cmd,out.i,u,g,top,0,c,VK_ACCESS_SHADER_WRITE_BIT);
  check(rr.recordPack(0,v.cmd,a[0].v,r),"direct pack slot0");
  check(rr.recordPack(1,v.cmd,a[0].v,r),"direct pack slot1");
  check(!rr.recordPack(2,v.cmd,a[0].v,r),"invalid pack slot");
  check(rr.recordWarp(v.cmd,a[0].v,a[1].v,r,out.v),"direct warp");
  gpu::imageBarrier(v.cmd,out.i,g,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,c,VK_ACCESS_SHADER_WRITE_BIT,t,VK_ACCESS_TRANSFER_READ_BIT);
  vkCmdCopyImageToBuffer(v.cmd,out.i,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,pixels.b,1,&region);
  gpu::bufferBarrier(v.cmd,pixels.b,rgbaSize,t,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
  vkOk(vkEndCommandBuffer(v.cmd));
  auto sub=init<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);sub.commandBufferCount=1;sub.pCommandBuffers=&v.cmd;
  vkOk(vkQueueSubmit(v.q,1,&sub,v.fence));rr.warpSubmitted();vkOk(vkWaitForFences(v.d,1,&v.fence,VK_TRUE,10000000000ull));
  hmx.sync(DMA_BUF_SYNC_START|DMA_BUF_SYNC_READ);
  std::vector<uint8_t> expected(kMfV3PackedInput);
  for(unsigned y2=0;y2<136;++y2)for(unsigned x2=0;x2<240;++x2)for(unsigned c0=0;c0<3;++c0)for(unsigned k=0;k<4;++k){
   const auto x=2*x2+k%2,y=std::min(269u,2*y2+k/2);
   const size_t ix=((size_t(y2)*4+x2/64)*512+(x2%16)*32+c0*4+k)*4+(x2/16)%4;
   expected[ix]=sample(4*x,4*y,c0,0)+12;
  }
  const auto mismatch=std::inner_product(expected.begin(),expected.end(),static_cast<const uint8_t*>(hmx.addr),size_t(0),std::plus<>(),std::not_equal_to<>());
  hmx.sync(DMA_BUF_SYNC_END|DMA_BUF_SYNC_READ);
  std::printf("Pack mismatches %zu / %zu bytes (all channels, zero padding, rows 270/271)\n",mismatch,kMfV3PackedInput);
  check(mismatch==0,"HMX packet parity");
  hmxAlternate.sync(DMA_BUF_SYNC_START|DMA_BUF_SYNC_READ);
  check(std::equal(expected.begin(),expected.end(),static_cast<const uint8_t*>(hmxAlternate.addr)),"second HMX x parity");
  hmxAlternate.sync(DMA_BUF_SYNC_END|DMA_BUF_SYNC_READ);
  const auto got=v.output(pixels,rgbaSize);unsigned maxErr=0;size_t bad=0;
  for(unsigned y=0;y<H;++y)for(unsigned x=0;x<W;++x)for(unsigned c0=0;c0<4;++c0){
   const float M=std::clamp(((float(x)+.5f)/8)-119.5f,0.f,1.f);
   const int A=sample(std::min(x+4,W-1),y,c0,0),B=sample(x>=4?x-4:0,y,c0,1);
   const float res=c0==0?8.f/512*255:(c0==1?-8.f/512*255:0);
   const auto want=int(std::round(std::clamp(M*A+(1-M)*B+res,0.f,255.f)));
   const auto err=unsigned(std::abs(want-int(got[(size_t(y)*W+x)*4+c0])));
   maxErr=std::max(maxErr,err);bad+=err>1;
  }
  std::printf("Warp 1080p: max %u RGB8 steps; >1: %zu / %zu channels (signed flow ±4 physical px, step M, dRGB, clamp)\n",maxErr,bad,rgbaSize);
  // Cross-GPU sampler/shader rounding tolerance: >=99.99% within one
  // level and strict maximum two, equivalent to <=0.8% of UNORM range.
  check(maxErr<=2 && bad<=rgbaSize/10000,"warp parity");

  return 0;
 }catch(const std::exception& e){std::fprintf(stderr,"%s\n",e.what());return 1;}
}
