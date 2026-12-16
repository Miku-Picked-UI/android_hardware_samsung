/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "CamDev-HighRes"

#include "SamsungHighResPhoto.h"

#include <aidl/android/hardware/camera/device/StreamConfigurationMode.h>
#include <aidl/android/hardware/camera/device/StreamType.h>
#include <log/log.h>
#include <system/camera_vendor_tags.h>
#include <system/graphics-base.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#ifndef CAMERA_HIGH_RES_PHOTO_CLIENT
// ExynosCameraParameters::isSupportRemosaicCapture() checks getSamsungCamera() && !getSamsungSDK().
// Values 1 and 5 select Samsung Camera app mode (whereas 2 selects SDK mode, where remosaic is
// disabled).
#define CAMERA_HIGH_RES_PHOTO_CLIENT 1
#endif

namespace android {
namespace hardware {
namespace camera {
namespace device {
namespace implementation {

using ::aidl::android::hardware::camera::device::StreamConfiguration;
using ::aidl::android::hardware::camera::device::StreamConfigurationMode;
using ::aidl::android::hardware::camera::device::StreamType;
using common::helper::CameraMetadata;

namespace {

// Standard & Samsung high-res stream config stride: (format, width, height, direction)
constexpr size_t kStreamConfigStride = 4;
constexpr int64_t kHighResMinFrameDurationNs = 50000000LL;  // 20 fps per GW2 64 MP table
constexpr int64_t kHighResBlobStallDurationNs = 50000000LL;
constexpr int64_t kMaxHighResJpegBufferSize = 48LL * 1024 * 1024;
constexpr size_t kMaxHighResStreamCount = 3;
// In libexynoscamera3.so: shootingMode > 0x27 disables multi-frame CaptureTNR, > 0x26 skips
// PersonalImprint (which deadlocks if libPersonal_interface.so is missing), and > 0x2b avoids
// 38..43 night/supernight RAW pipe checks and setShootingMode() scene overrides.
constexpr int32_t kRawOnlyShootingMode = 44;
// Samsung's m_vendorUpdateExposureTime/m_selectBayer_tn enter a long-exposure Bayer match loop
// when cameraClient=1 and exposure exceeds 100 ms (100000 us / 0x05f5e100 ns).
constexpr int64_t kMaxNonProExposureTimeNs = 100000000LL;

struct SamsungHighResTags {
    bool valid = false;
    uint32_t cameraClient = 0;
    uint32_t shootingMode = 0;
    uint32_t availablePictureStreamConfigurations = 0;
    uint32_t availableFullPictureStreamConfigurations = 0;
    uint32_t availableTetraPictureStreamConfigurations = 0;
    uint32_t availableFullTetraPictureStreamConfigurations = 0;
};

std::once_flag sInitFlag;
SamsungHighResTags sTags;

using StreamKey = std::tuple<int32_t, int32_t, int32_t>;

struct HighResStreamInfo {
    int64_t maxBaseArea = 0;
    bool hasHighResBlob = false;
    int32_t maxHighResW = 0;
    int32_t maxHighResH = 0;
    int64_t maxHighResArea = 0;
    std::set<StreamKey> baseOutputs;
    std::set<StreamKey> highResOutputSet;
    std::vector<StreamKey> highResOutputs;
};

bool findTag(const vendor_tag_ops_t& ops, const std::vector<uint32_t>& tags, const char* section,
             const char* name, uint32_t* out) {
    for (uint32_t tag : tags) {
        const char* s = ops.get_section_name(&ops, tag);
        const char* n = ops.get_tag_name(&ops, tag);
        if (s != nullptr && n != nullptr && strcmp(s, section) == 0 && strcmp(n, name) == 0) {
            *out = tag;
            return true;
        }
    }
    return false;
}

template <typename LookupFn>
void collectHighResStreamsImpl(LookupFn&& lookup, HighResStreamInfo* out) {
    camera_metadata_ro_entry_t existingConfigs =
            lookup(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS);
    if (existingConfigs.count == 0 || existingConfigs.count % kStreamConfigStride != 0) {
        return;
    }

    for (size_t i = 0; i < existingConfigs.count; i += kStreamConfigStride) {
        int32_t format = existingConfigs.data.i32[i];
        int32_t w = existingConfigs.data.i32[i + 1];
        int32_t h = existingConfigs.data.i32[i + 2];
        int32_t dir = existingConfigs.data.i32[i + 3];
        if (dir == ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT && w > 0 && h > 0) {
            out->baseOutputs.insert({format, w, h});
            out->maxBaseArea = std::max(out->maxBaseArea, static_cast<int64_t>(w) * h);
        }
    }

    if (out->maxBaseArea <= 0) {
        return;
    }

    std::set<StreamKey> seen = out->baseOutputs;
    const uint32_t vendorTags[] = {
            sTags.availablePictureStreamConfigurations,
            sTags.availableFullPictureStreamConfigurations,
            sTags.availableTetraPictureStreamConfigurations,
            sTags.availableFullTetraPictureStreamConfigurations,
    };
    for (uint32_t tag : vendorTags) {
        if (tag == 0) {
            continue;
        }
        camera_metadata_ro_entry_t entry = lookup(tag);
        if (entry.count == 0 || entry.count % kStreamConfigStride != 0) {
            continue;
        }
        for (size_t i = 0; i < entry.count; i += kStreamConfigStride) {
            int32_t format = entry.data.i32[i];
            int32_t w = entry.data.i32[i + 1];
            int32_t h = entry.data.i32[i + 2];
            int32_t dir = entry.data.i32[i + 3];
            int64_t area = static_cast<int64_t>(w) * h;
            if (format == HAL_PIXEL_FORMAT_RAW16 || format == HAL_PIXEL_FORMAT_RAW10 ||
                format == HAL_PIXEL_FORMAT_RAW12 || format == HAL_PIXEL_FORMAT_RAW_OPAQUE) {
                continue;
            }
            if (dir != ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT || w <= 0 || h <= 0 ||
                area <= out->maxBaseArea) {
                continue;
            }
            if (area > out->maxHighResArea) {
                out->maxHighResArea = area;
                out->maxHighResW = w;
                out->maxHighResH = h;
            }
            if (format == HAL_PIXEL_FORMAT_BLOB) {
                out->hasHighResBlob = true;
            }
            StreamKey key{format, w, h};
            if (seen.insert(key).second) {
                out->highResOutputSet.insert(key);
                out->highResOutputs.push_back(key);
            }
        }
    }
}

void collectHighResStreams(const CameraMetadata& metadata, HighResStreamInfo* out) {
    collectHighResStreamsImpl(
            [&metadata](uint32_t tag) { return metadata.find(tag); }, out);
}

void collectHighResStreams(const camera_metadata_t* raw, HighResStreamInfo* out) {
    if (raw == nullptr) {
        return;
    }
    collectHighResStreamsImpl(
            [raw](uint32_t tag) {
                camera_metadata_ro_entry_t entry{};
                if (find_camera_metadata_ro_entry(raw, tag, &entry) != 0) {
                    entry.count = 0;
                }
                return entry;
            },
            out);
}

}  // namespace

void SamsungHighResPhoto::init(const sp<common::helper::SamsungCameraModule>& module) {
    std::call_once(sInitFlag, [&module]() {
        if (module == nullptr || !module->isVendorTagDefined()) {
            return;
        }

        vendor_tag_ops_t ops{};
        module->getVendorTagOps(&ops);
        if (ops.get_tag_count == nullptr || ops.get_all_tags == nullptr ||
            ops.get_section_name == nullptr || ops.get_tag_name == nullptr) {
            return;
        }

        int count = ops.get_tag_count(&ops);
        if (count <= 0) {
            return;
        }
        std::vector<uint32_t> tags(count);
        ops.get_all_tags(&ops, tags.data());

        SamsungHighResTags t;
        findTag(ops, tags, "samsung.android.control", "cameraClient", &t.cameraClient);
        findTag(ops, tags, "samsung.android.control", "shootingMode", &t.shootingMode);
        findTag(ops, tags, "samsung.android.scaler", "availablePictureStreamConfigurations",
                &t.availablePictureStreamConfigurations);
        findTag(ops, tags, "samsung.android.scaler", "availableFullPictureStreamConfigurations",
                &t.availableFullPictureStreamConfigurations);
        findTag(ops, tags, "samsung.android.scaler", "availableTetraPictureStreamConfigurations",
                &t.availableTetraPictureStreamConfigurations);
        findTag(ops, tags, "samsung.android.scaler",
                "availableFullTetraPictureStreamConfigurations",
                &t.availableFullTetraPictureStreamConfigurations);

        t.valid = (t.cameraClient != 0) &&
                  (t.availablePictureStreamConfigurations != 0 ||
                   t.availableFullPictureStreamConfigurations != 0 ||
                   t.availableTetraPictureStreamConfigurations != 0 ||
                   t.availableFullTetraPictureStreamConfigurations != 0);
        if (!t.valid) {
            ALOGW("%s: Samsung high-res vendor tags not found, high-res photo disabled",
                  __FUNCTION__);
            return;
        }
        sTags = t;
    });
}

void SamsungHighResPhoto::patchCharacteristics(CameraMetadata* chars) {
    if (chars == nullptr || !sTags.valid) {
        return;
    }

    const CameraMetadata& ro = *chars;
    HighResStreamInfo info;
    collectHighResStreams(ro, &info);
    if (info.highResOutputs.empty()) {
        return;
    }

    camera_metadata_ro_entry existingConfigs = ro.find(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS);
    std::vector<int32_t> newConfigs(existingConfigs.data.i32,
                                    existingConfigs.data.i32 + existingConfigs.count);
    for (const auto& [format, w, h] : info.highResOutputs) {
        newConfigs.push_back(format);
        newConfigs.push_back(w);
        newConfigs.push_back(h);
        newConfigs.push_back(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT);
    }

    camera_metadata_ro_entry minDurations = ro.find(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS);
    std::vector<int64_t> newMinDurations;
    bool updateMinDurations = false;
    if (minDurations.count > 0 && minDurations.count % kStreamConfigStride == 0) {
        newMinDurations.assign(minDurations.data.i64, minDurations.data.i64 + minDurations.count);
        std::set<StreamKey> knownMin;
        for (size_t i = 0; i < minDurations.count; i += kStreamConfigStride) {
            knownMin.insert({static_cast<int32_t>(minDurations.data.i64[i]),
                             static_cast<int32_t>(minDurations.data.i64[i + 1]),
                             static_cast<int32_t>(minDurations.data.i64[i + 2])});
        }
        for (const auto& [format, w, h] : info.highResOutputs) {
            if (knownMin.insert({format, w, h}).second) {
                newMinDurations.push_back(format);
                newMinDurations.push_back(w);
                newMinDurations.push_back(h);
                newMinDurations.push_back(kHighResMinFrameDurationNs);
                updateMinDurations = true;
            }
        }
    }

    camera_metadata_ro_entry stallDurations = ro.find(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS);
    std::vector<int64_t> newStallDurations;
    bool updateStallDurations = false;
    if (stallDurations.count > 0 && stallDurations.count % kStreamConfigStride == 0) {
        newStallDurations.assign(stallDurations.data.i64,
                                 stallDurations.data.i64 + stallDurations.count);
        std::set<StreamKey> knownStall;
        for (size_t i = 0; i < stallDurations.count; i += kStreamConfigStride) {
            knownStall.insert({static_cast<int32_t>(stallDurations.data.i64[i]),
                               static_cast<int32_t>(stallDurations.data.i64[i + 1]),
                               static_cast<int32_t>(stallDurations.data.i64[i + 2])});
        }
        for (const auto& [format, w, h] : info.highResOutputs) {
            if (knownStall.insert({format, w, h}).second) {
                newStallDurations.push_back(format);
                newStallDurations.push_back(w);
                newStallDurations.push_back(h);
                newStallDurations.push_back(
                        format == HAL_PIXEL_FORMAT_BLOB ? kHighResBlobStallDurationNs : 0LL);
                updateStallDurations = true;
            }
        }
    }

    int32_t minJpegMaxSize = 0;
    bool updateJpegMaxSize = false;
    if (info.hasHighResBlob && info.maxHighResArea > 0) {
        minJpegMaxSize = static_cast<int32_t>(
                std::min<int64_t>(info.maxHighResArea / 2, kMaxHighResJpegBufferSize));
        camera_metadata_ro_entry jpegMax = ro.find(ANDROID_JPEG_MAX_SIZE);
        if (jpegMax.count == 0 || jpegMax.data.i32[0] < minJpegMaxSize) {
            updateJpegMaxSize = true;
        }
    }

    chars->update(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, newConfigs.data(),
                  newConfigs.size());
    if (updateMinDurations) {
        chars->update(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, newMinDurations.data(),
                      newMinDurations.size());
    }
    if (updateStallDurations) {
        chars->update(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, newStallDurations.data(),
                      newStallDurations.size());
    }
    if (updateJpegMaxSize) {
        chars->update(ANDROID_JPEG_MAX_SIZE, &minJpegMaxSize, 1);
    }

    ALOGI("%s: exposed %zu high-res stream configs (max %dx%d)", __FUNCTION__,
          info.highResOutputs.size(), info.maxHighResW, info.maxHighResH);
}

bool SamsungHighResPhoto::needsHighResSession(const CameraMetadata& rawDeviceInfo,
                                              const StreamConfiguration& config,
                                              bool* outRawOnly) {
    if (outRawOnly != nullptr) {
        *outRawOnly = false;
    }
    if (!sTags.valid) {
        return false;
    }

    HighResStreamInfo info;
    collectHighResStreams(rawDeviceInfo, &info);
    if (info.maxBaseArea <= 0 || info.highResOutputs.empty()) {
        return false;
    }

    bool hasHighRes = false;
    bool hasRaw16 = false;
    for (const auto& stream : config.streams) {
        if (stream.streamType == StreamType::OUTPUT && stream.width > 0 && stream.height > 0) {
            if (static_cast<int64_t>(stream.width) * stream.height > info.maxBaseArea) {
                hasHighRes = true;
            }
            // High-res/remosaic sensors (e.g. S5KGW2) run binned 4864x3648 in hardware, but with
            // cameraClient=0 ExynosCamera::m_setBuffers() allocates FLITE_BUF for the cropped
            // 3rd-party size (4624x3468), failing VIDIOC_QBUF on RAW16 sessions.
            if (static_cast<int32_t>(stream.format) == HAL_PIXEL_FORMAT_RAW16) {
                hasRaw16 = true;
            }
        }
    }
    if (!hasHighRes && !hasRaw16) {
        return false;
    }
    if (outRawOnly != nullptr) {
        *outRawOnly = (!hasHighRes && hasRaw16);
    }
    return true;
}

bool SamsungHighResPhoto::isHighResStreamCombinationSupported(const camera_metadata_t* rawDeviceInfo,
                                                              const StreamConfiguration& config) {
    if (!sTags.valid || rawDeviceInfo == nullptr ||
        config.operationMode != StreamConfigurationMode::NORMAL_MODE || config.streams.empty() ||
        config.streams.size() > kMaxHighResStreamCount) {
        return false;
    }

    HighResStreamInfo info;
    collectHighResStreams(rawDeviceInfo, &info);
    if (info.highResOutputs.empty()) {
        return false;
    }

    bool hasHighResStream = false;
    for (const auto& stream : config.streams) {
        if (stream.streamType != StreamType::OUTPUT || stream.width <= 0 || stream.height <= 0) {
            return false;
        }
        StreamKey key{static_cast<int32_t>(stream.format), stream.width, stream.height};
        if (info.highResOutputSet.count(key) > 0) {
            hasHighResStream = true;
        } else if (info.baseOutputs.count(key) == 0) {
            return false;
        }
    }
    return hasHighResStream;
}

bool SamsungHighResPhoto::patchSessionParams(CameraMetadata* params, bool isRawOnly) {
    if (params == nullptr || !sTags.valid) {
        return false;
    }

    bool needClient = true;
    bool needShootingMode = isRawOnly && (sTags.shootingMode != 0);
    if (!params->isEmpty()) {
        const CameraMetadata& ro = *params;
        camera_metadata_ro_entry clientEntry = ro.find(sTags.cameraClient);
        if (clientEntry.count > 0 &&
            (clientEntry.data.i32[0] == 1 || clientEntry.data.i32[0] == 5)) {
            needClient = false;
        }
        if (needShootingMode && ro.find(sTags.shootingMode).count > 0) {
            needShootingMode = false;
        }
    }
    if (!needClient && !needShootingMode) {
        return false;
    }

    if (params->isEmpty()) {
        params->acquire(allocate_camera_metadata(4, 64));
    }

    if (needClient) {
        int32_t client = CAMERA_HIGH_RES_PHOTO_CLIENT;
        params->update(sTags.cameraClient, &client, 1);
    }
    if (needShootingMode) {
        int32_t mode = kRawOnlyShootingMode;
        params->update(sTags.shootingMode, &mode, 1);
    }
    ALOGI("%s: high-res photo session (cameraClient=%s, shootingMode=%s)", __FUNCTION__,
          needClient ? "1" : "unchanged", needShootingMode ? "44" : "unchanged");
    return true;
}

bool SamsungHighResPhoto::patchRequestSettings(const CameraMetadata& chars,
                                               CameraMetadata* requestSettings) {
    if (requestSettings == nullptr) {
        return false;
    }

    camera_metadata_entry expEntry = requestSettings->find(ANDROID_SENSOR_EXPOSURE_TIME);
    if (expEntry.count < 1 || expEntry.type != TYPE_INT64) {
        return false;
    }

    int64_t maxExpNs = kMaxNonProExposureTimeNs;
    camera_metadata_ro_entry range = chars.find(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE);
    if (range.count >= 2 && range.type == TYPE_INT64 && range.data.i64[1] > 0) {
        maxExpNs = std::min(maxExpNs, range.data.i64[1]);
    }

    if (expEntry.data.i64[0] <= maxExpNs) {
        return false;
    }

    return requestSettings->update(ANDROID_SENSOR_EXPOSURE_TIME, &maxExpNs, 1) == 0;
}

}  // namespace implementation
}  // namespace device
}  // namespace camera
}  // namespace hardware
}  // namespace android
