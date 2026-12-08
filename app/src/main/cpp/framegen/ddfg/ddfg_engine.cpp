#include "ddfg_engine.h"
#include "ddfg_vkd.h"
#include "log.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace ddfg {
namespace {

float alphaFor(uint32_t k, uint32_t n) {
    if (n <= 1) return 0.5f;
    return (float)(k + 1) / (float)(n + 1);
}

VkImageMemoryBarrier bar(VkImage img, VkImageLayout from, VkImageLayout to,
                         VkAccessFlags src, VkAccessFlags dst) {
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = from; b.newLayout = to;
    b.srcAccessMask = src; b.dstAccessMask = dst;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return b;
}

}

Engine::Engine() = default;
Engine::~Engine() { (void)destroy(); }

bool Engine::destroy() {
    if (!fg_.destroy()) {
        DDFG_LOGE("native: retaining the input ring because GPU completion is unknown");
        return false;
    }
    if (!destroyRing(true)) {
        DDFG_LOGE("native: could not release the input ring during teardown");
        return false;
    }
#ifdef DDFG_ENABLE_RC4
    rc4_.reset();
    rc4Ready_ = false;
#endif
    if (timingPool_ && dd_.DestroyQueryPool) dd_.DestroyQueryPool(dev_, timingPool_, nullptr);
    timingPool_ = VK_NULL_HANDLE;
    dev_ = VK_NULL_HANDLE;
    unavailable_ = true;
    return true;
}

void Engine::abandon() {
    fg_.abandon();
#ifdef DDFG_ENABLE_RC4
    // Device teardown reclaims these Vulkan objects; do not call into a lost device.
    (void)rc4_.release();
    rc4Ready_ = false;
#endif
    ring_[0] = Slot{};
    ring_[1] = Slot{};
    timingPool_ = VK_NULL_HANDLE;
    timingActive_ = false;
    timingPendingSubmit_ = false;
    timingAwaitingCompletion_ = false;
    dev_ = VK_NULL_HANDLE;
    queue_ = VK_NULL_HANDLE;
    phys_ = VK_NULL_HANDLE;
    unavailable_ = true;
}

bool Engine::init(const VkTable& table, VkPhysicalDevice phys, VkDevice dev,
                  uint32_t queueFamily, VkQueue queue,
                  PFN_vkGetInstanceProcAddr gipa, VkInstance instance,
                  bool rc4FeaturesEnabled) {
#ifndef DDFG_ENABLE_RC4
    (void)gipa;
    (void)instance;
    (void)rc4FeaturesEnabled;
#endif
    if (!ddfgVkdInit(table, dd_, id_)) {
        DDFG_LOGE("native: dispatch incomplete; frame generation unavailable");
        return false;
    }
    phys_ = phys; dev_ = dev; qf_ = queueFamily; queue_ = queue;
    id_.GetPhysicalDeviceMemoryProperties(phys_, &memProps_);
    if (!fg_.init(&dd_, &id_, phys_, dev_, qf_, queue_)) {
        DDFG_LOGE("native: FrameGen::init failed");
        unavailable_ = true;
        return false;
    }
    VkPhysicalDeviceProperties props{};
    if (id_.GetPhysicalDeviceProperties &&
        id_.GetPhysicalDeviceQueueFamilyProperties &&
        dd_.CreateQueryPool && dd_.DestroyQueryPool && dd_.CmdResetQueryPool &&
        dd_.CmdWriteTimestamp && dd_.GetQueryPoolResults) {
        id_.GetPhysicalDeviceProperties(phys_, &props);
        uint32_t familyCount = 0;
        id_.GetPhysicalDeviceQueueFamilyProperties(phys_, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        if (familyCount) id_.GetPhysicalDeviceQueueFamilyProperties(phys_, &familyCount, families.data());
        if (qf_ < familyCount && families[qf_].timestampValidBits > 0 &&
            props.limits.timestampComputeAndGraphics && props.limits.timestampPeriod > 0.0f) {
            VkQueryPoolCreateInfo queryInfo{};
            queryInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
            queryInfo.queryCount = kTimingSlots * 2;
            if (dd_.CreateQueryPool(dev_, &queryInfo, nullptr, &timingPool_) == VK_SUCCESS) {
                timestampPeriodNs_ = props.limits.timestampPeriod;
                timestampValidBits_ = families[qf_].timestampValidBits;
                DDFG_LOGI("native: GPU timing enabled (timestamp period %.3f ns)", timestampPeriodNs_);
            }
        }
    }
    if (!timingPool_) DDFG_LOGI("native: GPU timing unavailable; using fixed preset");
#ifdef DDFG_ENABLE_RC4
    rc4Gipa_ = gipa;
    rc4Instance_ = instance;
    rc4FeaturesEnabled_ = rc4FeaturesEnabled && gipa && instance &&
                          id_.GetPhysicalDeviceProperties;
    DDFG_LOGI("native: chain ready (10 pipelines, embedded shaders%s)",
              rc4FeaturesEnabled_ ? ", RC4 experimental available on request" : "");
#else
    DDFG_LOGI("native: chain ready (10 pipelines, embedded shaders)");
#endif
    return true;
}

bool Engine::configure(uint32_t multiplier, uint32_t targetFps, float refreshHz, int model, int perfPreset, float flowScale) {
    Config requested = cfg_;
    requested.enabled = true;
    requested.multiplier = (int)std::max<uint32_t>(2, multiplier);
    requested.model = (model == 3) ? 3 : 4;
#ifdef DDFG_ENABLE_RC4
    if (model == 5) {
        if (requested.multiplier == 2 && initializeRc4()) {
            requested.model = 5;
        } else {
            DDFG_LOGE("RC4 experimental mode requested but unavailable or multiplier is not 2x; using default DDFG");
        }
    }
#else
    if (model == 5)
        DDFG_LOGE("RC4 experimental mode requested but DROIDDECK_DDFG_RC4 is off; using default DDFG");
#endif
    requested.perfPreset = std::clamp(perfPreset, 0, 3);
    requested.flowScale = std::clamp(flowScale, 0.25f, 1.0f);

    const int previousRequestedPreset = cfg_.perfPreset;
    const int candidatePreset = requested.perfPreset == 3
        ? (previousRequestedPreset == 3 ? activePreset_ : std::clamp(previousRequestedPreset, 0, 2))
        : requested.perfPreset;
    Config effective = requested;
    effective.perfPreset = candidatePreset;
    if (effective.model == 5) effective.model = 4;

    const float budgetFps = targetFps ? (float)targetFps : (refreshHz > 1.0f ? refreshHz : 60.0f);
    const float candidateBudgetMs = std::clamp(1000.0f / budgetFps, 4.0f, 50.0f);
    const int previousActivePreset = activePreset_;
    if (!fg_.configure(effective) || (!fg_.valid() && builtW_ != 0 && builtH_ != 0)) {
        if (fg_.terminalFailure()) {
            unavailable_ = true;
            configPending_ = false;
            DDFG_LOGE("configure failed terminally; frame generation unavailable");
            return false;
        }
        pendingRequested_ = requested;
        pendingEffectivePreset_ = candidatePreset;
        pendingFrameBudgetMs_ = candidateBudgetMs;
        configPending_ = true;
        DDFG_LOGE("configure failed; retaining requested configuration for retry (active preset=%d)", previousActivePreset);
        return false;
    }

#ifdef DDFG_ENABLE_RC4
    if (cfg_.model != requested.model) rc4SequenceValid_ = false;
#endif
    cfg_ = requested;
    activePreset_ = candidatePreset;
    if (requested.perfPreset == 3) frameBudgetMs_ = candidateBudgetMs;
    configPending_ = false;
    DDFG_LOGI("configured preset=%d (requested=%d)", activePreset_, requested.perfPreset);
    return true;
}

bool Engine::prepare(uint32_t w, uint32_t h, VkFormat fmt) {
    if (unavailable_ || w == 0 || h == 0 || fmt == VK_FORMAT_UNDEFINED) return false;
    if (configPending_) {
        Config effective = pendingRequested_;
        effective.perfPreset = pendingEffectivePreset_;
        if (effective.model == 5) effective.model = 4;
        if (!fg_.configure(effective)) {
            if (fg_.terminalFailure()) {
                unavailable_ = true;
                configPending_ = false;
                DDFG_LOGE("configuration retry failed terminally; frame generation unavailable");
            }
            return false;
        }
        cfg_ = pendingRequested_;
        activePreset_ = pendingEffectivePreset_;
        if (cfg_.perfPreset == 3) frameBudgetMs_ = pendingFrameBudgetMs_;
        configPending_ = false;
        DDFG_LOGI("configuration retry succeeded (active preset=%d, requested=%d)",
                  activePreset_, cfg_.perfPreset);
    }
    updateGpuTiming();
    if (configPending_) return false;
    if (builtW_ == w && builtH_ == h && builtFmt_ == fmt && fg_.valid()) {
#ifdef DDFG_ENABLE_RC4
        if (cfg_.model == 5 && rc4_) (void)prepareRc4(w, h, fmt, true);
#endif
        return true;
    }

    const bool formatChanged = fmt != builtFmt_;
    if (!fg_.onResize(VkExtent2D{w, h}, fmt, formatChanged)) {
        if (!fg_.valid()) unavailable_ = true;
        DDFG_LOGE("native: onResize %ux%u failed; will retry on the next frame", w, h);
        return false;
    }
    bool deviceLost = false;
    if (!destroyRing(false, &deviceLost)) {
        DDFG_LOGE("native: could not safely release the previous input ring");
        unavailable_ = true;
        return false;
    }
    if (deviceLost) {
        DDFG_LOGE("native: device lost while releasing the input ring");
        unavailable_ = true;
        return false;
    }
    for (Slot& s : ring_) {
        if (!makeSlot(s, w, h, fmt)) {
            destroyRing(true);
            unavailable_ = true;
            return false;
        }
    }
    builtW_ = w; builtH_ = h; builtFmt_ = fmt;
#ifdef DDFG_ENABLE_RC4
    rc4Ready_ = false;
    rc4SequenceValid_ = false;
    if (cfg_.model == 5 && rc4_) (void)prepareRc4(w, h, fmt, false);
#endif
    history_ = 0; curr_ = 0; frames_ = 0;
    timingActive_ = false;
    timingPendingSubmit_ = false;
    timingAwaitingCompletion_ = false;
    for (bool& expected : timingExpected_) expected = false;
    DDFG_LOGI("native: built %ux%u fmt=%d model=%d preset=%d flow=%.2f",
             w, h, (int)fmt, cfg_.model, cfg_.perfPreset, (double)cfg_.flowScale);
    return true;
}

static_assert(kMaxGenerations <= (uint32_t)FrameGen::kSynthSlots, "each generation needs its own synth slot");

#ifdef DDFG_ENABLE_RC4
bool Engine::prepareRc4(uint32_t w, uint32_t h, VkFormat fmt, bool waitIdle) {
    if (!rc4_) return false;
    if (rc4Attempted_ && rc4Width_ == w && rc4Height_ == h && rc4Format_ == fmt)
        return rc4Ready_;

    rc4Attempted_ = true;
    rc4Width_ = w;
    rc4Height_ = h;
    rc4Format_ = fmt;
    rc4Ready_ = false;
    if (waitIdle && builtW_ != 0 && dd_.DeviceWaitIdle) {
        const VkResult idle = dd_.DeviceWaitIdle(dev_);
        if (idle != VK_SUCCESS) {
            if (idle == VK_ERROR_DEVICE_LOST) unavailable_ = true;
            DDFG_LOGE("RC4 resize skipped: DeviceWaitIdle returned %d", (int)idle);
            return false;
        }
    }

    const rc4::Status status = rc4_->Resize(w, h, fmt, fmt);
    rc4Ready_ = status == rc4::Status::kSuccess;
    if (!rc4Ready_)
        DDFG_LOGE("RC4 format/size unsupported at %ux%u fmt=%d (status=%d); using default DDFG",
                  w, h, (int)fmt, (int)status);
    return rc4Ready_;
}
#endif

#ifdef DDFG_ENABLE_RC4
bool Engine::initializeRc4() {
    if (rc4_) return true;
    if (rc4InitAttempted_) return false;
    rc4InitAttempted_ = true;
    if (!rc4FeaturesEnabled_) {
        DDFG_LOGE("RC4 unavailable: Vulkan 1.3/synchronization2/storage-image features were not enabled");
        return false;
    }

    VkPhysicalDeviceProperties props{};
    id_.GetPhysicalDeviceProperties(phys_, &props);
    rc4::CreateInfo createInfo{};
    createInfo.vulkan.instance = rc4Instance_;
    createInfo.vulkan.physical_device = phys_;
    createInfo.vulkan.device = dev_;
    createInfo.vulkan.get_instance_proc_addr = rc4Gipa_;
    createInfo.backend = rc4::Backend::kCompat;
    createInfo.capabilities.effective_api_version = props.apiVersion;
    createInfo.capabilities.synchronization2_enabled = true;
    createInfo.capabilities.shader_storage_image_extended_formats_enabled = true;
    createInfo.frame_context_count = 3;
    rc4::Status status = rc4::Status::kSuccess;
    rc4_ = rc4::Interpolator::Create(createInfo, &status);
    if (!rc4_) {
        DDFG_LOGE("RC4 backend unavailable (status=%d); retaining the default DDFG backend", (int)status);
        return false;
    }
    DDFG_LOGI("RC4 experimental backend initialized on demand (Compat; runtime format checks still apply)");
    return true;
}
#endif

uint32_t Engine::plan(uint32_t capacity) const {
    if (!valid() || history_ < 2) return 0;
    const uint32_t want = (uint32_t)std::max(cfg_.multiplier - 1, 0);
    return std::min({want, capacity, kMaxGenerations});
}

void Engine::process(VkCommandBuffer cmd, VkImage source, uint32_t w, uint32_t h,
                     uint32_t generations, uint64_t sequence) {
    if (!valid()) return;
    timingActive_ = false;
    if (timingPool_ && dd_.CmdResetQueryPool && dd_.CmdWriteTimestamp) {
        activeTimingSlot_ = (uint32_t)(frames_ % kTimingSlots);
        timingExpected_[activeTimingSlot_] = false;
        dd_.CmdResetQueryPool(cmd, timingPool_, activeTimingSlot_ * 2, 2);
        dd_.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timingPool_, activeTimingSlot_ * 2);
        timingActive_ = true;
    }
    curr_ = 1 - curr_;
    Slot& dst = ring_[curr_];

    VkImageMemoryBarrier pre[2] = {
        bar(source, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
        bar(dst.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT),
    };
    dd_.CmdPipelineBarrier(cmd,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, pre);

    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {w, h, 1};
    dd_.CmdCopyImage(cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     dst.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier post[2] = {
        bar(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT),
        bar(dst.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
    };
    dd_.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 0, nullptr, 2, post);
    dst.valid = true;
    dst.sequence = sequence;
    if (history_ < 2) history_++;
    if (generations == 0) writeTimingEnd(cmd);
    frames_++;
}

void Engine::generateInto(VkCommandBuffer cmd, uint32_t generation, uint32_t count,
                          VkImage targetImage, VkImageView targetView, uint32_t w, uint32_t h) {
    if (!valid() || history_ < 2) return;
    const Slot& prev = ring_[1 - curr_];
    const Slot& curr = ring_[curr_];
    if (!prev.valid || !curr.valid) return;

    VkImageMemoryBarrier toWrite = bar(targetImage, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
        VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    dd_.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &toWrite);

    bool usedRc4 = false;
#ifdef DDFG_ENABLE_RC4
    if (cfg_.model == 5 && rc4_ && rc4Ready_ && generation == 0 && count == 1) {
        rc4::Image a{};
        a.image = prev.img;
        a.view = prev.view;
        a.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        a.format = builtFmt_;
        a.width = w;
        a.height = h;
        a.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        a.sequence = rc4SequenceValid_ ? prev.sequence : 0;

        rc4::Image b{};
        b.image = curr.img;
        b.view = curr.view;
        b.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.format = builtFmt_;
        b.width = w;
        b.height = h;
        b.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        b.sequence = curr.sequence;

        rc4::Image out{};
        out.image = targetImage;
        out.view = targetView;
        out.layout = VK_IMAGE_LAYOUT_GENERAL;
        out.format = builtFmt_;
        out.width = w;
        out.height = h;
        out.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        const rc4::Status status = rc4_->Interpolate(cmd, rc4Slot_, a, b, 0.5f, out);
        if (status == rc4::Status::kSuccess) {
            usedRc4 = true;
            rc4SequenceValid_ = true;
            rc4Slot_ = (rc4Slot_ + 1) % 3;
        } else {
            rc4Ready_ = false;
            rc4SequenceValid_ = false;
            DDFG_LOGE("RC4 recording failed (status=%d); using default DDFG for later frames", (int)status);
        }
    }
#endif
    if (!usedRc4)
        fg_.record(cmd, prev.view, curr.view, targetView, alphaFor(generation, count), gmSlot_,
                   generation, generation > 0);
    if (generation + 1 == count) {
        writeTimingEnd(cmd);
        gmSlot_ = (gmSlot_ + 1) % (uint32_t)FrameGen::kGmSlots;
    }

    (void)w; (void)h;
}

void Engine::writeTimingEnd(VkCommandBuffer cmd) {
    if (!timingActive_ || !timingPool_ || !dd_.CmdWriteTimestamp) return;
    dd_.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timingPool_, activeTimingSlot_ * 2 + 1);
    timingPendingSubmit_ = true;
    timingActive_ = false;
}

void Engine::timingSubmitted() {
    if (!timingPendingSubmit_) return;
    timingPendingSubmit_ = false;
    timingAwaitingCompletion_ = true;
}

void Engine::timingCompleted() {
    if (!timingAwaitingCompletion_) return;
    timingExpected_[activeTimingSlot_] = true;
    timingAwaitingCompletion_ = false;
}

void Engine::timingAborted() {
    if (timingActive_ || timingPendingSubmit_ || timingAwaitingCompletion_)
        timingExpected_[activeTimingSlot_] = false;
    timingActive_ = false;
    timingPendingSubmit_ = false;
    timingAwaitingCompletion_ = false;
}

void Engine::updateGpuTiming() {
    if (cfg_.perfPreset != 3 || !timingPool_ || frames_ < 2 || !dd_.GetQueryPoolResults) return;
    const uint64_t first = frames_ > kTimingSlots ? frames_ - kTimingSlots : 0;
    const uint64_t last = frames_ - 2;
    for (uint64_t frame = first; frame <= last; ++frame) {
        const uint32_t slot = (uint32_t)(frame % kTimingSlots);
        if (!timingExpected_[slot]) continue;
        uint64_t values[4]{};
        const VkResult result = dd_.GetQueryPoolResults(
            dev_, timingPool_, slot * 2, 2, sizeof(values), values, 2 * sizeof(uint64_t),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (result != VK_SUCCESS || !values[1] || !values[3]) continue;
        timingExpected_[slot] = false;
        const uint64_t mask = timestampValidBits_ >= 64 ? UINT64_MAX : ((uint64_t{1} << timestampValidBits_) - 1);
        const uint64_t ticks = (values[2] - values[0]) & mask;
        const float gpuMs = (float)((double)ticks * timestampPeriodNs_ / 1000000.0);
        if (!(gpuMs > 0.0f) || !std::isfinite(gpuMs)) continue;
        gpuMsAverage_ = gpuTimingHaveAverage_ ? gpuMsAverage_ * 0.85f + gpuMs * 0.15f : gpuMs;
        gpuTimingHaveAverage_ = true;

        if (gpuMs > frameBudgetMs_ * 0.80f || gpuMsAverage_ > frameBudgetMs_ * 0.80f) {
            ++overBudgetSamples_;
            underBudgetSamples_ = 0;
        } else if (gpuMsAverage_ < frameBudgetMs_ * 0.58f) {
            ++underBudgetSamples_;
            overBudgetSamples_ = 0;
        } else {
            overBudgetSamples_ = underBudgetSamples_ = 0;
        }

        int nextPreset = activePreset_;
        if (overBudgetSamples_ >= 12) {
            if (activePreset_ < 2) nextPreset = activePreset_ + 1;
            else overBudgetSamples_ = 0;
        } else if (underBudgetSamples_ >= 90) {
            if (activePreset_ > 0) nextPreset = activePreset_ - 1;
            else underBudgetSamples_ = 0;
        }

        if (nextPreset != activePreset_) {
            Config effective = cfg_;
            effective.perfPreset = nextPreset;
            if (effective.model == 5) effective.model = 4;
            if (fg_.configure(effective) && fg_.valid()) {
                activePreset_ = nextPreset;
                overBudgetSamples_ = underBudgetSamples_ = 0;
                DDFG_LOGI("auto preset: gpu=%.2fms avg budget=%.2fms -> preset=%d",
                          gpuMsAverage_, frameBudgetMs_, activePreset_);
            } else if (fg_.terminalFailure()) {
                unavailable_ = true;
                configPending_ = false;
                overBudgetSamples_ = underBudgetSamples_ = 0;
                DDFG_LOGE("auto preset: terminal rebuild failure; frame generation unavailable");
            } else {
                pendingRequested_ = cfg_;
                pendingEffectivePreset_ = nextPreset;
                pendingFrameBudgetMs_ = frameBudgetMs_;
                configPending_ = true;
                overBudgetSamples_ = underBudgetSamples_ = 0;
                DDFG_LOGE("auto preset: rebuild to preset=%d failed; retaining preset=%d; retrying configuration",
                          nextPreset, activePreset_);
            }
        }
        return;
    }
}

void Engine::reset() {
#ifdef DDFG_ENABLE_RC4
    rc4SequenceValid_ = false;
#endif
    history_ = 0;
    frames_ = 0;
    timingActive_ = false;
    timingPendingSubmit_ = false;
    timingAwaitingCompletion_ = false;
    for (bool& expected : timingExpected_) expected = false;
}


uint32_t Engine::memType(uint32_t bits, VkMemoryPropertyFlags props) const {
    for (uint32_t i = 0; i < memProps_.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (memProps_.memoryTypes[i].propertyFlags & props) == props) return i;
    return ~uint32_t{0};
}

bool Engine::makeSlot(Slot& s, uint32_t w, uint32_t h, VkFormat fmt) {
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D; ii.extent = {w, h, 1};
    ii.mipLevels = 1; ii.arrayLayers = 1; ii.format = fmt;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL; ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (dd_.CreateImage(dev_, &ii, nullptr, &s.img) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    dd_.GetImageMemoryRequirements(dev_, s.img, &req);
    const uint32_t type = memType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == ~uint32_t{0}) {
        DDFG_LOGE("native: no compatible device-local memory type for input image");
        destroySlot(s);
        return false;
    }

    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (dd_.AllocateMemory(dev_, &ai, nullptr, &s.mem) != VK_SUCCESS) {
        destroySlot(s);
        return false;
    }
    const VkResult bindResult = dd_.BindImageMemory(dev_, s.img, s.mem, 0);
    if (bindResult != VK_SUCCESS) {
        DDFG_LOGE("native: BindImageMemory for input image failed (%d)", (int)bindResult);
        destroySlot(s);
        return false;
    }

    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = s.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (dd_.CreateImageView(dev_, &vi, nullptr, &s.view) != VK_SUCCESS) {
        destroySlot(s);
        return false;
    }
    s.valid = false;
    return true;
}

void Engine::destroySlot(Slot& s) {
    if (s.view) dd_.DestroyImageView(dev_, s.view, nullptr);
    if (s.img)  dd_.DestroyImage(dev_, s.img, nullptr);
    if (s.mem)  dd_.FreeMemory(dev_, s.mem, nullptr);
    s = Slot{};
}

bool Engine::destroyRing(bool deviceIdleConfirmed, bool* deviceLost) {
    if (deviceLost) *deviceLost = false;
    const bool hasResources = ring_[0].img || ring_[0].mem || ring_[0].view ||
                              ring_[1].img || ring_[1].mem || ring_[1].view;
    if (!hasResources) {
        history_ = 0;
        return true;
    }
    if (dev_ == VK_NULL_HANDLE) {
        DDFG_LOGE("native: cannot release the input ring without a valid device");
        return false;
    }
    if (!deviceIdleConfirmed) {
        if (!dd_.DeviceWaitIdle) {
            DDFG_LOGE("native: cannot release the input ring without vkDeviceWaitIdle");
            return false;
        }
        const VkResult result = dd_.DeviceWaitIdle(dev_);
        if (result == VK_ERROR_DEVICE_LOST) {
            if (deviceLost) *deviceLost = true;
            unavailable_ = true;
        } else if (result != VK_SUCCESS) {
            DDFG_LOGE("native: DeviceWaitIdle failed (%d); retaining the input ring", (int)result);
            unavailable_ = true;
            return false;
        }
    }
    destroySlot(ring_[0]);
    destroySlot(ring_[1]);
    history_ = 0;
    return true;
}

}
