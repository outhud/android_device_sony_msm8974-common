/*
 * Copyright (C) 2013 Sony Mobile Communications AB
 * Copyright (C) 2014 The CyanogenMod Project
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// AIDL lights HAL for the msm8974 Sony devices. It drives the qpnp RGB LED the
// way liblights (lights.msm8974) did: a 16-step lut_pwm pattern per colour,
// step_duration for the period, rgb/sync_state + rgb/start_blink to run the
// three channels together.

#define LOG_TAG "android.hardware.light-service.sony"

#include <aidl/android/hardware/light/BnLights.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <mutex>
#include <string>
#include <vector>

using ::aidl::android::hardware::light::BnLights;
using ::aidl::android::hardware::light::FlashMode;
using ::aidl::android::hardware::light::HwLight;
using ::aidl::android::hardware::light::HwLightState;
using ::aidl::android::hardware::light::LightType;
using ::android::base::ReadFileToString;
using ::android::base::StringPrintf;
using ::android::base::WriteStringToFile;

namespace {

const std::string kBacklight = "/sys/class/leds/lcd-backlight/";
const std::string kRgb[3] = {
        "/sys/class/leds/led:rgb_red/",
        "/sys/class/leds/led:rgb_green/",
        "/sys/class/leds/led:rgb_blue/",
};
const std::string kSyncState = "/sys/class/leds/rgb/sync_state";
const std::string kStartBlink = "/sys/class/leds/rgb/start_blink";

constexpr int kPatternLen = 16;

bool writeInt(const std::string& path, int value) {
    if (!WriteStringToFile(std::to_string(value), path)) {
        PLOG(ERROR) << "write " << path;
        return false;
    }
    return true;
}

int readInt(const std::string& path, int fallback) {
    std::string s;
    if (!ReadFileToString(path, &s)) return fallback;
    int v = atoi(::android::base::Trim(s).c_str());
    return v > 0 ? v : fallback;
}

int rgbToBrightness(uint32_t color) {
    return ((77 * ((color >> 16) & 0xff)) + (150 * ((color >> 8) & 0xff)) + (29 * (color & 0xff))) >> 8;
}

// Pattern row i (0..15) lights i+1 of the 16 steps, centred; liblights' table.
bool patternStepOn(int index, int step) {
    int lit = index + 1;
    int start = (kPatternLen + 1 - lit) / 2;
    return step >= start && step < start + lit;
}

// Same arithmetic as liblights calc_pattern(): duty from on/off, step length
// so one lit run lasts about flashOnMs.
int calcPattern(int on, int off, int* duration) {
    int index = on * 15 / (on + off);
    *duration = on / (index + 1);
    return index;
}

class Lights : public BnLights {
  public:
    Lights() {
        // Highest priority first: what the LED shows is the first lit one.
        for (LightType t : {LightType::ATTENTION, LightType::NOTIFICATIONS, LightType::BATTERY,
                            LightType::BLUETOOTH}) {
            mShared.push_back({t, HwLightState{}});
        }
        int id = 0;
        mLights.push_back({id++, 0, LightType::BACKLIGHT});
        for (const auto& s : mShared) mLights.push_back({id++, 0, s.type});
    }

    ndk::ScopedAStatus setLightState(int32_t id, const HwLightState& state) override {
        if (id < 0 || id >= (int)mLights.size()) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }
        std::lock_guard<std::mutex> lock(mLock);
        LightType type = mLights[id].type;
        if (type == LightType::BACKLIGHT) {
            int max = readInt(kBacklight + "max_brightness", 255);
            writeInt(kBacklight + "brightness", rgbToBrightness(state.color) * max / 255);
            return ndk::ScopedAStatus::ok();
        }
        for (auto& s : mShared) {
            if (s.type == type) s.state = state;
        }
        updateRgb();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getLights(std::vector<HwLight>* lights) override {
        *lights = mLights;
        return ndk::ScopedAStatus::ok();
    }

  private:
    struct Shared {
        LightType type;
        HwLightState state;
    };

    void updateRgb() {
        const HwLightState* s = nullptr;
        for (const auto& sh : mShared) {
            if (sh.state.color & 0x00ffffff) {
                s = &sh.state;
                break;
            }
        }
        HwLightState off{};
        if (s == nullptr) s = &off;

        bool blink = s->flashMode != FlashMode::NONE && s->flashOnMs > 0 && s->flashOffMs > 0;
        int index = -1, duration = 0;
        if (blink) {
            writeInt(kSyncState, 1);
            index = calcPattern(s->flashOnMs, s->flashOffMs, &duration);
        } else {
            writeInt(kSyncState, 0);
        }

        uint32_t color = s->color;
        int channel[3] = {(int)((color >> 16) & 0xff), (int)((color >> 8) & 0xff), (int)(color & 0xff)};
        for (int c = 0; c < 3; c++) {
            int max = readInt(kRgb[c] + "max_brightness", 255);
            int scaled = channel[c] * max / 255;
            if (blink) {
                std::vector<std::string> values;
                for (int i = 0; i < kPatternLen; i++) {
                    values.push_back(std::to_string(patternStepOn(index, i) ? scaled : 0));
                }
                WriteStringToFile(::android::base::Join(values, ","), kRgb[c] + "lut_pwm");
                if (duration > 0) writeInt(kRgb[c] + "step_duration", duration);
            } else {
                writeInt(kRgb[c] + "brightness", scaled);
            }
        }
        if (blink) writeInt(kStartBlink, 1);
        LOG(DEBUG) << StringPrintf("rgb %06x %s", color & 0xffffff, blink ? "blink" : "solid");
    }

    std::mutex mLock;
    std::vector<HwLight> mLights;
    std::vector<Shared> mShared;
};

}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    std::shared_ptr<Lights> lights = ndk::SharedRefBase::make<Lights>();
    const std::string instance = std::string() + Lights::descriptor + "/default";
    CHECK(AServiceManager_addService(lights->asBinder().get(), instance.c_str()) == STATUS_OK);
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
