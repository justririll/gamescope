#include "FgNpuDirect.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <cstdlib>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace gamescope::fg
{
namespace
{
using Clock = std::chrono::steady_clock;
struct Hello { uint32_t magic, version, inBytes, outBytes; };
struct Request { uint32_t seq, op, w2, h2; };
struct Reply { uint32_t seq; int32_t err; uint32_t dspUs, callUs; float scale; uint32_t inBytes, outBytes; };
static_assert(std::endian::native == std::endian::little && sizeof(Hello)==16 &&
              sizeof(Request)==16 && sizeof(Reply)==28 && sizeof(float)==4);
constexpr uint32_t kMagic=0x4e504647, kVersion=3, kLegacyInput=482*272*8,
                   kLegacyOutput=60*34*32, kSetup=4, kRun=5;
struct Fds
{
    std::array<int, 16> data;
    size_t n = 0;
    Fds() { data.fill(-1); }
    ~Fds() { for (int d : data) if (d>=0) close(d); }
    int release(size_t i) { int fd=data[i]; data[i]=-1; return fd; }
};
bool ready(int fd, short events, NpuDeadline by)
{
    while(Clock::now()<by) {
        auto ms=std::chrono::ceil<std::chrono::milliseconds>(by-Clock::now()).count();
        if(ms<=0) return false;
        pollfd p{fd,events,0};
        int r=poll(&p,1,static_cast<int>(std::min<int64_t>(ms,INT_MAX)));
        if(r>0) return (p.revents&events)!=0;
        if(r==0 || errno!=EINTR) return false;
    }
    return false;
}
bool writeAll(int fd, const void *buf, size_t bytes, NpuDeadline by)
{
    auto p=static_cast<const uint8_t*>(buf);
    while(bytes && ready(fd,POLLOUT,by)) {
        auto n=send(fd,p,bytes,MSG_NOSIGNAL);
        if(n<0 && (errno==EAGAIN || errno==EINTR)) continue;
        if(n<=0) return false;
        p+=n; bytes-=static_cast<size_t>(n);
    }
    return bytes==0 && Clock::now()<by;
}
bool readAll(int fd, void *buf, size_t bytes, Fds &fds, NpuDeadline by)
{
    auto p=static_cast<uint8_t*>(buf);
    while(bytes && ready(fd,POLLIN,by)) {
        iovec iov{p,bytes};
        alignas(cmsghdr) std::array<unsigned char,CMSG_SPACE(16*sizeof(int))> control{};
        msghdr msg{}; msg.msg_iov=&iov; msg.msg_iovlen=1;
        msg.msg_control=control.data(); msg.msg_controllen=control.size();
        auto n=recvmsg(fd,&msg,MSG_CMSG_CLOEXEC);
        if(n<0 && (errno==EINTR || errno==EAGAIN)) continue;
        if(n<=0) return false;
        bool valid=!(msg.msg_flags&(MSG_CTRUNC|MSG_TRUNC));
        for(auto c=CMSG_FIRSTHDR(&msg); c; c=CMSG_NXTHDR(&msg,c)) {
            if(c->cmsg_level!=SOL_SOCKET || c->cmsg_type!=SCM_RIGHTS || c->cmsg_len<CMSG_LEN(0)) {
                valid=false; continue;
            }
            size_t bytesFd=c->cmsg_len-CMSG_LEN(0);
            if(bytesFd%sizeof(int)) valid=false;
            for(size_t i=0;i<bytesFd/sizeof(int);++i) {
                int received;
                std::memcpy(&received,CMSG_DATA(c)+i*sizeof(int),sizeof(int));
                if(fds.n>=fds.data.size()) { close(received); valid=false; }
                else fds.data[fds.n++]=received;
            }
        }
        if(!valid) return false;
        p+=n; bytes-=static_cast<size_t>(n);
    }
    return bytes==0 && Clock::now()<by;
}
} // namespace

DmaFds::~DmaFds() { for(int f:fd) if(f>=0) close(f); }
int DmaFds::release(size_t i) { int r=fd.at(i); fd[i]=-1; return r; }

DmaNpuSession::~DmaNpuSession() { closeSession(); }
void DmaNpuSession::closeSession() {
    // Only the control page is mapped; it carries enable/magic metadata.
    if(m_control) munmap(const_cast<uint32_t*>(m_control),4096);
    if(m_controlFd>=0) close(m_controlFd);
    if(m_socket>=0) close(m_socket);
    m_control=nullptr; m_controlFd=m_socket=-1; m_failed=true;
}
bool DmaNpuSession::setup(NpuDeadline by, DmaFds &fds)
{
    if(m_socket>=0 || m_failed) return false;
    if(!setupImpl(by,fds)) { m_reason=DmaFailure::Setup; closeSession(); return false; }
    return true;
}
bool DmaNpuSession::setupImpl(NpuDeadline by, DmaFds &fds)
{
    if(Clock::now()>=by || std::any_of(fds.fd.begin(),fds.fd.end(),[](int f){ return f>=0; }))
        return false;
    m_socket=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
    if(m_socket<0) return false;
    constexpr char kDmaSocket[]="\0npufg-npu-zc-v1";
    sockaddr_un addr{}; addr.sun_family=AF_UNIX;
    std::memcpy(addr.sun_path,kDmaSocket,sizeof(kDmaSocket)-1);
    if(connect(m_socket,reinterpret_cast<const sockaddr*>(&addr),
               offsetof(sockaddr_un,sun_path)+sizeof(kDmaSocket)-1)<0) {
        if(errno!=EINPROGRESS || !ready(m_socket,POLLOUT,by)) return false;
        int err=0; socklen_t len=sizeof(err);
        if(getsockopt(m_socket,SOL_SOCKET,SO_ERROR,&err,&len)<0 || err) return false;
    }
    ucred peer{}; socklen_t plen=sizeof(peer);
    if(getsockopt(m_socket,SOL_SOCKET,SO_PEERCRED,&peer,&plen)<0 ||
       plen!=sizeof(peer) || peer.uid!=0 || peer.pid<=0) return false;
    Fds hFds;
    Hello h{};
    if(!readAll(m_socket,&h,sizeof(h),hFds,by) || hFds.n!=3 ||
       h.magic!=kMagic || h.version!=kVersion || h.inBytes!=kLegacyInput || h.outBytes!=kLegacyOutput)
        return false;
    m_controlFd=hFds.release(2);
    if(lseek(m_controlFd,0,SEEK_END)<4096) return false;
    void *p=mmap(nullptr,4096,PROT_READ,MAP_SHARED,m_controlFd,0);
    if(p==MAP_FAILED) return false;
    m_control=static_cast<const uint32_t*>(p);
    if(__atomic_load_n(m_control,__ATOMIC_ACQUIRE)!=kMagic) return false;
    Request req{++m_req,kSetup,3,kNpuDirectV1};
    Reply rep{}; Fds mf;
    if(!writeAll(m_socket,&req,sizeof(req),by) || !readAll(m_socket,&rep,sizeof(rep),mf,by) ||
       rep.seq!=req.seq || rep.err || rep.dspUs!=kNpuDirectV1 || rep.inBytes!=kMfV3PackedInput ||
       rep.outBytes!=kMfV3Output || mf.n!=3) return false;
    // Exact sizes independently checked before surrendering any descriptor.
    for(size_t i=0;i<3;++i)
        if(lseek(mf.data[i],0,SEEK_END)<static_cast<off_t>(i<2?kMfV3PackedInput:kMfV3Output))
            return false;
    for(size_t i=0;i<3;++i) fds.fd[i]=mf.release(i);
    return true;
}
DmaSubmit DmaNpuSession::runAfterGpu(unsigned slot, uint64_t frameSeq, bool reset,
                                     NpuDeadline by, DmaReply &out)
{
    if(m_failed) return DmaSubmit::Error;
    if(m_socket<0 || m_hold || slot>1 || Clock::now()>=by ||
       !m_control || __atomic_load_n(m_control+1,__ATOMIC_ACQUIRE)!=1 ||
       !frameSeq || (m_last && frameSeq<=m_last) || m_req==UINT32_MAX) {
        m_reason=DmaFailure::NotSubmitted;
        return DmaSubmit::Error;
    }
    reset=reset || !m_seed || !m_last || frameSeq-1!=m_last;
    Request req{++m_req,kRun,reset?1u:0u,slot};
    Fds unexpected;
    Reply r{};
    if(!writeAll(m_socket,&req,sizeof(req),by) || !readAll(m_socket,&r,sizeof(r),unexpected,by)) {
        m_reason=DmaFailure::TransportUnconfirmed;
        closeSession(); return DmaSubmit::Error;
    }
    if(unexpected.n || r.seq!=req.seq || r.inBytes || r.scale!=0.f ||
       (r.outBytes && (!r.err || r.outBytes!=kNpuDirectQuarantined))) {
        m_reason=DmaFailure::ProtocolUnconfirmed;
        closeSession(); return DmaSubmit::Error;
    }
    if(r.err) {
        m_driverError=r.err;
        m_reason=(r.outBytes==kNpuDirectQuarantined || r.err==-ETIMEDOUT) ?
            DmaFailure::DriverQuarantined : DmaFailure::DriverRejected;
        closeSession(); return DmaSubmit::Error;
    }
    m_reason=DmaFailure::NoFailure;
    const auto old=m_last; m_last=frameSeq; m_seed=true;
    if(reset) return DmaSubmit::Primed;
    m_hold=true; m_holdA=old; m_holdB=frameSeq;
    out={old,frameSeq,r.dspUs,r.callUs,by};
    return DmaSubmit::Ready;
}
bool DmaNpuSession::releaseOutputAfterGpu(uint64_t a,uint64_t b)
{
    if(!m_hold || m_holdA!=a || m_holdB!=b) return false;
    m_hold=false; return true;
}
} // namespace gamescope::fg
