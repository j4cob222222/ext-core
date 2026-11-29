// SPDX-FileCopyrightText: Copyright 2026 Lemon-Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The add-on's entry point: the launcher loads this library in a process of its own (System.load) and calls the functions below
// (hernandez.kiwinative.kiwi.plugin.ExtNative). No Java class of this project is used: input goes to the always-assigned virtual
// gamepad and the touch screen, the surface is the launcher's, and the title runs on this library's own threads.

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <android/native_window_jni.h>
#include <jni.h>

#include "common/android/id_cache.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "jni/android_settings.h"
#include "core/crypto/key_manager.h"
#include "input_common/drivers/virtual_gamepad.h"
#include "input_common/main.h"
#include "jni/native.h"

namespace {

constexpr jint kAbiVersion = 1;
constexpr jint kKey = 0;
constexpr jint kAxis = 1;
constexpr jint kTouch = 2;

std::mutex g_mutex;
std::condition_variable g_surface_cv;
std::thread g_thread;
bool g_stop = false;
bool g_has_surface = false;
std::atomic<bool> g_booted{false};

// Sticks: Android's y grows downwards, the emulator's up.
float g_stick[2][2]{};

using Button = InputCommon::VirtualGamepad::VirtualButton;

InputCommon::VirtualGamepad* Pad() {
    return EmulationSession::GetInstance().GetInputSubsystem().GetVirtualGamepad();
}

bool MapKey(jint code, Button& out) {
    switch (code) {
    case 96: out = Button::ButtonB; return true;        // BUTTON_A (south) is the console's B
    case 97: out = Button::ButtonA; return true;        // BUTTON_B (east) is the console's A
    case 99: out = Button::ButtonY; return true;        // BUTTON_X (west)
    case 100: out = Button::ButtonX; return true;       // BUTTON_Y (north)
    case 102: out = Button::TriggerL; return true;      // BUTTON_L1
    case 103: out = Button::TriggerR; return true;      // BUTTON_R1
    case 104: out = Button::TriggerZL; return true;     // BUTTON_L2
    case 105: out = Button::TriggerZR; return true;     // BUTTON_R2
    case 106: out = Button::StickL; return true;        // BUTTON_THUMBL
    case 107: out = Button::StickR; return true;        // BUTTON_THUMBR
    case 108: out = Button::ButtonPlus; return true;    // BUTTON_START
    case 109: out = Button::ButtonMinus; return true;   // BUTTON_SELECT
    case 110: out = Button::ButtonHome; return true;    // BUTTON_MODE
    case 19: out = Button::ButtonUp; return true;       // DPAD_UP
    case 20: out = Button::ButtonDown; return true;     // DPAD_DOWN
    case 21: out = Button::ButtonLeft; return true;     // DPAD_LEFT
    case 22: out = Button::ButtonRight; return true;    // DPAD_RIGHT
    default: return false;
    }
}

void SetStick(int stick) {
    Pad()->SetStickPosition(0, static_cast<InputCommon::VirtualGamepad::VirtualStick>(stick), g_stick[stick][0],
                            -g_stick[stick][1]);
}

// A match list crosses as long[] pairs [address, value, address, value, ...], the value's 32 bits (sign-extended): the launcher's Memory search card
// (kiwi.memsearch.MemSearchCard) reads them, and sends a candidate list back the same way for a refine.
jlongArray Pairs(JNIEnv* env, const std::vector<Core::MemorySearch::Match>& matches) {
    std::vector<jlong> flat(matches.size() * 2);
    for (size_t i = 0; i < matches.size(); i++) {
        flat[i * 2] = static_cast<jlong>(matches[i].address);
        flat[i * 2 + 1] = static_cast<jlong>(matches[i].value);
    }
    jlongArray array = env->NewLongArray(static_cast<jsize>(flat.size()));
    if (array != nullptr && !flat.empty()) {
        env->SetLongArrayRegion(array, 0, static_cast<jsize>(flat.size()), flat.data());
    }
    return array;
}

std::vector<Core::MemorySearch::Match> Candidates(JNIEnv* env, jlongArray array) {
    std::vector<Core::MemorySearch::Match> out;
    const jsize length = array != nullptr ? env->GetArrayLength(array) : 0;
    if (length <= 0 || length % 2 != 0) {
        return out;
    }
    std::vector<jlong> flat(static_cast<size_t>(length));
    env->GetLongArrayRegion(array, 0, length, flat.data());
    out.reserve(flat.size() / 2);
    for (size_t i = 0; i < flat.size(); i += 2) {
        out.push_back({.address = static_cast<u64>(flat[i]), .value = static_cast<s32>(flat[i + 1])});
    }
    return out;
}

void Run(std::string path) {
    {
        std::unique_lock lock{g_mutex};
        g_surface_cv.wait(lock, [] { return g_has_surface || g_stop; });
        if (g_stop) {
            return;
        }
    }
    auto& session = EmulationSession::GetInstance();
    const auto result = session.InitializeEmulation(path, 0, false);
    if (result != Core::SystemResultStatus::Success) {
        LOG_CRITICAL(Frontend, "the title did not start: {}", static_cast<int>(result));
        session.ShutdownEmulation();
        return;
    }
    session.RunEmulation();
    session.ShutdownEmulation();
}

} // namespace

extern "C" {

// Loading the library hands the JavaVM to the code that attaches its own threads (the vibration thread of the Android input driver starts at once and needs it);
// none of this project's Java classes are looked up
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    Common::Android::SetJavaVm(vm);
    return JNI_VERSION_1_6;
}

JNIEXPORT jint JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_abiVersion(JNIEnv*, jclass) {
    return kAbiVersion;
}

JNIEXPORT jboolean JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_boot(JNIEnv* env, jclass, jstring j_game,
                                                                                jstring j_save, jstring j_data) {
    if (g_booted.exchange(true)) {
        return JNI_FALSE;
    }
    const auto text = [env](jstring s) {
        const char* c = env->GetStringUTFChars(s, nullptr);
        std::string out = c ? c : "";
        if (c) {
            env->ReleaseStringUTFChars(s, c);
        }
        return out;
    };
    const std::string game = text(j_game), save = text(j_save), data = text(j_data);
    if (game.empty() || data.empty()) {
        g_booted = false;
        return JNI_FALSE;
    }
    // Its own folders: keys, configuration and the system files under data, the title's save under save.
    Common::FS::SetAppDirectory(data);
    Common::FS::SetEdenPath(Common::FS::EdenPath::NANDDir, std::filesystem::path{save} / "nand");
    Common::FS::SetEdenPath(Common::FS::EdenPath::SDMCDir, std::filesystem::path{save} / "sdmc");
    auto& session = EmulationSession::GetInstance();
    session.System().Initialize();
    session.InitializeSystem(false);
    Core::Crypto::KeyManager::Instance().ReloadKeys();
    {
        std::scoped_lock lock{g_mutex};
        g_stop = false;
        g_has_surface = false;
    }
    g_thread = std::thread(Run, game);
    return JNI_TRUE;
}

JNIEXPORT void JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_setSurface(JNIEnv* env, jclass, jobject surface,
                                                                                  jint, jint) {
    auto& session = EmulationSession::GetInstance();
    if (surface == nullptr) {
        if (auto* window = session.NativeWindow(); window) {
            ANativeWindow_release(window);
        }
        session.SetNativeWindow(nullptr);
        return;
    }
    session.SetNativeWindow(ANativeWindow_fromSurface(env, surface));
    session.SurfaceChanged();
    {
        std::scoped_lock lock{g_mutex};
        g_has_surface = true;
    }
    g_surface_cv.notify_all();
}

JNIEXPORT void JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_input(JNIEnv*, jclass, jint kind, jint, jint code,
                                                                             jint value, jfloat x, jfloat y) {
    auto& session = EmulationSession::GetInstance();
    if (!session.IsRunning()) {
        return;
    }
    if (kind == kKey) {
        Button b;
        if (MapKey(code, b)) {
            Pad()->SetButtonState(0, b, value != 0);
        }
    } else if (kind == kAxis) {
        switch (code) {
        case 0: g_stick[0][0] = x; SetStick(0); break;    // AXIS_X
        case 1: g_stick[0][1] = x; SetStick(0); break;    // AXIS_Y
        case 11: g_stick[1][0] = x; SetStick(1); break;   // AXIS_Z
        case 14: g_stick[1][1] = x; SetStick(1); break;   // AXIS_RZ
        case 15:                                          // AXIS_HAT_X
            Pad()->SetButtonState(0, Button::ButtonLeft, x < -0.5f);
            Pad()->SetButtonState(0, Button::ButtonRight, x > 0.5f);
            break;
        case 16:                                          // AXIS_HAT_Y
            Pad()->SetButtonState(0, Button::ButtonUp, x < -0.5f);
            Pad()->SetButtonState(0, Button::ButtonDown, x > 0.5f);
            break;
        case 17:                                          // AXIS_LTRIGGER
        case 23: Pad()->SetButtonState(0, Button::TriggerZL, x > 0.5f); break;   // AXIS_BRAKE
        case 18:                                          // AXIS_RTRIGGER
        case 22: Pad()->SetButtonState(0, Button::TriggerZR, x > 0.5f); break;   // AXIS_GAS
        default: break;
        }
    } else if (kind == kTouch) {
        auto& window = session.Window();
        if (value == 0) {
            window.OnTouchPressed(code, x, y);
        } else if (value == 1) {
            window.OnTouchReleased(code);
        } else {
            window.OnTouchMoved(code, x, y);
        }
    }
}

JNIEXPORT void JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_pause(JNIEnv*, jclass) {
    EmulationSession::GetInstance().PauseEmulation();
}

JNIEXPORT void JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_resume(JNIEnv*, jclass) {
    EmulationSession::GetInstance().UnPauseEmulation();
}

JNIEXPORT void JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_shutdown(JNIEnv*, jclass) {
    {
        std::scoped_lock lock{g_mutex};
        g_stop = true;
    }
    g_surface_cv.notify_all();
    auto& session = EmulationSession::GetInstance();
    if (session.IsRunning()) {
        session.HaltEmulation();
    }
    if (g_thread.joinable()) {
        g_thread.join();
    }
    g_booted = false;
}

// Quick save and load (the launcher's Save and Load buttons over the title). They wait for a moment the game can be loaded back from, so they are called off the main
// thread. quickSave: 1 saved, 0 failed, 2 no safe moment, 3 no space; quickLoad: 1 loaded, 0 nothing to load, 2 changed since, 3 no safe moment, 4 game still loading,
// 5 nothing saved in this run, 6 the game moved past the save; quickSlots: how many saves are kept (also how the launcher asks whether this library has them).
JNIEXPORT jint JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_quickSave(JNIEnv*, jclass) {
    return static_cast<jint>(EmulationSession::GetInstance().QuickSaveState());
}

JNIEXPORT jint JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_quickLoad(JNIEnv*, jclass) {
    return static_cast<jint>(EmulationSession::GetInstance().QuickLoadState(0));
}

JNIEXPORT jint JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_quickSlots(JNIEnv*, jclass) {
    return static_cast<jint>(EmulationSession::GetInstance().QuickSaveSlots().size());
}

// The numbers the launcher's panel shows over the title: {system fps, the game's fps, frame time in seconds, emulation speed}, measured since the last call (call it about once
// a second). All zero while the title is not running. Also how the launcher asks whether this library has them.
JNIEXPORT jdoubleArray JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_perfStats(JNIEnv* env, jclass) {
    jdoubleArray out = env->NewDoubleArray(4);
    if (out && EmulationSession::GetInstance().IsRunning()) {
        const auto& r = EmulationSession::GetInstance().PerfStats();
        const double v[4] = {r.system_fps, r.average_game_fps, r.frametime, r.emulation_speed};
        env->SetDoubleArrayRegion(out, 0, 4, v);
    }
    return out;
}

// The GPU driver of the launcher's Settings (a custom driver such as Turnip), opened through adrenotools as the emulator's own app does it, before boot. Without this call
// the system's libvulkan.so is used (video_core/vulkan_common/vulkan_library.cpp).
JNIEXPORT void JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_setGpuDriver(JNIEnv* env, jclass, jstring j_hook, jstring j_dir, jstring j_name) {
    const auto text = [env](jstring s) {
        std::string out;
        if (s) {
            const char* c = env->GetStringUTFChars(s, nullptr);
            if (c) {
                out = c;
                env->ReleaseStringUTFChars(s, c);
            }
        }
        return out;
    };
    EmulationSession::GetInstance().InitializeGpuDriver(text(j_hook), text(j_dir), text(j_name), "");
}

// The launcher's Settings › Kiwi Core: lines "key=value" (a setting as config.ini stores it: a switch true or false, a choice its number), applied before boot
// through the registry every setting is in. A line of a setting this library does not have is skipped, so a newer launcher works with an older library.
// Returns how many settings were set.
JNIEXPORT jint JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_applySettings(JNIEnv* env, jclass, jstring j_lines) {
    if (!j_lines) {
        return 0;
    }
    const char* chars = env->GetStringUTFChars(j_lines, nullptr);
    const std::string lines = chars ? chars : "";
    if (chars) {
        env->ReleaseStringUTFChars(j_lines, chars);
    }
    jint applied = 0;
    std::size_t at = 0;
    while (at < lines.size()) {
        std::size_t end = lines.find('\n', at);
        if (end == std::string::npos) {
            end = lines.size();
        }
        const std::string line = lines.substr(at, end - at);
        at = end + 1;
        const auto eq = line.find('=');
        if (eq == std::string::npos || eq == 0) {
            continue;
        }
        const std::string key = line.substr(0, eq);
        Settings::BasicSetting* setting = nullptr;
        if (const auto found = Settings::values.linkage.by_key.find(key); found != Settings::values.linkage.by_key.end()) {
            setting = found->second;
        } else if (const auto android = AndroidSettings::values.linkage.by_key.find(key);
                   android != AndroidSettings::values.linkage.by_key.end()) {
            setting = android->second;   // the launcher-side ones: quick_save_slots, pipeline_worker_count
        }
        if (setting == nullptr) {
            LOG_WARNING(Frontend, "no setting {}", key);
            continue;
        }
        setting->LoadString(line.substr(eq + 1));
        ++applied;
    }
    return applied;
}

// Memory search (the launcher's kiwi.memsearch card): a value scanner over the title's heap, written for this library's own core/memory_search. Older
// libraries lack these; the launcher asks for them only after a call answers, so an older bundle simply has no Search tab. type: 0 integer, 1 float; cmp: 0
// increased, 1 decreased, 2 unchanged, -1 equal to the needle (refine only).
JNIEXPORT jlongArray JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_memSearch(JNIEnv* env, jclass, jint needle, jint type,
                                                                                    jfloat tolerance) {
    return Pairs(env, EmulationSession::GetInstance().CheatSearch(
                          static_cast<s32>(needle), static_cast<Core::MemorySearch::ValueType>(type), tolerance));
}

// The library does not say whether the snapshot fitted in memory (a failed one leaves nothing to compare), so this answers 0 and a comparison then lists nothing.
JNIEXPORT jint JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_memSnapshot(JNIEnv*, jclass) {
    EmulationSession::GetInstance().CheatTakeSnapshot();
    return 0;
}

JNIEXPORT jlongArray JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_memCompare(JNIEnv* env, jclass, jint cmp, jint type) {
    return Pairs(env, EmulationSession::GetInstance().CheatCompareSnapshot(
                          static_cast<Core::MemorySearch::Comparison>(cmp), static_cast<Core::MemorySearch::ValueType>(type)));
}

JNIEXPORT jlongArray JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_memRefine(JNIEnv* env, jclass, jlongArray candidates,
                                                                                    jint cmp, jint needle, jint type,
                                                                                    jfloat tolerance) {
    const auto list = Candidates(env, candidates);
    const std::optional<Core::MemorySearch::Comparison> comparison =
        cmp < 0 ? std::nullopt : std::make_optional(static_cast<Core::MemorySearch::Comparison>(cmp));
    return Pairs(env, EmulationSession::GetInstance().CheatRefine(
                          list, comparison, static_cast<s32>(needle), static_cast<Core::MemorySearch::ValueType>(type),
                          tolerance));
}

JNIEXPORT jboolean JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_memWrite(JNIEnv* env, jclass, jlong address,
                                                                                  jbyteArray value) {
    const jsize length = value != nullptr ? env->GetArrayLength(value) : 0;
    if (length <= 0) {
        return JNI_FALSE;
    }
    std::vector<u8> bytes(static_cast<size_t>(length));
    env->GetByteArrayRegion(value, 0, length, reinterpret_cast<jbyte*>(bytes.data()));
    return EmulationSession::GetInstance().CheatWrite(static_cast<u64>(address), bytes) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_memFreeze(JNIEnv*, jclass, jlong address, jint value) {
    EmulationSession::GetInstance().CheatSetFrozen(static_cast<u64>(address), static_cast<s32>(value));
}

JNIEXPORT void JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_memUnfreeze(JNIEnv*, jclass, jlong address) {
    EmulationSession::GetInstance().CheatClearFrozen(static_cast<u64>(address));
}

JNIEXPORT jlongArray JNICALL Java_hernandez_kiwinative_kiwi_plugin_ExtNative_memFrozen(JNIEnv* env, jclass) {
    return Pairs(env, EmulationSession::GetInstance().CheatGetFrozen());
}

} // extern "C"
