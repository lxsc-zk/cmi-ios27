#include <Block.h>
#include <notify.h>
#include <pthread.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <time.h>
#include <dlfcn.h>
#include <dispatch/dispatch.h>
#include <CoreFoundation/CoreFoundation.h>
#include <os/log.h>
#include <ImageIO/ImageIO.h>
#include <CoreVideo/CoreVideo.h>
#include <CoreGraphics/CoreGraphics.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <objc/message.h>

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void uifix_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    int fd = open("/private/var/mobile/Library/Caches/cmi_uifix.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd >= 0) {
        (void)write(fd, buf, (size_t)n);
        close(fd);
    }
}

static bool in_window(uint64_t ref, uint64_t ms)
{
    uint64_t t = now_ms();
    return (ref != 0 && t >= ref && (t - ref) < ms);
}

/* ---- backboardd hooks: ringerState, 625-nit calib, disable auto-brightness (no ALS yet) ---- */
static IMP orig_bb_button_init = NULL;
static IMP orig_get_backlight_calib = NULL;
static bool bb_ringer_hooked = false;
static bool bb_cb_hooked = false;

static void bb_disable_auto_brightness_async(void)
{
    static bool s_started = false;
    if (s_started) return;
    s_started = true;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(6000000000ULL)), dispatch_get_global_queue(0, 0), ^{
        /* 1. Try BrightnessSystemClient (public client API) */
        Class cls = objc_getClass("BrightnessSystemClient");
        if (cls) {
            id client = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
            if (client) client = ((id (*)(id, SEL))objc_msgSend)(client, sel_registerName("init"));
            if (client) {
                Class nsStr = objc_getClass("NSString");
                Class nsNum = objc_getClass("NSNumber");
                SEL sSet = sel_registerName("setProperty:forKey:");
                if (nsStr && nsNum && class_getInstanceMethod(object_getClass(client), sSet)) {
                    id kNo = ((id (*)(id, SEL, BOOL))objc_msgSend)((id)nsNum, sel_registerName("numberWithBool:"), NO);
                    const char *keys[] = { "DisplayAutoBrightnessEnabled", "DisplayBrightnessAuto", NULL };
                    for (int i = 0; keys[i]; ++i) {
                        id k = ((id (*)(id, SEL, const char *))objc_msgSend)((id)nsStr, sel_registerName("stringWithUTF8String:"), keys[i]);
                        BOOL ok = ((BOOL (*)(id, SEL, id, id))objc_msgSend)(client, sSet, kNo, k);
                        uifix_log("[%llu] backboardd: BrightnessSystemClient setProperty(%s=NO) -> %d\n",
                                  (unsigned long long)now_ms(), keys[i], (int)ok);
                    }
                }
            }
        }
        /* 2. Also update com.apple.CoreBrightness & com.apple.backboardd via CFPreferences */
        CFStringRef cbApp = CFSTR("com.apple.CoreBrightness");
        CFStringRef bbApp = CFSTR("com.apple.backboardd");
        CFStringRef kInternal = CFSTR("internal-0");
        CFPropertyListRef cur = CFPreferencesCopyValue(kInternal, cbApp, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        CFMutableDictionaryRef dict = NULL;
        if (cur && CFGetTypeID(cur) == CFDictionaryGetTypeID()) {
            dict = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)cur);
        } else {
            dict = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        }
        if (cur) CFRelease(cur);
        if (dict) {
            CFDictionarySetValue(dict, CFSTR("DisplayBrightnessAuto"), kCFBooleanFalse);
            CFDictionaryRemoveValue(dict, CFSTR("ALSUserPreference"));
            CFPreferencesSetValue(kInternal, dict, cbApp, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            CFPreferencesSynchronize(cbApp, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            CFRelease(dict);
        }
        CFPreferencesSetValue(CFSTR("BKEnableAutoBrightness"), kCFBooleanFalse, bbApp, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        CFPreferencesSetValue(CFSTR("BKALSUserPreferences"), NULL, bbApp, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        CFPreferencesSynchronize(bbApp, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        uifix_log("[%llu] backboardd: CFPreferences auto-brightness cleared\n", (unsigned long long)now_ms());
    });
}

static BOOL bb27_get_backlight_calib(id self, SEL selector, float *out)
{
    if (orig_get_backlight_calib != NULL &&
        ((BOOL (*)(id, SEL, float *))orig_get_backlight_calib)(self, selector, out)) {
        return YES;
    }
    if (out == NULL) return NO;
    out[0] = 100.0f;
    out[1] = 25.0f;
    out[2] = 100.0f;
    out[3] = 625.0f;
    out[4] = 155.0f;
    out[5] = 2.0f;
    out[6] = 625.0f;
    out[7] = 155.0f;
    out[8] = 2.0f;
    out[9] = 625.0f;
    return YES;
}

static uint64_t bb27_ringer_state(id self __attribute__((unused)), SEL selector __attribute__((unused)))
{
    return 1ULL;
}

static id bb27_button_init_with_context(id self, SEL selector, id ctx)
{
    id res = orig_bb_button_init != NULL ?
        ((id (*)(id, SEL, id))orig_bb_button_init)(self, selector, ctx) : self;
    if (res != NULL) {
        SEL set_sel = sel_registerName("setRingerState:");
        if (class_getInstanceMethod(object_getClass(res), set_sel) != NULL) {
            ((void (*)(id, SEL, uint64_t))objc_msgSend)(res, set_sel, 1ULL);
        }
    }
    return res;
}

/* ---- SpringBoard hooks: CoreBluetooth deadlock fix, BLS watchdog, long-press Power -> Slide to Power Off ---- */
static bool sb_nc_hooked = false;
static bool sb_bls_hooked = false;
static bool sb_lock_hooked = false;
static bool sb_lsm_hooked = false;
static bool sb_auth_hooked = false;

static IMP orig_nc_add_obs = NULL;
static IMP orig_nc_add_blk = NULL;
static IMP orig_perform_long_press = NULL;
static IMP orig_init_down = NULL;
static IMP orig_init_up = NULL;
static IMP orig_single_press = NULL;
static IMP orig_single_press_up = NULL;
static IMP orig_single_press_up_src = NULL;
static IMP orig_lock_ui = NULL;
static IMP orig_set_passcode_2 = NULL;
static IMP orig_set_passcode_3 = NULL;
static IMP orig_priv_passcode_2 = NULL;
static IMP orig_priv_passcode_3 = NULL;
static IMP orig_revoke_1 = NULL;
static IMP orig_revoke_2 = NULL;
static IMP orig_revoke_3 = NULL;

static uint64_t g_last_long_press_ms = 0;
static uint64_t g_last_powerdown_ms = 0;
static bool g_power_is_down = false;
static uint64_t g_power_down_ms = 0;
static uint64_t g_power_press_seq = 0;

static BOOL sb27_return_no(id self __attribute__((unused)), SEL selector __attribute__((unused))) { return NO; }
static void sb27_noop(id self __attribute__((unused)), SEL selector __attribute__((unused))) {}

static bool is_corebluetooth_addr(const void *addr)
{
    if (!addr) return false;
    Dl_info info;
    memset(&info, 0, sizeof(info));
    return (dladdr(addr, &info) && info.dli_fname && strstr(info.dli_fname, "CoreBluetooth") != NULL);
}

static bool is_bg_notif_name(id name)
{
    if (!name) return false;
    SEL sUtf8 = sel_registerName("UTF8String");
    if (!class_getInstanceMethod(object_getClass(name), sUtf8)) return false;
    const char *cs = ((const char *(*)(id, SEL))objc_msgSend)(name, sUtf8);
    if (!cs) return false;
    return (strstr(cs, "Background") != NULL || strstr(cs, "ResignActive") != NULL ||
            strstr(cs, "Suspend") != NULL || strstr(cs, "SceneDidDisconnect") != NULL);
}

static void sb_nc_add_obs(id self, SEL selector, id observer, SEL aSelector, id aName, id anObject)
{
    if (observer && is_bg_notif_name(aName)) {
        const char *cname = object_getClassName(observer);
        Method m = aSelector ? class_getInstanceMethod(object_getClass(observer), aSelector) : NULL;
        IMP imp = m ? method_getImplementation(m) : NULL;
        if ((cname && strncmp(cname, "CB", 2) == 0) || is_corebluetooth_addr((const void *)imp)) {
            uifix_log("[%llu] SpringBoard: blocked CoreBluetooth observer -[%s %s]\n",
                      (unsigned long long)now_ms(), cname ? cname : "?", aSelector ? sel_getName(aSelector) : "?");
            return;
        }
    }
    if (orig_nc_add_obs) ((void (*)(id, SEL, id, SEL, id, id))orig_nc_add_obs)(self, selector, observer, aSelector, aName, anObject);
}

static id sb_nc_add_blk(id self, SEL selector, id name, id obj, id queue, id block)
{
    if (is_bg_notif_name(name) && is_corebluetooth_addr(__builtin_return_address(0))) {
        uifix_log("[%llu] SpringBoard: blocked CoreBluetooth block observer\n", (unsigned long long)now_ms());
        return nil;
    }
    if (orig_nc_add_blk) return ((id (*)(id, SEL, id, id, id, id))orig_nc_add_blk)(self, selector, name, obj, queue, block);
    return nil;
}

static void cmi_hook_bls_watchdog(void)
{
    Class cls = objc_getClass("BLSHWatchdogProvider");
    if (cls == NULL) return;
    sb_bls_hooked = true;
    Method m;
    if ((m = class_getInstanceMethod(cls, sel_registerName("isWatchdogEnabled"))) != NULL)
        (void)method_setImplementation(m, (IMP)sb27_return_no);
    if ((m = class_getInstanceMethod(cls, sel_registerName("setWatchdogEnabled:"))) != NULL)
        (void)method_setImplementation(m, (IMP)sb27_noop);
    unsigned int count = 0;
    Method *methods = class_copyMethodList(cls, &count);
    for (unsigned int i = 0; methods && i < count; i++) {
        const char *name = sel_getName(method_getName(methods[i]));
        if (name && (strstr(name, "fireWatchdog") || strstr(name, "abortForWatchdog") || strstr(name, "terminateWithReason")))
            (void)method_setImplementation(methods[i], (IMP)sb27_noop);
    }
    if (methods) free(methods);
}

static bool try_send_void(id target, const char *sel_name)
{
    if (!target) return false;
    SEL s = sel_registerName(sel_name);
    if (class_getInstanceMethod(object_getClass(target), s) != NULL) {
        ((void (*)(id, SEL))objc_msgSend)(target, s);
        return true;
    }
    return false;
}

static void sb_trigger_powerdown_now(id self, SEL selector)
{
    g_last_long_press_ms = now_ms();
    g_last_powerdown_ms = g_last_long_press_ms;
    uifix_log("[%llu] SpringBoard: PowerDown triggered after >=2.0s hold\n", (unsigned long long)g_last_long_press_ms);
    if (try_send_void(self, "performPresentPowerDownTransientOverlayAction")) return;
    Class wsCls = objc_getClass("SBMainWorkspace");
    if (wsCls != NULL) {
        SEL sharedSel = sel_registerName("sharedInstance");
        if (class_getClassMethod(wsCls, sharedSel) != NULL) {
            id ws = ((id (*)(id, SEL))objc_msgSend)((id)wsCls, sharedSel);
            if (try_send_void(ws, "presentPowerDownTransientOverlay")) return;
            if (try_send_void(ws, "performPresentPowerDownTransientOverlayAction")) return;
            if (try_send_void(ws, "presentPowerDownUI")) return;
        }
    }
    if (orig_perform_long_press) ((void (*)(id, SEL))orig_perform_long_press)(self, selector);
}

static void sb_init_down(id self, SEL selector)
{
    g_power_is_down = true;
    g_power_down_ms = now_ms();
    uint64_t seq = ++g_power_press_seq;
    /* Works on both Lock Screen and Home Screen even if performLongPressActions is skipped */
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2000000000ULL)), dispatch_get_main_queue(), ^{
        if (g_power_is_down && g_power_press_seq == seq) {
            sb_trigger_powerdown_now(self, selector);
        }
    });
    if (orig_init_down) ((void (*)(id, SEL))orig_init_down)(self, selector);
}

static void sb_perform_long_press_actions(id self, SEL selector)
{
    uint64_t now = now_ms();
    if (!g_power_is_down) return;
    uint64_t held_ms = (g_power_down_ms != 0 && now >= g_power_down_ms) ? (now - g_power_down_ms) : 400ULL;
    if (held_ms >= 2000ULL) { sb_trigger_powerdown_now(self, selector); return; }
    (void)held_ms; /* already scheduled 2.0s timer in sb_init_down */
}

static void sb_init_up(id self, SEL selector)
{
    g_power_is_down = false; g_power_press_seq++;
    if (in_window(g_last_long_press_ms, 2500ULL)) return;
    if (orig_init_up) ((void (*)(id, SEL))orig_init_up)(self, selector);
}

static void sb_single_press(id self, SEL selector)
{
    if (in_window(g_last_long_press_ms, 2500ULL)) return;
    if (orig_single_press) ((void (*)(id, SEL))orig_single_press)(self, selector);
}

static void sb_single_press_up(id self, SEL selector)
{
    g_power_is_down = false; g_power_press_seq++;
    if (in_window(g_last_long_press_ms, 2500ULL)) return;
    if (orig_single_press_up) ((void (*)(id, SEL))orig_single_press_up)(self, selector);
}

static void sb_single_press_up_src(id self, SEL selector, int64_t src)
{
    g_power_is_down = false; g_power_press_seq++;
    if (in_window(g_last_long_press_ms, 2500ULL)) return;
    if (orig_single_press_up_src) ((void (*)(id, SEL, int64_t))orig_single_press_up_src)(self, selector, src);
}

static BOOL sb_lock_ui_from_source(id self, SEL selector, int source, id options, void (^completion)(BOOL))
{
    if (source == 23 || source == 1023 || in_window(g_last_long_press_ms, 6000ULL)) {
        g_last_powerdown_ms = now_ms();
        if (completion) completion(NO);
        return NO;
    }
    if (orig_lock_ui) return ((BOOL (*)(id, SEL, int, id, void (^)(BOOL)))orig_lock_ui)(self, selector, source, options, completion);
    return NO;
}

static void sb_set_passcode_2(id self, SEL s, BOOL v, BOOL a) { if (!(v && in_window(g_last_powerdown_ms, 6000ULL)) && orig_set_passcode_2) ((void (*)(id, SEL, BOOL, BOOL))orig_set_passcode_2)(self, s, v, a); }
static void sb_set_passcode_3(id self, SEL s, BOOL v, BOOL a, BOOL i) { if (!(v && in_window(g_last_powerdown_ms, 6000ULL)) && orig_set_passcode_3) ((void (*)(id, SEL, BOOL, BOOL, BOOL))orig_set_passcode_3)(self, s, v, a, i); }
static void sb_priv_passcode_2(id self, SEL s, BOOL v, BOOL a) { if (!(v && in_window(g_last_powerdown_ms, 6000ULL)) && orig_priv_passcode_2) ((void (*)(id, SEL, BOOL, BOOL))orig_priv_passcode_2)(self, s, v, a); }
static void sb_priv_passcode_3(id self, SEL s, BOOL v, BOOL a, BOOL i) { if (!(v && in_window(g_last_powerdown_ms, 6000ULL)) && orig_priv_passcode_3) ((void (*)(id, SEL, BOOL, BOOL, BOOL))orig_priv_passcode_3)(self, s, v, a, i); }

static bool is_powerdown_reason(id reason)
{
    if (!reason) return false;
    SEL utf8Sel = sel_registerName("UTF8String");
    if (class_getInstanceMethod(object_getClass(reason), utf8Sel)) {
        const char *cs = ((const char *(*)(id, SEL))objc_msgSend)(reason, utf8Sel);
        if (cs && (strstr(cs, "PowerDown") || strstr(cs, "powerDown") || strstr(cs, "Power") || strstr(cs, "SOS"))) return true;
    }
    return false;
}
static void sb_revoke_1(id self, SEL s, id r) { if (!(in_window(g_last_powerdown_ms, 6000ULL) || is_powerdown_reason(r)) && orig_revoke_1) ((void (*)(id, SEL, id))orig_revoke_1)(self, s, r); }
static void sb_revoke_2(id self, SEL s, id r) { if (!(in_window(g_last_powerdown_ms, 6000ULL) || is_powerdown_reason(r)) && orig_revoke_2) ((void (*)(id, SEL, id))orig_revoke_2)(self, s, r); }
static void sb_revoke_3(id self, SEL s, id r) { if (!(in_window(g_last_powerdown_ms, 6000ULL) || is_powerdown_reason(r)) && orig_revoke_3) ((void (*)(id, SEL, id))orig_revoke_3)(self, s, r); }



/* ---- ToneLibrary: play ringtones/alert tones via AVAudioPlayer (ToneLibrary TLAlert writes 0 PCM on cmi) ---- */
static bool tl_alert_hooked = false;
static id g_tl_player = NULL;
static void *g_tl_completion = NULL;
static pthread_mutex_t g_tl_lock = PTHREAD_MUTEX_INITIALIZER;

static void tl_fire_completion_async(void *cb, long ctype)
{
    if (!cb) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        ((void (^)(long, id))cb)(ctype, nil);
        Block_release(cb);
    });
}

static void tl_stop_current_player(void)
{
    pthread_mutex_lock(&g_tl_lock);
    id p = g_tl_player;
    g_tl_player = NULL;
    void *cb = g_tl_completion;
    g_tl_completion = NULL;
    pthread_mutex_unlock(&g_tl_lock);
    if (p != NULL) {
        ((void (*)(id, SEL))objc_msgSend)(p, sel_registerName("stop"));
        CFRelease((CFTypeRef)p);
        const char *prog = getprogname();
        if (prog && strcmp(prog, "callservicesd") == 0) {
            uifix_log("[%llu] callservicesd: TL_STOP stopped player %p cb=%p\n",
                (unsigned long long)now_ms(), (void *)p, cb);
        }
    }
    if (cb != NULL) {
        tl_fire_completion_async(cb, 0 /* TLAlertPlaybackCompletionTypeCompleted */);
    }
}

static void tl_play_for_alert(id alert, id completion)
{
    tl_stop_current_player();
    void *cb_copy = completion ? Block_copy((const void *)completion) : NULL;
    if (!alert) {
        tl_fire_completion_async(cb_copy, 4);
        return;
    }

    id cfg = NULL;
    if (class_getInstanceMethod(object_getClass(alert), sel_registerName("configuration")))
        cfg = ((id (*)(id, SEL))objc_msgSend)(alert, sel_registerName("configuration"));
    long atype = 0;
    id topic = NULL;
    BOOL shouldRepeat = NO;
    if (cfg) {
        if (class_getInstanceMethod(object_getClass(cfg), sel_registerName("type")))
            atype = ((long (*)(id, SEL))objc_msgSend)(cfg, sel_registerName("type"));
        if (class_getInstanceMethod(object_getClass(cfg), sel_registerName("topic")))
            topic = ((id (*)(id, SEL))objc_msgSend)(cfg, sel_registerName("topic"));
        if (class_getInstanceMethod(object_getClass(cfg), sel_registerName("shouldRepeat")))
            shouldRepeat = ((BOOL (*)(id, SEL))objc_msgSend)(cfg, sel_registerName("shouldRepeat"));
    }

    /* Respect silent/mute switch for incoming calls */
    {
        const char *p0 = getprogname();
        if (p0 && strcmp(p0, "callservicesd") == 0 && atype == 1) {
            int rtok = -1;
            uint64_t rstate = 1;
            if (notify_register_check("com.apple.springboard.ringerstate", &rtok) == NOTIFY_STATUS_OK) {
                (void)notify_get_state(rtok, &rstate);
                notify_cancel(rtok);
            }
            if (rstate == 0) {
                uifix_log("[%llu] callservicesd: TL_PLAY skipped (ringer muted)\n", (unsigned long long)now_ms());
                tl_fire_completion_async(cb_copy, 0);
                return;
            }
        }
    }

    /* Resolve tone file path via TLToneManager (supports user-selected ringtone & per-account topic) */
    id tid = NULL;
    if (class_getInstanceMethod(object_getClass(alert), sel_registerName("toneIdentifier")))
        tid = ((id (*)(id, SEL))objc_msgSend)(alert, sel_registerName("toneIdentifier"));
    if (!tid && cfg && class_getInstanceMethod(object_getClass(cfg), sel_registerName("toneIdentifier")))
        tid = ((id (*)(id, SEL))objc_msgSend)(cfg, sel_registerName("toneIdentifier"));

    Class tmCls = objc_getClass("TLToneManager");
    id tm = tmCls ? ((id (*)(id, SEL))objc_msgSend)((id)tmCls, sel_registerName("sharedToneManager")) : NULL;
    id fpath = NULL;
    id url = NULL;

    if (cfg && class_getInstanceMethod(object_getClass(cfg), sel_registerName("externalToneFileURL"))) {
        url = ((id (*)(id, SEL))objc_msgSend)(cfg, sel_registerName("externalToneFileURL"));
    }
    if (!url && tm && tid) {
        fpath = ((id (*)(id, SEL, id))objc_msgSend)(tm, sel_registerName("filePathForToneIdentifier:"), tid);
    }
    if (!url && !fpath && tm) {
        id curTid = NULL;
        SEL sCurTopic = sel_registerName("currentToneIdentifierForAlertType:topic:");
        if (topic && class_getInstanceMethod(object_getClass(tm), sCurTopic))
            curTid = ((id (*)(id, SEL, long, id))objc_msgSend)(tm, sCurTopic, atype, topic);
        if (!curTid)
            curTid = ((id (*)(id, SEL, long))objc_msgSend)(tm, sel_registerName("currentToneIdentifierForAlertType:"), atype);
        if (curTid)
            fpath = ((id (*)(id, SEL, id))objc_msgSend)(tm, sel_registerName("filePathForToneIdentifier:"), curTid);
        if (!fpath && class_getInstanceMethod(object_getClass(tm), sel_registerName("defaultToneIdentifierForAlertType:"))) {
            id defTid = ((id (*)(id, SEL, long))objc_msgSend)(tm, sel_registerName("defaultToneIdentifierForAlertType:"), atype);
            if (defTid)
                fpath = ((id (*)(id, SEL, id))objc_msgSend)(tm, sel_registerName("filePathForToneIdentifier:"), defTid);
        }
    }
    if (!url && !fpath && atype == 1) {
        fpath = (id)CFSTR("/Library/Ringtones/Opening.m4r");
    }
    if (!url && !fpath) {
        tl_fire_completion_async(cb_copy, 4);
        return;
    }

    dlopen("/System/Library/Frameworks/AVFAudio.framework/AVFAudio", RTLD_NOW);
    dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_NOW);

    Class urlCls = objc_getClass("NSURL");
    Class avpCls = objc_getClass("AVAudioPlayer");
    Class sessCls = objc_getClass("AVAudioSession");
    if (!urlCls || !avpCls) {
        tl_fire_completion_async(cb_copy, 4);
        return;
    }

    if (sessCls) {
        id sess = ((id (*)(id, SEL))objc_msgSend)((id)sessCls, sel_registerName("sharedInstance"));
        if (sess) {
            id err = NULL;
            ((BOOL (*)(id, SEL, id, id *))objc_msgSend)(sess, sel_registerName("setCategory:error:"), (id)CFSTR("AVAudioSessionCategoryPlayback"), &err);
            ((BOOL (*)(id, SEL, BOOL, id *))objc_msgSend)(sess, sel_registerName("setActive:error:"), YES, &err);
        }
    }

    if (!url) url = ((id (*)(id, SEL, id))objc_msgSend)((id)urlCls, sel_registerName("fileURLWithPath:"), fpath);
    id err = NULL;
    id ap = ((id (*)(id, SEL))objc_msgSend)((id)avpCls, sel_registerName("alloc"));
    ap = ((id (*)(id, SEL, id, id *))objc_msgSend)(ap, sel_registerName("initWithContentsOfURL:error:"), url, &err);
    const char *prog = getprogname();
    if (prog && strcmp(prog, "callservicesd") == 0) {
        const char *fp_c = (fpath && class_getInstanceMethod(object_getClass(fpath), sel_registerName("UTF8String")))
            ? ((const char *(*)(id, SEL))objc_msgSend)(fpath, sel_registerName("UTF8String")) : "(url)";
        uifix_log("[%llu] callservicesd: TL_PLAY atype=%ld rep=%d fpath=%s ap=%p cb=%p\n",
            (unsigned long long)now_ms(), atype, (int)(shouldRepeat || atype == 1), fp_c, (void *)ap, cb_copy);
    }
    if (ap) {
        if (shouldRepeat || atype == 1) {
            ((void (*)(id, SEL, long))objc_msgSend)(ap, sel_registerName("setNumberOfLoops:"), -1L);
        }
        ((void (*)(id, SEL, float))objc_msgSend)(ap, sel_registerName("setVolume:"), 1.0f);
        ((BOOL (*)(id, SEL))objc_msgSend)(ap, sel_registerName("play"));
        pthread_mutex_lock(&g_tl_lock);
        g_tl_player = ap; /* owns +1 from alloc/init */
        g_tl_completion = cb_copy;
        pthread_mutex_unlock(&g_tl_lock);
        /* Notify playbackObserver if present */
        if (class_getInstanceMethod(object_getClass(alert), sel_registerName("playbackObserver"))) {
            id obs = ((id (*)(id, SEL))objc_msgSend)(alert, sel_registerName("playbackObserver"));
            SEL sBeg = sel_registerName("alertDidBeginPlaying:");
            if (obs && class_getInstanceMethod(object_getClass(obs), sBeg)) {
                ((void (*)(id, SEL, id))objc_msgSend)(obs, sBeg, alert);
            }
        }
    } else {
        tl_fire_completion_async(cb_copy, 4);
    }
}

static void tl_alert_play(id self, SEL _cmd __attribute__((unused)))
{
    tl_play_for_alert(self, NULL);
}

static void tl_alert_play_comp(id self, SEL _cmd __attribute__((unused)), id comp)
{
    tl_play_for_alert(self, comp);
}

static void tl_alert_play_comp_q(id self, SEL _cmd __attribute__((unused)), id comp, id q __attribute__((unused)))
{
    tl_play_for_alert(self, comp);
}

static void tl_alert_stop(id self __attribute__((unused)), SEL _cmd __attribute__((unused)))
{
    tl_stop_current_player();
}

static void tl_alert_stop_opts(id self __attribute__((unused)), SEL _cmd __attribute__((unused)), id opts __attribute__((unused)))
{
    tl_stop_current_player();
}

static void tl_ctrl_play_alert(id self __attribute__((unused)), SEL _cmd __attribute__((unused)), id alert, id comp)
{
    tl_play_for_alert(alert, comp);
}

static void tl_ctrl_stop_all(id self __attribute__((unused)), SEL _cmd __attribute__((unused)))
{
    tl_stop_current_player();
}

static void tl_ctrl_stop_alerts(id self __attribute__((unused)), SEL _cmd __attribute__((unused)), id alerts __attribute__((unused)), id opts __attribute__((unused)), long ctype __attribute__((unused)))
{
    tl_stop_current_player();
}

static void cmi_hook_tonelibrary(void)
{
    Class cls;
    Method m;
    if (!tl_alert_hooked && (cls = objc_getClass("TLAlert")) != NULL) {
        tl_alert_hooked = true;
        if ((m = class_getInstanceMethod(cls, sel_registerName("play"))) != NULL)
            (void)method_setImplementation(m, (IMP)tl_alert_play);
        if ((m = class_getInstanceMethod(cls, sel_registerName("playWithCompletionHandler:"))) != NULL)
            (void)method_setImplementation(m, (IMP)tl_alert_play_comp);
        if ((m = class_getInstanceMethod(cls, sel_registerName("playWithCompletionHandler:targetQueue:"))) != NULL)
            (void)method_setImplementation(m, (IMP)tl_alert_play_comp_q);
        if ((m = class_getInstanceMethod(cls, sel_registerName("stop"))) != NULL)
            (void)method_setImplementation(m, (IMP)tl_alert_stop);
        if ((m = class_getInstanceMethod(cls, sel_registerName("stopWithOptions:"))) != NULL)
            (void)method_setImplementation(m, (IMP)tl_alert_stop_opts);
        Class meta = object_getClass((id)cls);
        if (meta && (m = class_getInstanceMethod(meta, sel_registerName("_stopAllAlerts"))) != NULL)
            (void)method_setImplementation(m, (IMP)tl_ctrl_stop_all);
    }
    if ((cls = objc_getClass("TLAlertController")) != NULL) {
        if ((m = class_getInstanceMethod(cls, sel_registerName("playAlert:withCompletionHandler:"))) != NULL)
            (void)method_setImplementation(m, (IMP)tl_ctrl_play_alert);
        if ((m = class_getInstanceMethod(cls, sel_registerName("stopAllAlerts"))) != NULL)
            (void)method_setImplementation(m, (IMP)tl_ctrl_stop_all);
        if ((m = class_getInstanceMethod(cls, sel_registerName("stopPlayingAlerts:withOptions:playbackCompletionType:"))) != NULL)
            (void)method_setImplementation(m, (IMP)tl_ctrl_stop_alerts);
        if ((m = class_getInstanceMethod(cls, sel_registerName("_stopPlayingAlerts:withOptions:playbackCompletionType:"))) != NULL)
            (void)method_setImplementation(m, (IMP)tl_ctrl_stop_alerts);
        if ((m = class_getInstanceMethod(cls, sel_registerName("_stopAllAlertsInCurrentProcessWithUserInterruptionDate:"))) != NULL)
            (void)method_setImplementation(m, (IMP)tl_alert_stop_opts);
    }
}

/* ---- Preferences: fail CBController activateWithCompletion immediately (no bluetoothd) ---- */

/* ---- Preferences: fail CBController activateWithCompletion immediately (no bluetoothd) ---- */

static bool pref_cb_hooked = false;
static IMP orig_cb_activate = NULL;
static void pref_cb_activate(id self __attribute__((unused)), SEL _cmd __attribute__((unused)), id completion)
{
    if (completion) {
        void (^cb)(id) = (void (^)(id))((id(*)(id, SEL))objc_msgSend)(completion, sel_registerName("copy"));
        Class nsErr = objc_getClass("NSError");
        Class nsStr = objc_getClass("NSString");
        id dom = ((id(*)(id, SEL, const char *))objc_msgSend)((id)nsStr, sel_registerName("stringWithUTF8String:"), "CBErrorDomain");
        id err = ((id(*)(id, SEL, id, long, id))objc_msgSend)((id)nsErr, sel_registerName("errorWithDomain:code:userInfo:"), dom, 1L, nil);
        if (err) ((id(*)(id, SEL))objc_msgSend)(err, sel_registerName("retain"));
        dispatch_async(dispatch_get_main_queue(), ^{
            cb(err);
            if (err) ((void(*)(id, SEL))objc_msgSend)(err, sel_registerName("release"));
            ((void(*)(id, SEL))objc_msgSend)((id)cb, sel_registerName("release"));
        });
    }
}

/* ---- SpringBoard: disable Classic Mode 16:9 letterboxing for 3rd-party apps on 1080x2340 ---- */
static bool sb_classic_app_hooked = false;
static bool sb_classic_info_hooked = false;
static bool sb_classic_handle_hooked = false;
static BOOL sb_classic_ret_no(id self __attribute__((unused)), SEL _cmd __attribute__((unused))) { return NO; }
static BOOL sb_classic_ret_yes(id self __attribute__((unused)), SEL _cmd __attribute__((unused))) { return YES; }
static long sb_classic_ret_zero(id self __attribute__((unused)), SEL _cmd __attribute__((unused))) { return 0; }
static long sb_classic_ret_zero_size(id self __attribute__((unused)), SEL _cmd __attribute__((unused)), double w __attribute__((unused)), double h __attribute__((unused))) { return 0; }
static int sb_hook_sel(Class cls, const char *selname, IMP imp) {
    Method m = class_getInstanceMethod(cls, sel_registerName(selname));
    if (!m) return 0;
    (void)method_setImplementation(m, imp);
    return 1;
}


/* ---- PhotosPosterProvider: redirect public.heic -> public.jpeg + log PFParallaxImageLayer ---- */
static bool cmi_is_photos_poster(void) {
    const char *p = getprogname();
    return (p && strncmp(p, "PhotosPoster", 12) == 0);
}
static CFStringRef cmi_fix_heic_uti(CFStringRef type) {
    if (type && cmi_is_photos_poster()) {
        if (CFEqual(type, CFSTR("public.heic")) || CFEqual(type, CFSTR("public.heif"))) {
            os_log(OS_LOG_DEFAULT, "CMI_UIFIX_HEIC: redirected HEIC -> public.jpeg");
            return CFSTR("public.jpeg");
        }
    }
    return type;
}
static CGImageDestinationRef cmi_CGImageDestinationCreateWithURL(CFURLRef url, CFStringRef type, size_t count, CFDictionaryRef opts) {
    return CGImageDestinationCreateWithURL(url, cmi_fix_heic_uti(type), count, opts);
}
static CGImageDestinationRef cmi_CGImageDestinationCreateWithData(CFMutableDataRef data, CFStringRef type, size_t count, CFDictionaryRef opts) {
    return CGImageDestinationCreateWithData(data, cmi_fix_heic_uti(type), count, opts);
}
__attribute__((used, section("__DATA,__interpose")))
static struct { const void *replacement; const void *original; } cmi_heic_interpose[] = {
    { (const void *)cmi_CGImageDestinationCreateWithURL,  (const void *)CGImageDestinationCreateWithURL },
    { (const void *)cmi_CGImageDestinationCreateWithData, (const void *)CGImageDestinationCreateWithData },
};

static bool pp_layer_hooked = false;
static IMP orig_pp_layer_init = NULL;
static id cmi_pp_layer_init(id self, SEL _cmd, CVPixelBufferRef img, CGRect frame, double zpos, id ident) {
    if (img) {
        OSType fmt = CVPixelBufferGetPixelFormatType(img);
        char fcc[5] = { (char)(fmt>>24), (char)(fmt>>16), (char)(fmt>>8), (char)fmt, 0 };
        size_t w = CVPixelBufferGetWidth(img), h = CVPixelBufferGetHeight(img);
        CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        uint8_t b0[4] = {}, b1[4] = {};
        if (CVPixelBufferIsPlanar(img)) {
            const uint8_t *p0 = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 0);
            const uint8_t *p1 = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 1);
            if (p0) memcpy(b0, p0, 4);
            if (p1) memcpy(b1, p1, 4);
        } else {
            const uint8_t *p0 = (const uint8_t *)CVPixelBufferGetBaseAddress(img);
            if (p0) memcpy(b0, p0, 4);
        }
        CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        const char *idstr = ident ? ((const char *(*)(id, SEL))objc_msgSend)(ident, sel_registerName("UTF8String")) : "?";
        os_log(OS_LOG_DEFAULT, "CMI_UIFIX_LAYER: id=%{public}s fmt=%{public}s %zux%zu p0=%02x%02x%02x%02x p1=%02x%02x%02x%02x",
               idstr ? idstr : "?", fcc, w, h, b0[0], b0[1], b0[2], b0[3], b1[0], b1[1], b1[2], b1[3]);
    }
    return ((id(*)(id, SEL, CVPixelBufferRef, CGRect, double, id))orig_pp_layer_init)(self, _cmd, img, frame, zpos, ident);
}


/* ---- CMI Flashlight (SBUIFlashlightController + AVFlashlight -> hw.polaris_torch) ---- */
static bool cmi_torch_hooked = false;
static bool cmi_avflash_hooked = false;
static bool cmi_haptics_hooked = false;
static unsigned long g_torch_level = 0;
static unsigned long g_torch_last_on = 3;
static IMP orig_impact_occ = NULL;
static IMP orig_impact_int = NULL;
static IMP orig_sel_chg = NULL;
static IMP orig_notif_occ = NULL;

static void cmi_buzz(int ms)
{
    (void)sysctlbyname("hw.polaris_haptics", NULL, NULL, &ms, sizeof(ms));
}

static void cmi_impact_occ(id self, SEL sel)
{
    cmi_buzz(26);
    if (orig_impact_occ) ((void (*)(id, SEL))orig_impact_occ)(self, sel);
}

static void cmi_impact_int(id self, SEL sel, double intensity)
{
    if (intensity > 0.05) {
        int ms = (intensity < 0.4) ? 16 : ((intensity > 0.8) ? 36 : 24);
        cmi_buzz(ms);
    }
    if (orig_impact_int) ((void (*)(id, SEL, double))orig_impact_int)(self, sel, intensity);
}

static void cmi_sel_chg(id self, SEL sel)
{
    cmi_buzz(16);
    if (orig_sel_chg) ((void (*)(id, SEL))orig_sel_chg)(self, sel);
}

static void cmi_notif_occ(id self, SEL sel, long type)
{
    cmi_buzz(type == 2 ? 55 : 35);
    if (orig_notif_occ) ((void (*)(id, SEL, long))orig_notif_occ)(self, sel, type);
}

static void cmi_hook_haptics(void)
{
    if (cmi_haptics_hooked) return;
    Class cls = objc_getClass("UIImpactFeedbackGenerator");
    if (!cls) return;
    cmi_haptics_hooked = true;
    Method m;
    if ((m = class_getInstanceMethod(cls, sel_registerName("impactOccurred"))) != NULL)
        orig_impact_occ = method_setImplementation(m, (IMP)cmi_impact_occ);
    if ((m = class_getInstanceMethod(cls, sel_registerName("impactOccurredWithIntensity:"))) != NULL)
        orig_impact_int = method_setImplementation(m, (IMP)cmi_impact_int);
    Class cSel = objc_getClass("UISelectionFeedbackGenerator");
    if (cSel && (m = class_getInstanceMethod(cSel, sel_registerName("selectionChanged"))) != NULL)
        orig_sel_chg = method_setImplementation(m, (IMP)cmi_sel_chg);
    Class cNot = objc_getClass("UINotificationFeedbackGenerator");
    if (cNot && (m = class_getInstanceMethod(cNot, sel_registerName("notificationOccurred:"))) != NULL)
        orig_notif_occ = method_setImplementation(m, (IMP)cmi_notif_occ);
}

static void cmi_torch_apply(unsigned long lvl)
{
    if (lvl > 4) lvl = 4;
    g_torch_level = lvl;
    if (lvl > 0) g_torch_last_on = lvl;
    int v = (int)lvl;
    (void)sysctlbyname("hw.polaris_torch", NULL, NULL, &v, sizeof(v));
    cmi_buzz(25);
}

static void cmi_torch_notify(id self, unsigned long lvl)
{
    SEL sPost = sel_registerName("_postLevelChangeNotification:");
    if (class_getInstanceMethod(object_getClass(self), sPost) != NULL)
        ((void (*)(id, SEL, unsigned long))objc_msgSend)(self, sPost, lvl);
}

static BOOL cmi_torch_yes(id self __attribute__((unused)), SEL sel __attribute__((unused))) { return YES; }
static BOOL cmi_torch_no(id self __attribute__((unused)), SEL sel __attribute__((unused))) { return NO; }
static unsigned long cmi_torch_level(id self __attribute__((unused)), SEL sel __attribute__((unused))) { return g_torch_level; }
static void cmi_torch_set_level(id self, SEL sel __attribute__((unused)), unsigned long lvl) { cmi_torch_apply(lvl); cmi_torch_notify(self, g_torch_level); }
static void cmi_torch_turn_on(id self, SEL sel __attribute__((unused)), id reason __attribute__((unused))) { cmi_torch_apply(g_torch_last_on ? g_torch_last_on : 3); cmi_torch_notify(self, g_torch_level); }
static void cmi_torch_turn_off(id self, SEL sel __attribute__((unused)), id reason __attribute__((unused))) { cmi_torch_apply(0); cmi_torch_notify(self, 0); }
static float cmi_av_level(id self __attribute__((unused)), SEL sel __attribute__((unused))) { return (float)g_torch_level / 4.0f; }
static BOOL cmi_av_set_level(id self __attribute__((unused)), SEL sel __attribute__((unused)), float level, id *err __attribute__((unused)))
{
    unsigned long lvl = 0;
    if (level > 0.01f) {
        lvl = (unsigned long)(level * 4.0f + 0.5f);
        if (lvl < 1) lvl = 1;
        if (lvl > 4) lvl = 4;
    }
    cmi_torch_apply(lvl);
    return YES;
}
static BOOL cmi_av_turn_on(id self __attribute__((unused)), SEL sel __attribute__((unused)), id *err __attribute__((unused))) { cmi_torch_apply(g_torch_last_on ? g_torch_last_on : 3); return YES; }
static void cmi_av_turn_off(id self __attribute__((unused)), SEL sel __attribute__((unused))) { cmi_torch_apply(0); }
static void cmi_torch_noop(id self __attribute__((unused)), SEL sel __attribute__((unused))) {}

static void cmi_hook_torch(void)
{
    Class cls; Method m;
    if (!cmi_torch_hooked && (cls = objc_getClass("SBUIFlashlightController")) != NULL) {
        cmi_torch_hooked = true;
        if ((m = class_getInstanceMethod(cls, sel_registerName("isAvailable"))) != NULL) method_setImplementation(m, (IMP)cmi_torch_yes);
        if ((m = class_getInstanceMethod(cls, sel_registerName("isOverheated"))) != NULL) method_setImplementation(m, (IMP)cmi_torch_no);
        if ((m = class_getInstanceMethod(cls, sel_registerName("level"))) != NULL) method_setImplementation(m, (IMP)cmi_torch_level);
        if ((m = class_getInstanceMethod(cls, sel_registerName("setLevel:"))) != NULL) method_setImplementation(m, (IMP)cmi_torch_set_level);
        if ((m = class_getInstanceMethod(cls, sel_registerName("turnFlashlightOnForReason:"))) != NULL) method_setImplementation(m, (IMP)cmi_torch_turn_on);
        if ((m = class_getInstanceMethod(cls, sel_registerName("turnFlashlightOffForReason:"))) != NULL) method_setImplementation(m, (IMP)cmi_torch_turn_off);
        if ((m = class_getInstanceMethod(cls, sel_registerName("warmUp"))) != NULL) method_setImplementation(m, (IMP)cmi_torch_noop);
        if ((m = class_getInstanceMethod(cls, sel_registerName("coolDown"))) != NULL) method_setImplementation(m, (IMP)cmi_torch_noop);
        if ((m = class_getClassMethod(cls, sel_registerName("deviceSupportsFlashlight"))) != NULL) method_setImplementation(m, (IMP)cmi_torch_yes);
    }
    if (!cmi_avflash_hooked && (cls = objc_getClass("AVFlashlight")) != NULL) {
        cmi_avflash_hooked = true;
        if ((m = class_getClassMethod(cls, sel_registerName("hasFlashlight"))) != NULL) method_setImplementation(m, (IMP)cmi_torch_yes);
        if ((m = class_getInstanceMethod(cls, sel_registerName("isAvailable"))) != NULL) method_setImplementation(m, (IMP)cmi_torch_yes);
        if ((m = class_getInstanceMethod(cls, sel_registerName("isOverheated"))) != NULL) method_setImplementation(m, (IMP)cmi_torch_no);
        if ((m = class_getInstanceMethod(cls, sel_registerName("flashlightLevel"))) != NULL) method_setImplementation(m, (IMP)cmi_av_level);
        if ((m = class_getInstanceMethod(cls, sel_registerName("setFlashlightLevel:withError:"))) != NULL) method_setImplementation(m, (IMP)cmi_av_set_level);
        if ((m = class_getInstanceMethod(cls, sel_registerName("turnPowerOnWithError:"))) != NULL) method_setImplementation(m, (IMP)cmi_av_turn_on);
        if ((m = class_getInstanceMethod(cls, sel_registerName("turnPowerOff"))) != NULL) method_setImplementation(m, (IMP)cmi_av_turn_off);
    }
}

static IMP orig_setup_pipeline = NULL;
static bool sb_orient_hooked = false;
static void sb_setup_pipeline_hook(id self, SEL _cmd, id arbiter);
static void cmi_image_added(const struct mach_header *hdr __attribute__((unused)), intptr_t slide __attribute__((unused)))
{
    const char *prog = getprogname();
    if (prog && strncmp(prog, "PhotosPoster", 12) == 0) {
        Class cls; Method m;
        if (!pp_layer_hooked && (cls = objc_getClass("PFParallaxImageLayer")) != NULL) {
            if ((m = class_getInstanceMethod(cls, sel_registerName("initWithImage:frame:zPosition:identifier:"))) != NULL) {
                orig_pp_layer_init = method_setImplementation(m, (IMP)cmi_pp_layer_init);
                pp_layer_hooked = true;
                os_log(OS_LOG_DEFAULT, "CMI_UIFIX_LAYER: hooked PFParallaxImageLayer");
            }
        }
    } else if (prog && strcmp(prog, "callservicesd") == 0) {
        cmi_hook_tonelibrary();
    } else if (prog && strcmp(prog, "com.apple.WebKit.GPU") == 0) {
    } else if (prog && strcmp(prog, "Preferences") == 0) {
        Class cls; Method m;
        cmi_hook_tonelibrary();
        cmi_hook_haptics();
        if (!pref_cb_hooked && (cls = objc_getClass("CBController")) != NULL) {
            pref_cb_hooked = true;
            if ((m = class_getInstanceMethod(cls, sel_registerName("activateWithCompletion:"))) != NULL)
                orig_cb_activate = method_setImplementation(m, (IMP)pref_cb_activate);
        }
    } else if (prog && strcmp(prog, "backboardd") == 0) {
        Class cls; Method m;
        if (!bb_ringer_hooked && (cls = objc_getClass("BKButtonHIDEventProcessor")) != NULL) {
            bb_ringer_hooked = true;
            if ((m = class_getInstanceMethod(cls, sel_registerName("ringerState"))) != NULL)
                (void)method_setImplementation(m, (IMP)bb27_ringer_state);
            if ((m = class_getInstanceMethod(cls, sel_registerName("initWithContext:"))) != NULL)
                orig_bb_button_init = method_setImplementation(m, (IMP)bb27_button_init_with_context);
        }
        if (!bb_cb_hooked && (cls = objc_getClass("CBBacklightNode")) != NULL) {
            bb_cb_hooked = true;
            if ((m = class_getInstanceMethod(cls, sel_registerName("getBacklightCalibration:"))) != NULL)
                orig_get_backlight_calib = method_setImplementation(m, (IMP)bb27_get_backlight_calib);
            bb_disable_auto_brightness_async();
        }
    } else if (prog && strcmp(prog, "SpringBoard") == 0) {
        Class cls; Method m;
        if (!sb_nc_hooked && (cls = objc_getClass("NSNotificationCenter")) != NULL) {
            sb_nc_hooked = true;
            if ((m = class_getInstanceMethod(cls, sel_registerName("addObserver:selector:name:object:"))) != NULL)
                orig_nc_add_obs = method_setImplementation(m, (IMP)sb_nc_add_obs);
            if ((m = class_getInstanceMethod(cls, sel_registerName("addObserverForName:object:queue:usingBlock:"))) != NULL)
                orig_nc_add_blk = method_setImplementation(m, (IMP)sb_nc_add_blk);
        }
        cmi_hook_tonelibrary();
        if (!sb_bls_hooked) cmi_hook_bls_watchdog();
        cmi_hook_torch();
        cmi_hook_haptics();
        if (!sb_lock_hooked && (cls = objc_getClass("SBLockHardwareButtonActions")) != NULL) {
            sb_lock_hooked = true;
            if ((m = class_getInstanceMethod(cls, sel_registerName("performLongPressActions"))) != NULL) orig_perform_long_press = method_setImplementation(m, (IMP)sb_perform_long_press_actions);
            if ((m = class_getInstanceMethod(cls, sel_registerName("performInitialButtonDownActions"))) != NULL) orig_init_down = method_setImplementation(m, (IMP)sb_init_down);
            if ((m = class_getInstanceMethod(cls, sel_registerName("performInitialButtonUpActions"))) != NULL) orig_init_up = method_setImplementation(m, (IMP)sb_init_up);
            if ((m = class_getInstanceMethod(cls, sel_registerName("performSinglePressAction"))) != NULL) orig_single_press = method_setImplementation(m, (IMP)sb_single_press);
            if ((m = class_getInstanceMethod(cls, sel_registerName("performSinglePressUpActions"))) != NULL) orig_single_press_up = method_setImplementation(m, (IMP)sb_single_press_up);
            if ((m = class_getInstanceMethod(cls, sel_registerName("performSinglePressUpActionsWithSourceType:"))) != NULL) orig_single_press_up_src = method_setImplementation(m, (IMP)sb_single_press_up_src);
        }
        if (!sb_lsm_hooked && (cls = objc_getClass("SBLockScreenManager")) != NULL) {
            sb_lsm_hooked = true;
            if ((m = class_getInstanceMethod(cls, sel_registerName("lockUIFromSource:withOptions:completion:"))) != NULL) orig_lock_ui = method_setImplementation(m, (IMP)sb_lock_ui_from_source);
            if ((m = class_getInstanceMethod(cls, sel_registerName("setPasscodeVisible:animated:"))) != NULL) orig_set_passcode_2 = method_setImplementation(m, (IMP)sb_set_passcode_2);
            if ((m = class_getInstanceMethod(cls, sel_registerName("setPasscodeVisible:animated:ignoringPreflightRequirementsForPresentation:"))) != NULL) orig_set_passcode_3 = method_setImplementation(m, (IMP)sb_set_passcode_3);
            if ((m = class_getInstanceMethod(cls, sel_registerName("_setPasscodeVisible:animated:"))) != NULL) orig_priv_passcode_2 = method_setImplementation(m, (IMP)sb_priv_passcode_2);
            if ((m = class_getInstanceMethod(cls, sel_registerName("_setPasscodeVisible:animated:ignoringPreflightRequirementsForPresentation:"))) != NULL) orig_priv_passcode_3 = method_setImplementation(m, (IMP)sb_priv_passcode_3);
        }
        if (!sb_classic_info_hooked && (cls = objc_getClass("SBApplicationInfo")) != NULL) {
            sb_classic_info_hooked = true;
            sb_hook_sel(cls, "disablesClassicMode", (IMP)sb_classic_ret_yes);
            sb_hook_sel(cls, "_disablesClassicMode", (IMP)sb_classic_ret_yes);
        }
        if (!sb_classic_app_hooked && (cls = objc_getClass("SBApplication")) != NULL) {
            sb_classic_app_hooked = true;
            sb_hook_sel(cls, "isClassic", (IMP)sb_classic_ret_no);
            sb_hook_sel(cls, "classicMode", (IMP)sb_classic_ret_zero);
            sb_hook_sel(cls, "_classicMode", (IMP)sb_classic_ret_zero);
            sb_hook_sel(cls, "defaultClassicMode", (IMP)sb_classic_ret_zero);
            sb_hook_sel(cls, "_defaultClassicMode", (IMP)sb_classic_ret_zero);
            sb_hook_sel(cls, "_currentClassicMode", (IMP)sb_classic_ret_zero);
            sb_hook_sel(cls, "_classicModeFromSupportedTypes", (IMP)sb_classic_ret_zero);
            sb_hook_sel(cls, "_classicModeForLaunchingSize:", (IMP)sb_classic_ret_zero_size);
            sb_hook_sel(cls, "_main_effectiveClassicMode", (IMP)sb_classic_ret_zero);
            sb_hook_sel(cls, "disablesClassicMode", (IMP)sb_classic_ret_yes);
            sb_hook_sel(cls, "_disablesClassicMode", (IMP)sb_classic_ret_yes);
            sb_hook_sel(cls, "classicAppNonFullScreenWithHomeAffordance", (IMP)sb_classic_ret_no);
            sb_hook_sel(cls, "classicAppWithRoundedCorners", (IMP)sb_classic_ret_no);
            sb_hook_sel(cls, "classicAppScaled", (IMP)sb_classic_ret_no);
            sb_hook_sel(cls, "classicAppZoomedIn", (IMP)sb_classic_ret_no);
            sb_hook_sel(cls, "_useClassicWrapperView", (IMP)sb_classic_ret_no);
            sb_hook_sel(cls, "_needsClassicModeBackground", (IMP)sb_classic_ret_no);
            sb_hook_sel(cls, "needsClassicModeBackground", (IMP)sb_classic_ret_no);
        }
        if (!sb_classic_handle_hooked && (cls = objc_getClass("SBDeviceApplicationSceneHandle")) != NULL) {
            sb_classic_handle_hooked = true;
            sb_hook_sel(cls, "isClassic", (IMP)sb_classic_ret_no);
            sb_hook_sel(cls, "classicMode", (IMP)sb_classic_ret_zero);
            sb_hook_sel(cls, "_classicMode", (IMP)sb_classic_ret_zero);
            sb_hook_sel(cls, "_main_effectiveClassicMode", (IMP)sb_classic_ret_zero);
            sb_hook_sel(cls, "_useClassicWrapperView", (IMP)sb_classic_ret_no);
            sb_hook_sel(cls, "_needsClassicModeBackground", (IMP)sb_classic_ret_no);
            sb_hook_sel(cls, "needsClassicModeBackground", (IMP)sb_classic_ret_no);
        }
        if (!sb_orient_hooked && (cls = objc_getClass("SBTraitsEmbeddedDisplayPipelineManager")) != NULL) {
            sb_orient_hooked = true;
            if ((m = class_getInstanceMethod(cls, sel_registerName("setupDefaultPipelineForArbiter:"))) != NULL)
                orig_setup_pipeline = method_setImplementation(m, (IMP)sb_setup_pipeline_hook);
        }
        if (!sb_auth_hooked && (cls = objc_getClass("SBFUserAuthenticationController")) != NULL) {
            sb_auth_hooked = true;
            if ((m = class_getInstanceMethod(cls, sel_registerName("revokeAuthenticationIfNecessaryForPublicReason:"))) != NULL) orig_revoke_1 = method_setImplementation(m, (IMP)sb_revoke_1);
            if ((m = class_getInstanceMethod(cls, sel_registerName("revokeAuthenticationIfNecessaryForPrivateReason:"))) != NULL) orig_revoke_2 = method_setImplementation(m, (IMP)sb_revoke_2);
            if ((m = class_getInstanceMethod(cls, sel_registerName("revokeAuthenticationImmediatelyIfNecessaryForPublicReason:"))) != NULL) orig_revoke_3 = method_setImplementation(m, (IMP)sb_revoke_3);
        }
    }
}


/* ============================================================================
 * CMI SLPI Auto-Rotation Bridge (backboardd + SpringBoard) & Compass Bridge
 * ============================================================================ */
static id g_sb_pipeline = nil;
static int g_sb_ori_tok = -1;
static int g_bb_ori_tok = -1;


static id cmi_read_ivar_id(id obj, const char *name)
{
    if (!obj || !name) return nil;
    Ivar iv = class_getInstanceVariable(object_getClass(obj), name);
    if (!iv) return nil;
    return *(id *)((uintptr_t)obj + (size_t)ivar_getOffset(iv));
}

static void sb_apply_orientation(uint64_t ori)
{
    if (!g_sb_pipeline || ori < 1 || ori > 4) return;
    Class cLock = objc_getClass("SBOrientationLockManager");
    if (cLock) {
        SEL sShared = sel_registerName("sharedInstance");
        SEL sLocked = sel_registerName("isUserLocked");
        if (class_getClassMethod(cLock, sShared)) {
            id lm = ((id (*)(id, SEL))objc_msgSend)((id)cLock, sShared);
            if (lm && class_getInstanceMethod(object_getClass(lm), sLocked)) {
                if (((BOOL (*)(id, SEL))objc_msgSend)(lm, sLocked)) return;
            }
        }
    }
    Ivar iv = class_getInstanceVariable(object_getClass(g_sb_pipeline), "_backlightIsOn");
    if (iv) *((uint8_t *)((uintptr_t)g_sb_pipeline + (size_t)ivar_getOffset(iv))) = 1;
    SEL sUpd = sel_registerName("_updateOrientationEventsEnabledState");
    if (class_getInstanceMethod(object_getClass(g_sb_pipeline), sUpd))
        ((void (*)(id, SEL))objc_msgSend)(g_sb_pipeline, sUpd);
    SEL sDef = sel_registerName("_updateOrientationInputsDeferralAnimated:");
    if (class_getInstanceMethod(object_getClass(g_sb_pipeline), sDef))
        ((void (*)(id, SEL, BOOL))objc_msgSend)(g_sb_pipeline, sDef, NO);

    id acc = cmi_read_ivar_id(g_sb_pipeline, "_accelerometer");
    bool acc_en = false;
    SEL sAccEn = sel_registerName("orientationEventsEnabled");
    if (acc && class_getInstanceMethod(object_getClass(acc), sAccEn))
        acc_en = ((BOOL (*)(id, SEL))objc_msgSend)(acc, sAccEn) != NO;
    if (!acc_en) {
        SEL sDidChg = sel_registerName("accelerometer:didChangeDeviceOrientation:");
        if (class_getInstanceMethod(object_getClass(g_sb_pipeline), sDidChg)) {
            ((void (*)(id, SEL, id, long))objc_msgSend)(g_sb_pipeline, sDidChg, acc, (long)ori);
        }
    }
}

static void sb_setup_pipeline_hook(id self, SEL _cmd, id arbiter)
{
    if (orig_setup_pipeline)
        ((void (*)(id, SEL, id))orig_setup_pipeline)(self, _cmd, arbiter);
    g_sb_pipeline = self;
    Ivar iv = class_getInstanceVariable(object_getClass(self), "_backlightIsOn");
    if (iv) *((uint8_t *)((uintptr_t)self + (size_t)ivar_getOffset(iv))) = 1;
    SEL sUpd = sel_registerName("_updateOrientationEventsEnabledState");
    if (class_getInstanceMethod(object_getClass(self), sUpd))
        ((void (*)(id, SEL))objc_msgSend)(self, sUpd);
    SEL sDef = sel_registerName("_updateOrientationInputsDeferralAnimated:");
    if (class_getInstanceMethod(object_getClass(self), sDef))
        ((void (*)(id, SEL, BOOL))objc_msgSend)(self, sDef, NO);
    if (g_sb_ori_tok < 0) {
        notify_register_dispatch("com.apple.backboardd.rawOrientation", &g_sb_ori_tok,
            dispatch_get_main_queue(), ^(int t) {
                uint64_t ori = 0;
                if (notify_get_state(t, &ori) == NOTIFY_STATUS_OK && ori >= 1 && ori <= 4) {
                    sb_apply_orientation(ori);
                }
            });
    }
}

static uint64_t g_bb_want_ori = 0;
static void bb_deliver_orient_if_needed(id inst, id sys, SEL sRecv, uint64_t ori, int ms)
{
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        if (g_bb_want_ori != ori) return;
        static int et = -1;
        uint64_t es = 0;
        if (et < 0) (void)notify_register_check("com.apple.backboardd.orientation", &et);
        if (et >= 0) (void)notify_get_state(et, &es);
        if (es != ori) {
            ((void (*)(id, SEL, id, long))objc_msgSend)(inst, sRecv, sys, (long)ori);
            if (et >= 0) (void)notify_get_state(et, &es);
            uifix_log("[%llu] backboardd: retry@%dms want=%llu eff=%llu\n",
                (unsigned long long)now_ms(), ms, (unsigned long long)ori, (unsigned long long)es);
        }
    });
}

static void bb_start_orient_listener(void)
{
    if (g_bb_ori_tok >= 0) return;
    notify_register_dispatch("com.polaris.slpi.orientation", &g_bb_ori_tok,
        dispatch_get_main_queue(), ^(int t) {
            uint64_t ori = 0;
            if (notify_get_state(t, &ori) != NOTIFY_STATUS_OK || ori < 1 || ori > 4) return;
            g_bb_want_ori = ori;
            Class cIf = objc_getClass("BKHIDSystemInterface");
            if (!cIf) return;
            id inst = ((id (*)(id, SEL))objc_msgSend)((id)cIf, sel_registerName("sharedInstance"));
            if (!inst) return;
            SEL sSys = sel_registerName("system");
            id sys = class_getInstanceMethod(object_getClass(inst), sSys)
                ? ((id (*)(id, SEL))objc_msgSend)(inst, sSys) : nil;
            SEL sRecv = sel_registerName("hidSystem:receivedUpdatedDeviceOrientation:");
            if (class_getInstanceMethod(object_getClass(inst), sRecv)) {
                ((void (*)(id, SEL, id, long))objc_msgSend)(inst, sRecv, sys, (long)ori);
                bb_deliver_orient_if_needed(inst, sys, sRecv, ori, 120);
                bb_deliver_orient_if_needed(inst, sys, sRecv, ori, 280);
                bb_deliver_orient_if_needed(inst, sys, sRecv, ori, 500);
            }
        });
}

typedef struct { double x, y, z; } CmiVec3;
static double g_cmi_comp_heading = 0.0, g_cmi_comp_gx = 0.0, g_cmi_comp_gy = 0.0, g_cmi_comp_gz = -1.0;
static id g_cmi_dm_obj = nil;
static bool cmi_compass_hooked = false;

static void cmi_compass_refresh(void)
{
    static int tok = -1;
    if (tok < 0) (void)notify_register_check("com.polaris.slpi.compass", &tok);
    if (tok >= 0) {
        uint64_t packed = 0;
        if (notify_get_state(tok, &packed) == 0 && packed != 0) {
            g_cmi_comp_heading = (double)((uint16_t)(packed & 0xffffu)) / 100.0;
            g_cmi_comp_gx = (double)((int16_t)((packed >> 16) & 0xffffu)) / 1000.0;
            g_cmi_comp_gy = (double)((int16_t)((packed >> 32) & 0xffffu)) / 1000.0;
            g_cmi_comp_gz = (double)((int16_t)((packed >> 48) & 0xffffu)) / 1000.0;
        }
    }
}

static id cmi_mm_deviceMotion(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    cmi_compass_refresh();
    if (!g_cmi_dm_obj) {
        Class c = objc_getClass("CompassTestDeviceMotion");
        if (c) {
            id obj = ((id(*)(id, SEL))objc_msgSend)((id)c, sel_registerName("alloc"));
            g_cmi_dm_obj = ((id(*)(id, SEL))objc_msgSend)(obj, sel_registerName("init"));
        }
    }
    if (g_cmi_dm_obj) {
        ((void(*)(id, SEL, double))objc_msgSend)(g_cmi_dm_obj, sel_registerName("setHeading:"), g_cmi_comp_heading);
        CmiVec3 g = { g_cmi_comp_gx, g_cmi_comp_gy, g_cmi_comp_gz };
        ((void(*)(id, SEL, CmiVec3))objc_msgSend)(g_cmi_dm_obj, sel_registerName("setGravity:"), g);
        id ret = ((id(*)(id, SEL))objc_msgSend)(g_cmi_dm_obj, sel_registerName("retain"));
        return ((id(*)(id, SEL))objc_msgSend)(ret, sel_registerName("autorelease"));
    }
    return nil;
}

static void cmi_compass_image_added(const struct mach_header *mh, intptr_t slide)
{
    (void)mh; (void)slide;
    if (!cmi_compass_hooked) {
        Class cls = objc_getClass("CompassMotionManager");
        if (cls != NULL) {
            Method m = class_getInstanceMethod(cls, sel_registerName("deviceMotion"));
            if (m != NULL) {
                cmi_compass_hooked = true;
                method_setImplementation(m, (IMP)cmi_mm_deviceMotion);
            }
        }
    }
}


/* ---- InCallService scene/UI diagnostic logger ---- */
/* ---- SpringBoard & InCallService full-screen call UI fixes ---- */
static void (*orig_sb_incall_req)(id, SEL, id, id, id) = NULL;
static void hook_sb_incall_req(id self, SEL _cmd, id client, id config, id completion) {
    /* Drop spurious Continuity dismissed presentation requests that hide full-screen call UI */
    if (config) {
        id desc = ((id(*)(id, SEL))objc_msgSend)(config, sel_registerName("description"));
        const char *dstr = desc ? ((const char*(*)(id, SEL))objc_msgSend)(desc, sel_registerName("UTF8String")) : NULL;
        if (dstr && strstr(dstr, "preferredPresentationMode = dismissed") &&
            strstr(dstr, "prefersContinuityDisplayForFullScreenPresentation = YES")) {
            return;
        }
    }
    if (orig_sb_incall_req) orig_sb_incall_req(self, _cmd, client, config, completion);
}

static void sb_incall_setup_diag(void) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500LL * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        Class cls = objc_getClass("SBInCallPresentationManager");
        if (!cls) return;
        Method m = class_getInstanceMethod(cls, sel_registerName("_handlePresentationRequestFromClient:withConfiguration:completion:"));
        if (m) {
            orig_sb_incall_req = (void(*)(id, SEL, id, id, id))method_getImplementation(m);
            method_setImplementation(m, (IMP)hook_sb_incall_req);
        }
    });
}

static BOOL hook_provider_dynamic_ui(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return NO;
}

static void incall_setup_diag(void) {
    /* Disable China GreenTea 3P HUD early-return in PHInCallRootViewController so native full-screen call UI shows */
    Class pcls = objc_getClass("TUCallProvider");
    if (pcls) {
        Method pm = class_getInstanceMethod(pcls, sel_registerName("supportsDynamicSystemUI"));
        if (pm) method_setImplementation(pm, (IMP)hook_provider_dynamic_ui);
    }
}

/* ---- imagent / InCallService BGSystemTaskScheduler deadlock fix (dasd stripped) ---- */
static bool bgst_hooked = false;
static BOOL bgst_register_noop(id s, SEL c, id i, id q, id h) { (void)s;(void)c;(void)i;(void)q;(void)h; return YES; }
static BOOL bgst_submit_noop(id s, SEL c, id r, id *e) { (void)s;(void)c;(void)r; if (e) *e = NULL; return YES; }
static BOOL bgst_cancel_noop(id s, SEL c, id i, id *e) { (void)s;(void)c;(void)i; if (e) *e = NULL; return YES; }
static BOOL bgst_deregister_noop(id s, SEL c, id i) { (void)s;(void)c;(void)i; return YES; }
static id   bgst_task_req_noop(id s, SEL c, id i) { (void)s;(void)c;(void)i; return NULL; }

static void bgst_image_added(const struct mach_header *mh, intptr_t slide)
{
    (void)mh; (void)slide;
    if (bgst_hooked) return;
    Class cls = objc_getClass("BGSystemTaskScheduler");
    if (!cls) return;
    Method m;
    if ((m = class_getInstanceMethod(cls, sel_registerName("registerForTaskWithIdentifier:usingQueue:launchHandler:"))))
        method_setImplementation(m, (IMP)bgst_register_noop);
    if ((m = class_getInstanceMethod(cls, sel_registerName("submitTaskRequest:error:"))))
        method_setImplementation(m, (IMP)bgst_submit_noop);
    if ((m = class_getInstanceMethod(cls, sel_registerName("cancelTaskRequestWithIdentifier:error:"))))
        method_setImplementation(m, (IMP)bgst_cancel_noop);
    if ((m = class_getInstanceMethod(cls, sel_registerName("deregisterTaskWithIdentifier:"))))
        method_setImplementation(m, (IMP)bgst_deregister_noop);
    if ((m = class_getInstanceMethod(cls, sel_registerName("taskRequestForIdentifier:"))))
        method_setImplementation(m, (IMP)bgst_task_req_noop);
    bgst_hooked = true;
}


/* ---- SpringBoard: skip Setup.app (PurpleBuddy) after native DataMigrator progress bar ---- */
static bool g_sb_setup_hooked = false;
static BOOL sb_ret_no_0(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }
static BOOL sb_ret_no_1(id self, SEL _cmd, BOOL a) { (void)self; (void)_cmd; (void)a; return NO; }
static BOOL sb_ret_yes_0(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }

static void sb_setup_bypass_image_added(const struct mach_header *mh, intptr_t slide)
{
    (void)mh; (void)slide;
    if (g_sb_setup_hooked) return;
    Class cls = objc_getClass("SBSetupManager");
    if (!cls) return;
    Method m;
    if ((m = class_getInstanceMethod(cls, sel_registerName("isInSetupMode"))))
        method_setImplementation(m, (IMP)sb_ret_no_0);
    if ((m = class_getInstanceMethod(cls, sel_registerName("isInSetupModeForDeviceMigration"))))
        method_setImplementation(m, (IMP)sb_ret_no_0);
    if ((m = class_getInstanceMethod(cls, sel_registerName("isInSetupModeReadyToExit"))))
        method_setImplementation(m, (IMP)sb_ret_yes_0);
    if ((m = class_getInstanceMethod(cls, sel_registerName("_setInSetupMode:"))))
        method_setImplementation(m, (IMP)sb_ret_no_1);
    if ((m = class_getInstanceMethod(cls, sel_registerName("_isInSetupMode"))))
        method_setImplementation(m, (IMP)sb_ret_no_0);
    g_sb_setup_hooked = true;
}

__attribute__((constructor))
static void cmi_uifix_init(void)
{
    const char *prog = getprogname();
    if (prog && strcmp(prog, "backboardd") == 0) {
        bb_start_orient_listener();
    } else if (prog && strcmp(prog, "SpringBoard") == 0) {
        sb_incall_setup_diag();
        _dyld_register_func_for_add_image(sb_setup_bypass_image_added);
        sb_setup_bypass_image_added(NULL, 0);
    } else if (prog && strcmp(prog, "callservicesd") == 0) {
        static int g_tl_stop_tok = -1;
        if (g_tl_stop_tok < 0) {
            notify_register_dispatch("com.cmi.call.stop_ringtone", &g_tl_stop_tok,
                dispatch_get_main_queue(), ^(int t) { (void)t; tl_stop_current_player(); });
        }
    } else if (prog && strcmp(prog, "Compass") == 0) {
        _dyld_register_func_for_add_image(cmi_compass_image_added);
    } else if (prog && (strcmp(prog, "imagent") == 0 || strcmp(prog, "InCallService") == 0)) {
        _dyld_register_func_for_add_image(bgst_image_added);
        bgst_image_added(NULL, 0);
        if (strcmp(prog, "InCallService") == 0) incall_setup_diag();
    }
    _dyld_register_func_for_add_image(cmi_image_added);
    cmi_image_added(NULL, 0);
}
