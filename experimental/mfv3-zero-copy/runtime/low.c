// Device creation only. Scoped to one game and one Vulkan loader.
#include <vulkan/vk_layer.h>
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
static _Atomic(PFN_vkGetInstanceProcAddr) next_i;
static _Atomic(PFN_vkGetDeviceProcAddr) next_d;
static VkResult VKAPI_CALL instance(const VkInstanceCreateInfo *info,const VkAllocationCallbacks *a,VkInstance *out){
 VkLayerInstanceCreateInfo *c=(void*)info->pNext;
 while(c && !(c->sType==VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && c->function==VK_LAYER_LINK_INFO))c=(void*)c->pNext;
 if(!c)return VK_ERROR_INITIALIZATION_FAILED;
 PFN_vkGetInstanceProcAddr get=c->u.pLayerInfo->pfnNextGetInstanceProcAddr;
 next_i=get;c->u.pLayerInfo=c->u.pLayerInfo->pNext;
 return ((PFN_vkCreateInstance)get(NULL,"vkCreateInstance"))(info,a,out);
}
static VkResult VKAPI_CALL device(VkPhysicalDevice p,const VkDeviceCreateInfo *info,const VkAllocationCallbacks *a,VkDevice *out){
 VkLayerDeviceCreateInfo *c=(void*)info->pNext;
 while(c && !(c->sType==VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && c->function==VK_LAYER_LINK_INFO))c=(void*)c->pNext;
 if(!c)return VK_ERROR_INITIALIZATION_FAILED;
 VkLayerDeviceLink *link=c->u.pLayerInfo;
 PFN_vkCreateDevice create=(PFN_vkCreateDevice)link->pfnNextGetInstanceProcAddr(NULL,"vkCreateDevice");
 next_d=link->pfnNextGetDeviceProcAddr;
 c->u.pLayerInfo=link->pNext;
 VkDeviceCreateInfo ci=*info;
 VkDeviceQueueCreateInfo qs[16];
 VkDeviceQueueGlobalPriorityCreateInfoKHR ps[16];
 const char *names[512];
 if(ci.queueCreateInfoCount>16||ci.enabledExtensionCount>=512)return create(p,info,a,out);
 unsigned found=0;
 for(unsigned i=0;i<ci.enabledExtensionCount;i++){
  names[i]=info->ppEnabledExtensionNames[i];
  found|=!strcmp(names[i],VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);
 }
 if(!found)names[ci.enabledExtensionCount++]=VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME;
 ci.ppEnabledExtensionNames=names;
 for(unsigned i=0;i<ci.queueCreateInfoCount;i++){
  qs[i]=info->pQueueCreateInfos[i];
  for(const VkBaseInStructure *s=qs[i].pNext;s;s=s->pNext)
   if(s->sType==VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR)return create(p,info,a,out);
  ps[i]=(VkDeviceQueueGlobalPriorityCreateInfoKHR){VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR,qs[i].pNext,VK_QUEUE_GLOBAL_PRIORITY_LOW_KHR};
  qs[i].pNext=&ps[i];
 }
 ci.pQueueCreateInfos=qs;
 VkResult r=create(p,&ci,a,out);
 fprintf(stderr,"zc game GPU LOW queues=%u result=%d\n",ci.queueCreateInfoCount,r);
 return r;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL low_i(VkInstance i,const char*n){
 if(!strcmp(n,"vkCreateInstance"))return (PFN_vkVoidFunction)instance;
 if(!strcmp(n,"vkCreateDevice"))return (PFN_vkVoidFunction)device;
 PFN_vkGetInstanceProcAddr get=next_i;return get?get(i,n):NULL;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL low_d(VkDevice d,const char*n){
 PFN_vkGetDeviceProcAddr get=next_d;return get?get(d,n):NULL;
}
