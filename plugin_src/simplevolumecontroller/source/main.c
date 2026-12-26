#include <orbis/libkernel.h>
#include "Common.h"
#include <orbis/AudioOut.h>
#include <orbis/Pad.h>

#define SCE_AUDIO_VOLUME_FLAG_L_CH 0x0001
#define SCE_AUDIO_VOLUME_FLAG_R_CH 0x0002

typedef int32_t (*sceAudioOutOpen_t)(OrbisUserServiceUserId, enum OrbisAudioOutPort,
                                      int32_t, uint32_t, uint32_t, uint32_t);
typedef int32_t (*sceAudioOutClose_t)(int32_t);
typedef int32_t (*scePadRead_t)(int32_t, OrbisPadData *, int32_t);
typedef int32_t (*scePadReadState_t)(int32_t, OrbisPadData *);

typedef struct {
    int32_t Type;
    int32_t ReqId;
    int32_t Priority;
    int32_t MsgId;
    int32_t TargetId;
    int32_t UserId;
    int32_t unk1;
    int32_t unk2;
    int32_t AppId;
    int32_t ErrorNum;
    int32_t unk3;
    uint8_t UseIconImageUri;
    char Message[1024];
    char Uri[1024];
    char unkstr[1024];
    uint8_t pad_to_full_size[0xC30 - (45 + 1024 + 1024 + 1024)];
} NotifyBuffer;

typedef int (*sceSysUtilSendSystemNotificationWithParams_t)(NotifyBuffer *params);
static sceSysUtilSendSystemNotificationWithParams_t p_sceSysUtilSendSystemNotificationWithParams = NULL;

static void my_memset(void *dst, int val, long n) {
    unsigned char *d = (unsigned char *)dst;
    for (long i = 0; i < n; i++) d[i] = (unsigned char)val;
}

static void my_strcpy_truncate(char *dst, const char *src, long max_len) {
    long i = 0;
    for (; i < max_len - 1 && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

static void show_notification(const char *message) {
    if (!p_sceSysUtilSendSystemNotificationWithParams) {
        int sysUtil = sceKernelLoadStartModule("/system/common/lib/libSceSysUtil.sprx", 0, NULL, 0, NULL, NULL);
        if (sysUtil >= 0) {
            sceKernelDlsym(sysUtil, "sceSysUtilSendSystemNotificationWithParams", (void **)&p_sceSysUtilSendSystemNotificationWithParams);
        }
    }
    if (!p_sceSysUtilSendSystemNotificationWithParams) return;

    static NotifyBuffer buf;
    my_memset(&buf, 0, sizeof(buf));
    buf.Type = 0;
    buf.UseIconImageUri = 1;
    my_strcpy_truncate(buf.Message, message, sizeof(buf.Message));
    my_strcpy_truncate(buf.Uri, "cxml://psnotification/tex_default_icon_smaps", sizeof(buf.Uri));
    p_sceSysUtilSendSystemNotificationWithParams(&buf);
}

HOOK_INIT(sceAudioOutOpen);
HOOK_INIT(sceAudioOutClose);
HOOK_INIT(scePadRead);
HOOK_INIT(scePadReadState);

#define MAX_TRACKED_HANDLES 8
static int32_t g_handles[MAX_TRACKED_HANDLES];
static int g_handle_count = 0;
static int g_volume_percent = 100;
static int g_audio_notify_sent = 0;

static void apply_volume_to_handle(int32_t handle) {
    int32_t raw = (g_volume_percent * 32768) / 100;
    int32_t vol[8];
    for (int i = 0; i < 8; i++) vol[i] = raw;
    sceAudioOutSetVolume(handle, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
}

static void apply_volume_silently(void) {
    for (int i = 0; i < g_handle_count; i++) {
        apply_volume_to_handle(g_handles[i]);
    }
}

int32_t sceAudioOutOpen_hook(OrbisUserServiceUserId user, enum OrbisAudioOutPort port_type,
                              int32_t index, uint32_t length, uint32_t sample_rate,
                              uint32_t param_type) {
    int32_t handle = HOOK_CONTINUE(sceAudioOutOpen, sceAudioOutOpen_t,
                                    user, port_type, index, length, sample_rate, param_type);
    if (handle >= 0) {
        if (!g_audio_notify_sent) {
            g_audio_notify_sent = 1;
            show_notification("Simple Volume Controller: Loaded");
        }
        int exists = 0;
        for (int i = 0; i < g_handle_count; i++) {
            if (g_handles[i] == handle) { exists = 1; break; }
        }
        if (!exists && g_handle_count < MAX_TRACKED_HANDLES) {
            g_handles[g_handle_count++] = handle;
        }
        if (g_volume_percent != 100) {
            apply_volume_to_handle(handle);
        }
    }
    return handle;
}

int32_t sceAudioOutClose_hook(int32_t handle) {
    for (int i = 0; i < g_handle_count; i++) {
        if (g_handles[i] == handle) {
            g_handles[i] = g_handles[--g_handle_count];
            break;
        }
    }
    return HOOK_CONTINUE(sceAudioOutClose, sceAudioOutClose_t, handle);
}

static void show_volume_notification(int percent) {
    static char msg[32];
    int pos = 0;
    const char *p = "Volume: ";
    while (*p) msg[pos++] = *p++;
    int v = percent;
    char digits[4];
    int d = 0;
    if (v == 0) digits[d++] = '0';
    while (v > 0) { digits[d++] = '0' + (v % 10); v /= 10; }
    while (d > 0) msg[pos++] = digits[--d];
    msg[pos++] = '%';
    msg[pos] = 0;
    show_notification(msg);
}

#define DEBOUNCE_TICKS 30
static int g_first_pad_seen = 0;
static int g_prev_up_combo = 0;
static int g_prev_down_combo = 0;
static int g_showing_burst = 0;
static int g_volume_at_first_notify = 0;
static int g_debounce_countdown = 0;

static void process_buttons(uint32_t buttons) {
    if (!g_first_pad_seen) {
        g_first_pad_seen = 1;
        show_notification("Volume Controller: Pad Active");
    }

    int up_combo = (buttons & ORBIS_PAD_BUTTON_R3) && (buttons & ORBIS_PAD_BUTTON_UP);
    int down_combo = (buttons & ORBIS_PAD_BUTTON_R3) && (buttons & ORBIS_PAD_BUTTON_DOWN);

    if (up_combo && !g_prev_up_combo) {
        g_volume_percent += 10;
        if (g_volume_percent > 100) g_volume_percent = 100;
        apply_volume_silently();
        if (!g_showing_burst) {
            show_volume_notification(g_volume_percent);
            g_volume_at_first_notify = g_volume_percent;
            g_showing_burst = 1;
        }
        g_debounce_countdown = DEBOUNCE_TICKS;
    }
    if (down_combo && !g_prev_down_combo) {
        g_volume_percent -= 10;
        if (g_volume_percent < 0) g_volume_percent = 0;
        apply_volume_silently();
        if (!g_showing_burst) {
            show_volume_notification(g_volume_percent);
            g_volume_at_first_notify = g_volume_percent;
            g_showing_burst = 1;
        }
        g_debounce_countdown = DEBOUNCE_TICKS;
    }

    g_prev_up_combo = up_combo;
    g_prev_down_combo = down_combo;

    if (g_showing_burst) {
        g_debounce_countdown--;
        if (g_debounce_countdown <= 0) {
            if (g_volume_percent != g_volume_at_first_notify) {
                show_volume_notification(g_volume_percent);
            }
            g_showing_burst = 0;
        }
    }
}

int32_t scePadRead_hook(int32_t handle, OrbisPadData *data, int32_t count) {
    int32_t result = HOOK_CONTINUE(scePadRead, scePadRead_t, handle, data, count);
    if (result > 0 && data != NULL) {
        process_buttons(data[result - 1].buttons);
    }
    return result;
}

int32_t scePadReadState_hook(int32_t handle, OrbisPadData *data) {
    int32_t result = HOOK_CONTINUE(scePadReadState, scePadReadState_t, handle, data);
    if (result == 0 && data != NULL) {
        process_buttons(data->buttons);
    }
    return result;
}

int32_t module_start(size_t argc, const void *args) {
    (void)argc; (void)args;
    HOOK(sceAudioOutOpen);
    HOOK(sceAudioOutClose);
    HOOK(scePadRead);
    HOOK(scePadReadState);
    return 0;
}

int32_t module_stop(size_t argc, const void *args) {
    (void)argc; (void)args;
    UNHOOK(sceAudioOutOpen);
    UNHOOK(sceAudioOutClose);
    UNHOOK(scePadRead);
    UNHOOK(scePadReadState);
    return 0;
}
