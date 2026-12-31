#include <sys/stat.h>
/*
 * cmi-gpsd: SM8250 + SDX55M 5G Modem GNSS (QMI_SVC_LOC 0x10 over /dev/cmi_qrtr QRTR v2)
 *           -> iOS 27.3 locationd (CLSimulationManager) bridge daemon.
 */
#import <Foundation/Foundation.h>
#import <CoreLocation/CoreLocation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <dlfcn.h>
#import <xpc/xpc.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <time.h>
#include <signal.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <net/if.h>

#define SIOCGA80211                  0xc02869c9u
#define APPLE80211_IOC_BSSID         9

struct apple80211req_user {
    char     req_if_name[16];
    int32_t  req_type;
    int32_t  req_val;
    uint32_t req_len;
    uint64_t req_data __attribute__((aligned(8)));
};

#define QRTR_DEV_PATH                "/dev/cmi_qrtr"
#define QRTR_PROTO_VER_2             3u
#define QRTR_TYPE_DATA               1u
#define QRTR_TYPE_HELLO              2u
#define QRTR_TYPE_NEW_SERVER         4u
#define QRTR_TYPE_NEW_LOOKUP         6u
#define QRTR_LOCAL_NODE              1u
#define QRTR_LOCAL_PORT              0x4010u

#define QMI_SVC_DMS                  0x02u
#define QMI_DMS_GET_OP_MODE_REQ      0x002Du
#define QMI_DMS_SET_OP_MODE_REQ      0x002Eu

#define QMI_SVC_LOC                  0x10u
#define QMI_LOC_REG_EVENTS_REQ       0x0021u
#define QMI_LOC_START_REQ            0x0022u
#define QMI_LOC_STOP_REQ             0x0023u
#define QMI_LOC_EVENT_POS_IND        0x0024u
#define QMI_LOC_EVENT_SV_IND         0x0025u
#define QMI_LOC_EVENT_NMEA_IND       0x0026u
#define QMI_LOC_SET_ENGINE_LOCK_REQ  0x003Au
#define QMI_LOC_GET_ENGINE_LOCK_REQ  0x003Bu
#define QMI_LOC_SET_OP_MODE_REQ      0x004Au

#define LOG_PATH                     "/private/var/tmp/cmi_gpsd.log"
#define STATUS_PATH                  "/private/var/tmp/cmi_gpsd.status.json"
#define LAST_FIX_PATH                "/private/var/local/gps_last_fix.txt"

@interface CLSimulationManager : NSObject
@property (assign, nonatomic) uint8_t locationDeliveryBehavior;
@property (assign, nonatomic) double locationDistance;
@property (assign, nonatomic) double locationInterval;
@property (assign, nonatomic) double locationSpeed;
@property (assign, nonatomic) uint8_t locationRepeatBehavior;
- (void)clearSimulatedLocations;
- (void)appendSimulatedLocation:(CLLocation *)location;
- (void)startLocationSimulation;
- (void)stopLocationSimulation;
- (void)flush;
@end

static volatile sig_atomic_t g_stop = 0;
static CLSimulationManager *g_sim = nil;
static BOOL g_sim_started = NO;
static uint64_t g_fix_count = 0;
static uint32_t g_last_sv_cnt = 0;
static uint32_t g_last_sv_used = 0;
static float g_last_best_cn0 = 0.0f;

static void gps_log(const char *fmt, ...)
{
    char buf[512];
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    int pfx = snprintf(buf, sizeof(buf), "[%02d:%02d:%02d] ",
                       tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + pfx, sizeof(buf) - (size_t)pfx, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    size_t total = (size_t)pfx + (size_t)n;
    if (total >= sizeof(buf)) total = sizeof(buf) - 1;
    FILE *f = fopen(LOG_PATH, "a");
    if (f) {
        fwrite(buf, 1, total, f);
        if (total == 0 || buf[total - 1] != '\n') fputc('\n', f);
        fclose(f);
    }
}

static void write_status(int has_fix, double lat, double lon, double alt,
                         double hacc, double vacc, double speed, double course)
{
    FILE *f = fopen(STATUS_PATH ".tmp", "w");
    if (!f) return;
    fprintf(f,
        "{\n"
        "  \"has_fix\": %s,\n"
        "  \"fix_count\": %llu,\n"
        "  \"lat\": %.7f,\n"
        "  \"lon\": %.7f,\n"
        "  \"alt_m\": %.2f,\n"
        "  \"hacc_m\": %.2f,\n"
        "  \"vacc_m\": %.2f,\n"
        "  \"speed_mps\": %.2f,\n"
        "  \"course_deg\": %.2f,\n"
        "  \"sv_visible\": %u,\n"
        "  \"sv_tracked\": %u,\n"
        "  \"best_cn0_dbhz\": %.1f,\n"
        "  \"updated_unix\": %lld\n"
        "}\n",
        has_fix ? "true" : "false",
        (unsigned long long)g_fix_count,
        lat, lon, alt, hacc, vacc, speed, course,
        g_last_sv_cnt, g_last_sv_used, g_last_best_cn0,
        (long long)time(NULL));
    fclose(f);
    rename(STATUS_PATH ".tmp", STATUS_PATH);
}

static void save_last_fix(double lat, double lon, double alt, double hacc)
{
    FILE *f = fopen(LAST_FIX_PATH ".tmp", "w");
    if (!f) return;
    fprintf(f, "%.7f %.7f %.2f %.2f %lld\n", lat, lon, alt, hacc, (long long)time(NULL));
    fclose(f);
    rename(LAST_FIX_PATH ".tmp", LAST_FIX_PATH);
}

static int load_last_fix(double *lat, double *lon, double *alt, double *hacc)
{
    FILE *f = fopen(LAST_FIX_PATH, "r");
    if (!f) return 0;
    long long ts = 0;
    int n = fscanf(f, "%lf %lf %lf %lf %lld", lat, lon, alt, hacc, &ts);
    fclose(f);
    if (n >= 4 && isfinite(*lat) && isfinite(*lon) && fabs(*lat) > 0.1 && fabs(*lon) > 0.1)
        return 1;
    return 0;
}

static time_t g_last_push_ts = 0;
static double g_last_push_lat = 0.0, g_last_push_lon = 0.0;
static double g_cur_lat = 0.0, g_cur_lon = 0.0, g_cur_alt = 35.0, g_cur_hacc = 25.0;
static volatile int g_have_cur_fix = 0;
static volatile time_t g_gnss_fix_ts = 0;
static pid_t g_last_locationd_pid = -1;

static pid_t find_locationd_pid(void)
{
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t sz = 0;
    if (sysctl(mib, 3, NULL, &sz, NULL, 0) != 0 || sz == 0) return -1;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(sz + 4096);
    if (!procs) return -1;
    size_t rsz = sz + 4096;
    pid_t found = -1;
    if (sysctl(mib, 3, procs, &rsz, NULL, 0) == 0) {
        size_t cnt = rsz / sizeof(struct kinfo_proc);
        for (size_t i = 0; i < cnt; i++) {
            if (strcmp(procs[i].kp_proc.p_comm, "locationd") == 0) {
                found = procs[i].kp_proc.p_pid;
                break;
            }
        }
    }
    free(procs);
    return found;
}

static double g_last_push_hacc = 999.0;
static inline int system_clock_synced(void) { return time(NULL) >= 1700000000; }

static void push_location_to_locationd(double lat, double lon, double alt,
                                       double hacc, double vacc,
                                       double speed, double course)
{
    g_cur_lat = lat; g_cur_lon = lon; g_cur_alt = alt; g_cur_hacc = hacc;
    g_have_cur_fix = 1;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            if (!system_clock_synced()) {
                return; /* Wait for NTP clock sync so we never feed 1970 timestamps into locationd */
            }
            pid_t lpid = find_locationd_pid();
            if (lpid <= 0) {
                gps_log("Defer push: locationd not running yet");
                return;
            }
            static time_t g_locationd_seen_ts = 0;
            time_t now_chk = time(NULL);
            if (lpid != g_last_locationd_pid) {
                if (g_last_locationd_pid > 0) {
                    gps_log("Detected locationd restart (%d -> %d), waiting 6s settle",
                            (int)g_last_locationd_pid, (int)lpid);
                }
                g_last_locationd_pid = lpid;
                g_locationd_seen_ts = now_chk;
                g_sim = nil;
                g_sim_started = NO;
                return;
            }
            if ((now_chk - g_locationd_seen_ts) < 6) {
                return;
            }

            time_t now = time(NULL);
            double dlat = fabs(lat - g_last_push_lat);
            double dlon = fabs(lon - g_last_push_lon);
            double eff_hacc_chk = (hacc >= 5.0 && hacc <= 200.0) ? hacc : 10.0;
            BOOL acc_improved = (g_last_push_hacc - eff_hacc_chk >= 10.0);
            if (g_sim_started) {
                /* Never call appendSimulatedLocation while running (crashes locationd) */
                if ((!acc_improved && dlat < 0.0001 && dlon < 0.0001) || (now - g_last_push_ts) < 5)
                    return;
            }
            if (!g_sim) {
                Class cls = objc_getClass("CLSimulationManager");
                if (!cls) { gps_log("ERR: CLSimulationManager nil"); return; }
                g_sim = [[cls alloc] init];
            }
            double eff_hacc = (hacc >= 5.0 && hacc <= 200.0) ? hacc : 10.0;
            double eff_vacc = (vacc >= 5.0 && vacc <= 100.0) ? vacc : 5.0;
            double eff_crs  = (course > 0.0 && course <= 360.0) ? course : 90.0;
            double eff_spd  = (speed > 0.1 && speed < 150.0) ? speed : 1.0;
            double eff_alt  = isfinite(alt) ? alt : 35.0;

            CLLocation *l1 = [[CLLocation alloc] initWithCoordinate:CLLocationCoordinate2DMake(lat, lon)
                                                           altitude:eff_alt
                                                 horizontalAccuracy:eff_hacc
                                                   verticalAccuracy:eff_vacc
                                                             course:eff_crs
                                                              speed:eff_spd
                                                          timestamp:[NSDate date]];
            [g_sim stopLocationSimulation];
            [g_sim clearSimulatedLocations];
            g_sim.locationDeliveryBehavior = 1; /* Immediate: obey locationInterval */
            g_sim.locationRepeatBehavior = 1;   /* RepeatLast */
            g_sim.locationInterval = 5.0;       /* 0.20 Hz: light on locationd while keeping instant fix */
            g_sim.locationSpeed = 0.0;
            g_sim.locationDistance = 0.0;
            [g_sim appendSimulatedLocation:l1];
            [g_sim startLocationSimulation];
            [g_sim flush];

            BOOL first = !g_sim_started;
            g_sim_started = YES;
            g_last_push_ts = now;
            g_last_push_lat = lat;
            g_last_push_lon = lon;
            g_last_push_hacc = eff_hacc;
            gps_log("%s fix to locationd[%d]: %.6f, %.6f (alt=%.1fm hacc=%.1fm)",
                    first ? "PUSHED initial" : "UPDATED", (int)lpid, lat, lon, eff_alt, eff_hacc);
        }
    });
}

/* ---- Apple Wi-Fi WPS (gs-loc-cn.apple.com/clls/wloc) fallback when GNSS has no fix ---- */

static int get_current_wifi_bssid(char out_bssid[32])
{
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return -1;
    uint8_t mac[6] = {0};
    struct apple80211req_user req;
    memset(&req, 0, sizeof(req));
    strlcpy(req.req_if_name, "en0", sizeof(req.req_if_name));
    req.req_type = APPLE80211_IOC_BSSID;
    req.req_len  = sizeof(mac);
    req.req_data = (uint64_t)(uintptr_t)mac;
    int rc = ioctl(sock, SIOCGA80211, &req);
    close(sock);
    if (rc != 0) return -1;
    if ((mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0) return -1;
    snprintf(out_bssid, 32, "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return 0;
}

static void pb_append_varint(NSMutableData *d, uint64_t v)
{
    uint8_t b;
    while (v > 0x7fu) {
        b = (uint8_t)((v & 0x7fu) | 0x80u);
        [d appendBytes:&b length:1];
        v >>= 7;
    }
    b = (uint8_t)v;
    [d appendBytes:&b length:1];
}

static void pb_append_bytes(NSMutableData *d, uint32_t field, const void *bytes, NSUInteger len)
{
    pb_append_varint(d, ((uint64_t)field << 3) | 2u);
    pb_append_varint(d, (uint64_t)len);
    [d appendBytes:bytes length:len];
}

static int pb_read_varint(const uint8_t *buf, size_t len, size_t *pos, uint64_t *out)
{
    uint64_t v = 0;
    int shift = 0;
    while (*pos < len && shift < 64) {
        uint8_t b = buf[(*pos)++];
        v |= (uint64_t)(b & 0x7fu) << shift;
        if (!(b & 0x80u)) { *out = v; return 0; }
        shift += 7;
    }
    return -1;
}

static int query_apple_wps(NSArray<NSString *> *bssids, double *out_lat, double *out_lon,
                           double *out_alt, double *out_hacc)
{
    if (bssids.count == 0) return -1;
    NSMutableData *pb = [NSMutableData data];
    for (NSString *b in bssids) {
        NSData *bd = [b dataUsingEncoding:NSUTF8StringEncoding];
        NSMutableData *wdev = [NSMutableData data];
        pb_append_bytes(wdev, 1, bd.bytes, bd.length);
        pb_append_bytes(pb, 2, wdev.bytes, wdev.length);
    }
    pb_append_varint(pb, (3u << 3) | 0u); pb_append_varint(pb, 0);
    pb_append_varint(pb, (4u << 3) | 0u); pb_append_varint(pb, 20);

    NSMutableData *body = [NSMutableData data];
    static const uint8_t hdr_prefix[] =
        "\x00\x01\x00\x05" "en_US"
        "\x00\x13" "com.apple.locationd"
        "\x00\x0a" "24C69.18.0"
        "\x00\x00\x00\x01\x00\x00\x00";
    [body appendBytes:hdr_prefix length:sizeof(hdr_prefix) - 1];
    uint8_t pb_len_b = (uint8_t)pb.length;
    if (pb.length > 255) return -1;
    [body appendBytes:&pb_len_b length:1];
    [body appendData:pb];

    NSArray<NSString *> *urls = @[
        @"https://gs-loc-cn.apple.com/clls/wloc",
        @"https://gs-loc.apple.com/clls/wloc"
    ];
    NSSet<NSString *> *targetSet = [NSSet setWithArray:bssids];
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = 4.0;
    cfg.timeoutIntervalForResource = 5.0;
    NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];

    int found = 0;
    for (NSString *urlStr in urls) {
        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:urlStr]];
        req.HTTPMethod = @"POST";
        [req setValue:@"application/x-www-form-urlencoded" forHTTPHeaderField:@"Content-Type"];
        [req setValue:@"locationd/3188.0.11.0.2 CFNetwork/1568 Darwin/24.0.0" forHTTPHeaderField:@"User-Agent"];
        req.HTTPBody = body;

        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block NSData *respData = nil;
        __block NSError *respErr = nil;
        NSURLSessionDataTask *task = [sess dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
            (void)resp;
            respData = data;
            respErr = err;
            dispatch_semaphore_signal(sem);
        }];
        [task resume];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC)));

        if (respErr || !respData || respData.length <= 10) {
            gps_log("WPS %s err=%s len=%lu", urlStr.UTF8String,
                    respErr ? respErr.localizedDescription.UTF8String : "none",
                    (unsigned long)(respData ? respData.length : 0));
            continue;
        }

        const uint8_t *p = (const uint8_t *)respData.bytes + 10;
        size_t plen = respData.length - 10;
        size_t pos = 0;

        double m_wsum = 0, m_lat = 0, m_lon = 0, m_alt = 0, m_hacc = 0;
        int m_cnt = 0;
        double a_wsum = 0, a_lat = 0, a_lon = 0, a_alt = 0, a_hacc = 0;
        int a_cnt = 0;

        while (pos < plen) {
            uint64_t tag = 0;
            if (pb_read_varint(p, plen, &pos, &tag) != 0) break;
            uint32_t fn = (uint32_t)(tag >> 3), wt = (uint32_t)(tag & 7u);
            if (wt == 0) {
                uint64_t dummy;
                if (pb_read_varint(p, plen, &pos, &dummy) != 0) break;
            } else if (wt == 2) {
                uint64_t flen = 0;
                if (pb_read_varint(p, plen, &pos, &flen) != 0 || pos + flen > plen) break;
                const uint8_t *sub = p + pos;
                pos += (size_t)flen;
                if (fn == 2) {
                    NSString *apBssid = nil;
                    double lat = -180.0, lon = -180.0, alt = 35.0, hacc = 65.0;
                    int has_lat = 0, has_lon = 0;
                    size_t sp = 0;
                    while (sp < flen) {
                        uint64_t stag = 0;
                        if (pb_read_varint(sub, (size_t)flen, &sp, &stag) != 0) break;
                        uint32_t sfn = (uint32_t)(stag >> 3), swt = (uint32_t)(stag & 7u);
                        if (swt == 0) {
                            uint64_t dv; if (pb_read_varint(sub, (size_t)flen, &sp, &dv) != 0) break;
                        } else if (swt == 2) {
                            uint64_t slen = 0;
                            if (pb_read_varint(sub, (size_t)flen, &sp, &slen) != 0 || sp + slen > flen) break;
                            if (sfn == 1) {
                                apBssid = [[[NSString alloc] initWithBytes:sub + sp length:(NSUInteger)slen encoding:NSUTF8StringEncoding] lowercaseString];
                            } else if (sfn == 2) {
                                const uint8_t *lp = sub + sp;
                                size_t lpos = 0;
                                while (lpos < slen) {
                                    uint64_t ltag = 0;
                                    if (pb_read_varint(lp, (size_t)slen, &lpos, &ltag) != 0) break;
                                    uint32_t lfn = (uint32_t)(ltag >> 3), lwt = (uint32_t)(ltag & 7u);
                                    if (lwt == 0) {
                                        uint64_t lv = 0;
                                        if (pb_read_varint(lp, (size_t)slen, &lpos, &lv) != 0) break;
                                        int64_t sv = (int64_t)lv;
                                        if (lfn == 1) { lat = (double)sv * 1e-8; has_lat = 1; }
                                        else if (lfn == 2) { lon = (double)sv * 1e-8; has_lon = 1; }
                                        else if (lfn == 3 && sv > 0 && sv < 5000) hacc = (double)sv;
                                        else if (lfn == 5 && sv > -500 && sv < 10000) alt = (double)sv;
                                    } else if (lwt == 2) {
                                        uint64_t dlen = 0;
                                        if (pb_read_varint(lp, (size_t)slen, &lpos, &dlen) != 0 || lpos + dlen > slen) break;
                                        lpos += (size_t)dlen;
                                    } else if (lwt == 1) { lpos += 8; }
                                    else if (lwt == 5) { lpos += 4; }
                                    else break;
                                }
                            }
                            sp += (size_t)slen;
                        } else if (swt == 1) { sp += 8; }
                        else if (swt == 5) { sp += 4; }
                        else break;
                    }
                    if (has_lat && has_lon && fabs(lat) <= 90.0 && fabs(lon) <= 180.0 &&
                        lat != -180.0 && lon != -180.0 && (fabs(lat) > 0.1 || fabs(lon) > 0.1)) {
                        double w = 1.0 / (hacc * hacc);
                        a_wsum += w; a_lat += lat * w; a_lon += lon * w; a_alt += alt * w; a_hacc += hacc * w; a_cnt++;
                        if (apBssid && [targetSet containsObject:apBssid]) {
                            m_wsum += w; m_lat += lat * w; m_lon += lon * w; m_alt += alt * w; m_hacc += hacc * w; m_cnt++;
                        }
                    }
                }
            } else if (wt == 1) { pos += 8; }
            else if (wt == 5) { pos += 4; }
            else break;
        }

        if (m_cnt > 0 && m_wsum > 0) {
            *out_lat = m_lat / m_wsum;
            *out_lon = m_lon / m_wsum;
            *out_alt = m_alt / m_wsum;
            *out_hacc = m_hacc / m_wsum;
            gps_log("WPS matched %d/%d APs via %s -> %.6f, %.6f (hacc=%.1fm)",
                    m_cnt, a_cnt, urlStr.UTF8String, *out_lat, *out_lon, *out_hacc);
            found = 1;
            break;
        } else if (a_cnt > 0 && a_wsum > 0) {
            *out_lat = a_lat / a_wsum;
            *out_lon = a_lon / a_wsum;
            *out_alt = a_alt / a_wsum;
            *out_hacc = fmax(a_hacc / a_wsum, 50.0);
            gps_log("WPS neighbor fallback (%d APs) via %s -> %.6f, %.6f (hacc=%.1fm)",
                    a_cnt, urlStr.UTF8String, *out_lat, *out_lon, *out_hacc);
            found = 1;
            break;
        }
    }
    [sess finishTasksAndInvalidate];
    return found ? 0 : -1;
}

static void *wps_thread(void *arg)
{
    (void)arg;
    char last_bssid[32] = {0};
    time_t last_wps_ok = 0;

    while (!g_stop) {
        if (!system_clock_synced()) {
            sleep(1);
            continue;
        }
        @autoreleasepool {
            time_t now = time(NULL);
            /* If hardware GNSS has a fresh fix (< 60s), yield to hardware GNSS */
            if (g_gnss_fix_ts != 0 && (now - g_gnss_fix_ts) < 60) {
                sleep(5);
                continue;
            }
            char cur_bssid[32] = {0};
            if (get_current_wifi_bssid(cur_bssid) == 0) {
                int bssid_changed = (strcmp(cur_bssid, last_bssid) != 0);
                if (bssid_changed || last_wps_ok == 0 || (now - last_wps_ok) >= 600) {
                    NSMutableArray<NSString *> *list = [NSMutableArray array];
                    NSString *curStr = [NSString stringWithUTF8String:cur_bssid];
                    [list addObject:curStr];
                    /* Include sibling BSSIDs (same OUI prefix) from known networks for better triangulation */
                    NSDictionary *wplist = [NSDictionary dictionaryWithContentsOfFile:@"/private/var/preferences/SystemConfiguration/com.apple.wifi.plist"];
                    NSArray *known = wplist[@"List of known networks"];
                    if ([known isKindOfClass:[NSArray class]] && curStr.length >= 8) {
                        NSString *oui = [curStr substringToIndex:8];
                        for (NSDictionary *net in known) {
                            NSString *nb = [net[@"BSSID"] lowercaseString];
                            if ([nb isKindOfClass:[NSString class]] && nb.length == 17 &&
                                [nb hasPrefix:oui] && ![list containsObject:nb] && list.count < 4) {
                                [list addObject:nb];
                            }
                        }
                    }
                    double lat = 0, lon = 0, alt = 35.0, hacc = 35.0;
                    if (query_apple_wps(list, &lat, &lon, &alt, &hacc) == 0) {
                        strlcpy(last_bssid, cur_bssid, sizeof(last_bssid));
                        last_wps_ok = now;
                        g_fix_count++;
                        save_last_fix(lat, lon, alt, hacc);
                        g_cur_lat = lat; g_cur_lon = lon; g_cur_alt = alt; g_cur_hacc = hacc;
                        g_have_cur_fix = 1;
                        if (g_sim_started) {
                            push_location_to_locationd(lat, lon, alt, hacc, 15.0, 1.0, 90.0);
                        }
                        write_status(1, lat, lon, alt, hacc, 15.0, 1.0, 90.0);
                    }
                }
            }
        }
        sleep(last_wps_ok == 0 ? 2 : 5);
    }
    return NULL;
}

/* Raw QRTR v2 (16-byte header) over /dev/cmi_qrtr */
static int qrtr_send_v2(int fd, uint8_t type, uint16_t sport, uint16_t dnode, uint16_t dport,
                        const void *payload, uint32_t plen)
{
    uint32_t padded = (plen + 3u) & ~3u;
    uint8_t buf[16 + 2048];
    if (padded > 2048u) return -1;
    memset(buf, 0, 16u + padded);
    buf[0] = QRTR_PROTO_VER_2;
    buf[1] = type;
    memcpy(buf + 4, &plen, 4);
    uint16_t sn = QRTR_LOCAL_NODE;
    memcpy(buf + 8,  &sn, 2);
    memcpy(buf + 10, &sport, 2);
    memcpy(buf + 12, &dnode, 2);
    memcpy(buf + 14, &dport, 2);
    if (plen && payload) memcpy(buf + 16, payload, plen);
    ssize_t w = write(fd, buf, 16u + padded);
    return (w == (ssize_t)(16u + padded)) ? 0 : -1;
}

static uint16_t g_txn = 1;
static int send_qmi(int fd, uint16_t node, uint16_t port, uint16_t msg_id,
                    const uint8_t *tlvs, uint16_t tlv_len)
{
    uint8_t pkt[7 + 512];
    pkt[0] = 0x00;
    pkt[1] = (uint8_t)(g_txn & 0xff);
    pkt[2] = (uint8_t)(g_txn >> 8);
    g_txn++;
    pkt[3] = (uint8_t)(msg_id & 0xff);
    pkt[4] = (uint8_t)(msg_id >> 8);
    pkt[5] = (uint8_t)(tlv_len & 0xff);
    pkt[6] = (uint8_t)(tlv_len >> 8);
    if (tlv_len && tlvs) memcpy(pkt + 7, tlvs, tlv_len);
    return qrtr_send_v2(fd, QRTR_TYPE_DATA, QRTR_LOCAL_PORT, node, port, pkt, 7u + tlv_len);
}

static const uint8_t *find_tlv(const uint8_t *p, uint16_t len, uint8_t tag, uint16_t *out_len)
{
    uint16_t off = 0;
    while (off + 3 <= len) {
        uint8_t t = p[off];
        uint16_t l = (uint16_t)(p[off + 1] | (p[off + 2] << 8));
        if (off + 3 + l > len) break;
        if (t == tag) { *out_len = l; return p + off + 3; }
        off += 3 + l;
    }
    return NULL;
}

static void parse_sv_ind(const uint8_t *pl, uint16_t mlen)
{
    uint16_t l = 0;
    const uint8_t *t = find_tlv(pl, mlen, 0x10, &l);
    if (!t || l < 1) return;
    uint8_t cnt = t[0];
    g_last_sv_cnt = cnt;
    uint32_t tracked = 0;
    float best_cn0 = 0.0f;
    size_t off = 1;
    for (uint8_t i = 0; i < cnt && off + 28 <= l; i++, off += 28) {
        float snr = 0.0f;
        memcpy(&snr, t + off + 24, 4);
        if (snr > 0.1f && snr < 99.0f) {
            tracked++;
            if (snr > best_cn0) best_cn0 = snr;
        }
    }
    g_last_sv_used = tracked;
    g_last_best_cn0 = best_cn0;
}

static void *gnss_thread(void *arg)
{
    (void)arg;
    while (!g_stop) {
        int fd = open(QRTR_DEV_PATH, O_RDWR);
        if (fd < 0) { sleep(2); continue; }

        /* Wait for SDX55 AMSS ready (read returns ENXIO until g_sdx_ready=1) */
        uint8_t pkt[4096];
        uint16_t loc_node = 0, loc_port = 0;
        uint16_t dms_node = 0, dms_port = 0;
        int found_loc = 0, found_dms = 0;
        int lookup_sent = 0;
        time_t t0 = time(NULL);

        while (!g_stop && (!found_loc || (!found_dms && (time(NULL) - t0) < 4))) {
            ssize_t r = read(fd, pkt, sizeof(pkt));
            if (r < 0) {
                if (errno == ENXIO) {
                    sleep(2);
                    continue;
                }
                if (errno == EAGAIN) {
                    if (!lookup_sent || (!found_loc && (time(NULL) - t0) >= 5)) {
                        uint32_t ctrl1[5] = { QRTR_TYPE_NEW_LOOKUP, QMI_SVC_LOC, 0, 0, 0 };
                        uint32_t ctrl2[5] = { QRTR_TYPE_NEW_LOOKUP, QMI_SVC_DMS, 0, 0, 0 };
                        qrtr_send_v2(fd, QRTR_TYPE_NEW_LOOKUP, 0xfffeu, 0xffffu, 0xfffeu, ctrl1, sizeof(ctrl1));
                        qrtr_send_v2(fd, QRTR_TYPE_NEW_LOOKUP, 0xfffeu, 0xffffu, 0xfffeu, ctrl2, sizeof(ctrl2));
                        lookup_sent = 1;
                        t0 = time(NULL);
                    }
                    usleep(100000);
                    continue;
                }
                break;
            }
            if (r >= 36 && pkt[0] == QRTR_PROTO_VER_2 && pkt[1] == QRTR_TYPE_NEW_SERVER) {
                uint32_t svc = 0, node = 0, port = 0;
                memcpy(&svc,  pkt + 20, 4);
                memcpy(&node, pkt + 28, 4);
                memcpy(&port, pkt + 32, 4);
                if (svc == QMI_SVC_LOC) {
                    loc_node = (uint16_t)node;
                    loc_port = (uint16_t)port;
                    found_loc = 1;
                } else if (svc == QMI_SVC_DMS) {
                    dms_node = (uint16_t)node;
                    dms_port = (uint16_t)port;
                    found_dms = 1;
                }
            }
        }
        if (!found_loc) { close(fd); sleep(2); continue; }
        gps_log("Connected QMI_SVC_LOC (%u:%u) DMS (%u:%u) via %s",
                loc_node, loc_port, dms_node, dms_port, QRTR_DEV_PATH);

        /* Wait 3s for SDX55M RF/DMS init, query operating mode and bring ONLINE if in LPM */
        if (found_dms) {
            sleep(3);
            send_qmi(fd, dms_node, dms_port, QMI_DMS_GET_OP_MODE_REQ, NULL, 0);
            usleep(200000);
            uint8_t tlv_on[4] = { 0x01, 1, 0, 0 }; /* 0 = ONLINE */
            send_qmi(fd, dms_node, dms_port, QMI_DMS_SET_OP_MODE_REQ, tlv_on, sizeof(tlv_on));
            usleep(200000);
        }

        /* Unlock GNSS engine (0x003A: lockType = 1 = eQMI_LOC_LOCK_NONE_V02) */
        {
            uint8_t tlv_lk[7] = { 0x01, 4, 0, 1, 0, 0, 0 };
            send_qmi(fd, loc_node, loc_port, QMI_LOC_SET_ENGINE_LOCK_REQ, tlv_lk, sizeof(tlv_lk));
        }
        usleep(200000);
        /* Force STANDALONE GNSS mode (0x004A: opMode = 5 = STANDALONE) */
        {
            uint8_t tlv_op[7] = { 0x01, 4, 0, 5, 0, 0, 0 };
            send_qmi(fd, loc_node, loc_port, QMI_LOC_SET_OP_MODE_REQ, tlv_op, sizeof(tlv_op));
        }
        usleep(200000);
        /* Register POS | SV | NMEA | ENGINE_STATE | FIX_SESSION_STATE */
        {
            uint64_t ev_mask = 0x0000000000000307ULL;
            uint8_t tlv_reg[3 + 8];
            tlv_reg[0] = 0x01; tlv_reg[1] = 8; tlv_reg[2] = 0;
            memcpy(tlv_reg + 3, &ev_mask, 8);
            send_qmi(fd, loc_node, loc_port, QMI_LOC_REG_EVENTS_REQ, tlv_reg, sizeof(tlv_reg));
        }
        usleep(200000);
        /* Start periodic 1Hz high-accuracy GNSS session */
        {
            uint8_t tlv_start[4 + 7 + 7 + 7 + 7];
            int off = 0;
            tlv_start[off++] = 0x01; tlv_start[off++] = 1; tlv_start[off++] = 0; tlv_start[off++] = 1;
            tlv_start[off++] = 0x10; tlv_start[off++] = 4; tlv_start[off++] = 0;
            uint32_t rec = 1; memcpy(tlv_start + off, &rec, 4); off += 4;
            tlv_start[off++] = 0x11; tlv_start[off++] = 4; tlv_start[off++] = 0;
            uint32_t acc = 3; memcpy(tlv_start + off, &acc, 4); off += 4;
            tlv_start[off++] = 0x12; tlv_start[off++] = 4; tlv_start[off++] = 0;
            uint32_t irp = 1; memcpy(tlv_start + off, &irp, 4); off += 4;
            tlv_start[off++] = 0x13; tlv_start[off++] = 4; tlv_start[off++] = 0;
            uint32_t iv = 1000; memcpy(tlv_start + off, &iv, 4); off += 4;
            send_qmi(fd, loc_node, loc_port, QMI_LOC_START_REQ, tlv_start, (uint16_t)off);
        }
        gps_log("GNSS 1Hz STANDALONE session started on SDX55M");

        time_t last_hb = 0;
        double last_lat = 0, last_lon = 0, last_alt = 0, last_hacc = 0, last_vacc = 0, last_spd = -1, last_crs = -1;
        int has_fix = 0;
        uint32_t rx_qmi_cnt = 0;

        while (!g_stop) {
            ssize_t r = read(fd, pkt, sizeof(pkt));
            if (r < 0) {
                if (errno == EAGAIN) {
                    usleep(50000);
                    continue;
                }
                gps_log("QRTR read err=%d, reopening...", errno);
                break;
            }
            if (r < 16 + 7 || pkt[0] != QRTR_PROTO_VER_2 || pkt[1] != QRTR_TYPE_DATA) continue;
            uint32_t qlen = 0;
            memcpy(&qlen, pkt + 4, 4);
            if (qlen < 7u || 16u + qlen > (uint32_t)r) continue;
            const uint8_t *data = pkt + 16;
            uint8_t flg = data[0];
            uint16_t mid = (uint16_t)(data[3] | (data[4] << 8));
            uint16_t mlen = (uint16_t)(data[5] | (data[6] << 8));
            const uint8_t *pl = data + 7;
            if (rx_qmi_cnt < 30u) {
                rx_qmi_cnt++;
                uint16_t txn = (uint16_t)(data[1] | (data[2] << 8));
                uint16_t rl = 0, qres = 0, qerr = 0;
                const uint8_t *rt = find_tlv(pl, mlen, 0x02, &rl);
                if (rt && rl >= 4) { memcpy(&qres, rt, 2); memcpy(&qerr, rt + 2, 2); }
                char hex[96]; int hp = 0;
                for (uint16_t k = 0; k < mlen && k < 24 && hp < 80; ++k)
                    hp += snprintf(hex + hp, sizeof(hex) - (size_t)hp, "%02x", pl[k]);
                hex[hp] = '\0';
                gps_log("QMI RX #%u txn=%u flg=0x%02x mid=0x%04x mlen=%u res=%u err=%u hex=%s",
                        rx_qmi_cnt, txn, flg, mid, mlen, qres, qerr, hex);
            }
            if (flg == 0x04 && mid == QMI_LOC_EVENT_SV_IND) {
                parse_sv_ind(pl, mlen);
                time_t tnow = time(NULL);
                if (!has_fix && tnow - last_hb >= 10) {
                    gps_log("SV_IND sv_vis=%u sv_trk=%u best_cn0=%.1f",
                            g_last_sv_cnt, g_last_sv_used, g_last_best_cn0);
                    write_status(has_fix, last_lat, last_lon, last_alt, last_hacc, last_vacc, last_spd, last_crs);
                    last_hb = tnow;
                }
            } else if (flg == 0x04 && mid == QMI_LOC_EVENT_POS_IND) {
                uint16_t l = 0;
                uint32_t st = 99;
                const uint8_t *t = find_tlv(pl, mlen, 0x01, &l);
                if (t && l >= 4) memcpy(&st, t, 4);
                double lat = 0, lon = 0;
                float hacc = 0, alt = 0, vacc = 15.0f, spd = -1.0f, crs = -1.0f;
                int have_lat = 0, have_lon = 0;
                if ((t = find_tlv(pl, mlen, 0x10, &l)) && l >= 8) { memcpy(&lat, t, 8); have_lat = 1; }
                if ((t = find_tlv(pl, mlen, 0x11, &l)) && l >= 8) { memcpy(&lon, t, 8); have_lon = 1; }
                if ((t = find_tlv(pl, mlen, 0x12, &l)) && l >= 4) memcpy(&hacc, t, 4);
                else if ((t = find_tlv(pl, mlen, 0x14, &l)) && l >= 4) memcpy(&hacc, t, 4);
                else hacc = 15.0f;
                if ((t = find_tlv(pl, mlen, 0x16, &l)) && l >= 4) memcpy(&alt, t, 4);
                else if ((t = find_tlv(pl, mlen, 0x15, &l)) && l >= 4) memcpy(&alt, t, 4);
                if ((t = find_tlv(pl, mlen, 0x17, &l)) && l >= 4) memcpy(&spd, t, 4);
                if ((t = find_tlv(pl, mlen, 0x18, &l)) && l >= 4) memcpy(&crs, t, 4);
                if ((t = find_tlv(pl, mlen, 0x19, &l)) && l >= 4) memcpy(&vacc, t, 4);

                if ((st == 0 || st == 1) && have_lat && have_lon && fabs(lat) > 0.1 && fabs(lon) > 0.1 &&
                    hacc >= 0.0f && hacc < 5000.0f && isfinite(lat) && isfinite(lon)) {
                    g_fix_count++;
                    has_fix = 1;
                    g_gnss_fix_ts = time(NULL);
                    last_lat = lat; last_lon = lon; last_alt = alt;
                    last_hacc = hacc; last_vacc = vacc; last_spd = spd; last_crs = crs;
                    if (st == 0) save_last_fix(lat, lon, alt, hacc);
                    push_location_to_locationd(lat, lon, alt, hacc, vacc, spd, crs);
                    write_status(1, lat, lon, alt, hacc, vacc, spd, crs);
                    time_t tnow = time(NULL);
                    if (g_fix_count <= 3 || tnow - last_hb >= 30) {
                        gps_log("FIX #%llu lat=%.6f lon=%.6f alt=%.1fm hacc=%.1fm sv=%u/%u cn0=%.1f",
                                (unsigned long long)g_fix_count, lat, lon, alt, hacc,
                                g_last_sv_used, g_last_sv_cnt, g_last_best_cn0);
                        last_hb = tnow;
                    }
                } else {
                    time_t tnow = time(NULL);
                    if (tnow - last_hb >= 15) {
                        gps_log("Searching... status=%u sv_vis=%u sv_trk=%u best_cn0=%.1f",
                                st, g_last_sv_cnt, g_last_sv_used, g_last_best_cn0);
                        write_status(has_fix, last_lat, last_lon, last_alt, last_hacc, last_vacc, last_spd, last_crs);
                        last_hb = tnow;
                    }
                }
            }
        }
        uint8_t tlv_stop[4] = { 0x01, 1, 0, 1 };
        send_qmi(fd, loc_node, loc_port, QMI_LOC_STOP_REQ, tlv_stop, sizeof(tlv_stop));
        close(fd);
        sleep(2);
    }
    return NULL;
}


@interface CmiLocDiagDelegate : NSObject <CLLocationManagerDelegate>
@property (assign, nonatomic) int gotCount;
@end
@implementation CmiLocDiagDelegate
- (void)locationManager:(CLLocationManager *)manager didUpdateLocations:(NSArray<CLLocation *> *)locations {
    (void)manager;
    self.gotCount++;
    CLLocation *l = [locations lastObject];
    printf("DIAG didUpdateLocations #%d: %.6f, %.6f hacc=%.1f ts=%.0f\n",
           self.gotCount, l.coordinate.latitude, l.coordinate.longitude,
           l.horizontalAccuracy, [l.timestamp timeIntervalSince1970]);
    fflush(stdout);
}
- (void)locationManager:(CLLocationManager *)manager didFailWithError:(NSError *)error {
    (void)manager;
    printf("DIAG didFailWithError: domain=%s code=%ld desc=%s\n",
           [[error domain] UTF8String], (long)[error code], [[error localizedDescription] UTF8String]);
    fflush(stdout);
}
- (void)locationManagerDidChangeAuthorization:(CLLocationManager *)manager {
    printf("DIAG authChanged: status=%d\n", (int)[manager authorizationStatus]);
    fflush(stdout);
}
@end

static void dlog(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    char buf[512]; vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    printf("%s", buf); fflush(stdout);
    FILE *f = fopen("/private/var/tmp/loc_diag.txt", "a");
    if (f) { fputs(buf, f); fflush(f); fclose(f); }
}

static int run_diag(int force_enable)
{
    unlink("/private/var/tmp/loc_diag.txt");
    @autoreleasepool {
        dlog("DIAG pid=%d uid=%d locationd_pid=%d\n", (int)getpid(), (int)getuid(), (int)find_locationd_pid());
        CFPropertyListRef v_mob = CFPreferencesCopyValue(CFSTR("LocationServicesEnabledIn8.0"),
            CFSTR("com.apple.locationd"), CFSTR("mobile"), kCFPreferencesAnyHost);
        CFPropertyListRef v_cur = CFPreferencesCopyValue(CFSTR("LocationServicesEnabledIn8.0"),
            CFSTR("com.apple.locationd"), kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        dlog("DIAG CFPref mobile=%s current=%s\n",
               v_mob ? [[NSString stringWithFormat:@"%@", (__bridge id)v_mob] UTF8String] : "nil",
               v_cur ? [[NSString stringWithFormat:@"%@", (__bridge id)v_cur] UTF8String] : "nil");
        if (v_mob) CFRelease(v_mob);
        if (v_cur) CFRelease(v_cur);

        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        BOOL en0 = [CLLocationManager locationServicesEnabled];
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ms0 = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
        dlog("DIAG locationServicesEnabled=%d (%.1f ms)\n", (int)en0, ms0);
        SEL authBidSel = NSSelectorFromString(@"authorizationStatusForBundleIdentifier:");
        dlog("DIAG step: calling authForBid...\n");
        if ([CLLocationManager respondsToSelector:authBidSel]) {
            int stM = ((int (*)(id, SEL, id))objc_msgSend)([CLLocationManager class], authBidSel, @"com.apple.Maps");
            int stW = ((int (*)(id, SEL, id))objc_msgSend)([CLLocationManager class], authBidSel, @"com.apple.weather");
            dlog("DIAG authForBid Maps=%d Weather=%d\n", stM, stW);
        }
        typedef Boolean (*fn_cl_en_t)(void *);
        fn_cl_en_t fn_en = (fn_cl_en_t)dlsym(RTLD_DEFAULT, "CLClientIsLocationServicesEnabled");
        dlog("DIAG step: calling CLInternalGetLocationServicesEnabled & CLCopyAppsUsingLocation...\n");
        {
            typedef Boolean (*fn_ig_t)(Boolean *);
            typedef Boolean (*fn_is_t)(Boolean);
            typedef CFDictionaryRef (*fn_ca_t)(void);
            fn_ig_t fn_ig = (fn_ig_t)dlsym(RTLD_DEFAULT, "CLInternalGetLocationServicesEnabled");
            fn_is_t fn_is = (fn_is_t)dlsym(RTLD_DEFAULT, "CLInternalSetLocationServicesEnabled");
            fn_ca_t fn_ca = (fn_ca_t)dlsym(RTLD_DEFAULT, "CLCopyAppsUsingLocation");
            if (fn_ig) {
                Boolean b = 99;
                Boolean ok = fn_ig(&b);
                dlog("DIAG CLInternalGetLocationServicesEnabled: ok=%d val=%d\n", (int)ok, (int)b);
            } else {
                dlog("DIAG CLInternalGetLocationServicesEnabled: sym NULL\n");
            }
            if (fn_ca) {
                CFDictionaryRef apps = fn_ca();
                dlog("DIAG CLCopyAppsUsingLocation: %s count=%ld\n",
                     apps ? "OK" : "NULL", apps ? (long)CFDictionaryGetCount(apps) : -1L);
                if (apps) CFRelease(apps);
            }
            if (force_enable && fn_is) {
                Boolean sok = fn_is(true);
                Boolean b2 = 99;
                Boolean ok2 = fn_ig ? fn_ig(&b2) : false;
                dlog("DIAG CLInternalSetLocationServicesEnabled(true): sok=%d -> ok=%d val=%d\n",
                     (int)sok, (int)ok2, (int)b2);
            }
        }
        dlog("DIAG step: calling CLClientIsLocationServicesEnabled...\n");
        if (fn_en) {
            const uint32_t *ins = (const uint32_t *)fn_en;
            dlog("DIAG fn_en=%p ins=[0x%08x 0x%08x 0x%08x 0x%08x]\n",
                 (void *)fn_en, ins[0], ins[1], ins[2], ins[3]);
            const char *cpaths[2] = {
                "/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e.11",
                "/private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e.11"
            };
            for (int ci = 0; ci < 2; ci++) {
                struct stat st;
                int fd = open(cpaths[ci], O_RDONLY);
                uint32_t w[2] = {0, 0};
                if (fd >= 0) {
                    fstat(fd, &st);
                    pread(fd, w, 8, 0xd3cbc);
                    close(fd);
                    dlog("DIAG disk[%d] ino=%llu sz=%lld w=[0x%08x 0x%08x]\n",
                         ci, (unsigned long long)st.st_ino, (long long)st.st_size, w[0], w[1]);
                } else {
                    dlog("DIAG disk[%d] open err=%d\n", ci, errno);
                }
            }
            typedef Boolean (*fn_ff4_t)(char *);
            fn_ff4_t fn_ff4 = (fn_ff4_t)((uintptr_t)fn_en + 0x338);
            char ob = 99;
            Boolean ff4_ok = fn_ff4(&ob);
            dlog("DIAG fn_ff4(+0x338)=%p ok=%d ob=%d\n", (void *)fn_ff4, (int)ff4_ok, (int)ob);
            dlog("DIAG CLClientIsLocationServicesEnabled(NULL)=%d\n", (int)fn_en(NULL));
        }
        dlog("DIAG step: probing CLLocationInternalClient directly...\n");
        {
            Class icCls = NSClassFromString(@"CLLocationInternalClient");
            id client = icCls ? ((id (*)(id, SEL))objc_msgSend)(icCls, NSSelectorFromString(@"sharedServiceClient")) : nil;
            dlog("DIAG CLLocationInternalClient=%s client=%p\n", icCls ? "ok" : "nil", (__bridge void *)client);
            if (client) {
                char outb = 99;
                BOOL ok = ((BOOL (*)(id, SEL, char *))objc_msgSend)(client, NSSelectorFromString(@"getLocationServicesEnabled:"), &outb);
                dlog("DIAG [client getLocationServicesEnabled:] ok=%d outb=%d\n", (int)ok, (int)outb);
                SEL sroSel = NSSelectorFromString(@"synchronousRemoteObject");
                if ([client respondsToSelector:sroSel]) {
                    id proxy = ((id (*)(id, SEL))objc_msgSend)(client, sroSel);
                    dlog("DIAG synchronousRemoteObject=%p\n", (__bridge void *)proxy);
                    if (proxy) {
                        SEL gSel = NSSelectorFromString(@"getLocationServicesEnabledWithReplyBlock:");
                        ((void (*)(id, SEL, void (^)(NSError *, BOOL)))objc_msgSend)(proxy, gSel, ^(NSError *err, BOOL en) {
                            dlog("DIAG replyBlock: err=%s en=%d\n", err ? [[err description] UTF8String] : "nil", (int)en);
                        });
                    }
                }
            }
        }
        dlog("DIAG step: starting XPC probe...\n");
        /* Direct XPC probe to com.apple.locationd.synchronous (2s timeout, never hangs) */
        {
            typedef xpc_connection_t (*fn_xpc_mach_t)(const char *, dispatch_queue_t, uint64_t);
            fn_xpc_mach_t fn_mach = (fn_xpc_mach_t)dlsym(RTLD_DEFAULT, "xpc_connection_create_mach_service");
            const char *svcs[2] = { "com.apple.locationd.synchronous", "com.apple.locationd.spi" };
            for (int si = 0; si < 2; si++) {
                if (!fn_mach) break;
                dispatch_queue_t q = dispatch_queue_create("cmi.diag.xpc", DISPATCH_QUEUE_SERIAL);
                xpc_connection_t conn = fn_mach(svcs[si], q, 0);
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                __block char *ev_str = NULL;
                xpc_connection_set_event_handler(conn, ^(xpc_object_t ev) {
                    if (!ev_str) {
                        ev_str = xpc_copy_description(ev);
                        dispatch_semaphore_signal(sem);
                    }
                });
                xpc_connection_resume(conn);
                xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
                xpc_dictionary_set_string(msg, "kCLConnectionMessageNameKey", "kCLConnectionMessageGetLocationServicesEnabled");
                __block char *rep_str = NULL;
                clock_gettime(CLOCK_MONOTONIC, &t0);
                xpc_connection_send_message_with_reply(conn, msg, q, ^(xpc_object_t rep) {
                    rep_str = xpc_copy_description(rep);
                    dispatch_semaphore_signal(sem);
                });
                long w = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
                clock_gettime(CLOCK_MONOTONIC, &t1);
                double xms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
                dlog("DIAG XPC %s (%.1f ms, tout=%ld): rep=%.180s ev=%.180s\n",
                       svcs[si], xms, w, rep_str ? rep_str : "nil", ev_str ? ev_str : "nil");
                xpc_connection_cancel(conn);
                if (rep_str) free(rep_str);
                if (ev_str) free(ev_str);
            }
            /* Also test NSXPCConnection to com.apple.locationd.synchronous */
            id xpcConn = [[NSClassFromString(@"NSXPCConnection") alloc] performSelector:NSSelectorFromString(@"initWithMachServiceName:options:") withObject:@"com.apple.locationd.synchronous" withObject:nil];
            dlog("DIAG NSXPCConnection=%s\n", xpcConn ? "ok" : "nil");
        }
        if (force_enable) {
            SEL setSel = NSSelectorFromString(@"setLocationServicesEnabled:");
            if ([CLLocationManager respondsToSelector:setSel]) {
                clock_gettime(CLOCK_MONOTONIC, &t0);
                ((void (*)(id, SEL, BOOL))objc_msgSend)([CLLocationManager class], setSel, YES);
                clock_gettime(CLOCK_MONOTONIC, &t1);
                double ms1 = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
                BOOL en1 = [CLLocationManager locationServicesEnabled];
                dlog("DIAG after setLocationServicesEnabled:YES -> %d (%.1f ms)\n", (int)en1, ms1);
            } else {
                dlog("DIAG setLocationServicesEnabled: not found\n");
            }
        }
        fflush(stdout);

        dlog("DIAG step: creating CLLocationManager...\n");
        CmiLocDiagDelegate *del = [[CmiLocDiagDelegate alloc] init];
        CLLocationManager *mgr = [[CLLocationManager alloc] init];
        mgr.delegate = del;
        mgr.desiredAccuracy = kCLLocationAccuracyBest;
        dlog("DIAG mgr.authorizationStatus=%d\n", (int)[mgr authorizationStatus]);
        [mgr startUpdatingLocation];
        fflush(stdout);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 5.0, false);
        dlog("DIAG done gotCount=%d\n", del.gotCount);
        fflush(stdout);
    }
    return 0;
}
static void on_sig(int s) { (void)s; g_stop = 1; }

int main(int argc, char **argv)
{
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGPIPE, SIG_IGN);

    if (argc >= 2 && strcmp(argv[1], "--diag") == 0) {
        return run_diag(argc >= 3 && strcmp(argv[2], "enable") == 0);
    }
    if (argc == 3 && strcmp(argv[1], "--abrt") == 0) {
        pid_t p = (pid_t)atoi(argv[2]);
        int rc = (p > 1) ? kill(p, SIGABRT) : -1;
        printf("kill(%d, SIGABRT) = %d errno=%d\n", (int)p, rc, errno);
        return rc == 0 ? 0 : 1;
    }
    if (argc == 3 && strcmp(argv[1], "--kill") == 0) {
        pid_t p = (pid_t)atoi(argv[2]);
        int rc = (p > 1) ? kill(p, SIGTERM) : -1;
        printf("kill(%d, SIGTERM) = %d errno=%d\n", (int)p, rc, errno);
        return rc == 0 ? 0 : 1;
    }
    if (argc == 4 && strcmp(argv[1], "--inject") == 0) {
        double lat = atof(argv[2]), lon = atof(argv[3]);
        gps_log("Manual --inject lat=%.6f lon=%.6f", lat, lon);
        push_location_to_locationd(lat, lon, 500.0, 5.0, 5.0, 0.0, 0.0);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 2.0, false);
        return 0;
    }

    gps_log("cmi-gpsd starting (pid=%d)", (int)getpid());
    write_status(0, 0, 0, 0, 0, 0, -1, -1);

    {
        double clat = 0, clon = 0, calt = 35.0, chacc = 50.0;
        if (load_last_fix(&clat, &clon, &calt, &chacc)) {
            g_cur_lat = clat; g_cur_lon = clon; g_cur_alt = calt; g_cur_hacc = 65.0;
            g_have_cur_fix = 1;
            gps_log("Loaded cached last real fix: %.6f, %.6f (waiting for clock sync)", clat, clon);
        }
    }

    pthread_t th, th_wps;
    pthread_create(&th, NULL, gnss_thread, NULL);
    pthread_detach(th);
    pthread_create(&th_wps, NULL, wps_thread, NULL);
    pthread_detach(th_wps);

    @autoreleasepool {
        __block pid_t seen_pid = 0;
        __block time_t seen_since = 0;
        [NSTimer scheduledTimerWithTimeInterval:2.0 repeats:YES block:^(NSTimer *t) {
            (void)t;
            if (!g_have_cur_fix || !system_clock_synced()) return;
            pid_t lpid = find_locationd_pid();
            if (lpid <= 0) { seen_pid = 0; seen_since = 0; return; }
            time_t now = time(NULL);
            if (lpid != seen_pid) {
                seen_pid = lpid;
                seen_since = now;
                return; /* Wait >= 6s so newly spawned locationd finishes init before CLSimulationManager */
            }
            if ((now - seen_since) < 6) return;
            if (!g_sim_started || lpid != g_last_locationd_pid) {
                push_location_to_locationd(g_cur_lat, g_cur_lon, g_cur_alt, g_cur_hacc, 15.0, 1.0, 90.0);
            }
        }];
        [[NSRunLoop mainRunLoop] run];
    }
    return 0;
}
