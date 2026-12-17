#pragma once
#include "FgNpuDirect.hpp"
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace gamescope::fg
{
// One async socket thread, metadata only. Owns the sole CDSP session; callers
// cannot read or touch HMX/flow contents through this type.
class DmaNpuWorker
{
public:
    using Wake = void(*)();
    struct Request { unsigned slot; uint64_t frame, cookie; bool reset; NpuDeadline expires; };
    struct Result {
        uint64_t cookie;
        DmaSubmit status;
        DmaReply reply;
        DmaFailure reason=DmaFailure::NoFailure;
        int driverError=0;
    };

    explicit DmaNpuWorker(Wake wake) : wake_(wake)
    {
        thread_=std::thread(&DmaNpuWorker::loop,this);
    }
    ~DmaNpuWorker() { stop(); }
    void stop()
    {
        {
            std::lock_guard lock(mutex_);
            stopped_=true;
        }
        cv_.notify_one();
        if(thread_.joinable()) thread_.join();
    }
    std::unique_ptr<DmaFds> takeFds()
    {
        std::lock_guard lock(mutex_);
        return std::move(fds_);
    }
    bool failed()
    {
        std::lock_guard lock(mutex_);
        return failed_;
    }
    bool submit(Request request)
    {
        {
            std::lock_guard lock(mutex_);
            if(stopped_||failed_||!prepared_||request_||result_) return false;
            request_=request;
        }
        cv_.notify_one();
        return true;
    }
    std::optional<Result> takeResult()
    {
        std::lock_guard lock(mutex_);
        return std::exchange(result_,std::nullopt);
    }
    bool release(uint64_t a,uint64_t b)
    {
        {
            std::lock_guard lock(mutex_);
            if(stopped_||failed_||release_) return false;
            release_={{a,b}};
        }
        cv_.notify_one();
        return true;
    }
private:
    void announce() { if(wake_) wake_(); }
    void loop()
    {
        using Clock=std::chrono::steady_clock;
        DmaNpuSession session;
        auto fds=std::make_unique<DmaFds>();
        const bool ok=session.setup(Clock::now()+std::chrono::milliseconds(400),*fds);
        {
            std::lock_guard lock(mutex_);
            prepared_=ok;
            failed_=!ok;
            if(ok&&!stopped_) fds_=std::move(fds);
        }
        announce();
        if(!ok) return;

        while(true)
        {
            std::optional<Request> request;
            std::optional<std::pair<uint64_t,uint64_t>> release;
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock,[&]{return stopped_||request_||release_;});
                if(stopped_) break;
                // Always release the previous shared output before any next job.
                release=std::exchange(release_,std::nullopt);
                request=std::exchange(request_,std::nullopt);
            }
            if(release&&!session.releaseOutputAfterGpu(release->first,release->second))
            {
                {
                    std::lock_guard lock(mutex_);
                    failed_=true;
                }
                announce();
                break;
            }
            if(request)
            {
                DmaReply reply{};
                const auto status=session.runAfterGpu(request->slot,request->frame,request->reset,request->expires,reply);
                {
                    std::lock_guard lock(mutex_);
                    if(stopped_) break;
                    failed_=status==DmaSubmit::Error;
                    result_=Result{request->cookie,status,reply,session.failure(),session.driverError()};
                }
                announce();
                if(status==DmaSubmit::Error) break;
            }
        }
        session.closeSession();
    }

    Wake wake_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::unique_ptr<DmaFds> fds_;
    std::optional<Request> request_;
    std::optional<Result> result_;
    std::optional<std::pair<uint64_t,uint64_t>> release_;
    bool stopped_=false,prepared_=false,failed_=false;
    std::thread thread_;
};
}
