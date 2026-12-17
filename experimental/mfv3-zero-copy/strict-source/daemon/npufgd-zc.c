/* Isolated MFNet v3-only zero-copy daemon. Match stock ICC/NSP vote.
 * No explicit clock control, FastRPC, GPU calls or CPU frame mapping. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <limits.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "../npufg_proto.h"
#include "open_cdsp_uapi.h"

#define ZC_V1 0x5a434631u
#define ZC_QUARANTINED 0x5a435146u
#define WEIGHTS_BYTES 1993728u
#ifndef OPEN_CDSP_FEATURE_MAILBOX_QUARANTINE
#define OPEN_CDSP_FEATURE_MAILBOX_QUARANTINE (1U << 15)
#endif
static const char socket_name[]="\0npufg-npu-zc-v1";
static volatile sig_atomic_t stopped;
static void stop_signal(int sig) { (void)sig; stopped=1; }
struct slab { int fd; uint32_t handle; size_t len; };
static int init_slab(int cdsp,int heap,struct slab *s,size_t size)
{
    size_t align=(size_t)sysconf(_SC_PAGESIZE);
    if(!align || align>65536) return -EINVAL;
    s->len=(size+align-1)/align*align;
    struct dma_heap_allocation_data a={.len=s->len,.fd_flags=O_RDWR|O_CLOEXEC};
    if(ioctl(heap,DMA_HEAP_IOCTL_ALLOC,&a)<0) return -errno;
    s->fd=(int)a.fd;
    struct open_cdsp_dmabuf_req m={.fd=s->fd,.flags=0};
    if(ioctl(cdsp,OPEN_CDSP_IOC_MAP_DMABUF,&m)<0) return -errno;
    s->handle=m.handle;
    return s->handle?0:-EIO;
}
static void free_slab(int cdsp,struct slab *s)
{
    if(s->handle) ioctl(cdsp,OPEN_CDSP_IOC_UNMAP,&s->handle);
    if(s->fd>=0) close(s->fd);
}
static int attachment_sync(int cdsp,struct slab *s)
{
    struct open_cdsp_sync_req req={.handle=s->handle,.dir=OPEN_CDSP_SYNC_FOR_DEVICE};
    return ioctl(cdsp,OPEN_CDSP_IOC_SYNC_BUF,&req)<0 ? -errno : 0;
}
static int weight_cpu_sync(int fd,uint64_t flags)
{
    struct dma_buf_sync arg={.flags=flags};
    int r;
    do r=ioctl(fd,DMA_BUF_IOCTL_SYNC,&arg);
    while(r<0 && errno==EINTR && !stopped);
    return r<0 ? -errno : 0;
}
static int read_exact(int fd, void *p, size_t n)
{
    size_t done=0;
    while(done<n && !stopped) {
        ssize_t r=read(fd,(uint8_t*)p+done,n-done);
        if(r<0 && errno==EINTR) continue;
        if(r<=0) return r<0?-errno:-EPIPE;
        done+=(size_t)r;
    }
    return done==n?0:-EINTR;
}
static int open_model(int dir,const char *name,size_t want)
{
    int fd=openat(dir,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0) return -1;
    struct stat s;
    if(fstat(fd,&s)<0 || !S_ISREG(s.st_mode) || s.st_size!=(off_t)want) {
        close(fd); errno=EINVAL; return -1;
    }
    return fd;
}
static int load_weights(int cdsp,int fd,struct slab *target)
{
    // One-time model upload; not a frame/input/output copy.
    void *p=mmap(NULL,target->len,PROT_READ|PROT_WRITE,MAP_SHARED,target->fd,0);
    if(p==MAP_FAILED) return -errno;
    int r=weight_cpu_sync(target->fd,DMA_BUF_SYNC_START|DMA_BUF_SYNC_WRITE);
    if(!r) {
        r=read_exact(fd,p,WEIGHTS_BYTES);
        int e=weight_cpu_sync(target->fd,DMA_BUF_SYNC_END|DMA_BUF_SYNC_WRITE);
        if(!r) r=e;
    }
    munmap(p,target->len);
    return r?r:attachment_sync(cdsp,target);
}
static int sealed_memfd(const char *name,size_t n,const void *data,size_t m)
{
    int d=memfd_create(name,MFD_CLOEXEC|MFD_ALLOW_SEALING);
    if(d<0) return -1;
    if(ftruncate(d,(off_t)n)<0 || (m && pwrite(d,data,m,0)!=(ssize_t)m) ||
       fcntl(d,F_ADD_SEALS,F_SEAL_WRITE|F_SEAL_GROW|F_SEAL_SHRINK|F_SEAL_SEAL)<0) {
        close(d); return -1;
    }
    return d;
}
static int packet(int conn,const void *p,size_t n,const int *fds,size_t nf)
{
    union { char data[CMSG_SPACE(3*sizeof(int))]; struct cmsghdr align; } ancillary;
    struct iovec io={.iov_base=(void*)p,.iov_len=n};
    struct msghdr m={.msg_iov=&io,.msg_iovlen=1};
    if(nf) {
        memset(&ancillary,0,sizeof(ancillary));
        m.msg_control=ancillary.data; m.msg_controllen=CMSG_SPACE(nf*sizeof(int));
        struct cmsghdr *c=CMSG_FIRSTHDR(&m);
        c->cmsg_level=SOL_SOCKET;c->cmsg_type=SCM_RIGHTS;c->cmsg_len=CMSG_LEN(nf*sizeof(int));
        memcpy(CMSG_DATA(c),fds,nf*sizeof(int));
    }
    return sendmsg(conn,&m,MSG_NOSIGNAL)==(ssize_t)n ? 0 : -EPIPE;
}
static int listener_open(void)
{
    int fd=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);
    if(fd<0) return -1;
    struct sockaddr_un a={.sun_family=AF_UNIX};
    memcpy(a.sun_path,socket_name,sizeof(socket_name)-1);
    if(bind(fd,(struct sockaddr*)&a,offsetof(struct sockaddr_un,sun_path)+sizeof(socket_name)-1)<0 ||
       listen(fd,1)<0) {close(fd);return -1;}
    return fd;
}
static uint64_t mono_us(void)
{
    struct timespec t={0};
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000+t.tv_nsec/1000;
}
// A negotiated client owns this daemon's slabs for its whole lifetime.  Never
// export them to a new compositor after disconnect: old GPU work may still hold imports.
static struct npufg_reply submit_mfv3(int cdsp, struct slab io[3],
    struct slab *weights, struct slab *scratch, const int32_t stages[128],
    uint32_t seq, unsigned slot, unsigned flags)
{
    const uint64_t start=mono_us();
    struct npufg_reply r={.seq=seq};
    if(slot>1 || flags>1) { r.err=-EINVAL; return r; }
    r.err=attachment_sync(cdsp,&io[slot]);
    if(!r.err) {
        struct open_cdsp_npumf_req call={
            .input_handle=io[slot].handle,.input_len=NPUFG_MF2_IN_BYTES,
            .weights_handle=weights->handle,.weights_len=WEIGHTS_BYTES,
            .output_handle=io[2].handle,.output_len=NPUFG_MF3_OUT_BYTES,
            .scratch_handle=scratch->handle,.scratch_len=8u*1024u*1024u,.flags=flags
        };
        memcpy(call.stages,stages,sizeof(call.stages));
        if(ioctl(cdsp,OPEN_CDSP_IOC_NPUMF,&call)<0) r.err=-errno;
        else r.dsp_us=(uint32_t)call.usecs;
    }
    r.call_us=(uint32_t)(mono_us()-start);
    return r;
}
enum session_end { BEFORE_LEASE, LEASE_RETIRED, DRIVER_QUARANTINED };
static enum session_end serve(int conn,int cdsp,int placeholder,int control,
                  struct slab io[3],struct slab *weights,struct slab *scratch,
                  const int32_t stages[128])
{
    const struct npufg_hello hello={NPUFG_MAGIC,NPUFG_VERSION,NPUFG_IN_BYTES,NPUFG_OUT_BYTES};
    const int hfd[3]={placeholder,placeholder,control};
    if(packet(conn,&hello,sizeof(hello),hfd,3)) return BEFORE_LEASE;
    struct npufg_request q;
    if(read_exact(conn,&q,sizeof(q)) || !q.seq || q.op!=NPUFG_OP_MF2_SETUP || q.w2!=3 || q.h2!=ZC_V1) return BEFORE_LEASE;
    struct npufg_reply ready={.seq=q.seq,.dsp_us=ZC_V1,.sr_in_bytes=NPUFG_MF2_IN_BYTES,.sr_out_bytes=NPUFG_MF3_OUT_BYTES};
    const int wire[3]={io[0].fd,io[1].fd,io[2].fd};
    // On a partial write SCM_RIGHTS may already have crossed the socket: retire once attempted.
    if(packet(conn,&ready,sizeof(ready),wire,3)) return LEASE_RETIRED;
    uint32_t seq=q.seq;
    int seeded=0;
    while(!stopped && !read_exact(conn,&q,sizeof(q))) {
        if(seq==UINT32_MAX || q.seq!=seq+1 || q.op!=NPUFG_OP_MF2_RUN || q.h2>1 ||
           q.w2>1 || (!seeded && q.w2!=1)) return LEASE_RETIRED;
        seq=q.seq;
        struct npufg_reply r=submit_mfv3(cdsp,io,weights,scratch,stages,q.seq,q.h2,q.w2);
        seeded=!r.err;
        if(r.err==-ETIMEDOUT || r.err==-EIO) {
            // EIO may also be a completed network error; conservatively do not reopen.
            r.sr_out_bytes=ZC_QUARANTINED;
            (void)packet(conn,&r,sizeof(r),NULL,0);
            fprintf(stderr,"npufgd-zc: stopped after untrusted driver completion: %d; no retry\n",r.err);
            return DRIVER_QUARANTINED;
        }
        if(packet(conn,&r,sizeof(r),NULL,0) || r.err) return LEASE_RETIRED;
    }
    return LEASE_RETIRED;
}
/* Power readiness gate for this Gentoo kernel. SET_BW alone does not report
 * PM attachment failures. If debugfs is absent or unfamiliar, stop. */
static int nsp_active(void)
{
    FILE *f=fopen("/sys/kernel/debug/pm_genpd/pm_genpd_summary","r");
    if(!f) return 0;
    char line[512],domain[64],state[64];
    unsigned level;
    int ready=0;
    while(fgets(line,sizeof(line),f)) {
        if(sscanf(line,"%63s %63s %u",domain,state,&level)==3 &&
           !strcmp(domain,"nsp") && !strcmp(state,"on") && level==416) {
            ready=1;
            break;
        }
    }
    fclose(f);
    return ready;
}

int main(int argc,char **argv)
{
    const char *opt=getenv("NPUFG_ZC_EXPERIMENT");
    const char *uid_value=getenv("NPUFG_ZC_CLIENT_UID");
    char *end=NULL;
    errno=0;
    unsigned long allowed=uid_value?strtoul(uid_value,&end,10):0;
    const int probe=argc==3 && !strcmp(argv[2],"--probe-kernel-zero-prime");
    if(!opt || strcmp(opt,"1") || (argc!=2 && !probe) || !uid_value || !*uid_value ||
       errno || !end || *end || allowed>UINT_MAX || geteuid()!=0 ||
       getenv("LISTEN_FDS") || getenv("LISTEN_PID")) {
        fputs("Requires isolated root launch, explicit client UID and pinned V3 weights directory.\n",stderr);
        return 2;
    }
    struct sigaction sig={.sa_handler=stop_signal};
    sigemptyset(&sig.sa_mask);
    sigaction(SIGTERM,&sig,NULL);sigaction(SIGINT,&sig,NULL);
    int status=1,quarantined=0,dir=-1,stage=-1,files=-1,cdsp=-1,heap=-1,placeholder=-1,ctl=-1,listener=-1;
    struct slab io[3]={{.fd=-1},{.fd=-1},{.fd=-1}},weights={.fd=-1},scratch={.fd=-1};
    int32_t stages[128];
    void *control_arena = MAP_FAILED;
    size_t control_arena_bytes = 0;
    dir=open(argv[1],O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(dir<0) goto cleanup;
    stage=open_model(dir,"stages.bin",sizeof(stages));
    files=open_model(dir,"weights.bin",WEIGHTS_BYTES);
    if(stage<0 || files<0 || read_exact(stage,stages,sizeof(stages)) || stages[5*16+5]<10) goto cleanup;
    cdsp=open("/dev/open-cdsp",O_RDWR|O_CLOEXEC);
    if(cdsp<0) goto cleanup;
    struct open_cdsp_caps caps={0};
    const uint32_t requires=OPEN_CDSP_FEATURE_DMABUF|OPEN_CDSP_FEATURE_NPUSR|
                            OPEN_CDSP_FEATURE_MAILBOX_QUARANTINE;
    if(ioctl(cdsp,OPEN_CDSP_IOC_GET_CAPS,&caps)<0) goto cleanup;
    if(caps.firmware<16 || (caps.features&requires)!=requires) {
        errno=EOPNOTSUPP;
        fputs("npufgd-zc: requires mailbox quarantine on fd close; refusing pre-quarantine driver\n",stderr);
        goto cleanup;
    }
    /* begin_job requires ctx->mapped. A single PROT_NONE arena page creates
     * only the driver's context; no userspace access/mapping to DMA tensors.
     * Never map the raw mailbox, which would take raw_owner. */
    long page = sysconf(_SC_PAGESIZE);
    if(page<=0 || (uint64_t)page>caps.arena_bytes || OPEN_CDSP_MMAP_ARENA_OFF%(uint64_t)page) {
        errno=EINVAL;
        goto cleanup;
    }
    control_arena_bytes=(size_t)page;
    control_arena=mmap(NULL,control_arena_bytes,PROT_NONE,MAP_SHARED,cdsp,OPEN_CDSP_MMAP_ARENA_OFF);
    if(control_arena==MAP_FAILED) goto cleanup;
    /* Same point and values as npufgd. update_votes also requests the NSP
     * power domain. Never clear this vote manually after a timeout. */
    const struct open_cdsp_bw_req bw={.avg_kbps=20000000u,.peak_kbps=135000000u};
    if(ioctl(cdsp,OPEN_CDSP_IOC_SET_BW,&bw)<0) {
        perror("npufgd-zc: SET_BW failed before any DMA import");
        status=4;
        goto cleanup;
    }
    if(!nsp_active()) {
        fputs("npufgd-zc: cannot confirm NSP on at 416, refusing PRIME\n",stderr);
        status=4;
        goto cleanup;
    }
    fputs("npufgd-zc: stock SET_BW accepted, NSP on at 416\n",stderr);
    heap=open("/dev/dma_heap/system",O_RDWR|O_CLOEXEC);
    if(heap<0 || init_slab(cdsp,heap,&io[0],NPUFG_MF2_IN_BYTES) ||
       init_slab(cdsp,heap,&io[1],NPUFG_MF2_IN_BYTES) ||
       init_slab(cdsp,heap,&io[2],NPUFG_MF3_OUT_BYTES) ||
       init_slab(cdsp,heap,&weights,WEIGHTS_BYTES) ||
       init_slab(cdsp,heap,&scratch,8u*1024u*1024u) ||
       load_weights(cdsp,files,&weights)) goto cleanup;
    if(probe) {
        // DMA heap returns zeroed buffers. No CPU mappings/writes of frame
        // buffers, no external FD handoff, no socket, no Vulkan. Exactly one
        // real command: slot0, stock reset/prime flag1.
        fprintf(stderr,"npufgd-zc: PRIME-ONLY start: kernel-zeroed slot=0 flags=1 ABI=%u fw=%u\n",
                caps.abi,caps.firmware);
        struct npufg_reply r=submit_mfv3(cdsp,io,&weights,&scratch,stages,1,0,1);
        quarantined=r.err==-ETIMEDOUT || r.err==-EIO;
        status=quarantined?3:r.err?4:0;
        fprintf(stderr,"npufgd-zc: PRIME-ONLY result err=%d dsp_us=%u call_us=%u quarantine=%d; no retry\n",
                r.err,r.dsp_us,r.call_us,quarantined);
        goto cleanup;
    }
    const struct npufg_control control={.magic=NPUFG_MAGIC,.enabled=1};
    placeholder=sealed_memfd("npufg-zc-unused-legacy",NPUFG_IN_BYTES,NULL,0);
    ctl=sealed_memfd("npufg-zc-control",NPUFG_CONTROL_BYTES,&control,sizeof(control));
    listener=listener_open();
    if(ctl<0 || placeholder<0 || listener<0) goto cleanup;
    printf("npufgd-zc: ready @%s ABI=%u fw=%u; stock ICC/NSP vote\n",socket_name+1,caps.abi,caps.firmware);
    fflush(stdout);
    status=0;
    while(!stopped) {
        int client=accept4(listener,NULL,NULL,SOCK_CLOEXEC);
        if(client<0) {if(errno==EINTR) continue;status=1;break;}
        struct ucred who={0};socklen_t n=sizeof(who);
        enum session_end done=BEFORE_LEASE;
        if(!getsockopt(client,SOL_SOCKET,SO_PEERCRED,&who,&n) && n==sizeof(who) &&
           who.pid>0 && who.uid==(uid_t)allowed)
            done=serve(client,cdsp,placeholder,ctl,io,&weights,&scratch,stages);
        close(client);
        if(done!=BEFORE_LEASE) {
            quarantined=done==DRIVER_QUARANTINED;
            if(quarantined) status=3;
            break;
        }
    }
cleanup:
    if(status==1) fprintf(stderr,"npufgd-zc: startup failed (%s)\n",strerror(errno));
    if(listener>=0) close(listener);
    if(ctl>=0) close(ctl);
    if(placeholder>=0) close(placeholder);
    if(!quarantined) {
        for(int k=0;k<3;++k) free_slab(cdsp,&io[k]);
        free_slab(cdsp,&weights);free_slab(cdsp,&scratch);
    } else {
        // No UNMAP request on a potentially active job. Driver's advertised
        // quarantine contract keeps its attachments on context close.
        for(int k=0;k<3;++k) if(io[k].fd>=0) close(io[k].fd);
        if(weights.fd>=0) close(weights.fd);
        if(scratch.fd>=0) close(scratch.fd);
    }
    if(heap>=0) close(heap);
    if(control_arena!=MAP_FAILED) munmap(control_arena,control_arena_bytes);
    if(cdsp>=0) close(cdsp);
    if(files>=0) close(files);
    if(stage>=0) close(stage);
    if(dir>=0) close(dir);
    return status;
}
