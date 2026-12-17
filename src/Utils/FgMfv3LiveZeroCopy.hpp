#pragma once
#include "FgMfv3DirectLease.hpp"
#include "FgMfv3VkDirectResources.hpp"
#include "FgNpuDirectWorker.hpp"
#include <cstdio>

namespace gamescope::fg
{
// Caller includes commit.h first. This production path has no tensor mappings,
// staging buffers, tensor copies, or PipeWire; only normal GPU shader passes.
class LiveMfv3ZeroCopy
{
public:
    using Wake=void(*)();
    static constexpr uint32_t Width=1920,Height=1080;
    LiveMfv3ZeroCopy(std::span<const uint32_t> pack,std::span<const uint32_t> warp,Wake wake)
        : pack_(pack),warp_(warp),worker_(wake),wake_(wake)
    {
        watcher_=std::thread(&LiveMfv3ZeroCopy::watchTimeline,this);
    }

    void reset()
    {
        lease_.resetHistory();
        ++sourceEpoch_;
        pending_={}; ready={}; due={}; dueNs=lastID=0;
        previous_={};
        output_={};
        if(gpu_) gpu_->resetAge();
    }

    void accept(const Rc<commit_t> &c,NpuDeadline at,bool enabled)
    {
        if(!c||!c->done||!suitable(c->vulkanTex)||
           (c->colorspace()!=GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB&&
            c->colorspace()!=GAMESCOPE_APP_TEXTURE_COLORSPACE_LINEAR))
            return;
        if(!c->commitID||c->commitID==seen_)
            return;
        if(seen_&&c->commitID<seen_)
            reset();
        seen_=c->commitID;
        fprintf(stderr,"zc input=%lu ns=%ld\n",seen_,std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count());
        if(!enabled) return;
        pending_=c;
        poll(at);
    }

    void noteMidpoint() { ++admitted_; }
    struct Pair { uint64_t a{}; Rc<commit_t> b{}; Rc<CVulkanTexture> mid{}; NpuDeadline at{}; };
    Pair ready{};
    Rc<commit_t> due{};
    uint64_t dueNs{},lastID{},halfNs=8333333;
    bool active(NpuDeadline now)
    {
        return !worker_.failed() && (due || ready.b || (current_.c && current_.epoch==sourceEpoch_ && now-current_.at<std::chrono::milliseconds(80)));
    }
    void pump(NpuDeadline at)
    {
        if(!pending_) return;
        if(!gpu_||!gpu_->valid()||lease_.phase()!=MfDirectLease::Phase::Idle||worker_.failed())
            return;
        auto c=std::move(pending_);
        ++inputSeq_;
        if(previous_.c && at-previous_.at>std::chrono::milliseconds(80))
            reset();

        auto t=c->vulkanTex;
        auto cmd=g_device.commandBuffer();
        cmd->bindTexture(0,t);
        cmd->prepareSrcImage(t.get());
        cmd->insertBarrier();
        const unsigned slot=inputSeq_&1u;
        if(!gpu_->recordPack(slot,cmd->rawBuffer(),t->linearView(),VK_IMAGE_LAYOUT_GENERAL))
            return;
        const auto seq=g_device.submit(std::move(cmd));
        watch(seq);
        current_={c,inputSeq_,sourceEpoch_,at};
        packLease_=lease_.reserve(inputSeq_,seq);
        if(packLease_) ++packed_;
    }

    void poll(NpuDeadline now)
    {
        if(auto f=worker_.takeFds())
        {
            gpu_=std::make_unique<Direct>(g_device.physDev(),g_device.device(),g_device.queueFamily(),
                  Width,Height,pack_,warp_,f->fd);
            fprintf(stderr,"dot-fg MFNet ZC imported=%u; CPU tensor staging prohibited\n",unsigned(gpu_->valid()));
            if(!gpu_->valid())
                worker_.stop(); // no jobs posted; releases unsupported session
        }
        if(!gpu_||!gpu_->valid())
        {
            if(worker_.failed()&&!reportedUnavailable_)
            {
                reportedUnavailable_=true;
                fprintf(stderr,"dot-fg MFNet ZC unavailable: no compatible direct daemon; originals only\n");
            }
            return;
        }
        const auto completed=g_device.completedSeqNo();
        if(warpLease_&&lease_.releasable(warpLease_,completed))
        {
            worker_.release(warpReply_.a,warpReply_.b);
            warpLease_=0;
            if(output_.tex && !worker_.failed() && now<output_.expires)
                ready={output_.aID,gpuReadB_,std::move(output_.tex),now};
            gpuReadA_={};
            gpuReadB_={};
        }
        if(auto p=lease_.packReady(completed))
        {
            if(now-current_.at>=std::chrono::milliseconds(65))
                lease_.skipBeforeSend(p->cookie);
            else if(worker_.submit({p->slot,p->id,p->cookie,p->prime,now+std::chrono::milliseconds(150)}))
                lease_.sent(p->cookie);
            else
                lease_.skipBeforeSend(p->cookie);
        }
        if(auto result=worker_.takeResult())
            completeDsp(*result,now,completed);
        if(lease_.phase()==MfDirectLease::Phase::Idle)
            current_={};
        if(ready.b && now-ready.at>std::chrono::milliseconds(80)) ready={};
        pump(now);
    }

    bool canLookahead(uint64_t aID,uint64_t bID,NpuDeadline now)
    {
        if(!gpu_||!gpu_->valid()||worker_.failed())
            return false;
        if(output_.tex&&output_.aID==aID&&output_.bID==bID&&output_.expires>now)
            return true;
        const auto phase=lease_.phase();
        return current_.c&&previous_.c&&current_.c->commitID==bID&&previous_.c->commitID==aID&&
            now<current_.at+std::chrono::milliseconds(80)&&
            (phase==MfDirectLease::Phase::GpuPack||phase==MfDirectLease::Phase::GpuPackReady||phase==MfDirectLease::Phase::Dsp);
    }

    Rc<CVulkanTexture> take(uint64_t aID,uint64_t bID,const Rc<CVulkanTexture> &b,NpuDeadline now)
    {
        if(!output_.tex||output_.aID!=aID||output_.bID!=bID||output_.bTexture!=b.get()||
           now>output_.expires||output_.gpu>g_device.completedSeqNo())
            return {};
        // The socket worker may have failed since the last compositor poll.
        // Discard the logical candidate, but leave submitted GPU work and input
        // refs to the existing timeline retirement/shutdown path.
        if(worker_.failed())
        {
            output_={};
            return {};
        }
        auto tex=std::move(output_.tex);
        output_={};
        ++admitted_;
        return tex;
    }

    void shutdown()
    {
        {
            std::lock_guard lock(watchMutex_);
            quit_=true;
        }
        watchCv_.notify_one();
        if(watcher_.joinable()) watcher_.join();
        // Drain only at compositor exit, before releasing the held DMA-BUF
        // or closing the worker. Never wait on either device in paint.
        if(lastGpu_) g_device.wait(lastGpu_,true);
        worker_.stop();
        previous_={}; current_={}; gpuReadA_={}; gpuReadB_={}; output_={};
        for(auto &t:targets_) t=nullptr;
        gpu_.reset();
        fprintf(stderr,"dot-fg MFNet ZC packed=%lu dsp_pairs=%lu warped=%lu admitted=%lu dsp_us_sum=%lu\n",
            static_cast<unsigned long>(packed_),static_cast<unsigned long>(dspPairs_),
            static_cast<unsigned long>(warped_),static_cast<unsigned long>(admitted_),
            static_cast<unsigned long>(dspUs_));
    }
private:
    using Direct=mvk::dmabuf::DirectResources;
    struct Source { Rc<commit_t> c{}; uint64_t seq{},epoch{}; NpuDeadline at{}; };
    struct Output
    {
        uint64_t aID{},bID{},gpu{};
        const CVulkanTexture *bTexture{};
        NpuDeadline expires{};
        Rc<CVulkanTexture> tex{};
    };
    void completeDsp(const DmaNpuWorker::Result &run,NpuDeadline now,uint64_t completed)
    {
        if(run.status==DmaSubmit::Error)
        {
            // A transport/driver fault invalidates every pending candidate in
            // this session, even if the cookie now belongs to an older epoch.
            lease_.quarantine();
            reset();
            fprintf(stderr,"dot-fg MFNet ZC fault reason=%u driver_error=%d; originals only\n",
                static_cast<unsigned>(run.reason),run.driverError);
            return;
        }
        if(!packLease_||run.cookie!=packLease_->cookie)
            return;
        const bool ready=lease_.dspDone(run.cookie,true);
        if(run.status==DmaSubmit::Ready)
        {
            ++dspPairs_;
            dspUs_+=run.reply.dspUs;
        }
        const auto expiry=current_.at+std::chrono::milliseconds(80);
        bool paired=ready&&run.status==DmaSubmit::Ready&&previous_.c&&current_.c&&
            previous_.seq==run.reply.a&&current_.seq==run.reply.b&&current_.epoch==sourceEpoch_&&now<expiry;
        if(paired)
        {
            auto interval=std::chrono::duration_cast<std::chrono::nanoseconds>(current_.at-previous_.at).count();
            if(interval>2000000 && interval<80000000) halfNs=(3*halfNs+interval/2)/4;
            auto a=previous_.c->vulkanTex,b=current_.c->vulkanTex,target=availableTarget();
            if(target)
            {
                auto cmd=g_device.commandBuffer();
                cmd->bindTexture(0,a);
                cmd->bindTexture(1,b);
                cmd->bindTarget(target);
                cmd->prepareSrcImage(a.get());
                cmd->prepareSrcImage(b.get());
                cmd->prepareDestImage(target.get());
                cmd->insertBarrier();
                if(gpu_->recordWarp(cmd->rawBuffer(),a->linearView(),b->linearView(),
                        VK_IMAGE_LAYOUT_GENERAL,target->linearView(),mvk::WarpPush{4,.5f,1}))
                {
                    cmd->markDirty(target.get());
                    const auto seq=g_device.submit(std::move(cmd));
                    gpu_->warpSubmitted();
                    // From OutputReady with a non-stale exact cookie; stock
                    // timeline values always strictly increase.
                    watch(seq);
                    gpuReadA_=previous_.c;
                    gpuReadB_=current_.c;
                    if(!lease_.warp(run.cookie,seq))
                    {
                        lease_.quarantine();
                        return;
                    }
                    warpLease_=run.cookie;
                    warpReply_=run.reply;
                    output_={previous_.c->commitID,current_.c->commitID,seq,b.get(),expiry,target};
                    ++warped_;
                }
            }
        }
        if(!warpLease_&&lease_.releasable(run.cookie,completed)&&run.status==DmaSubmit::Ready)
            worker_.release(run.reply.a,run.reply.b);
        if(!warpLease_ && current_.c && current_.epoch==sourceEpoch_)
            this->ready={0,current_.c,{},now};
        if(current_.c&&current_.epoch==sourceEpoch_)
            previous_=current_;
        else
            previous_={};
    }

    static bool suitable(const Rc<CVulkanTexture> &t)
    {
        return t&&t->width()==Width&&t->height()==Height&&t->contentWidth()==Width&&t->contentHeight()==Height&&
            !t->outputImage()&&!t->isYcbcr()&&t->linearView();
    }
    Rc<CVulkanTexture> availableTarget()
    {
        for(auto &slot:targets_)
        {
            if(!slot)
            {
                CVulkanTexture::createFlags flags;
                flags.bSampled=true;
                flags.bStorage=true;
                flags.bFlippable=true;
                OwningRc<CVulkanTexture> t=new CVulkanTexture();
                if(!t->BInit(Width,Height,1,VulkanFormatToDRM(VK_FORMAT_R8G8B8A8_UNORM),flags)||
                   t->format()!=VK_FORMAT_R8G8B8A8_UNORM)
                    return {};
                slot=std::move(t);
            }
            if(slot->GetBackendFb() && !slot->IsInUse()) return slot;
        }
        return {};
    }
    void watch(uint64_t seq)
    {
        lastGpu_=seq;
        {
            std::lock_guard lock(watchMutex_);
            watched_=seq;
        }
        watchCv_.notify_one();
    }
    void watchTimeline()
    {
        uint64_t observed=0;
        for(;;)
        {
            uint64_t pending=0;
            {
                std::unique_lock lock(watchMutex_);
                watchCv_.wait(lock,[&]{return quit_||watched_>observed;});
                if(quit_) return;
                pending=watched_;
            }
            const auto result=g_device.waitForTimelineEvent(pending,2'000'000);
            if(result==VK_TIMEOUT) continue;
            observed=pending;
            if(result==VK_SUCCESS&&wake_) wake_();
        }
    }

    std::span<const uint32_t> pack_,warp_;
    DmaNpuWorker worker_;
    std::unique_ptr<Direct> gpu_;
    MfDirectLease lease_;
    std::optional<MfDirectLease::Pack> packLease_;
    Rc<commit_t> pending_;
    Source previous_,current_;
    Rc<commit_t> gpuReadA_,gpuReadB_;
    DmaReply warpReply_{};
    Output output_{};
    std::array<OwningRc<CVulkanTexture>,6> targets_;
    uint64_t seen_{},inputSeq_{},sourceEpoch_{},warpLease_{},lastGpu_{};
    uint64_t packed_{},dspPairs_{},warped_{},admitted_{},dspUs_{};
    std::mutex watchMutex_;
    std::condition_variable watchCv_;
    uint64_t watched_{};
    bool quit_{},reportedUnavailable_{};
    Wake wake_;
    std::thread watcher_;
};
}
