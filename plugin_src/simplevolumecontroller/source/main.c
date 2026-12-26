// simplevolumecontroller: In-game audio volume control via controller combo.
//
// Hold R3 and press D-Pad Up / D-Pad Down to raise / lower the game's audio
// output volume in 10% steps (0% - 100%). A notification shows the current
// level after every change, and a startup notification confirms the plugin
// is active a few seconds after boot.
//
// Design notes, matching the working plugins in this repository
// (gamepad_helper, button_swap, plugin_template):
// - Entry points are plugin_load()/plugin_unload() with default visibility,
//   exactly like every other plugin here; module_start()/module_stop() are
//   empty stubs (GoldHEN dlsym()s plugin_load, and crt/crtprx.c in the
//   GoldHEN Plugin SDK wires _init/_fini to the module_* stubs).
// - Pad hooking is installed exactly like gamepad_helper: HOOK32 detour on
//   the public scePadRead/scePadReadState symbols, but the hook bodies call
//   the Ext variants (scePadReadExt/scePadReadStateExt) as the "real"
//   implementation instead of the Detour trampoline (HOOK_CONTINUE). The
//   5-byte trampoline is not reliable for these two firmware functions and
//   executing it kills the first game thread that calls them, which is what
//   black-screened Dark Souls II after the startup notification fired.
// - scePadReadExt/scePadReadStateExt are byte-patched (xor ecx/edx) to
//   behave like the plain functions, exactly as gamepad_helper does, so the
//   game keeps receiving data in the plain ScePadData layout.
// - libScePad.sprx / libSceAudioOut.sprx are preloaded via
//   sys_dynlib_load_prx (same pattern as gamepad_helper) so the detour
//   targets resolve even when plugin_load runs before the game loads them.
// - Notifications use Notify()/NotifyStatic() from common/plugin_common.c
//   (plain, non-blocking sceKernelSendNotificationRequest). Never load
//   libSceSysUtil.sprx or do any other blocking work from inside a hooked
//   game thread.
// - The startup notification runs on a detached pthread created in
//   plugin_load() that sleeps ~5 seconds, so it never touches the game's
//   boot path.
// - sceAudioOutSetVolume takes raw levels 0..0x8000
//   (ORBIS_AUDIO_OUT_VOLUME_0DB = 32768), so percent maps to
//   percent * 32768 / 100.
// - No mutex is held inside any hook: the audio handle list is a small,
//   race-tolerant int array (stale or duplicate handles only cause a
//   harmless error return from sceAudioOutSetVolume), so no game thread can
//   ever block on plugin state.

#include <Common.h>          // GH SDK: klog, HOOK*/Detour, sys_dynlib_*, scePthread*, libkernel
#include <Patcher.h>         // GH SDK: raw 5-byte patches for the Ext read functions
#include <orbis/AudioOut.h>  // sceAudioOutOpen/Close/SetVolume
#include <stdbool.h>

// Shared notification helpers from common/plugin_common.c, which the
// Makefile builds and links into this plugin.
void NotifyStatic(const char *IconUri, const char *text);
void Notify(const char *IconUri, const char *FMT, ...);

#define TEX_ICON_SYSTEM "cxml://psnotification/tex_icon_system"
#define PLUGIN_NAME "simplevolumecontroller"

// ------------------------------------------------------------------ pad ---
// Mirrors plugin_src/gamepad_helper/include/pad.h (proven against firmware).

typedef enum ScePadButtonDataOffset {
    SCE_PAD_BUTTON_L3 = 0x00000002,
    SCE_PAD_BUTTON_R3 = 0x00000004,
    SCE_PAD_BUTTON_OPTIONS = 0x00000008,
    SCE_PAD_BUTTON_UP = 0x00000010,
    SCE_PAD_BUTTON_RIGHT = 0x00000020,
    SCE_PAD_BUTTON_DOWN = 0x00000040,
    SCE_PAD_BUTTON_LEFT = 0x00000080,
    SCE_PAD_BUTTON_TRIANGLE = 0x00001000,
    SCE_PAD_BUTTON_CIRCLE = 0x00002000,
    SCE_PAD_BUTTON_CROSS = 0x00004000,
    SCE_PAD_BUTTON_SQUARE = 0x00008000,
} ScePadButtonDataOffset;

typedef struct ScePadAnalogStick {
    uint8_t x;
    uint8_t y;
} ScePadAnalogStick;

typedef struct ScePadAnalogButtons {
    uint8_t l2;
    uint8_t r2;
    uint8_t padding[2];
} ScePadAnalogButtons;

typedef struct SceFQuaternion {
    float x, y, z, w;
} SceFQuaternion;

typedef struct SceFVector3 {
    float x, y, z;
} SceFVector3;

typedef struct ScePadTouch {
    uint16_t x;
    uint16_t y;
    uint8_t id;
    uint8_t reserve[3];
} ScePadTouch;

typedef struct ScePadTouchData {
    uint8_t touchNum;
    uint8_t reserve[3];
    uint32_t reserve1;
    ScePadTouch touch[2];
} ScePadTouchData;

typedef struct ScePadExtensionUnitData {
    uint32_t extensionUnitId;
    uint8_t reserve[1];
    uint8_t dataLength;
    uint8_t data[10];
} ScePadExtensionUnitData;

typedef struct ScePadData {
    uint32_t buttons;
    ScePadAnalogStick leftStick;
    ScePadAnalogStick rightStick;
    ScePadAnalogButtons analogButtons;
    SceFQuaternion orientation;
    SceFVector3 acceleration;
    SceFVector3 angularVelocity;
    ScePadTouchData touchData;
    bool connected;
    uint64_t timestamp;
    ScePadExtensionUnitData extensionUnitData;
    uint8_t connectedCount;
    uint8_t reserve[2];
    uint8_t deviceUniqueDataLen;
    uint8_t deviceUniqueData[12];
} ScePadData;

int scePadRead(int32_t handle, ScePadData *pData, int32_t num);
int scePadReadState(int32_t handle, ScePadData *pData);
int scePadReadExt(int32_t handle, ScePadData *pData, int32_t num);
int scePadReadStateExt(int32_t handle, ScePadData *pData);

// ----------------------------------------------------------------- hooks --

typedef int32_t (*sceAudioOutOpen_t)(OrbisUserServiceUserId UserId,
                                     enum OrbisAudioOutPort PortType,
                                     int32_t Index, uint32_t Length,
                                     uint32_t SampleRate, uint32_t ParamType);
typedef int32_t (*sceAudioOutClose_t)(int32_t Handle);

HOOK_INIT(sceAudioOutOpen);
HOOK_INIT(sceAudioOutClose);
HOOK_INIT(scePadRead);
HOOK_INIT(scePadReadState);

// ----------------------------------------------------------------- state --

#define MAX_TRACKED_HANDLES 32
#define VOLUME_STEP 10
#define VOLUME_MIN 0
#define VOLUME_MAX 100
#define VOLUME_MAX_RAW 0x8000 // ORBIS_AUDIO_OUT_VOLUME_0DB = 32768

#define SCE_AUDIO_VOLUME_FLAG_L_CH 0x0001
#define SCE_AUDIO_VOLUME_FLAG_R_CH 0x0002

// Hold-to-repeat tuning, counted in pad polls (~60 Hz in most games).
#define REPEAT_DELAY_POLLS 45 // ~0.75 s until auto-repeat kicks in
#define REPEAT_RATE_POLLS 15  // one step every ~0.25 s while held

static Patcher *g_padReadExtPatcher = NULL;
static Patcher *g_padReadStateExtPatcher = NULL;
static int32_t g_handles[MAX_TRACKED_HANDLES];
static volatile int g_handle_count = 0;
static volatile int g_volume_percent = VOLUME_MAX;
static volatile int g_hold_polls = 0;
static volatile int g_running = 0;

// ------------------------------------------------------ volume management --

static int32_t percent_to_raw(int32_t percent) {
    return (int32_t)((percent * VOLUME_MAX_RAW) / 100);
}

static void apply_volume_to_handle(int32_t handle, int32_t percent) {
    int32_t vol[8];
    int32_t raw = percent_to_raw(percent);
    for (int i = 0; i < 8; i++) {
        vol[i] = raw;
    }
    sceAudioOutSetVolume(handle,
                         SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH,
                         vol);
}

static void apply_volume_all(int32_t percent) {
    int32_t snapshot[MAX_TRACKED_HANDLES];
    int count = g_handle_count;
    if (count > MAX_TRACKED_HANDLES) {
        count = MAX_TRACKED_HANDLES;
    }
    for (int i = 0; i < count; i++) {
        snapshot[i] = g_handles[i];
    }
    for (int i = 0; i < count; i++) {
        apply_volume_to_handle(snapshot[i], percent);
    }
}

static void track_handle(int32_t handle) {
    int count = g_handle_count;
    if (count >= MAX_TRACKED_HANDLES) {
        return;
    }
    for (int i = 0; i < count; i++) {
        if (g_handles[i] == handle) {
            return; // already tracked
        }
    }
    g_handles[count] = handle;
    g_handle_count = count + 1;
}

static void untrack_handle(int32_t handle) {
    int count = g_handle_count;
    for (int i = 0; i < count; i++) {
        if (g_handles[i] == handle) {
            g_handles[i] = g_handles[count - 1];
            g_handle_count = count - 1;
            return;
        }
    }
}

// -------------------------------------------------------------- pad combo --

static void notify_volume(int32_t percent) {
    Notify(TEX_ICON_SYSTEM, "Volume: %d%%", percent);
}

static void process_pad_buttons(uint32_t buttons) {
    if (!g_running) {
        return;
    }

    int up_combo = (buttons & SCE_PAD_BUTTON_R3) && (buttons & SCE_PAD_BUTTON_UP);
    int down_combo = (buttons & SCE_PAD_BUTTON_R3) && (buttons & SCE_PAD_BUTTON_DOWN);

    if (!up_combo && !down_combo) {
        g_hold_polls = 0;
        return;
    }
    if (up_combo && down_combo) {
        return; // contradictory input, ignore this poll
    }

    g_hold_polls++;

    int step_now = 0;
    if (g_hold_polls == 1) {
        step_now = 1; // fresh press
    } else if (g_hold_polls > REPEAT_DELAY_POLLS &&
               ((g_hold_polls - REPEAT_DELAY_POLLS) % REPEAT_RATE_POLLS) == 0) {
        step_now = 1; // auto-repeat while held
    }
    if (!step_now) {
        return;
    }

    int32_t percent = g_volume_percent;
    if (up_combo) {
        percent += VOLUME_STEP;
        if (percent > VOLUME_MAX) {
            percent = VOLUME_MAX;
        }
    } else {
        percent -= VOLUME_STEP;
        if (percent < VOLUME_MIN) {
            percent = VOLUME_MIN;
        }
    }

    if (percent == g_volume_percent) {
        // Pinned at 0% or 100%: tell the user once per press, not on repeat.
        if (g_hold_polls == 1) {
            notify_volume(percent);
        }
        return;
    }

    g_volume_percent = percent;
    apply_volume_all(percent);
    notify_volume(percent);
}

// ------------------------------------------------------------------ hooks --

static int32_t sceAudioOutOpen_hook(OrbisUserServiceUserId UserId,
                                    enum OrbisAudioOutPort PortType,
                                    int32_t Index, uint32_t Length,
                                    uint32_t SampleRate, uint32_t ParamType) {
    int32_t handle = HOOK_CONTINUE(sceAudioOutOpen, sceAudioOutOpen_t, UserId,
                                   PortType, Index, Length, SampleRate,
                                   ParamType);
    if (handle >= 0) {
        track_handle(handle);
    }
    return handle;
}

static int32_t sceAudioOutClose_hook(int32_t Handle) {
    untrack_handle(Handle);
    return HOOK_CONTINUE(sceAudioOutClose, sceAudioOutClose_t, Handle);
}

// Pad hooks call the (byte-patched) Ext variants as the real implementation,
// never the Detour trampoline. This is the exact pattern gamepad_helper
// ships with; the trampoline killed Dark Souls II's input thread.

static int32_t scePadRead_hook(int32_t Handle, ScePadData *pData, int32_t Num) {
    int32_t ret = scePadReadExt(Handle, pData, Num);
    if (ret > 0 && pData != NULL) {
        // scePadRead fills an array of samples; the last one is the newest.
        process_pad_buttons(pData[ret - 1].buttons);
    }
    return ret;
}

static int32_t scePadReadState_hook(int32_t Handle, ScePadData *pData) {
    int32_t ret = scePadReadStateExt(Handle, pData);
    if (ret == 0 && pData != NULL) {
        process_pad_buttons(pData->buttons);
    }
    return ret;
}

// ------------------------------------------------------ startup notifier --

static void *startup_notify_thread(void *arg) {
    (void)arg;
    // Let the game finish booting before showing anything. The notification
    // request itself is non-blocking and safe from any thread, but firing it
    // while the game is still starting up interferes with boot.
    sceKernelSleep(5);
    if (g_running) {
        NotifyStatic(TEX_ICON_SYSTEM,
                     "Volume Controller ready: hold R3 + Up/Down");
    }
    return NULL;
}

// ------------------------------------------------------------ entry points --

__attribute__((visibility("default"))) const char *g_pluginName = PLUGIN_NAME;
__attribute__((visibility("default"))) const char *g_pluginDesc =
    "In-game volume control (R3 + D-Pad Up/Down)";
__attribute__((visibility("default"))) const char *g_pluginAuth = "1ncb";
__attribute__((visibility("default"))) uint32_t g_pluginVersion = 0x00000100;

int32_t plugin_load(int32_t argc, const char *argv[]) {
    (void)argc;
    (void)argv;

    klog("[%s] plugin_load\n", PLUGIN_NAME);

    // Preload the modules we hook (same pattern as gamepad_helper) so the
    // detour targets resolve even when plugin_load runs before the game has
    // loaded them itself. Loading an already loaded module just bumps its
    // refcount.
    const char *sandbox = sceKernelGetFsSandboxRandomWord();
    if (sandbox != NULL) {
        char module_path[256];
        int mod_handle = 0;
        snprintf(module_path, sizeof(module_path),
                 "/%s/common/lib/libScePad.sprx", sandbox);
        sys_dynlib_load_prx(module_path, &mod_handle);
        mod_handle = 0;
        snprintf(module_path, sizeof(module_path),
                 "/%s/common/lib/libSceAudioOut.sprx", sandbox);
        sys_dynlib_load_prx(module_path, &mod_handle);
    }

    // Force the Ext read functions into plain-read mode by zeroing their
    // extra argument register, exactly like gamepad_helper. The pad hooks
    // below then call the Ext variants as untouched "real" implementations.
    g_padReadExtPatcher = (Patcher *)malloc(sizeof(Patcher));
    g_padReadStateExtPatcher = (Patcher *)malloc(sizeof(Patcher));
    if (g_padReadExtPatcher == NULL || g_padReadStateExtPatcher == NULL) {
        klog("[%s] failed to allocate patchers\n", PLUGIN_NAME);
        return -1;
    }
    Patcher_Construct(g_padReadExtPatcher);
    Patcher_Construct(g_padReadStateExtPatcher);
    uint8_t xor_ecx_ecx[5] = {0x31, 0xC9, 0x90, 0x90, 0x90}; // xor ecx, ecx; nop*3
    uint8_t xor_edx_edx[5] = {0x31, 0xD2, 0x90, 0x90, 0x90}; // xor edx, edx; nop*3
    Patcher_Install_Patch(g_padReadExtPatcher, (uint64_t)scePadReadExt,
                          xor_ecx_ecx, sizeof(xor_ecx_ecx));
    Patcher_Install_Patch(g_padReadStateExtPatcher, (uint64_t)scePadReadStateExt,
                          xor_edx_edx, sizeof(xor_edx_edx));

    // 5-byte detours on the public symbols. Pad hook bodies call the Ext
    // functions; the audio out hooks are plain pass-throughs (HOOK_CONTINUE)
    // and are safe: the game reaches its first frame with them installed
    // (verified on Dark Souls II).
    HOOK32(scePadRead);
    HOOK32(scePadReadState);
    HOOK32(sceAudioOutOpen);
    HOOK32(sceAudioOutClose);

    g_running = 1;

    OrbisPthread thread;
    if (scePthreadCreate(&thread, NULL, startup_notify_thread, NULL,
                         "svc_boot_notify") == 0) {
        scePthreadDetach(thread);
    } else {
        klog("[%s] failed to create startup notify thread\n", PLUGIN_NAME);
    }

    klog("[%s] hooks installed\n", PLUGIN_NAME);
    return 0;
}

int32_t plugin_unload(int32_t argc, const char *argv[]) {
    (void)argc;
    (void)argv;

    g_running = 0;

    // Hand the game its original (full) volume back before restoring the
    // original code bytes.
    apply_volume_all(VOLUME_MAX);

    UNHOOK(scePadReadState);
    UNHOOK(scePadRead);
    UNHOOK(sceAudioOutClose);
    UNHOOK(sceAudioOutOpen);

    if (g_padReadExtPatcher != NULL) {
        Patcher_Destroy(g_padReadExtPatcher);
        free(g_padReadExtPatcher);
        g_padReadExtPatcher = NULL;
    }
    if (g_padReadStateExtPatcher != NULL) {
        Patcher_Destroy(g_padReadStateExtPatcher);
        free(g_padReadStateExtPatcher);
        g_padReadStateExtPatcher = NULL;
    }

    klog("[%s] plugin_unload\n", PLUGIN_NAME);
    return 0;
}

// Entry points invoked by the GoldHEN SDK CRT (crtprx.c: _init -> module_start,
// _fini -> module_stop). All real work happens in plugin_load/plugin_unload,
// which GoldHEN resolves by dlsym() - same as every other plugin here.

int32_t module_start(size_t argc, const void *args) {
    (void)argc;
    (void)args;
    return 0;
}

int32_t module_stop(size_t argc, const void *args) {
    (void)argc;
    (void)args;
    return 0;
}
