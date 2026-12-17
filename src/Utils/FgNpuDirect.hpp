#pragma once
#include "FgNpuBridge.hpp"
#include <array>
namespace gamescope::fg
{
constexpr uint32_t kNpuDirectV1 = 0x5a434631; // socket setup h2 feature echo in reply.dspUs
enum class DmaSubmit { Error, Primed, Ready };
constexpr uint32_t kNpuDirectQuarantined = 0x5a435146; // error-only sr_out_bytes marker
enum class DmaFailure {
    NoFailure, NotSubmitted, Setup, TransportUnconfirmed, ProtocolUnconfirmed,
    DriverRejected, DriverQuarantined
};
struct DmaFds
{
    std::array<int,3> fd{-1,-1,-1}; // [two exact HMX writes, one flow read]
    DmaFds() = default;
    DmaFds(const DmaFds&) = delete;
    DmaFds& operator=(const DmaFds&) = delete;
    ~DmaFds();
    int release(size_t i);
};
struct DmaReply { uint64_t a{},b{}; uint32_t dspUs{},callUs{}; NpuDeadline expires{}; };
// SOCKET WORKER ONLY. No local tensor mapping, copying, implicit dma sync, or Vulkan.
// setup/run touch only metadata. Each descriptor is transferred once to Vulkan import.
// The single output remains held after Ready until explicit GPU external release completes.
class DmaNpuSession
{
public:
    DmaNpuSession() = default;
    ~DmaNpuSession();
    DmaNpuSession(const DmaNpuSession&) = delete;
    DmaNpuSession& operator=(const DmaNpuSession&) = delete;
    bool setup(NpuDeadline, DmaFds &);
    DmaSubmit runAfterGpu(unsigned slot, uint64_t frameSeq, bool reset,
                          NpuDeadline, DmaReply&);
    bool releaseOutputAfterGpu(uint64_t a,uint64_t b);
    // Session permanently unusable after close or a submitted/ambiguous failure.
    // Destroy Vulkan imports only once all GPU accesses complete. Neither timeout nor close
    // cancels CDSP. Never reuse a timed-out generation. Restart means a fresh daemon,
    // fresh exported pages and separately verified healthy hardware.
    bool failed() const { return m_failed; }
    DmaFailure failure() const { return m_reason; }
    int driverError() const { return m_driverError; }
    void closeSession();
private:
    bool setupImpl(NpuDeadline, DmaFds&);
    int m_socket=-1, m_controlFd=-1;
    const uint32_t* m_control=nullptr;
    uint32_t m_req=0;
    uint64_t m_last=0,m_holdA=0,m_holdB=0;
    bool m_failed=false,m_seed=false,m_hold=false;
    DmaFailure m_reason=DmaFailure::NoFailure;
    int m_driverError=0;
};
}
