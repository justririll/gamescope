#include "../src/Utils/FgNpuBridge.hpp"
#define private public
#include "../src/Utils/FgNpuDirect.hpp"
#undef private
#include "../src/Utils/FgNpuDirect.cpp"
#include <cassert>
#include <cstdio>
#include "../experimental/mfv3-zero-copy/strict-source/FgRecoveryGate.hpp"

using namespace std::chrono_literals;
namespace gamescope::fg
{
void mockDirect()
{
    int s[2]; assert(socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0,s)==0);
    auto ctl=static_cast<uint32_t*>(mmap(nullptr,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
    assert(ctl!=MAP_FAILED);
    ctl[0]=kMagic; ctl[1]=1;
    DmaNpuSession session;
    session.m_socket=s[0];
    session.m_control=ctl;
    std::thread server([&]{
        for(auto cfg : std::array<std::pair<unsigned,unsigned>,5>{{{0,1},{1,0},{1,1},{0,0},{1,0}}}) {
            Fds got;
            Request r{};
            assert(readAll(s[1],&r,sizeof(r),got,Clock::now()+1s));
            assert(got.n==0 && r.op==kRun && r.w2==cfg.second && r.h2==cfg.first);
            if(r.seq==5) {
                std::this_thread::sleep_for(70ms);
                Reply late{r.seq,0,6000,7000,0,0,0};
                assert(!writeAll(s[1],&late,sizeof(late),Clock::now()+100ms));
                break;
            }
            Reply rep{r.seq,0,6000,7000,0,0,0};
            assert(writeAll(s[1],&rep,sizeof(rep),Clock::now()+1s));
        }
    });
    DmaReply r{};
    assert(session.runAfterGpu(0,40,false,Clock::now()+1s,r)==DmaSubmit::Primed);
    assert(session.runAfterGpu(1,41,false,Clock::now()+1s,r)==DmaSubmit::Ready);
    assert(r.a==40 && r.b==41 && r.dspUs==6000 && r.callUs==7000);
    assert(session.runAfterGpu(1,42,false,Clock::now()+1s,r)==DmaSubmit::Error); // held shared output
    assert(!session.releaseOutputAfterGpu(41,42));
    assert(session.releaseOutputAfterGpu(40,41));
    assert(!session.releaseOutputAfterGpu(40,41));
    assert(session.runAfterGpu(1,45,false,Clock::now()+1s,r)==DmaSubmit::Primed); // skipped frames
    assert(session.runAfterGpu(0,46,false,Clock::now()+1s,r)==DmaSubmit::Ready);
    assert(r.a==45 && r.b==46 && session.releaseOutputAfterGpu(45,46));
    assert(session.runAfterGpu(1,47,false,Clock::now()+25ms,r)==DmaSubmit::Error);
    assert(session.failed()); // timeout never permits reusing a DMA page
    assert(session.failure()==DmaFailure::TransportUnconfirmed);
    assert(session.runAfterGpu(1,48,false,Clock::now()+1s,r)==DmaSubmit::Error);
    server.join();
    close(s[1]);
    DmaFds unused;
    assert(!session.setup(Clock::now()+1s,unused)); // no accidental reconnect

    int t[2];assert(socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0,t)==0);
    auto control=static_cast<uint32_t*>(mmap(nullptr,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
    assert(control!=MAP_FAILED);
    control[0]=kMagic; control[1]=1;
    DmaNpuSession newlyAuthorized;
    newlyAuthorized.m_socket=t[0];
    newlyAuthorized.m_control=control;
    std::thread driver([&]{
        Fds got; Request req{};
        assert(readAll(t[1],&req,sizeof(req),got,Clock::now()+1s));
        Reply quarantined{req.seq,-ETIMEDOUT,0,5000,0,0,kNpuDirectQuarantined};
        assert(writeAll(t[1],&quarantined,sizeof(quarantined),Clock::now()+1s));
    });
    r={};
    assert(newlyAuthorized.runAfterGpu(0,1,false,Clock::now()+1s,r)==DmaSubmit::Error);
    assert(newlyAuthorized.failure()==DmaFailure::DriverQuarantined && newlyAuthorized.driverError()==-ETIMEDOUT);
    assert(r.a==0 && r.b==0 && !newlyAuthorized.setup(Clock::now()+1s,unused));
    driver.join();close(t[1]);

    using experimental::Health; using experimental::RecoveryGate;
    const auto now=Clock::now();
    Health healthy{"boot-a",1,true,true,false,true,true,true};
    RecoveryGate uncertain("boot-a",1,false);
    auto busy=healthy;busy.noClients=false;
    assert(!uncertain.claim(busy,now,now+1s));
    assert(!uncertain.claim(healthy,now,now));
    assert(uncertain.claim(healthy,now,now+1s));
    assert(!uncertain.claim(healthy,now,now+1s));
    RecoveryGate sticky("boot-a",1,true);
    assert(!sticky.claim(healthy,now,now+1s));
    auto newBoot=healthy;newBoot.boot="boot-b";newBoot.driverGeneration=2;newBoot.mailboxFault=true;
    assert(!sticky.claim(newBoot,now,now+1s));
    newBoot.mailboxFault=false;
    assert(sticky.claim(newBoot,now,now+1s));
}
}
int main() { gamescope::fg::mockDirect(); std::puts("MFNet zero-copy DMA metadata/lease tests passed"); }
