#pragma once
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace gamescope::fg::experimental
{
// Pure policy, never calls a driver or launches anything. Observe these fields
// from trusted local kernel/daemon state, not from socket or renderer inputs.
struct Health {
    std::string_view boot;
    uint64_t driverGeneration{};
    bool authenticated{}, capability{}, mailboxFault{}, noClients{}, oldDaemonExited{}, gpuRetired{};
};
class RecoveryGate {
public:
    using Clock=std::chrono::steady_clock;
    RecoveryGate(std::string_view boot,uint64_t generation,bool driverQuarantined)
        : boot_(boot),generation_(generation),fault_(driverQuarantined) {}
    bool claim(const Health& h,Clock::time_point now,Clock::time_point deadline)
    {
        if(used_ || now>=deadline || !h.authenticated || !h.capability || h.mailboxFault ||
           !h.noClients || !h.oldDaemonExited || !h.gpuRetired || h.boot.empty() ||
           !h.driverGeneration)
            return false;
        // Never initiate reset. A trusted later ordinary boot is the only
        // recovery recognized for explicit driver quarantine.
        if(fault_ && h.boot==boot_) return false;
        // A same-boot retry after transport loss must still use fresh DMA-FDs.
        if(h.boot==boot_ && h.driverGeneration!=generation_) return false;
        used_=true;
        return true;
    }
private:
    std::string boot_;
    uint64_t generation_;
    bool fault_,used_=false;
};
}
