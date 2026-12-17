#pragma once
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace gamescope::fg
{
constexpr size_t kMfV3PackedInput = 136u * 4 * 2048;
constexpr size_t kMfV3Output = 240u * 135 * 16;
struct V3Cell { int16_t f0x, f0y, f1x, f1y; uint8_t m,s,q; int8_t dr,dg,db; };
V3Cell decodeV3Cell(const uint8_t *p);
using NpuDeadline = std::chrono::steady_clock::time_point;
struct PackedFrame
{
    uint64_t seq; // increment by one for every real source frame, never for inserts
    NpuDeadline deadline; // absolute time beyond which this frame's pair is unusable
    std::vector<uint8_t> bytes; // single mf_pack.comp HMX surface; A is cached in daemon
};
struct MotionResult
{
    uint64_t a, b;
    NpuDeadline expires;
    uint32_t dspUs, callUs;
    float meanQ, meanFlow480;
    std::vector<uint8_t> bytes; // owned copy, not a mapped DMA-BUF
};
struct NpuReply
{
    uint32_t dspUs{}, callUs{};
    float meanQ{}, meanFlow480{};
    std::vector<uint8_t> bytes;
};
class NpuTransport
{
public:
    virtual ~NpuTransport() = default;
    virtual bool run(const std::vector<uint8_t>&, bool reset,
                     NpuDeadline, NpuReply&) = 0;
    virtual void disconnect() = 0;
};
std::unique_ptr<NpuTransport> makeLinuxV3Transport();
class NpuBridge
{
public:
    explicit NpuBridge(std::unique_ptr<NpuTransport> transport,
                       std::function<void()> on_result = {});
    ~NpuBridge();
    NpuBridge(const NpuBridge&) = delete;
    NpuBridge& operator=(const NpuBridge&) = delete;
    // Caller owns GPU fences + CPU visibility: pass bytes only after signal/map/invalidate.
    // These functions never perform socket/ioctl, wait for the NPU, or touch Vulkan.
    bool submit(PackedFrame frame);
    std::optional<MotionResult> take(uint64_t a, uint64_t b);
    // Swapchain/scene/mode change: no previous-epoch result can escape after this.
    void invalidate();
private:
    struct Job { uint64_t epoch; PackedFrame frame; };
    void worker();
    std::unique_ptr<NpuTransport> m_transport;
    std::function<void()> m_onResult;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_stop = false, m_haveSubmitted = false;
    uint64_t m_epoch = 0, m_lastSubmitted = 0;
    std::optional<Job> m_pending;
    std::optional<MotionResult> m_ready;
    std::thread m_thread;
};
}
