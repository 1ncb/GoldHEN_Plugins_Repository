// simplevolumecontroller: In-game audio volume control via controller combo.
//
// Hold R3 and press D-Pad Up / D-Pad Down to raise / lower the game's audio
// output volume in 10% steps (0% - 100%). A notification shows the current
// level after every change, and a startup notification confirms the plugin
// is active a few seconds after boot.
//
// Implementation notes (matching the conventions of this repository):
// - Notifications go through Notify()/NotifyStatic() from
//   common/plugin_common.c (compiled and linked by this plugin's Makefile).
//   They send a plain, non-blocking sceKernelSendNotificationRequest.
//   Never load libSceSysUtil.sprx / call sceSysUtilSendSystemNotification-
//   WithParams from inside a hooked game thread: sceAudioOutOpen runs on the
//   game's boot/audio thread, and loading a module there deadlocks boot
//   before the first frame is presented (black screen).
// - No notification is sent from module_start() or sceAudioOutOpen_hook().
//   The startup confirmation runs on a detached pthread created in
//   module_start() that sleeps ~5 seconds, so the game is fully booted by
//   the time it fires.
// - Both scePadRead and scePadReadState are hooked with HOOK32 (5-byte
//   detours, same as gamepad_helper), because games poll the pad through
//   either entry point (Dark Souls II uses scePadReadState).
// - sceAudioOutSetVolume takes raw levels 0..0x8000
//   (ORBIS_AUDIO_OUT_VOLUME_0DB = 32768), so percent maps to
//   percent * 32768 / 100.

#include <Common.h>
#include <orbis/AudioOut.h>
#include <orbis/Pad.h>

// Shared notification helpers from common/plugin_common.c, which the
// Makefile builds and links into this plugin.
void NotifyStatic(const char *IconUri, const char *text);
void Notify(const char *IconUri, const char *FMT, ...);

#define TEX_ICON_SYSTEM "cxml://psnotification/tex_icon_system"
#define PLUGIN_NAME "simplevolumecontroller"

// ------------------------------------------------------------------ hooks ---

typedef int32_t (*sceAudioOutOpen_t)(OrbisUserServiceUserId UserId,
                                     enum OrbisAudioOutPort PortType,
                                     int32_t Index, uint32_t Length,
                                     uint32_t SampleRate, uint32_t ParamType);
typedef int32_t (*sceAudioOutClose_t)(int32_t Handle);
typedef int32_t (*scePadRead_t)(int32_t Handle, OrbisPadData *pData,
                                int32_t Num);
typedef int32_t (*scePadReadState_t)(int32_t Handle, OrbisPadData *pData);

HOOK_INIT(sceAudioOutOpen);
HOOK_INIT(sceAudioOutClose);
HOOK_INIT(scePadRead);
HOOK_INIT(scePadReadState);

// ------------------------------------------------------------------ state ---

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

static OrbisPthreadMutex g_lock;
static int32_t g_handles[MAX_TRACKED_HANDLES];
static int g_handle_count = 0;
static int g_volume_percent = VOLUME_MAX;
static int g_hold_polls = 0;
static volatile int g_running = 0;

// ------------------------------------------------------ volume management ---

static int32_t percent_to_raw(int percent) {
    return (int32_t)((percent * VOLUME_MAX_RAW) / 100);
}

static void apply_volume_to_handle(int32_t handle, int percent) {
    int32_t vol[8];
    int32_t raw = percent_to_raw(percent);
    for (int i = 0; i < 8; i++) {
        vol[i] = raw;
    }
    sceAudioOutSetVolume(handle,
                         SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH,
                         vol);
}

static void apply_volume_all(int percent) {
    int32_t snapshot[MAX_TRACKED_HANDLES];
    int count;

    scePthreadMutexLock(&g_lock);
    count = g_handle_count;
    for (int i = 0; i < count; i++) {
        snapshot[i] = g_handles[i];
    }
    scePthreadMutexUnlock(&g_lock);

    for (int i = 0; i < count; i++) {
        apply_volume_to_handle(snapshot[i], percent);
    }
}

static void track_handle(int32_t handle) {
    int percent;

    scePthreadMutexLock(&g_lock);
    int exists = 0;
    for (int i = 0; i < g_handle_count; i++) {
        if (g_handles[i] == handle) {
            exists = 1;
            break;
        }
    }
    if (!exists && g_handle_count < MAX_TRACKED_HANDLES) {
        g_handles[g_handle_count++] = handle;
    }
    percent = g_volume_percent;
    scePthreadMutexUnlock(&g_lock);

    // A new handle inherits the current volume level, but only touch it when
    // the user actually changed something (100% is the game's own default).
    if (percent != VOLUME_MAX) {
        apply_volume_to_handle(handle, percent);
    }
}

static void untrack_handle(int32_t handle) {
    scePthreadMutexLock(&g_lock);
    for (int i = 0; i < g_handle_count; i++) {
        if (g_handles[i] == handle) {
            g_handles[i] = g_handles[--g_handle_count];
            break;
        }
    }
    scePthreadMutexUnlock(&g_lock);
}

// -------------------------------------------------------------- pad combo ---

static void notify_volume(int percent) {
    Notify(TEX_ICON_SYSTEM, "Volume: %d%%", percent);
}

static void process_pad_buttons(uint32_t buttons) {
    int up_combo = (buttons & ORBIS_PAD_BUTTON_R3) && (buttons & ORBIS_PAD_BUTTON_UP);
    int down_combo = (buttons & ORBIS_PAD_BUTTON_R3) && (buttons & ORBIS_PAD_BUTTON_DOWN);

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

    int percent = g_volume_percent;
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
    klog("[%s] volume set to %d%%\n", PLUGIN_NAME, percent);
    notify_volume(percent);
}

// ------------------------------------------------------------------ hooks ---

static int32_t sceAudioOutOpen_hook(OrbisUserServiceUserId UserId,
                                    enum OrbisAudioOutPort PortType,
                                    int32_t Index, uint32_t Length,
                                    uint32_t SampleRate, uint32_t ParamType) {
    int32_t handle = HOOK_CONTINUE(sceAudioOutOpen, sceAudioOutOpen_t, UserId,
                                   PortType, Index, Length, SampleRate,
                                   ParamType);
    if (handle >= 0) {
        klog("[%s] sceAudioOutOpen -> handle %d (port %d)\n", PLUGIN_NAME,
             handle, (int)PortType);
        track_handle(handle);
    }
    return handle;
}

static int32_t sceAudioOutClose_hook(int32_t Handle) {
    untrack_handle(Handle);
    return HOOK_CONTINUE(sceAudioOutClose, sceAudioOutClose_t, Handle);
}

static int32_t scePadRead_hook(int32_t Handle, OrbisPadData *pData, int32_t Num) {
    int32_t ret = HOOK_CONTINUE(scePadRead, scePadRead_t, Handle, pData, Num);
    if (ret > 0 && pData != NULL) {
        // scePadRead fills an array of samples; the last one is the newest.
        process_pad_buttons(pData[ret - 1].buttons);
    }
    return ret;
}

static int32_t scePadReadState_hook(int32_t Handle, OrbisPadData *pData) {
    int32_t ret = HOOK_CONTINUE(scePadReadState, scePadReadState_t, Handle, pData);
    if (ret == 0 && pData != NULL) {
        process_pad_buttons(pData->buttons);
    }
    return ret;
}

// ------------------------------------------------------ startup notifier ---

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

// ------------------------------------------------------------ entry points ---

// Entry points invoked by the GoldHEN SDK CRT (crtprx.c: _init -> module_start,
// _fini -> module_stop). plugin_load/plugin_unload are intentionally omitted.

int32_t module_start(size_t argc, const void *args) {
    (void)argc;
    (void)args;

    klog("[%s] module_start\n", PLUGIN_NAME);

    if (scePthreadMutexInit(&g_lock, NULL, "svc_lock") != 0) {
        klog("[%s] failed to init mutex\n", PLUGIN_NAME);
        return -1;
    }

    g_handle_count = 0;
    g_hold_polls = 0;
    g_volume_percent = VOLUME_MAX;
    g_running = 1;

    // 5-byte detours, same convention as gamepad_helper / force_1080p_display.
    HOOK32(sceAudioOutOpen);
    HOOK32(sceAudioOutClose);
    HOOK32(scePadRead);
    HOOK32(scePadReadState);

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

int32_t module_stop(size_t argc, const void *args) {
    (void)argc;
    (void)args;

    g_running = 0;

    // Hand the game its original volume back through the real (unhooked)
    // sceAudioOutSetVolume before removing the hooks.
    g_volume_percent = VOLUME_MAX;
    apply_volume_all(VOLUME_MAX);

    UNHOOK(scePadReadState);
    UNHOOK(scePadRead);
    UNHOOK(sceAudioOutClose);
    UNHOOK(sceAudioOutOpen);

    klog("[%s] module_stop\n", PLUGIN_NAME);
    return 0;
}
