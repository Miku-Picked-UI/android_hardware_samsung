/*
 * Copyright (C) 2021-2023 The LineageOS Project
 * Copyright (C) 2026 Miku-Picked UI
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <aidl/android/hardware/vibrator/BnVibrator.h>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#define INTENSITY_MIN 1000
#define INTENSITY_MAX 10000
#define INTENSITY_DEFAULT INTENSITY_MAX

#define AMPLITUDE_LIGHT 0.50f
#define AMPLITUDE_MEDIUM 0.78f
#define AMPLITUDE_STRONG 1.00f

#ifdef VIBRATOR_SUPPORTS_DURATION_AMPLITUDE_CONTROL
#define DURATION_AMPLITUDE_LIGHT 0.65f
#define DURATION_AMPLITUDE_MEDIUM 0.80f
#define DURATION_AMPLITUDE_STRONG 1.00f
#endif

#define VIBRATOR_TIMEOUT_PATH "/sys/class/timed_output/vibrator/enable"
#define VIBRATOR_INTENSITY_PATH "/sys/class/timed_output/vibrator/intensity"
#define VIBRATOR_CP_TRIGGER_PATH "/sys/class/timed_output/vibrator/cp_trigger_index"

using ::aidl::android::hardware::vibrator::Braking;
using ::aidl::android::hardware::vibrator::CompositeEffect;
using ::aidl::android::hardware::vibrator::CompositePrimitive;
using ::aidl::android::hardware::vibrator::Effect;
using ::aidl::android::hardware::vibrator::EffectStrength;
using ::aidl::android::hardware::vibrator::IVibratorCallback;
using ::aidl::android::hardware::vibrator::PrimitivePwle;

namespace aidl {
namespace android {
namespace hardware {
namespace vibrator {

class Vibrator : public BnVibrator {
  public:
    Vibrator();
    ~Vibrator() override;

    ndk::ScopedAStatus getCapabilities(int32_t* _aidl_return) override;
    ndk::ScopedAStatus off() override;
    ndk::ScopedAStatus on(int32_t timeoutMs,
                          const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus perform(Effect effect, EffectStrength strength,
                               const std::shared_ptr<IVibratorCallback>& callback,
                               int32_t* _aidl_return) override;
    ndk::ScopedAStatus getSupportedEffects(std::vector<Effect>* _aidl_return) override;
    ndk::ScopedAStatus setAmplitude(float amplitude) override;
    ndk::ScopedAStatus setExternalControl(bool enabled) override;
    ndk::ScopedAStatus getCompositionDelayMax(int32_t* _aidl_return) override;
    ndk::ScopedAStatus getCompositionSizeMax(int32_t* _aidl_return) override;
    ndk::ScopedAStatus getSupportedPrimitives(
            std::vector<CompositePrimitive>* _aidl_return) override;
    ndk::ScopedAStatus getPrimitiveDuration(CompositePrimitive primitive,
                                            int32_t* _aidl_return) override;
    ndk::ScopedAStatus compose(const std::vector<CompositeEffect>& composite,
                               const std::shared_ptr<IVibratorCallback>& callback) override;
    ndk::ScopedAStatus getSupportedAlwaysOnEffects(std::vector<Effect>* _aidl_return) override;
    ndk::ScopedAStatus alwaysOnEnable(int32_t id, Effect effect,
                                      EffectStrength strength) override;
    ndk::ScopedAStatus alwaysOnDisable(int32_t id) override;
    ndk::ScopedAStatus getResonantFrequency(float* _aidl_return) override;
    ndk::ScopedAStatus getQFactor(float* _aidl_return) override;
    ndk::ScopedAStatus getFrequencyResolution(float* _aidl_return) override;
    ndk::ScopedAStatus getFrequencyMinimum(float* _aidl_return) override;
    ndk::ScopedAStatus getBandwidthAmplitudeMap(std::vector<float>* _aidl_return) override;
    ndk::ScopedAStatus getPwlePrimitiveDurationMax(int32_t* _aidl_return) override;
    ndk::ScopedAStatus getPwleCompositionSizeMax(int32_t* _aidl_return) override;
    ndk::ScopedAStatus getSupportedBraking(std::vector<Braking>* _aidl_return) override;
    ndk::ScopedAStatus composePwle(const std::vector<PrimitivePwle>& composite,
                                   const std::shared_ptr<IVibratorCallback>& callback) override;

  private:
    struct PulseStep {
        uint32_t delayMs{0};
        uint32_t durationMs{0};
        float amplitude{0.0f};
    };

    struct PlaybackJob {
        uint64_t seq{0};
        std::vector<PulseStep> steps;
        // When true, the hardware was already triggered synchronously by on()/perform() and the
        // worker only waits for completion before firing callback->onComplete().
        bool waitOnly{false};
        uint32_t waitMs{0};
        std::shared_ptr<IVibratorCallback> callback;
    };

    ndk::ScopedAStatus activate(uint32_t ms);
    ndk::ScopedAStatus setAmplitudeInternal(float amplitude);
    ndk::ScopedAStatus uploadFFEffect(std::vector<int16_t> effectData, int timeoutMs);
    void submitJob(PlaybackJob job);
    void cancelActiveJobLocked();
    void workerLoop();

    static uint32_t scaleToIntensity(float amplitude);
    static float strengthToAmplitude(EffectStrength strength, ndk::ScopedAStatus* status);
    static bool buildEffectSteps(Effect effect, float strengthScale,
                                 std::vector<PulseStep>* outSteps, int32_t* outTotalMs);
    static bool buildPrimitiveSteps(CompositePrimitive primitive, float scale,
                                    uint32_t initialDelayMs, std::vector<PulseStep>* outSteps,
                                    int32_t* outDurationMs);
    static int32_t primitiveDurationMs(CompositePrimitive primitive);

#ifdef VIBRATOR_SUPPORTS_DURATION_AMPLITUDE_CONTROL
    static float durationAmplitude(float amplitude);
    float mDurationAmplitude{1.0f};
#endif

    bool mEnabled{false};
    bool mExternalControl{false};
    std::mutex mMutex;

    std::mutex mWorkerMutex;
    std::condition_variable mWorkerCv;
    std::thread mWorkerThread;
    bool mStopping{false};
    uint64_t mSeq{0};
    bool mHasPendingJob{false};
    PlaybackJob mPendingJob;

    bool mIsTimedOutVibrator{false};
    bool mIsForceFeedbackVibrator{false};
    bool mHasTimedOutIntensity{false};
    bool mHasTimedOutEffect{false};

    int mVibratorFd{-1};
};

}  // namespace vibrator
}  // namespace hardware
}  // namespace android
}  // namespace aidl
