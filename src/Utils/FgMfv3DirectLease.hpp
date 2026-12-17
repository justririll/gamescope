#pragma once
#include <cstdint>
#include <optional>

namespace gamescope::fg
{
// Owning one shared output for a whole transaction is intentional. The two
// externally imported inputs do not make a single-output daemon double buffered.
// Main thread only: actual Vulkan timeline and authenticated DSP replies call it.
class MfDirectLease
{
public:
    enum class Phase { Idle, GpuPack, GpuPackReady, Dsp, OutputReady, GpuWarp, Unusable };
    struct Pack { uint64_t id, cookie; unsigned slot; bool prime; };
    Phase phase() const { return phase_; }

    std::optional<Pack> reserve(uint64_t seq, uint64_t gpuSerial)
    {
        if (phase_!=Phase::Idle || !seq || !gpuSerial || seq<=lastReserved_)
            return {};
        lastReserved_=seq;
        live_={seq,++cookie_,unsigned(seq&1u),!lastDsp_ || seq-lastDsp_!=1};
        fence_=gpuSerial;
        stale_=false;
        phase_=Phase::GpuPack;
        return live_;
    }

    std::optional<Pack> packReady(uint64_t gpuCompleted)
    {
        if (phase_!=Phase::GpuPack || gpuCompleted<fence_)
            return {};
        if (stale_) { phase_=Phase::Idle; return {}; }
        phase_=Phase::GpuPackReady;
        return live_;
    }

    bool sent(uint64_t cookie)
    {
        if (phase_!=Phase::GpuPackReady || cookie!=live_.cookie || stale_)
            return false;
        phase_=Phase::Dsp;
        return true;
    }

    bool skipBeforeSend(uint64_t cookie)
    {
        if (phase_!=Phase::GpuPackReady || cookie!=live_.cookie)
            return false;
        phase_=Phase::Idle;
        return true;
    }

    bool dspDone(uint64_t cookie, bool success)
    {
        if (phase_!=Phase::Dsp || cookie!=live_.cookie)
            return false;
        if (!success)
        {
            // A transport timeout does not prove that the DSP stopped writing.
            // Quarantine this entire session's DMA-BUF set; never auto reconnect.
            phase_=Phase::Unusable;
            return false;
        }
        if (!stale_) lastDsp_=live_.id;
        // A successful prime and stale reply still transfer output ownership
        // through OutputReady; caller releases with no GPU read.
        phase_=Phase::OutputReady;
        return !live_.prime && !stale_;
    }

    bool warp(uint64_t cookie, uint64_t gpuSerial)
    {
        if (phase_!=Phase::OutputReady || cookie!=live_.cookie || live_.prime || stale_ || gpuSerial<=fence_)
            return false;
        fence_=gpuSerial;
        phase_=Phase::GpuWarp;
        return true;
    }

    bool releasable(uint64_t cookie, uint64_t gpuCompleted)
    {
        if (cookie!=live_.cookie)
            return false;
        if (phase_!=Phase::OutputReady && !(phase_==Phase::GpuWarp && gpuCompleted>=fence_))
            return false;
        phase_=Phase::Idle;
        return true;
    }

    void quarantine() { phase_=Phase::Unusable; }

    void resetHistory()
    {
        lastDsp_=0;
        stale_=true;
        if (phase_==Phase::GpuPackReady) phase_=Phase::Idle;
    }

private:
    Phase phase_=Phase::Idle;
    Pack live_{};
    uint64_t cookie_=0,fence_=0,lastDsp_=0,lastReserved_=0;
    bool stale_=false;
};
}
