/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <CameraMetadata.h>
#include <SamsungCameraModule.h>
#include <aidl/android/hardware/camera/device/StreamConfiguration.h>
#include <system/camera_metadata.h>

namespace android {
namespace hardware {
namespace camera {
namespace device {
namespace implementation {

/*
 * Samsung Exynos camera HALs keep full-resolution Tetra/Remosaic sensor modes (such as 64 MP
 * 9248x6936 on camera ID 50) hidden in Samsung vendor characteristics tags rather than the
 * standard ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS table, and require a Samsung Camera app
 * client tag (samsung.android.control.cameraClient = 1) at stream configuration time so
 * ExynosCameraParameters::isSupportRemosaicCapture() enables remosaic capture.
 *
 * This helper:
 *  - exposes high-resolution processed output stream configurations (e.g. BLOB/YUV) from
 *    Samsung's Tetra/Highres vendor tags in standard StreamConfigurationMap characteristics,
 *    intentionally excluding high-res RAW streams because Samsung's ExynosCamera HAL only runs
 *    software remosaic on processed capture pipelines (not continuous ZSL RAW16),
 *  - detects when configureStreams requests an output stream larger than the base binned table
 *    (or a RAW16 stream on a high-res camera, where cameraClient = 1 is required so
 *    ExynosCamera allocates full-size sensor Bayer DMA buffers) and injects
 *    samsung.android.control.cameraClient = 1 for the HAL session; for RAW16-only sessions
 *    (no >base high-res output stream), also injects samsung.android.control.shootingMode = 44
 *    so Samsung multi-frame CaptureTNR is disabled without triggering PersonalImprint or
 *    night/supernight RAW overrides,
 *  - clamps ANDROID_SENSOR_EXPOSURE_TIME on high-res sessions (<= 100 ms / exposureTimeRange max)
 *    so Samsung's Pro-mode >100 ms long-exposure Bayer wait loop (m_selectBayer_tn) does not stall
 *    non-Pro captures when apps request longer exposures.
 */
class SamsungHighResPhoto {
  public:
    // Resolves the Samsung vendor tags from the camera module. Safe to call multiple times.
    static void init(const sp<common::helper::SamsungCameraModule>& module);

    // Adds the high-resolution processed picture configurations of the HAL to static characteristics.
    static void patchCharacteristics(common::helper::CameraMetadata* chars);

    // Returns true if |config| requests an output stream larger than the camera's base binned
    // stream table (or a RAW16 stream) on a camera that advertises high-resolution vendor stream
    // configurations. Sets |outRawOnly| (when non-null) to true if RAW16 was requested without any
    // >base high-res output stream.
    static bool needsHighResSession(
            const common::helper::CameraMetadata& rawDeviceInfo,
            const ::aidl::android::hardware::camera::device::StreamConfiguration& config,
            bool* outRawOnly = nullptr);

    // Returns true if |config| is a valid NORMAL_MODE output stream combination containing at
    // least one exposed high-resolution stream (for CameraX / Aperture isSessionConfigurationSupported).
    static bool isHighResStreamCombinationSupported(
            const camera_metadata_t* rawDeviceInfo,
            const ::aidl::android::hardware::camera::device::StreamConfiguration& config);

    // Sets samsung.android.control.cameraClient to a Samsung Camera app value in |params|, and
    // sets samsung.android.control.shootingMode to 44 when |isRawOnly| is true.
    // Returns false if nothing had to be changed.
    static bool patchSessionParams(common::helper::CameraMetadata* params, bool isRawOnly = false);

    // Clamps ANDROID_SENSOR_EXPOSURE_TIME in |requestSettings| to the camera's standard
    // exposureTimeRange max (capped at 100 ms) so libexynoscamera3 does not enter its
    // >100 ms Samsung Pro long-exposure wait loop on non-Pro high-res sessions.
    // Returns true if |requestSettings| was modified.
    static bool patchRequestSettings(const common::helper::CameraMetadata& chars,
                                     common::helper::CameraMetadata* requestSettings);
};

}  // namespace implementation
}  // namespace device
}  // namespace camera
}  // namespace hardware
}  // namespace android
