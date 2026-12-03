/*
 * Copyright (C) 2021-2023 The LineageOS Project
 * Copyright (C) 2026 Miku-Picked UI
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Vibrator.h"

#include <android-base/logging.h>
#include <android-base/properties.h>

#include <fcntl.h>
#include <linux/input.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>

namespace aidl {
namespace android {
namespace hardware {
namespace vibrator {

namespace {

constexpr int32_t kCompositionDelayMaxMs = 10000;
constexpr int32_t kCompositionSizeMax = 64;

const std::map<Effect, int> kCpTriggerEffects{
        {Effect::CLICK, 10},        {Effect::DOUBLE_CLICK, 14},
        {Effect::HEAVY_CLICK, 23},  {Effect::TEXTURE_TICK, 50},
        {Effect::TICK, 50},
};

const std::map<Effect, short> kFfEffectIds{
        {Effect::CLICK, 1},        {Effect::DOUBLE_CLICK, 5},
        {Effect::TICK, 41},        {Effect::HEAVY_CLICK, 14},
        {Effect::TEXTURE_TICK, 41},
};

#ifdef VIBRATOR_SUPPORTS_DURATION_AMPLITUDE_CONTROL
const std::map<EffectStrength, float> kDurationAmplitude = {
        {EffectStrength::LIGHT, DURATION_AMPLITUDE_LIGHT},
        {EffectStrength::MEDIUM, DURATION_AMPLITUDE_MEDIUM},
        {EffectStrength::STRONG, DURATION_AMPLITUDE_STRONG},
};
#endif

template <typename T>
ndk::ScopedAStatus writeNode(const std::string& path, const T& value) {
    std::ofstream node(path);
    if (!node) {
        LOG(ERROR) << "Failed to open: " << path;
        return ndk::ScopedAStatus::fromStatus(STATUS_UNKNOWN_ERROR);
    }

    LOG(DEBUG) << "writeNode node: " << path << " value: " << value;

    node << value << std::endl;
    if (!node) {
        LOG(ERROR) << "Failed to write: " << value;
        return ndk::ScopedAStatus::fromStatus(STATUS_UNKNOWN_ERROR);
    }

    return ndk::ScopedAStatus::ok();
}

bool nodeExists(const std::string& path) {
    std::ofstream f(path.c_str());
    return f.good();
}

}  // namespace

Vibrator::Vibrator() {
    mIsTimedOutVibrator = nodeExists(VIBRATOR_TIMEOUT_PATH);
    if (!mIsTimedOutVibrator) {
        for (const auto& file : std::filesystem::directory_iterator("/dev/input")) {
            auto fd = open(file.path().c_str(), O_RDWR);
            if (fd != -1) {
                char name[32] = {};
                ioctl(fd, EVIOCGNAME(sizeof(name)), name);
                if (strcmp("sec_vibrator_inputff", name) == 0) {
                    mVibratorFd = fd;
                    mIsForceFeedbackVibrator = true;
                    writeNode("/sys/class/sec_vib_inputff/control/use_sep_index", 1);
                    break;
                }
                close(fd);
            }
        }
    }
    mHasTimedOutIntensity = nodeExists(VIBRATOR_INTENSITY_PATH);
    mHasTimedOutEffect = nodeExists(VIBRATOR_CP_TRIGGER_PATH);
    mWorkerThread = std::thread(&Vibrator::workerLoop, this);
}

Vibrator::~Vibrator() {
    {
        std::lock_guard<std::mutex> lock(mWorkerMutex);
        mStopping = true;
        cancelActiveJobLocked();
    }
    mWorkerCv.notify_all();
    if (mWorkerThread.joinable()) {
        mWorkerThread.join();
    }
    if (mVibratorFd >= 0) {
        close(mVibratorFd);
        mVibratorFd = -1;
    }
}

void Vibrator::cancelActiveJobLocked() {
    ++mSeq;
    mHasPendingJob = false;
    mPendingJob = PlaybackJob{};
}

void Vibrator::submitJob(PlaybackJob job) {
    {
        std::lock_guard<std::mutex> lock(mWorkerMutex);
        job.seq = ++mSeq;
        mPendingJob = std::move(job);
        mHasPendingJob = true;
    }
    mWorkerCv.notify_all();
}

void Vibrator::workerLoop() {
    std::unique_lock<std::mutex> lock(mWorkerMutex);
    while (!mStopping) {
        mWorkerCv.wait(lock, [this] { return mStopping || mHasPendingJob; });
        if (mStopping) break;

        PlaybackJob job = std::move(mPendingJob);
        mHasPendingJob = false;
        const uint64_t mySeq = job.seq;

        auto waitInterruptible = [&](uint32_t ms) -> bool {
            if (ms == 0) return !mStopping && mSeq == mySeq;
            mWorkerCv.wait_for(lock, std::chrono::milliseconds(ms),
                               [this, mySeq] { return mStopping || mSeq != mySeq; });
            return !mStopping && mSeq == mySeq;
        };

        bool completed = true;
        if (job.waitOnly) {
            completed = waitInterruptible(job.waitMs);
        } else {
            for (const auto& step : job.steps) {
                if (!waitInterruptible(step.delayMs)) {
                    completed = false;
                    break;
                }
                if (step.durationMs > 0 && step.amplitude > 0.001f) {
                    const uint32_t dur = step.durationMs;
                    const float amp = step.amplitude;
                    lock.unlock();
                    if (mHasTimedOutEffect) {
                        writeNode(VIBRATOR_CP_TRIGGER_PATH, 0);
                    }
                    setAmplitudeInternal(amp);
                    if (mIsForceFeedbackVibrator) {
                        uploadFFEffect({0}, static_cast<int>(dur));
                    }
                    activate(dur);
                    lock.lock();
                    if (!waitInterruptible(dur)) {
                        completed = false;
                        break;
                    }
                } else if (step.durationMs > 0) {
                    if (!waitInterruptible(step.durationMs)) {
                        completed = false;
                        break;
                    }
                }
            }
        }

        auto cb = std::move(job.callback);
        if (completed && cb != nullptr) {
            lock.unlock();
            if (!cb->onComplete().isOk()) {
                LOG(ERROR) << "Failed to call onComplete";
            }
            lock.lock();
        }
    }
}

uint32_t Vibrator::scaleToIntensity(float amplitude) {
    const float clamped = std::clamp(amplitude, 0.0f, 1.0f);
    if (clamped <= 0.001f) return INTENSITY_MIN;
    // Compensate for LRA start-up stiction (~16% deadzone) with a perceptual gamma curve so even
    // subtle slider/scroll ticks (scale 0.15..0.35) snap cleanly like an iPhone Taptic Engine.
    const float shaped = 0.16f + 0.84f * std::pow(clamped, 0.78f);
    const uint32_t raw = static_cast<uint32_t>(std::lround(shaped * INTENSITY_MAX));
    return std::clamp<uint32_t>(raw, INTENSITY_MIN, INTENSITY_MAX);
}

ndk::ScopedAStatus Vibrator::getCapabilities(int32_t* _aidl_return) {
    *_aidl_return = IVibrator::CAP_ON_CALLBACK | IVibrator::CAP_PERFORM_CALLBACK |
                    IVibrator::CAP_COMPOSE_EFFECTS | IVibrator::CAP_EXTERNAL_CONTROL;

#ifdef VIBRATOR_SUPPORTS_DURATION_AMPLITUDE_CONTROL
    *_aidl_return |= IVibrator::CAP_AMPLITUDE_CONTROL | IVibrator::CAP_EXTERNAL_AMPLITUDE_CONTROL;
#else
    if (mHasTimedOutIntensity) {
        *_aidl_return |=
                IVibrator::CAP_AMPLITUDE_CONTROL | IVibrator::CAP_EXTERNAL_AMPLITUDE_CONTROL;
    }
#endif

    if (mIsForceFeedbackVibrator) {
        *_aidl_return |= IVibrator::CAP_AMPLITUDE_CONTROL;
    }

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
    {
        std::lock_guard<std::mutex> lock(mWorkerMutex);
        cancelActiveJobLocked();
    }
    mWorkerCv.notify_all();
    return activate(0);
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    if (timeoutMs < 0) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    {
        std::lock_guard<std::mutex> lock(mWorkerMutex);
        cancelActiveJobLocked();
    }
    mWorkerCv.notify_all();

    if (mHasTimedOutEffect) {
        writeNode(VIBRATOR_CP_TRIGGER_PATH, 0);  // Clear all effects
    }

    if (mIsForceFeedbackVibrator) {
        uploadFFEffect({0}, timeoutMs);
    }

    int32_t effectiveMs = timeoutMs;
#ifdef VIBRATOR_SUPPORTS_DURATION_AMPLITUDE_CONTROL
    effectiveMs = static_cast<int32_t>(effectiveMs * mDurationAmplitude);
#endif

    ndk::ScopedAStatus status = activate(static_cast<uint32_t>(effectiveMs));

    if (callback != nullptr) {
        PlaybackJob job;
        job.waitOnly = true;
        job.waitMs = static_cast<uint32_t>(effectiveMs);
        job.callback = callback;
        submitJob(std::move(job));
    }

    return status;
}

bool Vibrator::buildEffectSteps(Effect effect, float strengthScale,
                                std::vector<PulseStep>* outSteps, int32_t* outTotalMs) {
    outSteps->clear();
    auto push = [&](uint32_t delayMs, uint32_t durMs, float amp) {
        outSteps->push_back(PulseStep{delayMs, durMs, std::clamp(amp * strengthScale, 0.0f, 1.0f)});
    };

    // Precision Taptic Engine / Pixel impulse profiles: ultra-short high-punch transient clicks
    // with zero lingering buzz, calibrated for Samsung's wideband LRA (max77705_vibrator).
    switch (effect) {
        case Effect::TEXTURE_TICK:
            push(0, 4, 0.42f);
            *outTotalMs = 4;
            return true;
        case Effect::TICK:
            push(0, 6, 0.65f);
            *outTotalMs = 6;
            return true;
        case Effect::CLICK:
            push(0, 9, 0.90f);
            *outTotalMs = 9;
            return true;
        case Effect::POP:
            push(0, 5, 0.48f);
            push(6, 8, 0.96f);
            *outTotalMs = 19;
            return true;
        case Effect::THUD:
            push(0, 11, 1.00f);
            push(0, 4, 0.45f);
            *outTotalMs = 15;
            return true;
        case Effect::HEAVY_CLICK:
            push(0, 12, 1.00f);
            *outTotalMs = 12;
            return true;
        case Effect::DOUBLE_CLICK:
            // Tight iOS/Pixel double-tap (52ms gap instead of AOSP's mushy 100ms buzz).
            push(0, 8, 0.85f);
            push(52, 10, 1.00f);
            *outTotalMs = 70;
            return true;
        default:
            return false;
    }
}

int32_t Vibrator::primitiveDurationMs(CompositePrimitive primitive) {
    switch (primitive) {
        case CompositePrimitive::NOOP:
            return 0;
        case CompositePrimitive::LIGHT_TICK:
            return 5;
        case CompositePrimitive::LOW_TICK:
            return 7;
        case CompositePrimitive::CLICK:
            return 9;
        case CompositePrimitive::THUD:
            return 15;
        case CompositePrimitive::QUICK_RISE:
            return 40;
        case CompositePrimitive::QUICK_FALL:
            return 38;
        case CompositePrimitive::SPIN:
            return 60;
        case CompositePrimitive::SLOW_RISE:
            return 108;
        default:
            return -1;
    }
}

bool Vibrator::buildPrimitiveSteps(CompositePrimitive primitive, float scale,
                                   uint32_t initialDelayMs, std::vector<PulseStep>* outSteps,
                                   int32_t* outDurationMs) {
    const float s = std::clamp(scale, 0.0f, 1.0f);
    auto push = [&](uint32_t delayMs, uint32_t durMs, float amp) {
        outSteps->push_back(PulseStep{delayMs, durMs, std::clamp(amp * s, 0.0f, 1.0f)});
    };

    switch (primitive) {
        case CompositePrimitive::NOOP:
            if (initialDelayMs > 0) {
                outSteps->push_back(PulseStep{initialDelayMs, 0, 0.0f});
            }
            *outDurationMs = 0;
            return true;
        case CompositePrimitive::LIGHT_TICK:
            push(initialDelayMs, 5, 0.62f);
            *outDurationMs = 5;
            return true;
        case CompositePrimitive::LOW_TICK:
            push(initialDelayMs, 7, 0.48f);
            *outDurationMs = 7;
            return true;
        case CompositePrimitive::CLICK:
            push(initialDelayMs, 9, 0.94f);
            *outDurationMs = 9;
            return true;
        case CompositePrimitive::THUD:
            push(initialDelayMs, 11, 1.00f);
            push(0, 4, 0.45f);
            *outDurationMs = 15;
            return true;
        case CompositePrimitive::QUICK_RISE:
            push(initialDelayMs, 10, 0.30f);
            push(4, 11, 0.60f);
            push(3, 12, 0.96f);
            *outDurationMs = 40;
            return true;
        case CompositePrimitive::QUICK_FALL:
            push(initialDelayMs, 12, 0.92f);
            push(3, 10, 0.54f);
            push(4, 9, 0.24f);
            *outDurationMs = 38;
            return true;
        case CompositePrimitive::SPIN:
            push(initialDelayMs, 6, 0.45f);
            push(12, 6, 0.62f);
            push(12, 6, 0.78f);
            push(12, 6, 0.94f);
            *outDurationMs = 60;
            return true;
        case CompositePrimitive::SLOW_RISE:
            push(initialDelayMs, 16, 0.18f);
            push(2, 16, 0.32f);
            push(2, 16, 0.46f);
            push(2, 16, 0.62f);
            push(2, 16, 0.78f);
            push(2, 18, 0.96f);
            *outDurationMs = 108;
            return true;
        default:
            return false;
    }
}

ndk::ScopedAStatus Vibrator::perform(Effect effect, EffectStrength strength,
                                     const std::shared_ptr<IVibratorCallback>& callback,
                                     int32_t* _aidl_return) {
    ndk::ScopedAStatus status;
    const float strengthScale = strengthToAmplitude(strength, &status);
    if (!status.isOk()) {
        return status;
    }

    {
        std::lock_guard<std::mutex> lock(mWorkerMutex);
        cancelActiveJobLocked();
    }
    mWorkerCv.notify_all();

    // Hardware trigger / ForceFeedback fast paths for Samsung devices that expose them.
    if (mHasTimedOutEffect && kCpTriggerEffects.find(effect) != kCpTriggerEffects.end()) {
        if (mIsTimedOutVibrator) {
            activate(0);
        }
        setAmplitudeInternal(strengthScale);
        writeNode(VIBRATOR_CP_TRIGGER_PATH, kCpTriggerEffects.at(effect));
        int32_t ms = 1000;
        status = activate(static_cast<uint32_t>(ms));
        if (callback != nullptr) {
            PlaybackJob job;
            job.waitOnly = true;
            job.waitMs = static_cast<uint32_t>(ms);
            job.callback = callback;
            submitJob(std::move(job));
        }
        *_aidl_return = ms;
        return status;
    }

    if (mIsForceFeedbackVibrator && kFfEffectIds.find(effect) != kFfEffectIds.end()) {
        setAmplitudeInternal(strengthScale);
        uploadFFEffect({0, kFfEffectIds.at(effect)}, 0);
        int32_t ms = 1000;
        status = activate(static_cast<uint32_t>(ms));
        if (callback != nullptr) {
            PlaybackJob job;
            job.waitOnly = true;
            job.waitMs = static_cast<uint32_t>(ms);
            job.callback = callback;
            submitJob(std::move(job));
        }
        *_aidl_return = ms;
        return status;
    }

    std::vector<PulseStep> steps;
    int32_t totalMs = 0;
    if (!buildEffectSteps(effect, strengthScale, &steps, &totalMs)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

#ifdef VIBRATOR_SUPPORTS_DURATION_AMPLITUDE_CONTROL
    const float durScale = kDurationAmplitude.at(strength);
    totalMs = 0;
    for (auto& step : steps) {
        step.durationMs = std::max<uint32_t>(1, static_cast<uint32_t>(step.durationMs * durScale));
        totalMs += static_cast<int32_t>(step.delayMs + step.durationMs);
    }
#endif

    // Single-pulse effects fire synchronously with zero thread wakeup latency.
    if (steps.size() == 1 && steps[0].delayMs == 0) {
        if (mHasTimedOutEffect) {
            writeNode(VIBRATOR_CP_TRIGGER_PATH, 0);
        }
        setAmplitudeInternal(steps[0].amplitude);
        if (mIsForceFeedbackVibrator) {
            uploadFFEffect({0}, static_cast<int>(steps[0].durationMs));
        }
        status = activate(steps[0].durationMs);
        if (callback != nullptr) {
            PlaybackJob job;
            job.waitOnly = true;
            job.waitMs = steps[0].durationMs;
            job.callback = callback;
            submitJob(std::move(job));
        }
        *_aidl_return = totalMs;
        return status;
    }

    // Multi-pulse effects (DOUBLE_CLICK, POP, THUD) run cleanly on the worker thread.
    PlaybackJob job;
    job.steps = std::move(steps);
    job.callback = callback;
    submitJob(std::move(job));

    *_aidl_return = totalMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    *_aidl_return = {
            Effect::CLICK,
            Effect::DOUBLE_CLICK,
            Effect::TICK,
            Effect::THUD,
            Effect::POP,
            Effect::HEAVY_CLICK,
            Effect::TEXTURE_TICK,
    };
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setAmplitudeInternal(float amplitude) {
    if (amplitude <= 0.0f || amplitude > 1.0f) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

#ifdef VIBRATOR_SUPPORTS_DURATION_AMPLITUDE_CONTROL
    mDurationAmplitude = durationAmplitude(amplitude);
#endif

    const uint32_t intensity = scaleToIntensity(amplitude);
    LOG(DEBUG) << "Setting amplitude: " << amplitude << " -> intensity: " << intensity;

#ifndef VIBRATOR_SUPPORTS_DURATION_AMPLITUDE_CONTROL
    if (mHasTimedOutIntensity) {
        return writeNode(VIBRATOR_INTENSITY_PATH, intensity);
    }

    if (mIsForceFeedbackVibrator) {
        struct input_event event{};
        event.type = EV_FF;
        event.code = FF_GAIN;
        event.value = static_cast<__s32>(intensity);
        if (write(mVibratorFd, &event, sizeof(event)) == -1) {
            return ndk::ScopedAStatus::fromStatus(STATUS_UNKNOWN_ERROR);
        }
        return ndk::ScopedAStatus::ok();
    }
#endif

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setAmplitude(float amplitude) {
    return setAmplitudeInternal(amplitude);
}

ndk::ScopedAStatus Vibrator::setExternalControl(bool enabled) {
    if (mEnabled) {
        LOG(WARNING) << "Setting external control while the vibrator is enabled is unsupported!";
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    LOG(INFO) << "ExternalControl: " << mExternalControl << " -> " << enabled;
    mExternalControl = enabled;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getCompositionDelayMax(int32_t* _aidl_return) {
    *_aidl_return = kCompositionDelayMaxMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getCompositionSizeMax(int32_t* _aidl_return) {
    *_aidl_return = kCompositionSizeMax;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedPrimitives(
        std::vector<CompositePrimitive>* _aidl_return) {
    *_aidl_return = {
            CompositePrimitive::NOOP,
            CompositePrimitive::CLICK,
            CompositePrimitive::THUD,
            CompositePrimitive::SPIN,
            CompositePrimitive::QUICK_RISE,
            CompositePrimitive::SLOW_RISE,
            CompositePrimitive::QUICK_FALL,
            CompositePrimitive::LIGHT_TICK,
            CompositePrimitive::LOW_TICK,
    };
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive primitive,
                                                  int32_t* _aidl_return) {
    const int32_t duration = primitiveDurationMs(primitive);
    if (duration < 0) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    *_aidl_return = duration;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>& composite,
                                     const std::shared_ptr<IVibratorCallback>& callback) {
    if (composite.empty() || static_cast<int32_t>(composite.size()) > kCompositionSizeMax) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    std::vector<PulseStep> steps;
    steps.reserve(composite.size() * 2);

    for (const auto& entry : composite) {
        if (entry.delayMs < 0 || entry.delayMs > kCompositionDelayMaxMs) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        if (entry.scale < 0.0f || entry.scale > 1.0f || std::isnan(entry.scale)) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        int32_t primDur = 0;
        if (!buildPrimitiveSteps(entry.primitive, entry.scale,
                                 static_cast<uint32_t>(entry.delayMs), &steps, &primDur)) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }
    }

    // Fast path for single immediate primitive (slider ticks, keyboard taps, back arrow snaps):
    // trigger the LRA synchronously before returning for sub-millisecond Taptic responsiveness.
    if (steps.size() == 1 && steps[0].delayMs == 0 && steps[0].durationMs > 0 &&
        steps[0].amplitude > 0.001f) {
        {
            std::lock_guard<std::mutex> lock(mWorkerMutex);
            cancelActiveJobLocked();
        }
        mWorkerCv.notify_all();

        if (mHasTimedOutEffect) {
            writeNode(VIBRATOR_CP_TRIGGER_PATH, 0);
        }
        setAmplitudeInternal(steps[0].amplitude);
        if (mIsForceFeedbackVibrator) {
            uploadFFEffect({0}, static_cast<int>(steps[0].durationMs));
        }
        ndk::ScopedAStatus status = activate(steps[0].durationMs);
        if (callback != nullptr) {
            PlaybackJob job;
            job.waitOnly = true;
            job.waitMs = steps[0].durationMs;
            job.callback = callback;
            submitJob(std::move(job));
        }
        return status;
    }

    PlaybackJob job;
    job.steps = std::move(steps);
    job.callback = callback;
    submitJob(std::move(job));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(std::vector<Effect>* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::alwaysOnEnable(int32_t /*id*/, Effect /*effect*/,
                                            EffectStrength /*strength*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::alwaysOnDisable(int32_t /*id*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getResonantFrequency(float* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getQFactor(float* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getFrequencyResolution(float* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getFrequencyMinimum(float* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getBandwidthAmplitudeMap(std::vector<float>* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getPwlePrimitiveDurationMax(int32_t* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getPwleCompositionSizeMax(int32_t* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getSupportedBraking(std::vector<Braking>* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::composePwle(const std::vector<PrimitivePwle>& /*composite*/,
                                         const std::shared_ptr<IVibratorCallback>& /*callback*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::activate(uint32_t timeoutMs) {
    std::lock_guard<std::mutex> lock{mMutex};
    mEnabled = (timeoutMs != 0);
    if (mIsTimedOutVibrator) {
        return writeNode(VIBRATOR_TIMEOUT_PATH, timeoutMs);
    }
    if (mIsForceFeedbackVibrator) {
        struct input_event event{};
        event.type = EV_FF;
        event.code = 0;
        event.value = timeoutMs != 0;
        if (write(mVibratorFd, &event, sizeof(event)) == -1) {
            return ndk::ScopedAStatus::fromStatus(STATUS_UNKNOWN_ERROR);
        }
        return ndk::ScopedAStatus::ok();
    }
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::uploadFFEffect(std::vector<int16_t> effectData, int timeoutMs) {
    int ret;

    // Remove previously uploaded effect in case it exists
    ret = ioctl(mVibratorFd, EVIOCRMFF, 0);
    if (ret == -1) {
        LOG(WARNING) << "Failed to remove effect";
    }

    struct ff_effect effect{};
    effect.type = FF_PERIODIC;
    effect.id = -1;
    effect.replay.length = static_cast<uint16_t>(timeoutMs);
    effect.u.periodic.waveform = FF_CUSTOM;
    effect.u.periodic.custom_len = static_cast<uint32_t>(effectData.size());
    effect.u.periodic.custom_data = effectData.data();

    ret = ioctl(mVibratorFd, EVIOCSFF, &effect);
    if (ret == -1) {
        LOG(ERROR) << "Effect upload failed: " << errno;
        return ndk::ScopedAStatus::fromStatus(STATUS_UNKNOWN_ERROR);
    }
    return ndk::ScopedAStatus::ok();
}

float Vibrator::strengthToAmplitude(EffectStrength strength, ndk::ScopedAStatus* status) {
    *status = ndk::ScopedAStatus::ok();

    switch (strength) {
        case EffectStrength::LIGHT:
            return AMPLITUDE_LIGHT;
        case EffectStrength::MEDIUM:
            return AMPLITUDE_MEDIUM;
        case EffectStrength::STRONG:
            return AMPLITUDE_STRONG;
    }

    *status = ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    return 0;
}

#ifdef VIBRATOR_SUPPORTS_DURATION_AMPLITUDE_CONTROL
float Vibrator::durationAmplitude(float amplitude) {
    if (amplitude == 1.0f) {
        return DURATION_AMPLITUDE_STRONG;
    } else if (amplitude >= 0.5f) {
        return DURATION_AMPLITUDE_MEDIUM;
    }

    return DURATION_AMPLITUDE_LIGHT;
}
#endif

}  // namespace vibrator
}  // namespace hardware
}  // namespace android
}  // namespace aidl
