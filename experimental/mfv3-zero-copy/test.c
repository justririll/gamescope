/* Host-only test. All device opens and ioctls are replaced at link time. */
#define main probe_entry
#include "strict-source/daemon/npufgd-zc.c"
#undef main
#include <stdarg.h>
#include <assert.h>
enum {OK, VOTE_FAIL, PM_OFF, TIMEOUT, FAULT, NO_CAP, PM_UNKNOWN};
static int scenario,votes,imports,submits,unmaps,syncs,arena,weights_mapped;
static int heap_fds[5];
static int fakefd(size_t len){
    int fd=memfd_create("mock",0);
    assert(fd>=0 && !ftruncate(fd,len));return fd;
}
uid_t __wrap_geteuid(void){return 0;}
int __wrap_open(const char *p,int flags,...){
    (void)flags;
    if(!strcmp(p,"mock-model")||!strcmp(p,"/dev/open-cdsp"))return fakefd(0);
    assert(!strcmp(p,"/dev/dma_heap/system") && votes==1);
    return fakefd(0);
}
FILE *__wrap_fopen(const char *p,const char *mode){
    assert(!strcmp(p,"/sys/kernel/debug/pm_genpd/pm_genpd_summary") && votes==1);
    if(scenario==PM_UNKNOWN)return NULL;
    static char on[]="nsp   on   416\n",off[]="nsp off-0   0\n";
    char *s=scenario==PM_OFF?off:on;
    return fmemopen(s,strlen(s),mode);
}
int __wrap_openat(int dir,const char *p,int flags,...){
    (void)dir;(void)flags;
    if(!strcmp(p,"weights.bin"))return fakefd(WEIGHTS_BYTES);
    assert(!strcmp(p,"stages.bin"));
    int fd=fakefd(512);int32_t v=10;
    assert(pwrite(fd,&v,4,85*4)==4);return fd;
}
void *__real_mmap(void*,size_t,int,int,int,off_t);
void *__wrap_mmap(void*a,size_t len,int prot,int flags,int fd,off_t off){
    if(off==OPEN_CDSP_MMAP_ARENA_OFF){
        assert(!arena++ && !votes && prot==PROT_NONE);
        return __real_mmap(a,len,prot,MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
    }
    assert(imports==5 && fd==heap_fds[3] && !weights_mapped++);
    return __real_mmap(a,len,prot,flags,fd,off);
}
int __wrap_ioctl(int fd,unsigned long op,...){
    va_list ap;va_start(ap,op);void *p=va_arg(ap,void*);va_end(ap);
    switch(op){
    case OPEN_CDSP_IOC_GET_CAPS:{
        struct open_cdsp_caps *c=p;
        c->abi=1;c->firmware=16;c->arena_bytes=1<<24;
        c->features=OPEN_CDSP_FEATURE_DMABUF|OPEN_CDSP_FEATURE_NPUSR;
        if(scenario!=NO_CAP)c->features|=OPEN_CDSP_FEATURE_MAILBOX_QUARANTINE;
        break;}
    case OPEN_CDSP_IOC_SET_BW:{
        struct open_cdsp_bw_req *b=p;
        assert(arena==1 && !imports && !votes++ && b->avg_kbps==20000000 && b->peak_kbps==135000000);
        if(scenario==VOTE_FAIL){errno=EIO;return -1;}break;}
    case DMA_HEAP_IOCTL_ALLOC:{
        struct dma_heap_allocation_data *b=p;assert(imports<5 && votes==1);
        b->fd=heap_fds[imports]=fakefd(b->len);break;}
    case OPEN_CDSP_IOC_MAP_DMABUF:{
        struct open_cdsp_dmabuf_req *b=p;assert(imports<5 && b->fd==heap_fds[imports]);
        b->handle=++imports;break;}
    case DMA_BUF_IOCTL_SYNC:assert(fd==heap_fds[3]);break;
    case OPEN_CDSP_IOC_SYNC_BUF:{
        struct open_cdsp_sync_req *b=p;
        assert(b->dir==OPEN_CDSP_SYNC_FOR_DEVICE && b->handle==(syncs?1:4));syncs++;break;}
    case OPEN_CDSP_IOC_NPUMF:{
        struct open_cdsp_npumf_req *r=p;
        assert(votes==1 && imports==5 && syncs==2 && !submits++ && r->flags==1);
        assert(r->input_handle==1 && r->weights_handle==4 && r->output_handle==3 && r->scratch_handle==5);
        assert(r->input_len==1114112 && r->weights_len==1993728 && r->output_len==518400 && r->scratch_len==8388608);
        if(scenario==TIMEOUT||scenario==FAULT){errno=scenario==FAULT?EIO:ETIMEDOUT;return -1;}
        break;}
    case OPEN_CDSP_IOC_UNMAP:assert(scenario==OK);unmaps++;break;
    default:assert(0);
    }
    return 0;
}
int main(void){
    clearenv();setenv("NPUFG_ZC_EXPERIMENT","1",1);setenv("NPUFG_ZC_CLIENT_UID","1000",1);
    char *args[]={"diag","mock-model","--probe-kernel-zero-prime",NULL};
    for(scenario=0;scenario<=PM_UNKNOWN;scenario++){
        votes=imports=submits=unmaps=syncs=arena=weights_mapped=0;
        int rc=probe_entry(3,args);
        int ran=scenario==OK||scenario==TIMEOUT||scenario==FAULT;
        assert(rc==(scenario==OK?0:ran?3:scenario==NO_CAP?1:4));
        assert(submits==ran && imports==5*ran && unmaps==(scenario==OK?5:0));
        assert(votes==(scenario!=NO_CAP));
    }
    puts("PASS: seven mock scenarios, no real device access");
}
