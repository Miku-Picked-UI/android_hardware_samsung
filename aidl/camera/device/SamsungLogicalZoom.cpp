/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "CamDev-LogicalZoom"

#include "SamsungLogicalZoom.h"

#include <log/log.h>
#include <system/camera_vendor_tags.h>
#include <system/graphics-base.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#ifndef CAMERA_LOGICAL_ZOOM_CLIENT
// samsung.android.control.cameraClient value injected for logical multi-camera sessions.
// 2 triggers the HAL's Samsung SDK path (dual operation mode + pure Bayer reprocessing),
// avoiding FLITE_BUF P7 vs P1 bufferManager stalls and enabling smooth multi-lens switching.
#define CAMERA_LOGICAL_ZOOM_CLIENT 2
#endif

namespace android {
namespace hardware {
namespace camera {
namespace device {
namespace implementation {

using common::helper::CameraMetadata;

namespace {

struct SamsungLogicalZoomTags {
    bool valid = false;
    uint32_t availableMinDigitalZoomList = 0;
    uint32_t availableMaxDigitalZoomList = 0;
    uint32_t scalerZoomRatio = 0;
    uint32_t cameraClient = 0;
};

std::once_flag sInitFlag;
SamsungLogicalZoomTags sTags;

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

bool hasLogicalMultiCameraCapability(const CameraMetadata& chars) {
    camera_metadata_ro_entry caps = chars.find(ANDROID_REQUEST_AVAILABLE_CAPABILITIES);
    for (size_t i = 0; i < caps.count; i++) {
        if (caps.data.u8[i] == ANDROID_REQUEST_AVAILABLE_CAPABILITIES_LOGICAL_MULTI_CAMERA) {
            return true;
        }
    }
    return false;
}

void appendKeysIfMissing(CameraMetadata* chars, uint32_t listTag,
                         const std::vector<int32_t>& keysToAdd) {
    const CameraMetadata& ro = *chars;
    camera_metadata_ro_entry entry = ro.find(listTag);
    if (entry.count == 0) {
        return;
    }

    std::vector<int32_t> keys(entry.data.i32, entry.data.i32 + entry.count);
    bool changed = false;
    for (int32_t key : keysToAdd) {
        if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
            keys.push_back(key);
            changed = true;
        }
    }
    if (changed) {
        chars->update(listTag, keys.data(), keys.size());
    }
}

void patchLogicalRawSupport(CameraMetadata* chars) {
    const CameraMetadata& ro = *chars;

    camera_metadata_ro_entry maxOut = ro.find(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS);
    if (maxOut.count < 1 || maxOut.data.i32[0] < 1) {
        return;
    }

    camera_metadata_ro_entry active = ro.find(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE);
    if (active.count < 4 || active.data.i32[2] <= 0 || active.data.i32[3] <= 0) {
        return;
    }
    int32_t w = active.data.i32[2];
    int32_t h = active.data.i32[3];

    camera_metadata_ro_entry configs = ro.find(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS);
    if (configs.count > 0 && configs.count % 4 == 0) {
        bool hasRaw = false;
        for (size_t i = 0; i < configs.count; i += 4) {
            if (configs.data.i32[i] == HAL_PIXEL_FORMAT_RAW16 &&
                configs.data.i32[i + 1] == w && configs.data.i32[2 + i] == h &&
                configs.data.i32[i + 3] == ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT) {
                hasRaw = true;
                break;
            }
        }
        if (!hasRaw) {
            std::vector<int32_t> newConfigs(configs.data.i32, configs.data.i32 + configs.count);
            newConfigs.push_back(HAL_PIXEL_FORMAT_RAW16);
            newConfigs.push_back(w);
            newConfigs.push_back(h);
            newConfigs.push_back(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT);
            chars->update(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, newConfigs.data(),
                          newConfigs.size());
        }
    }

    camera_metadata_ro_entry minDur = ro.find(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS);
    if (minDur.count > 0 && minDur.count % 4 == 0) {
        bool hasRaw = false;
        for (size_t i = 0; i < minDur.count; i += 4) {
            if (minDur.data.i64[i] == HAL_PIXEL_FORMAT_RAW16 &&
                minDur.data.i64[i + 1] == w && minDur.data.i64[i + 2] == h) {
                hasRaw = true;
                break;
            }
        }
        if (!hasRaw) {
            std::vector<int64_t> newDur(minDur.data.i64, minDur.data.i64 + minDur.count);
            newDur.push_back(HAL_PIXEL_FORMAT_RAW16);
            newDur.push_back(w);
            newDur.push_back(h);
            newDur.push_back(33333333LL);
            chars->update(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, newDur.data(),
                          newDur.size());
        }
    }

    camera_metadata_ro_entry stallDur = ro.find(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS);
    if (stallDur.count > 0 && stallDur.count % 4 == 0) {
        bool hasRaw = false;
        for (size_t i = 0; i < stallDur.count; i += 4) {
            if (stallDur.data.i64[i] == HAL_PIXEL_FORMAT_RAW16 &&
                stallDur.data.i64[i + 1] == w && stallDur.data.i64[i + 2] == h) {
                hasRaw = true;
                break;
            }
        }
        if (!hasRaw) {
            std::vector<int64_t> newStall(stallDur.data.i64, stallDur.data.i64 + stallDur.count);
            newStall.push_back(HAL_PIXEL_FORMAT_RAW16);
            newStall.push_back(w);
            newStall.push_back(h);
            newStall.push_back(0LL);
            chars->update(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, newStall.data(),
                          newStall.size());
        }
    }

    camera_metadata_ro_entry caps = ro.find(ANDROID_REQUEST_AVAILABLE_CAPABILITIES);
    if (caps.count > 0) {
        bool hasRawCap = false;
        for (size_t i = 0; i < caps.count; i++) {
            if (caps.data.u8[i] == ANDROID_REQUEST_AVAILABLE_CAPABILITIES_RAW) {
                hasRawCap = true;
                break;
            }
        }
        if (!hasRawCap) {
            std::vector<uint8_t> newCaps(caps.data.u8, caps.data.u8 + caps.count);
            newCaps.push_back(ANDROID_REQUEST_AVAILABLE_CAPABILITIES_RAW);
            chars->update(ANDROID_REQUEST_AVAILABLE_CAPABILITIES, newCaps.data(), newCaps.size());
        }
    }

    ALOGI("%s: exposed RAW16 %dx%d on logical camera", __FUNCTION__, w, h);
}

}  // namespace

void SamsungLogicalZoom::init(const sp<common::helper::SamsungCameraModule>& module) {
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

        SamsungLogicalZoomTags t;
        t.valid = findTag(ops, tags, "samsung.android.scaler", "availableMinDigitalZoomList",
                          &t.availableMinDigitalZoomList) &&
                  findTag(ops, tags, "samsung.android.scaler", "availableMaxDigitalZoomList",
                          &t.availableMaxDigitalZoomList) &&
                  findTag(ops, tags, "samsung.android.scaler", "zoomRatio", &t.scalerZoomRatio);
        if (!t.valid) {
            ALOGW("%s: Samsung zoom vendor tags not found, logical zoom disabled", __FUNCTION__);
            return;
        }
        if (!findTag(ops, tags, "samsung.android.control", "cameraClient", &t.cameraClient)) {
            ALOGW("%s: samsung.android.control.cameraClient vendor tag not found", __FUNCTION__);
        }
        sTags = t;
    });
}

bool SamsungLogicalZoom::getZoomRange(const CameraMetadata& chars, float* minZoom, float* maxZoom) {
    if (!sTags.valid || !hasLogicalMultiCameraCapability(chars)) {
        return false;
    }

    camera_metadata_ro_entry minEntry = chars.find(sTags.availableMinDigitalZoomList);
    camera_metadata_ro_entry maxEntry = chars.find(sTags.availableMaxDigitalZoomList);
    if (minEntry.count < 1 || minEntry.type != TYPE_FLOAT || maxEntry.count < 1 ||
        maxEntry.type != TYPE_FLOAT) {
        return false;
    }

    float minZ = minEntry.data.f[0];
    float maxZ = maxEntry.data.f[0];
    if (!std::isfinite(minZ) || !std::isfinite(maxZ) || minZ <= 0.0f || minZ >= 1.0f ||
        maxZ <= 1.0f) {
        return false;
    }

    if (minZoom != nullptr) *minZoom = minZ;
    if (maxZoom != nullptr) *maxZoom = maxZ;
    return true;
}

void SamsungLogicalZoom::patchCharacteristics(CameraMetadata* chars) {
    if (chars == nullptr || !sTags.valid) {
        return;
    }

    float minZoom = 1.0f;
    float maxZoom = 1.0f;
    if (!getZoomRange(*chars, &minZoom, &maxZoom)) {
        return;
    }

    if (!chars->exists(ANDROID_CONTROL_ZOOM_RATIO_RANGE)) {
        float zoomRange[2] = {minZoom, maxZoom};
        chars->update(ANDROID_CONTROL_ZOOM_RATIO_RANGE, zoomRange, 2);
    }

    appendKeysIfMissing(chars, ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS,
                        {ANDROID_CONTROL_ZOOM_RATIO_RANGE});
    appendKeysIfMissing(chars, ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS,
                        {ANDROID_CONTROL_ZOOM_RATIO});
    appendKeysIfMissing(chars, ANDROID_REQUEST_AVAILABLE_RESULT_KEYS,
                        {ANDROID_CONTROL_ZOOM_RATIO,
                         ANDROID_LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID});
    patchLogicalRawSupport(chars);

    ALOGI("%s: exposed logical zoom range [%.2f, %.2f]", __FUNCTION__, minZoom, maxZoom);
}

bool SamsungLogicalZoom::patchSessionParams(CameraMetadata* params) {
    if (params == nullptr || sTags.cameraClient == 0) {
        return false;
    }
    if (!params->isEmpty() && params->exists(sTags.cameraClient)) {
        return false;
    }
    if (params->isEmpty()) {
        params->acquire(allocate_camera_metadata(4, 64));
    }
    int32_t client = CAMERA_LOGICAL_ZOOM_CLIENT;
    params->update(sTags.cameraClient, &client, 1);
    ALOGI("%s: logical zoom session, cameraClient %d", __FUNCTION__, client);
    return true;
}

void SamsungLogicalZoom::patchDefaultRequestSettings(CameraMetadata* settings) {
    if (settings == nullptr || settings->isEmpty()) {
        return;
    }

    float defaultZoom = 1.0f;
    if (!settings->exists(ANDROID_CONTROL_ZOOM_RATIO)) {
        settings->update(ANDROID_CONTROL_ZOOM_RATIO, &defaultZoom, 1);
    }
    if (sTags.valid && !settings->exists(sTags.scalerZoomRatio)) {
        settings->update(sTags.scalerZoomRatio, &defaultZoom, 1);
    }
}

bool SamsungLogicalZoom::patchRequestSettings(const CameraMetadata& chars, float minZoom,
                                              float maxZoom, CameraMetadata* requestSettings,
                                              float* outZoomRatio, bool startOnWide) {
    if (requestSettings == nullptr || !sTags.valid) {
        return false;
    }

    float controlZoom = 1.0f;
    camera_metadata_entry zoomEntry = requestSettings->find(ANDROID_CONTROL_ZOOM_RATIO);
    if (zoomEntry.count >= 1 && zoomEntry.type == TYPE_FLOAT) {
        float z = zoomEntry.data.f[0];
        if (std::isfinite(z) && z > 0.0f) {
            controlZoom = z;
        }
    }

    if (controlZoom == 1.0f) {
        camera_metadata_entry crop = requestSettings->find(ANDROID_SCALER_CROP_REGION);
        camera_metadata_ro_entry active = chars.find(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE);
        if (crop.count >= 4 && active.count >= 4) {
            int32_t activeW = active.data.i32[2];
            int32_t activeH = active.data.i32[3];
            int32_t cropW = crop.data.i32[2];
            int32_t cropH = crop.data.i32[3];
            if (activeW > 0 && activeH > 0 && cropW > 0 && cropH > 0) {
                float cropZoom = std::min(static_cast<float>(activeW) / static_cast<float>(cropW),
                                          static_cast<float>(activeH) / static_cast<float>(cropH));
                if (std::isfinite(cropZoom) && cropZoom > 1.0f) {
                    controlZoom = cropZoom;
                }
            }
        }
    }

    float vendorZoom = startOnWide ? 1.0f : std::clamp(controlZoom, minZoom, maxZoom);
    if (outZoomRatio != nullptr) {
        *outZoomRatio = vendorZoom;
    }

    bool changed = false;
    if (startOnWide && controlZoom != 1.0f) {
        // The Exynos fast-AE sequence starts the wide sensor even if the first
        // requested zoom selects an auxiliary sensor. Complete that sequence
        // before letting the normal SAT transition select the other lens.
        changed = requestSettings->update(ANDROID_CONTROL_ZOOM_RATIO, &vendorZoom, 1) == 0;
        camera_metadata_ro_entry active = chars.find(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE);
        if (active.count == 4) {
            int32_t crop[4] = {0, 0, active.data.i32[2], active.data.i32[3]};
            changed = requestSettings->update(ANDROID_SCALER_CROP_REGION, crop, 4) == 0 || changed;
        }
    }

    camera_metadata_entry existing = requestSettings->find(sTags.scalerZoomRatio);
    if (existing.count == 1 && existing.type == TYPE_FLOAT && existing.data.f[0] == vendorZoom) {
        return changed;
    }

    return requestSettings->update(sTags.scalerZoomRatio, &vendorZoom, 1) == 0 || changed;
}

bool SamsungLogicalZoom::patchCaptureResult(const camera_metadata_t* halResult, float fallbackZoom,
                                            CameraMetadata* outResult) {
    if (halResult == nullptr || outResult == nullptr) {
        return false;
    }

    camera_metadata_ro_entry_t existing{};
    if (find_camera_metadata_ro_entry(halResult, ANDROID_CONTROL_ZOOM_RATIO, &existing) == 0) {
        return false;
    }

    float zoomRatio = (std::isfinite(fallbackZoom) && fallbackZoom > 0.0f) ? fallbackZoom : 1.0f;
    if (sTags.valid) {
        camera_metadata_ro_entry_t vendorZoom{};
        if (find_camera_metadata_ro_entry(halResult, sTags.scalerZoomRatio, &vendorZoom) == 0 &&
            vendorZoom.count >= 1 && vendorZoom.type == TYPE_FLOAT &&
            std::isfinite(vendorZoom.data.f[0]) && vendorZoom.data.f[0] > 0.0f) {
            zoomRatio = vendorZoom.data.f[0];
        }
    }

    return outResult->update(ANDROID_CONTROL_ZOOM_RATIO, &zoomRatio, 1) == 0;
}

namespace {

// Largest valid value of each 3A state, from the Android camera metadata definitions.
// The Exynos HAL reports Samsung-only values (for example afState 101 while the
// fixed-focus ultrawide sensor is active), which break clients that map the
// standard enums strictly.
struct StateLimit {
    uint32_t tag;
    uint8_t maxValue;
    uint8_t fallback;
};

constexpr StateLimit kStateLimits[] = {
        {ANDROID_CONTROL_AF_STATE, ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED,
         ANDROID_CONTROL_AF_STATE_INACTIVE},
        {ANDROID_CONTROL_AE_STATE, ANDROID_CONTROL_AE_STATE_PRECAPTURE,
         ANDROID_CONTROL_AE_STATE_INACTIVE},
        {ANDROID_CONTROL_AWB_STATE, ANDROID_CONTROL_AWB_STATE_LOCKED,
         ANDROID_CONTROL_AWB_STATE_INACTIVE},
};

}  // namespace

bool SamsungLogicalZoom::hasInvalidStates(const camera_metadata_t* halResult) {
    if (halResult == nullptr) {
        return false;
    }
    for (const auto& limit : kStateLimits) {
        camera_metadata_ro_entry_t entry{};
        if (find_camera_metadata_ro_entry(halResult, limit.tag, &entry) == 0 && entry.count == 1 &&
            entry.type == TYPE_BYTE && entry.data.u8[0] > limit.maxValue) {
            return true;
        }
    }
    return false;
}

void SamsungLogicalZoom::sanitizeStates(CameraMetadata* result) {
    if (result == nullptr) {
        return;
    }
    for (const auto& limit : kStateLimits) {
        camera_metadata_entry entry = result->find(limit.tag);
        if (entry.count == 1 && entry.type == TYPE_BYTE && entry.data.u8[0] > limit.maxValue) {
            result->update(limit.tag, &limit.fallback, 1);
        }
    }
}

}  // namespace implementation
}  // namespace device
}  // namespace camera
}  // namespace hardware
}  // namespace android
