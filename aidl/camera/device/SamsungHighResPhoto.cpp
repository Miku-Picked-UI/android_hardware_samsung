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

struct SamsungHighResTags {
    bool valid = false;
    uint32_t cameraClient = 0;
    uint32_t availablePictureStreamConfigurations = 0;
    uint32_t availableFullPictureStreamConfigurations = 0;
    uint32_t availableTetraPictureStreamConfigurations = 0;
    uint32_t availableFullTetraPictureStreamConfigurations = 0;
    uint32_t availableHighresRawStreamConfigurations = 0;
};

std::once_flag sInitFlag;
SamsungHighResTags sTags;

using StreamKey = std::tuple<int32_t, int32_t, int32_t>;

struct HighResStreamInfo {
    int64_t maxBaseArea = 0;
    bool supportsRaw16 = false;
    bool hasHighResBlob = false;
    int32_t maxHighResW = 0;
    int32_t maxHighResH = 0;
    int64_t maxHighResArea = 0;
    int32_t maxHighResRawW = 0;
    int32_t maxHighResRawH = 0;
    int64_t maxHighResRawArea = 0;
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
            if (format == HAL_PIXEL_FORMAT_RAW16) {
                out->supportsRaw16 = true;
            }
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
            sTags.availableHighresRawStreamConfigurations,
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
            if (format == HAL_PIXEL_FORMAT_RAW16 && area > out->maxHighResRawArea) {
                out->maxHighResRawArea = area;
                out->maxHighResRawW = w;
                out->maxHighResRawH = h;
            }
        }
    }

    if (out->supportsRaw16 && out->maxHighResW > 0 && out->maxHighResH > 0) {
        StreamKey rawKey{HAL_PIXEL_FORMAT_RAW16, out->maxHighResW, out->maxHighResH};
        if (seen.insert(rawKey).second) {
            out->highResOutputSet.insert(rawKey);
            out->highResOutputs.push_back(rawKey);
        }
        int64_t rawArea = static_cast<int64_t>(out->maxHighResW) * out->maxHighResH;
        if (rawArea > out->maxHighResRawArea) {
            out->maxHighResRawArea = rawArea;
            out->maxHighResRawW = out->maxHighResW;
            out->maxHighResRawH = out->maxHighResH;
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
        findTag(ops, tags, "samsung.android.scaler", "availablePictureStreamConfigurations",
                &t.availablePictureStreamConfigurations);
        findTag(ops, tags, "samsung.android.scaler", "availableFullPictureStreamConfigurations",
                &t.availableFullPictureStreamConfigurations);
        findTag(ops, tags, "samsung.android.scaler", "availableTetraPictureStreamConfigurations",
                &t.availableTetraPictureStreamConfigurations);
        findTag(ops, tags, "samsung.android.scaler",
                "availableFullTetraPictureStreamConfigurations",
                &t.availableFullTetraPictureStreamConfigurations);
        findTag(ops, tags, "samsung.android.scaler", "availableHighresRawStreamConfigurations",
                &t.availableHighresRawStreamConfigurations);

        t.valid = (t.cameraClient != 0) &&
                  (t.availablePictureStreamConfigurations != 0 ||
                   t.availableFullPictureStreamConfigurations != 0 ||
                   t.availableTetraPictureStreamConfigurations != 0 ||
                   t.availableFullTetraPictureStreamConfigurations != 0 ||
                   t.availableHighresRawStreamConfigurations != 0);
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

    int32_t newPixelArraySize[2] = {0, 0};
    bool updatePixelArraySize = false;
    if (info.maxHighResRawW > 0 && info.maxHighResRawH > 0) {
        camera_metadata_ro_entry pixelArray = ro.find(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE);
        if (pixelArray.count == 2 && (pixelArray.data.i32[0] < info.maxHighResRawW ||
                                      pixelArray.data.i32[1] < info.maxHighResRawH)) {
            newPixelArraySize[0] = info.maxHighResRawW;
            newPixelArraySize[1] = info.maxHighResRawH;
            updatePixelArraySize = true;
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
    if (updatePixelArraySize) {
        chars->update(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, newPixelArraySize, 2);
    }

    ALOGI("%s: exposed %zu high-res stream configs (max %dx%d)", __FUNCTION__,
          info.highResOutputs.size(), info.maxHighResW, info.maxHighResH);
}

bool SamsungHighResPhoto::needsHighResSession(const CameraMetadata& rawDeviceInfo,
                                              const StreamConfiguration& config) {
    if (!sTags.valid) {
        return false;
    }

    HighResStreamInfo info;
    collectHighResStreams(rawDeviceInfo, &info);
    if (info.maxBaseArea <= 0 || info.highResOutputs.empty()) {
        return false;
    }

    for (const auto& stream : config.streams) {
        if (stream.streamType == StreamType::OUTPUT && stream.width > 0 && stream.height > 0 &&
            static_cast<int64_t>(stream.width) * stream.height > info.maxBaseArea) {
            return true;
        }
    }
    return false;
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

bool SamsungHighResPhoto::patchSessionParams(CameraMetadata* params) {
    if (params == nullptr || !sTags.valid) {
        return false;
    }

    if (params->isEmpty()) {
        params->acquire(allocate_camera_metadata(4, 64));
    } else {
        camera_metadata_ro_entry entry =
                static_cast<const CameraMetadata&>(*params).find(sTags.cameraClient);
        if (entry.count > 0 && (entry.data.i32[0] == 1 || entry.data.i32[0] == 5)) {
            return false;
        }
    }

    int32_t client = CAMERA_HIGH_RES_PHOTO_CLIENT;
    params->update(sTags.cameraClient, &client, 1);
    ALOGI("%s: high-res photo session, cameraClient %d", __FUNCTION__, client);
    return true;
}

}  // namespace implementation
}  // namespace device
}  // namespace camera
}  // namespace hardware
}  // namespace android
