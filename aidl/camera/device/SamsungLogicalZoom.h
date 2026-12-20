/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <CameraMetadata.h>
#include <SamsungCameraModule.h>
#include <system/camera_metadata.h>

#include <string>
#include <unordered_set>

namespace android {
namespace hardware {
namespace camera {
namespace device {
namespace implementation {

/*
 * Samsung Exynos camera HALs expose multi-camera zoom ranges on logical multi-camera devices
 * (e.g. camera 20 combining wide/tele/ultrawide) via Samsung vendor tags
 * (samsung.android.scaler.availableMinDigitalZoomList / availableMaxDigitalZoomList) and read the
 * target zoom ratio from samsung.android.scaler.zoomRatio rather than standard
 * ANDROID_CONTROL_ZOOM_RATIO.
 *
 * Without ANDROID_CONTROL_ZOOM_RATIO_RANGE in static characteristics, the Android camera
 * framework caps zoom to [1.0, maxDigitalZoom] and never switches to the ultrawide lens below 1x.
 * This helper:
 *  - advertises ANDROID_CONTROL_ZOOM_RATIO_RANGE and the corresponding request/result keys on
 *    logical multi-camera devices whose vendor min/max zoom list spans <1.0x to >1.0x,
 *  - populates default ANDROID_CONTROL_ZOOM_RATIO and samsung.android.scaler.zoomRatio=1.0f,
 *  - translates per-request ANDROID_CONTROL_ZOOM_RATIO (or legacy SCALER_CROP_REGION) into
 *    samsung.android.scaler.zoomRatio clamped to [minZoom, maxZoom],
 *  - populates ANDROID_CONTROL_ZOOM_RATIO in capture results when omitted by the HAL.
 */
class SamsungLogicalZoom {
  public:
    // Resolves the Samsung vendor tags from the camera module. Safe to call multiple times.
    static void init(const sp<common::helper::SamsungCameraModule>& module);

    // Returns true and fills |minZoom|/|maxZoom| if |chars| represents a logical multi-camera
    // whose vendor zoom list spans below 1.0x and above 1.0x.
    static bool getZoomRange(const common::helper::CameraMetadata& chars, float* minZoom,
                             float* maxZoom);

    // Adds ANDROID_CONTROL_ZOOM_RATIO_RANGE and related keys to |chars| when applicable.
    static void patchCharacteristics(common::helper::CameraMetadata* chars);

    // Injects Samsung session parameters (cameraClient=2) needed for logical multi-camera
    // dual-operation mode and pure Bayer reprocessing. Returns true if |params| was modified.
    static bool patchSessionParams(common::helper::CameraMetadata* params);

    // Ensures default request settings contain ANDROID_CONTROL_ZOOM_RATIO=1.0f and
    // samsung.android.scaler.zoomRatio=1.0f.
    static void patchDefaultRequestSettings(common::helper::CameraMetadata* settings);

    // Translates ANDROID_CONTROL_ZOOM_RATIO (or fallback SCALER_CROP_REGION) into
    // samsung.android.scaler.zoomRatio clamped to [minZoom, maxZoom]. Stores the effective zoom in
    // |outZoomRatio| if non-null. Returns true if |requestSettings| was modified.
    static bool patchRequestSettings(const common::helper::CameraMetadata& chars, float minZoom,
                                     float maxZoom, common::helper::CameraMetadata* requestSettings,
                                     float* outZoomRatio, bool startOnWide = false);

    // Sets samsung.android.scaler.zoomRatio in |requestSettings|. Returns true on success.
    static bool setVendorZoomRatio(common::helper::CameraMetadata* requestSettings, float zoomRatio);

    // Populates ANDROID_CONTROL_ZOOM_RATIO in |outResult| if |halResult| does not already contain
    // it, preferring samsung.android.scaler.zoomRatio from |halResult| or |fallbackZoom|.
    // Returns true if |outResult| was modified.
    static bool patchCaptureResult(const camera_metadata_t* halResult, float fallbackZoom,
                                   common::helper::CameraMetadata* outResult);

    // Returns true if |halResult| reports an AF, AE or AWB state outside the standard enum.
    static bool hasInvalidStates(const camera_metadata_t* halResult);

    // Replaces out-of-range AF, AE and AWB states in |result| with INACTIVE.
    static void sanitizeStates(common::helper::CameraMetadata* result);

    // Returns true if RAW frames captured by the ultrawide (shortest focal length) physical camera
    // of the logical camera |chars| use a color filter arrangement that is one column offset from
    // the one |chars| advertises (e.g. RGGB vs GRBG), so that dropping the first column of each
    // row makes them match.
    static bool ultraWideNeedsCfaShift(const common::helper::CameraMetadata& chars,
                                       const std::unordered_set<std::string>& physicalIds);

    // Shifts each row of the RAW16 |buffer| (|width| x |height|) left by one pixel, keeping the
    // color filter phase of the last column. Returns true on success.
    static bool shiftRaw16Columns(buffer_handle_t* buffer, int releaseFence, uint32_t width,
                                  uint32_t height);
};

}  // namespace implementation
}  // namespace device
}  // namespace camera
}  // namespace hardware
}  // namespace android
