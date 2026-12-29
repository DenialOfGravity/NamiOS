/* uiprobe.m — On-device UI target & static/moving detector via AXRuntime.
 * Outputs compact touch targets in panel pixels (1080x2340) + static/moving state,
 * or compact UI state summary via --state-json.
 */
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <dlfcn.h>
#import <mach/mach.h>
#import <math.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <stdint.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <time.h>
#import <unistd.h>

static const double PANEL_W = 1080.0;
static const double PANEL_H = 2340.0;
static const double DEFAULT_LOGICAL_W = 375.0;
static const double DEFAULT_LOGICAL_H = 812.0;

static double g_logical_w = DEFAULT_LOGICAL_W;
static double g_logical_h = DEFAULT_LOGICAL_H;

/* AXRuntime trait bit for secure text fields (password / passcode inputs). */
static const uint64_t AX_TRAIT_SECURE_TEXT_FIELD = 0x2000000ULL;

typedef void (*ax_set_enabled_fn)(Boolean);
typedef Boolean (*ax_get_enabled_fn)(void);

/* Dynamic IOKit function typedefs so uiprobe needs no extra link flags. */
typedef mach_port_t io_object_t_dyn;
typedef io_object_t_dyn io_service_t_dyn;
typedef io_object_t_dyn io_connect_t_dyn;
typedef io_object_t_dyn io_registry_entry_t_dyn;
typedef CFMutableDictionaryRef (*io_service_matching_fn)(const char *);
typedef io_service_t_dyn (*io_service_get_matching_fn)(mach_port_t, CFDictionaryRef);
typedef CFTypeRef (*io_reg_search_prop_fn)(io_registry_entry_t_dyn, const char *, CFStringRef, CFAllocatorRef, uint32_t);
typedef kern_return_t (*io_service_open_fn)(io_service_t_dyn, task_port_t, uint32_t, io_connect_t_dyn *);
typedef kern_return_t (*io_service_close_fn)(io_connect_t_dyn);
typedef kern_return_t (*io_object_release_fn)(io_object_t_dyn);
typedef kern_return_t (*io_connect_call_scalar_fn)(io_connect_t_dyn, uint32_t, const uint64_t *, uint32_t, uint64_t *, uint32_t *);

static BOOL valid_logical_dims(double w, double h) {
    return isfinite(w) && isfinite(h) && w >= 200.0 && w <= 600.0 && h >= 400.0 && h <= 1400.0;
}

static BOOL pixel_canvas_to_logical(double px_w, double px_h, double scale_hint, double *out_w, double *out_h) {
    if (!isfinite(px_w) || !isfinite(px_h) || px_w <= 0.0 || px_h <= 0.0) return NO;
    /* Normalize to portrait to match PANEL_W x PANEL_H. */
    if (px_w > px_h) {
        double tmp = px_w;
        px_w = px_h;
        px_h = tmp;
    }
    if (valid_logical_dims(px_w, px_h)) {
        *out_w = px_w;
        *out_h = px_h;
        return YES;
    }
    /* Known 3x NamiOS canvas presets (namictl canvas 320|360|375|390). */
    int iw = (int)llround(px_w), ih = (int)llround(px_h);
    if (iw == 960 && ih == 2080)  { *out_w = 320.0; *out_h = 2080.0 / 3.0; return YES; }
    if (iw == 1080 && ih == 2340) { *out_w = 360.0; *out_h = 780.0; return YES; }
    if (iw == 1125 && ih == 2436) { *out_w = 375.0; *out_h = 812.0; return YES; }
    if (iw == 1170 && ih == 2532) { *out_w = 390.0; *out_h = 844.0; return YES; }

    double scale = (isfinite(scale_hint) && scale_hint >= 1.0 && scale_hint <= 4.0) ? scale_hint : 3.0;
    double lw = px_w / scale;
    double lh = px_h / scale;
    if (valid_logical_dims(lw, lh)) {
        *out_w = lw;
        *out_h = lh;
        return YES;
    }
    return NO;
}

static BOOL detect_canvas_via_cadisplay(double *out_w, double *out_h) {
    void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_LAZY);
    if (!qc) return NO;
    Class CADisp = NSClassFromString(@"CADisplay");
    if (!CADisp || ![CADisp respondsToSelector:sel_registerName("mainDisplay")]) return NO;
    id disp = ((id(*)(id, SEL))objc_msgSend)(CADisp, sel_registerName("mainDisplay"));
    if (!disp || ![disp respondsToSelector:sel_registerName("bounds")]) return NO;

    CGRect b = ((CGRect(*)(id, SEL))objc_msgSend)(disp, sel_registerName("bounds"));
    double scale = 0.0;
    if ([disp respondsToSelector:sel_registerName("currentMode")]) {
        id mode = ((id(*)(id, SEL))objc_msgSend)(disp, sel_registerName("currentMode"));
        if (mode && [mode respondsToSelector:sel_registerName("preferredScale")]) {
            scale = (double)((CGFloat(*)(id, SEL))objc_msgSend)(mode, sel_registerName("preferredScale"));
        }
    }
    if (scale <= 0.0 && [disp respondsToSelector:sel_registerName("scale")]) {
        scale = (double)((CGFloat(*)(id, SEL))objc_msgSend)(disp, sel_registerName("scale"));
    }
    return pixel_canvas_to_logical(b.size.width, b.size.height, scale, out_w, out_h);
}

static BOOL reg_u32_dyn(io_reg_search_prop_fn search_fn, io_registry_entry_t_dyn entry, CFStringRef key, uint32_t *out) {
    /* kIORegistryIterateRecursively (1) | kIORegistryIterateParents (2) = 3 */
    CFTypeRef prop = search_fn(entry, "IOService", key, kCFAllocatorDefault, 3);
    if (!prop) return NO;
    BOOL ok = NO;
    if (CFGetTypeID(prop) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)prop) >= 4) {
        uint32_t v = 0;
        memcpy(&v, CFDataGetBytePtr((CFDataRef)prop), sizeof(v));
        if (v > 0) {
            *out = v;
            ok = YES;
        }
    } else if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
        int32_t v = 0;
        if (CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt32Type, &v) && v > 0) {
            *out = (uint32_t)v;
            ok = YES;
        }
    }
    CFRelease(prop);
    return ok;
}

static BOOL detect_canvas_via_iomfb(double *out_w, double *out_h) {
    void *iok = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (!iok) return NO;
    io_service_matching_fn matching_fn = (io_service_matching_fn)dlsym(iok, "IOServiceMatching");
    io_service_get_matching_fn get_svc_fn = (io_service_get_matching_fn)dlsym(iok, "IOServiceGetMatchingService");
    io_reg_search_prop_fn search_fn = (io_reg_search_prop_fn)dlsym(iok, "IORegistryEntrySearchCFProperty");
    io_service_open_fn open_fn = (io_service_open_fn)dlsym(iok, "IOServiceOpen");
    io_service_close_fn close_fn = (io_service_close_fn)dlsym(iok, "IOServiceClose");
    io_object_release_fn release_fn = (io_object_release_fn)dlsym(iok, "IOObjectRelease");
    io_connect_call_scalar_fn scalar_fn = (io_connect_call_scalar_fn)dlsym(iok, "IOConnectCallScalarMethod");
    if (!matching_fn || !get_svc_fn || !release_fn) return NO;

    io_service_t_dyn fb = get_svc_fn(MACH_PORT_NULL, matching_fn("IOMobileFramebuffer"));
    if (!fb) return NO;

    uint32_t cw = 0, ch = 0;
    if (search_fn &&
        reg_u32_dyn(search_fn, fb, CFSTR("canvas-width"), &cw) &&
        reg_u32_dyn(search_fn, fb, CFSTR("canvas-height"), &ch)) {
        release_fn(fb);
        return pixel_canvas_to_logical((double)cw, (double)ch, 3.0, out_w, out_h);
    }

    BOOL ok = NO;
    if (open_fn && close_fn && scalar_fn) {
        io_connect_t_dyn conn = 0;
        if (open_fn(fb, mach_task_self(), 0, &conn) == KERN_SUCCESS) {
            uint64_t out[2] = { 0, 0 };
            uint32_t cnt = 2;
            /* IOMobileFramebuffer selector 8: get canvas size */
            if (scalar_fn(conn, 8, NULL, 0, out, &cnt) == KERN_SUCCESS && out[0] > 0 && out[1] > 0) {
                ok = pixel_canvas_to_logical((double)out[0], (double)out[1], 3.0, out_w, out_h);
            }
            close_fn(conn);
        }
    }
    release_fn(fb);
    return ok;
}

static BOOL detect_canvas_via_ax(Class AXEl, double *out_w, double *out_h) {
    if (!AXEl) return NO;
    id sys = ((id(*)(id, SEL))objc_msgSend)(AXEl, sel_registerName("systemWideElement"));
    if (!sys) return NO;
    id sbApp = ((id(*)(id, SEL))objc_msgSend)(sys, sel_registerName("springBoardApplication"));
    id sysApp = ((id(*)(id, SEL))objc_msgSend)(sys, sel_registerName("systemApplication"));
    NSMutableArray *cands = [NSMutableArray array];
    if (sysApp) {
        id curApps = ((id(*)(id, SEL))objc_msgSend)(sysApp, sel_registerName("currentApplications"));
        if (curApps) [cands addObjectsFromArray:curApps];
    }
    if (sbApp) [cands addObject:sbApp];

    for (id app in cands) {
        if ([app respondsToSelector:sel_registerName("frame")]) {
            CGRect f = ((CGRect(*)(id, SEL))objc_msgSend)(app, sel_registerName("frame"));
            if (pixel_canvas_to_logical(f.size.width, f.size.height, 3.0, out_w, out_h)) {
                return YES;
            }
        }
        if ([app respondsToSelector:sel_registerName("visibleFrame")]) {
            CGRect f = ((CGRect(*)(id, SEL))objc_msgSend)(app, sel_registerName("visibleFrame"));
            if (pixel_canvas_to_logical(f.size.width, f.size.height, 3.0, out_w, out_h)) {
                return YES;
            }
        }
    }
    return NO;
}

static void detect_logical_canvas(Class AXEl) {
    double lw = DEFAULT_LOGICAL_W, lh = DEFAULT_LOGICAL_H;
    if (detect_canvas_via_cadisplay(&lw, &lh) ||
        detect_canvas_via_iomfb(&lw, &lh) ||
        detect_canvas_via_ax(AXEl, &lw, &lh)) {
        g_logical_w = lw;
        g_logical_h = lh;
    } else {
        g_logical_w = DEFAULT_LOGICAL_W;
        g_logical_h = DEFAULT_LOGICAL_H;
    }
}

static uint64_t current_uptime_ms(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL;
}

@interface UITarget : NSObject
@property (nonatomic, copy) NSString *bundle;
@property (nonatomic, copy) NSString *label;
@property (nonatomic, copy) NSString *value;
@property (nonatomic, copy) NSString *ident;
@property (nonatomic, copy) NSString *role;
@property (nonatomic, copy) NSString *axRole;
@property (nonatomic, assign) uint64_t traits;
@property (nonatomic, assign) CGRect ptFrame;
@property (nonatomic, assign) int px, py, pw, ph, cx, cy;
@property (nonatomic, assign) BOOL moving;
@property (nonatomic, assign) int dx, dy;
@property (nonatomic, strong) id axEl;
@end

@implementation UITarget
@end

static NSString *role_for_traits(uint64_t t) {
    NSMutableArray<NSString *> *parts = [NSMutableArray array];
    if (t & 0x1ULL)                   [parts addObject:@"btn"];
    if (t & 0x2ULL)                   [parts addObject:@"link"];
    if (t & 0x1000ULL)                [parts addObject:@"slider"];
    if (t & 0x10000ULL)               [parts addObject:@"hdr"];
    if (t & 0x4ULL)                   [parts addObject:@"img"];
    if (t & 0x40ULL)                  [parts addObject:@"txt"];
    if (t & AX_TRAIT_SECURE_TEXT_FIELD) [parts addObject:@"secure"];
    if (t & 0x8ULL)                   [parts addObject:@"sel"];
    if (t & 0x100ULL)                 [parts addObject:@"off"];
    if ([parts count] == 0) return @"el";
    return [parts componentsJoinedByString:@","];
}

static NSString *clean_str(id obj) {
    if (!obj) return @"";
    NSString *s = [obj isKindOfClass:[NSString class]] ? (NSString *)obj : [obj description];
    if (!s || [s isEqualToString:@"0"]) return @"";
    s = [s stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
    s = [s stringByReplacingOccurrencesOfString:@"\r" withString:@" "];
    s = [s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if ([s length] > 100) s = [[s substringToIndex:97] stringByAppendingString:@"..."];
    return s;
}

static void ensure_ax_enabled(void) {
    void *libax = dlopen("/usr/lib/libAccessibility.dylib", RTLD_NOW);
    if (!libax) return;
    ax_get_enabled_fn get_en = (ax_get_enabled_fn)dlsym(libax, "_AXSApplicationAccessibilityEnabled");
    ax_set_enabled_fn set_en = (ax_set_enabled_fn)dlsym(libax, "_AXSApplicationAccessibilitySetEnabled");
    if (get_en && set_en && !get_en()) {
        set_en(true);
        usleep(180000);
    }
}

static void collect_app(id app, BOOL include_all, NSMutableArray<UITarget *> *out, NSMutableArray<NSString *> *bundles) {
    if (!app) return;
    NSString *bundle = clean_str(((id(*)(id, SEL))objc_msgSend)(app, sel_registerName("bundleId")));
    if ([bundle length] == 0) bundle = @"unknown";
    if (![bundles containsObject:bundle]) [bundles addObject:bundle];

    id els = ((id(*)(id, SEL))objc_msgSend)(app, sel_registerName("visibleElements"));
    if (!els || [els count] == 0) {
        els = ((id(*)(id, SEL))objc_msgSend)(app, sel_registerName("explorerElements"));
    }
    if (!els) return;

    double sx = PANEL_W / g_logical_w;
    double sy = PANEL_H / g_logical_h;

    for (id el in els) {
        CGRect f = ((CGRect(*)(id, SEL))objc_msgSend)(el, sel_registerName("frame"));
        if (f.size.width < 1.0 || f.size.height < 1.0) continue;
        if (f.origin.x + f.size.width <= 0 || f.origin.y + f.size.height <= 0) continue;
        if (f.origin.x >= g_logical_w + 2 || f.origin.y >= g_logical_h + 2) continue;

        NSString *lbl = clean_str(((id(*)(id, SEL))objc_msgSend)(el, sel_registerName("label")));
        NSString *val = clean_str(((id(*)(id, SEL))objc_msgSend)(el, sel_registerName("value")));
        NSString *ident = clean_str(((id(*)(id, SEL))objc_msgSend)(el, sel_registerName("identifier")));
        uint64_t traits = ((uint64_t(*)(id, SEL))objc_msgSend)(el, sel_registerName("traits"));
        NSString *axRole = @"";
        if ([el respondsToSelector:sel_registerName("roleDescription")]) {
            axRole = clean_str(((id(*)(id, SEL))objc_msgSend)(el, sel_registerName("roleDescription")));
        }

        if (!include_all && [lbl length] == 0 && [ident length] == 0 && [val length] == 0) {
            continue;
        }

        UITarget *t = [UITarget new];
        t.bundle = bundle;
        t.label = lbl;
        t.value = val;
        t.ident = ident;
        t.traits = traits;
        t.role = role_for_traits(traits);
        t.axRole = axRole;
        t.ptFrame = f;
        t.px = (int)llround(f.origin.x * sx);
        t.py = (int)llround(f.origin.y * sy);
        t.pw = (int)llround(f.size.width * sx);
        t.ph = (int)llround(f.size.height * sy);
        t.cx = t.px + t.pw / 2;
        t.cy = t.py + t.ph / 2;
        if (t.cx < 0) t.cx = 0;
        if (t.cx >= (int)PANEL_W) t.cx = (int)PANEL_W - 1;
        if (t.cy < 0) t.cy = 0;
        if (t.cy >= (int)PANEL_H) t.cy = (int)PANEL_H - 1;
        t.axEl = el;
        [out addObject:t];
    }
}

static NSArray<UITarget *> *snapshot(Class AXEl, BOOL include_all, NSArray<NSString *> **out_bundles) {
    id sys = ((id(*)(id, SEL))objc_msgSend)(AXEl, sel_registerName("systemWideElement"));
    id sysApp = ((id(*)(id, SEL))objc_msgSend)(sys, sel_registerName("systemApplication"));
    id sbApp = ((id(*)(id, SEL))objc_msgSend)(sys, sel_registerName("springBoardApplication"));

    NSMutableArray<UITarget *> *out = [NSMutableArray array];
    NSMutableArray<NSString *> *bundles = [NSMutableArray array];

    id curApps = sysApp ? ((id(*)(id, SEL))objc_msgSend)(sysApp, sel_registerName("currentApplications")) : nil;
    if (curApps && [curApps count] > 0) {
        for (id app in curApps) {
            collect_app(app, include_all, out, bundles);
        }
    }
    if ([out count] == 0 && sbApp) {
        collect_app(sbApp, include_all, out, bundles);
    }
    if (out_bundles) *out_bundles = bundles;
    return out;
}

static int diff_snapshots(NSArray<UITarget *> *prev, NSArray<UITarget *> *curr) {
    int moving_count = 0;
    NSMutableIndexSet *used = [NSMutableIndexSet indexSet];

    for (UITarget *c in curr) {
        NSInteger bestIdx = -1;
        double bestDist = 1e9;
        for (NSUInteger i = 0; i < [prev count]; i++) {
            if ([used containsIndex:i]) continue;
            UITarget *p = prev[i];
            if (![p.bundle isEqualToString:c.bundle]) continue;
            if (![p.label isEqualToString:c.label]) continue;
            if (![p.ident isEqualToString:c.ident]) continue;
            double d = fabs(p.ptFrame.origin.x - c.ptFrame.origin.x)
                     + fabs(p.ptFrame.origin.y - c.ptFrame.origin.y)
                     + fabs(p.ptFrame.size.width - c.ptFrame.size.width)
                     + fabs(p.ptFrame.size.height - c.ptFrame.size.height);
            if (d < bestDist) {
                bestDist = d;
                bestIdx = (NSInteger)i;
            }
        }
        if (bestIdx >= 0) {
            [used addIndex:(NSUInteger)bestIdx];
            UITarget *p = prev[(NSUInteger)bestIdx];
            double delta = fabs(p.ptFrame.origin.x - c.ptFrame.origin.x)
                         + fabs(p.ptFrame.origin.y - c.ptFrame.origin.y)
                         + fabs(p.ptFrame.size.width - c.ptFrame.size.width)
                         + fabs(p.ptFrame.size.height - c.ptFrame.size.height);
            if (delta > 1.5) {
                c.moving = YES;
                c.dx = c.cx - p.cx;
                c.dy = c.cy - p.cy;
                moving_count++;
            } else {
                c.moving = NO;
            }
        } else {
            // Newly appeared element between samples
            c.moving = YES;
            moving_count++;
        }
    }
    return moving_count;
}

static BOOL target_matches(UITarget *t, NSString *query) {
    if (!query || [query length] == 0) return YES;
    NSStringCompareOptions opts = NSCaseInsensitiveSearch;
    if ([t.label rangeOfString:query options:opts].location != NSNotFound) return YES;
    if ([t.ident rangeOfString:query options:opts].location != NSNotFound) return YES;
    if ([t.value rangeOfString:query options:opts].location != NSNotFound) return YES;
    return NO;
}

static BOOL str_contains_ci(NSString *hay, NSString *needle) {
    if (!hay || !needle || [hay length] == 0 || [needle length] == 0) return NO;
    return [hay rangeOfString:needle options:NSCaseInsensitiveSearch].location != NSNotFound;
}

static BOOL str_eq_ci(NSString *a, NSString *b) {
    if (!a || !b) return NO;
    return [a caseInsensitiveCompare:b] == NSOrderedSame;
}

static NSDictionary *build_state_json_dict(NSArray<NSString *> *bundles, NSArray<UITarget *> *curr, int moving_count) {
    NSString *fg = @"";
    BOOL has_springboard = NO;
    BOOL is_control_center = NO;
    BOOL is_notification_center = NO;
    BOOL is_lock_screen = NO;
    BOOL is_passcode_pad = NO;
    BOOL is_modal_alert = NO;
    BOOL has_secure_text_field = NO;
    NSString *home_page_hint = @"";

    for (NSString *b in bundles) {
        if ([b isEqualToString:@"com.apple.springboard"]) {
            has_springboard = YES;
        }
        if (str_contains_ci(b, @"ControlCenter")) {
            is_control_center = YES;
        }
        if ([fg length] == 0 && ![b isEqualToString:@"com.apple.springboard"] && ![b isEqualToString:@"unknown"]) {
            fg = b;
        }
    }
    if ([fg length] == 0) {
        if (has_springboard) {
            fg = @"com.apple.springboard";
        } else if ([bundles count] > 0) {
            fg = bundles[0];
        }
    }

    BOOL saw_emergency = NO;
    BOOL saw_delete = NO;
    BOOL saw_passcode_prompt = NO;
    BOOL saw_cancel_btn = NO;
    BOOL saw_confirm_btn = NO;
    BOOL saw_alert_ident = NO;
    BOOL saw_lock_cue = NO;
    BOOL saw_sb_lock_ident = NO;
    int cc_controls = 0;
    NSMutableSet<NSString *> *keypad_digits = [NSMutableSet set];

    for (UITarget *t in curr) {
        NSString *lbl = t.label ?: @"";
        NSString *val = t.value ?: @"";
        NSString *ident = t.ident ?: @"";
        NSString *axRole = t.axRole ?: @"";
        BOOL is_btn = (t.traits & 0x1ULL) != 0;

        /* Secure text field detection: AX secure trait 0x2000000 or password/secure role. */
        if ((t.traits & AX_TRAIT_SECURE_TEXT_FIELD) != 0 ||
            str_contains_ci(axRole, @"secure") ||
            str_contains_ci(axRole, @"password") ||
            str_contains_ci(ident, @"SecureTextField") ||
            str_contains_ci(ident, @"PasswordField")) {
            has_secure_text_field = YES;
        }

        /* Passcode pad cues. */
        if (str_contains_ci(ident, @"SBUIPasscode") ||
            str_contains_ci(ident, @"PasscodeLock") ||
            str_contains_ci(ident, @"SBLockScreenPasscode") ||
            str_contains_ci(ident, @"PasscodeField")) {
            is_passcode_pad = YES;
        }
        if (str_contains_ci(ident, @"SBLockScreen") || str_contains_ci(ident, @"CSCoverSheet") ||
            str_contains_ci(ident, @"CoverSheet") || str_contains_ci(ident, @"LockScreen")) {
            saw_sb_lock_ident = YES;
            saw_lock_cue = YES;
        }
        if (str_contains_ci(lbl, @"Enter Passcode") || str_contains_ci(lbl, @"Touch ID or Enter Passcode") ||
            str_contains_ci(lbl, @"Face ID or Enter Passcode") || str_contains_ci(lbl, @"Require Passcode")) {
            saw_passcode_prompt = YES;
        }
        if (str_eq_ci(lbl, @"Emergency") || str_contains_ci(ident, @"EmergencyCall")) {
            saw_emergency = YES;
        }
        if (str_eq_ci(lbl, @"Delete") || str_eq_ci(lbl, @"Backspace") || str_contains_ci(ident, @"DeleteButton")) {
            saw_delete = YES;
        }
        if (is_btn && [lbl length] == 1) {
            unichar ch = [lbl characterAtIndex:0];
            if (ch >= '0' && ch <= '9') {
                [keypad_digits addObject:lbl];
            }
        }
        if (is_btn && [lbl length] >= 1) {
            unichar ch = [lbl characterAtIndex:0];
            if (ch >= '0' && ch <= '9' && ([lbl length] == 1 || [lbl characterAtIndex:1] == ' ')) {
                [keypad_digits addObject:[NSString stringWithCharacters:&ch length:1]];
            }
        }

        /* Lock screen cues. */
        if (str_contains_ci(lbl, @"Swipe up to unlock") || str_contains_ci(lbl, @"Swipe up to open") ||
            str_contains_ci(lbl, @"Press home to unlock") || str_contains_ci(lbl, @"Press home to open") ||
            str_contains_ci(ident, @"CSQuickActions") || str_contains_ci(ident, @"LockScreen")) {
            saw_lock_cue = YES;
        }

        /* Control Center cues. */
        if (str_contains_ci(ident, @"ControlCenter") || str_contains_ci(ident, @"CCUI") ||
            str_contains_ci(t.bundle, @"ControlCenter")) {
            is_control_center = YES;
        }
        if ([t.bundle isEqualToString:@"com.apple.springboard"] &&
            (str_eq_ci(lbl, @"Airplane Mode") || str_eq_ci(lbl, @"Screen Mirroring") ||
             str_eq_ci(lbl, @"Orientation Lock") || str_eq_ci(lbl, @"Brightness") ||
             str_eq_ci(lbl, @"Focus") || str_eq_ci(lbl, @"Do Not Disturb") ||
             str_eq_ci(lbl, @"Low Power Mode"))) {
            cc_controls++;
        }

        /* Notification Center cues. */
        if (str_contains_ci(ident, @"NotificationCenter") || str_contains_ci(ident, @"NCNotification") ||
            str_contains_ci(lbl, @"Notification Center") || str_contains_ci(lbl, @"No Older Notifications") ||
            str_contains_ci(lbl, @"Clear All Notifications")) {
            is_notification_center = YES;
        }

        /* Modal alert / dialog cues. */
        if (str_contains_ci(ident, @"UIAlertController") || str_contains_ci(ident, @"SBAlertItem") ||
            str_contains_ci(ident, @"_UIAlert") || str_contains_ci(axRole, @"alert")) {
            saw_alert_ident = YES;
        }
        if (is_btn) {
            if (str_eq_ci(lbl, @"Cancel") || str_eq_ci(lbl, @"Don't Allow") ||
                str_eq_ci(lbl, @"Don\u2019t Allow") || str_eq_ci(lbl, @"Not Now") ||
                str_eq_ci(lbl, @"Dismiss") || str_eq_ci(lbl, @"Deny") ||
                str_eq_ci(lbl, @"Close")) {
                saw_cancel_btn = YES;
            }
            if (str_eq_ci(lbl, @"OK") || str_eq_ci(lbl, @"Allow") ||
                str_eq_ci(lbl, @"Allow Once") || str_eq_ci(lbl, @"Allow While Using App") ||
                str_eq_ci(lbl, @"Continue") || str_eq_ci(lbl, @"Trust") ||
                str_eq_ci(lbl, @"Open") || str_eq_ci(lbl, @"Settings")) {
                saw_confirm_btn = YES;
            }
        }

        /* Home screen page hint (e.g. "Page 1 of 2"). */
        if ([home_page_hint length] == 0 && [t.bundle isEqualToString:@"com.apple.springboard"]) {
            if (str_contains_ci(val, @"Page ") && str_contains_ci(val, @" of ")) {
                home_page_hint = val;
            } else if (str_contains_ci(lbl, @"Page ") && str_contains_ci(lbl, @" of ")) {
                home_page_hint = lbl;
            }
        }
    }

    if (saw_passcode_prompt ||
        (saw_emergency && (saw_delete || [keypad_digits count] >= 6 || has_secure_text_field)) ||
        ([keypad_digits count] >= 9 && (saw_delete || saw_sb_lock_ident || has_secure_text_field))) {
        is_passcode_pad = YES;
    }
    if (saw_lock_cue || is_passcode_pad) {
        is_lock_screen = YES;
    }
    if (cc_controls >= 2) {
        is_control_center = YES;
    }
    if (saw_alert_ident || (saw_cancel_btn && saw_confirm_btn && !is_passcode_pad)) {
        is_modal_alert = YES;
    }

    return @{
        @"logical_w": @((int)llround(g_logical_w)),
        @"logical_h": @((int)llround(g_logical_h)),
        @"panel_w": @((int)PANEL_W),
        @"panel_h": @((int)PANEL_H),
        @"bundles": bundles ?: @[],
        @"foreground_bundle": fg ?: @"",
        @"is_lock_screen": @(is_lock_screen),
        @"is_passcode_pad": @(is_passcode_pad),
        @"is_modal_alert": @(is_modal_alert),
        @"is_control_center": @(is_control_center),
        @"is_notification_center": @(is_notification_center),
        @"has_secure_text_field": @(has_secure_text_field),
        @"target_count": @((int)[curr count]),
        @"moving_count": @(moving_count),
        @"home_page_hint": home_page_hint ?: @"",
        @"uptime_ms": @(current_uptime_ms()),
    };
}

static void usage(void) {
    fprintf(stderr,
        "usage: uiprobe [--sample-ms N] [--wait-idle MS] [--find TEXT] [--index N]\n"
        "               [--coords] [--press] [--json] [--state-json] [--all]\n");
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    int sample_ms = 120;
    int wait_idle_ms = 0;
    NSString *find_query = nil;
    int pick_index = -1;
    BOOL coords_only = NO;
    BOOL do_press = NO;
    BOOL json_out = NO;
    BOOL state_json_out = NO;
    BOOL include_all = NO;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--sample-ms") && i + 1 < argc) {
            sample_ms = atoi(argv[++i]);
            if (sample_ms < 0) sample_ms = 0;
            if (sample_ms > 60000) sample_ms = 60000;
        } else if (!strcmp(argv[i], "--wait-idle")) {
            wait_idle_ms = 2000;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') {
                wait_idle_ms = atoi(argv[++i]);
                if (wait_idle_ms > 600000) wait_idle_ms = 600000;
            }
        } else if (!strcmp(argv[i], "--find") && i + 1 < argc) {
            find_query = [NSString stringWithUTF8String:argv[++i]];
            if (!find_query) {
                fprintf(stderr, "uiprobe: invalid UTF-8 for --find\n");
                return 2;
            }
        } else if (!strcmp(argv[i], "--index") && i + 1 < argc) {
            pick_index = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--coords")) {
            coords_only = YES;
        } else if (!strcmp(argv[i], "--press")) {
            do_press = YES;
        } else if (!strcmp(argv[i], "--json")) {
            json_out = YES;
        } else if (!strcmp(argv[i], "--state-json")) {
            state_json_out = YES;
        } else if (!strcmp(argv[i], "--all")) {
            include_all = YES;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage();
            return 0;
        } else {
            fprintf(stderr, "uiprobe: unknown arg: %s\n", argv[i]);
            usage();
            return 2;
        }
    }

    @autoreleasepool {
        ensure_ax_enabled();
        void *h = dlopen("/System/Library/PrivateFrameworks/AXRuntime.framework/AXRuntime", RTLD_NOW);
        if (!h) {
            fprintf(stderr, "uiprobe: dlopen AXRuntime failed: %s\n", dlerror());
            return 1;
        }
        Class AXEl = NSClassFromString(@"AXElement");
        if (!AXEl) {
            fprintf(stderr, "uiprobe: AXElement class missing\n");
            return 1;
        }

        detect_logical_canvas(AXEl);

        NSArray<NSString *> *bundles = @[];
        NSArray<UITarget *> *prev = snapshot(AXEl, include_all, &bundles);
        NSArray<UITarget *> *curr = prev;
        int moving_count = 0;
        int elapsed_ms = 0;

        if (wait_idle_ms > 0) {
            int step = sample_ms > 0 ? sample_ms : 120;
            while (elapsed_ms < wait_idle_ms) {
                usleep((useconds_t)step * 1000);
                elapsed_ms += step;
                curr = snapshot(AXEl, include_all, &bundles);
                moving_count = diff_snapshots(prev, curr);
                BOOL target_static = YES;
                if (find_query) {
                    BOOL any_match = NO;
                    for (UITarget *t in curr) {
                        if (target_matches(t, find_query)) {
                            any_match = YES;
                            if (t.moving) target_static = NO;
                        }
                    }
                    if (!any_match) target_static = NO;
                } else {
                    target_static = (moving_count == 0 && [curr count] > 0);
                }
                if (target_static) break;
                prev = curr;
            }
        } else if (sample_ms > 0) {
            usleep((useconds_t)sample_ms * 1000);
            elapsed_ms = sample_ms;
            curr = snapshot(AXEl, include_all, &bundles);
            moving_count = diff_snapshots(prev, curr);
        }

        if (state_json_out) {
            NSDictionary *state = build_state_json_dict(bundles, curr, moving_count);
            NSData *data = [NSJSONSerialization dataWithJSONObject:state options:0 error:nil];
            if (data) {
                fwrite([data bytes], 1, [data length], stdout);
                fputc('\n', stdout);
            }
            return 0;
        }

        // Filter if --find or --index
        NSMutableArray<UITarget *> *matched = [NSMutableArray array];
        for (NSUInteger i = 0; i < [curr count]; i++) {
            UITarget *t = curr[i];
            if (pick_index >= 0) {
                if ((int)i == pick_index) [matched addObject:t];
            } else if (target_matches(t, find_query)) {
                [matched addObject:t];
            }
        }

        if (do_press) {
            if ([matched count] == 0) {
                fprintf(stderr, "uiprobe: no matching target\n");
                return 3;
            }
            UITarget *t = matched[0];
            BOOL ok = NO;
            if ([t.axEl respondsToSelector:sel_registerName("press")]) {
                ok = ((BOOL(*)(id, SEL))objc_msgSend)(t.axEl, sel_registerName("press"));
            }
            printf("pressed #%d (%d,%d) \"%s\" ok=%d %s\n",
                   pick_index >= 0 ? pick_index : 0, t.cx, t.cy,
                   [t.label UTF8String], ok ? 1 : 0, t.moving ? "moving" : "static");
            return ok ? 0 : 4;
        }

        if (coords_only) {
            if ([matched count] == 0) {
                fprintf(stderr, "uiprobe: no matching target\n");
                return 3;
            }
            UITarget *t = matched[0];
            printf("%d %d %s %s\n", t.cx, t.cy, t.moving ? "moving" : "static", [t.label UTF8String]);
            return 0;
        }

        if (json_out) {
            NSMutableArray *items = [NSMutableArray array];
            for (NSUInteger i = 0; i < [curr count]; i++) {
                UITarget *t = curr[i];
                if (pick_index >= 0 && (int)i != pick_index) continue;
                if (pick_index < 0 && !target_matches(t, find_query)) continue;
                [items addObject:@{
                    @"idx": @(i),
                    @"bundle": t.bundle,
                    @"role": t.role,
                    @"label": t.label,
                    @"value": t.value,
                    @"id": t.ident,
                    @"cx": @(t.cx),
                    @"cy": @(t.cy),
                    @"frame": @[@(t.px), @(t.py), @(t.pw), @(t.ph)],
                    @"static": @(!t.moving),
                    @"dx": @(t.dx),
                    @"dy": @(t.dy),
                }];
            }
            NSDictionary *doc = @{
                @"logical_w": @((int)llround(g_logical_w)),
                @"logical_h": @((int)llround(g_logical_h)),
                @"panel_w": @((int)PANEL_W),
                @"panel_h": @((int)PANEL_H),
                @"bundles": bundles,
                @"screen_static": @(moving_count == 0),
                @"moving_count": @(moving_count),
                @"sample_ms": @(elapsed_ms),
                @"count": @([items count]),
                @"targets": items,
            };
            NSData *data = [NSJSONSerialization dataWithJSONObject:doc options:0 error:nil];
            if (data) {
                fwrite([data bytes], 1, [data length], stdout);
                fputc('\n', stdout);
            }
            return 0;
        }

        NSString *bstr = [bundles count] ? [bundles componentsJoinedByString:@","] : @"none";
        if ([curr count] == 0) {
            printf("ui: %s | 0 targets (display off or no AX elements)\n", [bstr UTF8String]);
            return 0;
        }
        if (moving_count == 0) {
            printf("ui: %s | %lu targets | static (%dms)\n",
                   [bstr UTF8String], (unsigned long)[curr count], elapsed_ms);
        } else {
            printf("ui: %s | %lu targets | MOVING (%d moving, %dms)\n",
                   [bstr UTF8String], (unsigned long)[curr count], moving_count, elapsed_ms);
        }
        for (NSUInteger i = 0; i < [curr count]; i++) {
            UITarget *t = curr[i];
            if (pick_index >= 0 && (int)i != pick_index) continue;
            if (pick_index < 0 && !target_matches(t, find_query)) continue;
            printf("#%lu [%s] (%d,%d) %dx%d %s",
                   (unsigned long)i,
                   [t.role UTF8String],
                   t.cx, t.cy, t.pw, t.ph,
                   t.moving ? "MOVING" : "static");
            if (t.moving && (t.dx || t.dy)) printf("(%+d,%+d)", t.dx, t.dy);
            if ([t.label length]) printf(" \"%s\"", [t.label UTF8String]);
            if ([t.value length]) printf(" val=\"%s\"", [t.value UTF8String]);
            if ([t.ident length]) printf(" id=%s", [t.ident UTF8String]);
            printf("\n");
        }
    }
    return 0;
}
