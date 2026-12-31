/*
 * cmi_firstboot.c — Mi 10 Pro (cmi) iOS 27.3 First-Boot Provisioner
 *
 * 1. Scans physical block devices (/dev/rdisk0..5) for the 256 MiB tail staging
 *    slot header "CMIUSERFW0000001" written by Recovery cmi_extract_user_fw.sh,
 *    unpacks user's own Wi-Fi/BT/SDX55M/ADSP/SLPI firmware directly into
 *    /private/var/local/ (built-in ustar extractor, zero external tool deps),
 *    and wipes the staging magic header.
 * 2. Invokes APFS.framework APFSContainerResize(container, 0) to expand the
 *    root APFS container online to 100% of the allocated ios27 partition size.
 *
 * Build (on macOS VM):
 *   xcrun -sdk iphoneos clang -arch arm64 -Os -Wall -o cmi-firstboot cmi_firstboot.c
 *   codesign --force --sign - --pagesize 4096 cmi-firstboot
 */

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <dlfcn.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>

static void set_boot_progress(int pct) {
    (void)pct;
}

extern char **environ;
extern int reboot(int howto);
#ifndef RB_AUTOBOOT
#define RB_AUTOBOOT 0
#endif

#ifndef DKIOCGETBLOCKSIZE
#define DKIOCGETBLOCKSIZE   _IOR('d', 24, uint32_t)
#endif
#ifndef DKIOCGETBLOCKCOUNT
#define DKIOCGETBLOCKCOUNT  _IOR('d', 25, uint64_t)
#endif

#define MAGIC_STR        "CMIUSERFW0000001"
#define MAGIC_LEN        16
#define TAIL_SLOT_BYTES  (256ULL * 1024ULL * 1024ULL)
#define DEST_ROOT        "/private/var/local"
#define DONE_MARKER      "/private/var/local/.firstboot_done"
#define IR_REG_MARKER    "/private/var/local/.cmiremote_registered"
#define LOG_PATH         "/private/var/local/firstboot.log"

typedef int (*apfs_resize_fn)(const char *disk, uint64_t new_size);

static FILE *g_log = NULL;

static void fb_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);

    if (g_log) {
        va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        fprintf(g_log, "\n");
        fflush(g_log);
        va_end(ap);
    }
}

static int mkdir_p(const char *path, mode_t mode) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (len > 1 && tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, mode);
            *p = '/';
        }
    }
    return mkdir(tmp, mode);
}

static uint64_t parse_octal(const char *s, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n && s[i]; i++) {
        if (s[i] >= '0' && s[i] <= '7') v = (v << 3) | (uint64_t)(s[i] - '0');
    }
    return v;
}

static ssize_t pread_aligned(int fd, void *dst, size_t len, uint64_t off) {
    uint8_t *out = (uint8_t *)dst;
    size_t done = 0;
    static uint8_t secbuf[65536];

    while (done < len) {
        uint64_t cur = off + done;
        uint64_t aligned = cur & ~4095ULL;
        size_t head = (size_t)(cur - aligned);
        size_t want = len - done;
        size_t max_copy = sizeof(secbuf) - head;
        if (want > max_copy) want = max_copy;
        size_t read_len = ((head + want) + 4095ULL) & ~4095ULL;
        if (read_len > sizeof(secbuf)) read_len = sizeof(secbuf);

        ssize_t r = pread(fd, secbuf, read_len, (off_t)aligned);
        if (r <= (ssize_t)head) return (done > 0) ? (ssize_t)done : -1;
        size_t avail = (size_t)r - head;
        if (avail < want) want = avail;
        memcpy(out + done, secbuf + head, want);
        done += want;
    }
    return (ssize_t)done;
}

static int unpack_tar_from_fd(int fd, uint64_t tar_off, uint64_t tar_size) {
    uint8_t *buf = malloc(1024 * 1024);
    if (!buf) return -1;

    uint64_t pos = 0;
    int files_ok = 0;
    uint64_t total_bytes = 0;
    uint8_t hdr[512];

    while (pos + 512 <= tar_size) {
        if (pread_aligned(fd, hdr, 512, tar_off + pos) != 512) break;
        pos += 512;

        // Two zero blocks = EOF
        bool all_zero = true;
        for (int i = 0; i < 512; i++) {
            if (hdr[i] != 0) { all_zero = false; break; }
        }
        if (all_zero) break;

        char name[256];
        memset(name, 0, sizeof(name));
        if (hdr[345] != '\0') {
            snprintf(name, sizeof(name), "%.155s/%.100s", (char *)(hdr + 345), (char *)hdr);
        } else {
            snprintf(name, sizeof(name), "%.100s", (char *)hdr);
        }

        uint64_t fsz = parse_octal((char *)(hdr + 124), 12);
        char typeflag = (char)hdr[156];
        uint64_t padded = (fsz + 511ULL) & ~511ULL;

        // Sanitize relative path
        const char *rel = name;
        while (rel[0] == '.' && rel[1] == '/') rel += 2;
        while (rel[0] == '/') rel++;
        if (strstr(rel, "..") != NULL || rel[0] == '\0') {
            pos += padded;
            continue;
        }

        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", DEST_ROOT, rel);

        if (typeflag == '5') {
            mkdir_p(full, 0755);
        } else if (typeflag == '0' || typeflag == '\0') {
            char dir[1024];
            snprintf(dir, sizeof(dir), "%s", full);
            char *slash = strrchr(dir, '/');
            if (slash) {
                *slash = '\0';
                mkdir_p(dir, 0755);
            }
            int out = open(full, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (out >= 0) {
                uint64_t rem = fsz;
                uint64_t foff = tar_off + pos;
                uint64_t written = 0;
                while (rem > 0) {
                    size_t chunk = (rem > 1024 * 1024) ? (1024 * 1024) : (size_t)rem;
                    ssize_t r = pread_aligned(fd, buf, chunk, foff);
                    if (r <= 0) break;
                    ssize_t w = write(out, buf, (size_t)r);
                    if (w != r) break;
                    foff += (uint64_t)r;
                    rem -= (uint64_t)r;
                    written += (uint64_t)w;
                }
                close(out);
                if (written == fsz) {
                    files_ok++;
                    total_bytes += written;
                    if ((files_ok % 15) == 0) {
                        int pct = 8 + (files_ok * 70) / 430;
                        if (pct > 78) pct = 78;
                        set_boot_progress(pct);
                    }
                } else {
                    fb_log("ERROR: short write on %s (%llu/%llu)", full,
                           (unsigned long long)written, (unsigned long long)fsz);
                }
            } else {
                fb_log("WARN: open(%s) failed: %s", full, strerror(errno));
            }
        }
        pos += padded;
    }

    free(buf);
    fb_log("Imported %d firmware/calibration files (%llu bytes) into %s",
           files_ok, (unsigned long long)total_bytes, DEST_ROOT);
    return (total_bytes > 1024 * 1024) ? files_ok : -1;
}

static int import_tail_firmware(void) {
    uint8_t blk[4096];
    for (int i = 0; i <= 5; i++) {
        char dev[32];
        snprintf(dev, sizeof(dev), "/dev/rdisk%d", i);
        int fd = open(dev, O_RDWR);
        if (fd < 0) fd = open(dev, O_RDONLY);
        if (fd < 0) continue;

        uint32_t bs = 0;
        uint64_t bc = 0;
        if (ioctl(fd, DKIOCGETBLOCKSIZE, &bs) != 0 || ioctl(fd, DKIOCGETBLOCKCOUNT, &bc) != 0) {
            close(fd);
            continue;
        }
        uint64_t total = (uint64_t)bs * bc;
        if (total < 16ULL * 1024ULL * 1024ULL * 1024ULL) {
            close(fd);
            continue;
        }

        uint64_t slot_off = total - TAIL_SLOT_BYTES;
        slot_off &= ~(uint64_t)(bs - 1);
        if (pread(fd, blk, sizeof(blk), (off_t)slot_off) != sizeof(blk)) {
            close(fd);
            continue;
        }

        if (memcmp(blk, MAGIC_STR, MAGIC_LEN) != 0) {
            close(fd);
            continue;
        }

        uint64_t tar_size = 0;
        memcpy(&tar_size, blk + MAGIC_LEN, sizeof(tar_size));
        fb_log("Found staged user firmware on %s @ 0x%llx (tar_size=%llu bytes)",
               dev, (unsigned long long)slot_off, (unsigned long long)tar_size);

        if (tar_size == 0 || tar_size >= TAIL_SLOT_BYTES - 4096) {
            fb_log("ERROR: invalid tar_size=%llu", (unsigned long long)tar_size);
            close(fd);
            return -1;
        }

        int cnt = unpack_tar_from_fd(fd, slot_off + 4096, tar_size);

        // Clear magic header so it never re-imports
        memset(blk, 0, sizeof(blk));
        if (pwrite(fd, blk, sizeof(blk), (off_t)slot_off) == sizeof(blk)) {
            fb_log("Cleared staging magic header on %s", dev);
        }
        close(fd);
        return (cnt > 0) ? 1 : -1;  // return 1 = freshly imported firmware
    }

    fb_log("No staged tail firmware found (already imported or not staged).");
    return 0;
}

static int resize_root_apfs(void) {
    struct statfs st;
    if (statfs("/", &st) != 0) {
        fb_log("ERROR: statfs('/') failed: %s", strerror(errno));
        return -1;
    }

    uint64_t before_total = (uint64_t)st.f_blocks * (uint64_t)st.f_bsize;
    uint64_t before_avail = (uint64_t)st.f_bavail * (uint64_t)st.f_bsize;
    fb_log("Root mount: %s  before=%.2f GiB total, %.2f GiB avail",
           st.f_mntfromname,
           (double)before_total / (1024.0 * 1024.0 * 1024.0),
           (double)before_avail / (1024.0 * 1024.0 * 1024.0));

    // Extract container bsd name: "/dev/disk3s1" -> "disk3"
    const char *base = strrchr(st.f_mntfromname, '/');
    base = base ? (base + 1) : st.f_mntfromname;
    char container[32];
    snprintf(container, sizeof(container), "%s", base);
    char *s = strrchr(container, 's');
    if (s && s > container + 4) *s = '\0';

    void *lib = dlopen("/System/Library/PrivateFrameworks/APFS.framework/APFS", RTLD_LAZY);
    if (!lib) {
        fb_log("ERROR: dlopen(APFS.framework) failed: %s", dlerror());
        return -1;
    }

    apfs_resize_fn fn = (apfs_resize_fn)dlsym(lib, "APFSContainerResize");
    if (!fn) {
        fb_log("ERROR: dlsym(APFSContainerResize) failed: %s", dlerror());
        return -1;
    }

    fb_log("Calling APFSContainerResize(\"%s\", 0)...", container);
    int rc = fn(container, 0);
    if (rc != 0) {
        // On iOS/macOS, APFSContainerResize sometimes expects the physical store (e.g. disk0/disk2)
        // or returns EALREADY/0 when already at max size; try physical store fallback if needed.
        fb_log("APFSContainerResize(\"%s\", 0) returned %d", container, rc);
        for (int p = 0; p <= 4 && rc != 0; p++) {
            char pdev[16];
            snprintf(pdev, sizeof(pdev), "disk%d", p);
            if (strcmp(pdev, container) == 0) continue;
            int r2 = fn(pdev, 0);
            fb_log("  fallback APFSContainerResize(\"%s\", 0) -> %d", pdev, r2);
            if (r2 == 0) { rc = 0; break; }
        }
    } else {
        fb_log("APFSContainerResize(\"%s\", 0) returned 0 (OK)", container);
    }

    if (statfs("/", &st) == 0) {
        uint64_t after_total = (uint64_t)st.f_blocks * (uint64_t)st.f_bsize;
        uint64_t after_avail = (uint64_t)st.f_bavail * (uint64_t)st.f_bsize;
        fb_log("After resize: %.2f GiB total, %.2f GiB avail",
               (double)after_total / (1024.0 * 1024.0 * 1024.0),
               (double)after_avail / (1024.0 * 1024.0 * 1024.0));
    }
    return rc;
}

static void prepare_first_boot_migration_and_lsd(void) {
    // Bump LastBuildVersion from "24C69" -> "24C68" in-place inside
    // com.apple.migration.plist so native com.apple.datamigrator runs and
    // renders the real Apple Logo progress bar on first user boot.
    // The 5 SEP/app-demotion/buddy migrators are disabled in master image so
    // built-in apps stay intact, Setup.app never launches, and datamigrator
    // finishes cleanly and writes 24C69 back.
    const char *mig = "/private/var/mobile/Library/Preferences/com.apple.migration.plist";
    int fd = open(mig, O_RDWR);
    if (fd < 0) {
        fb_log("WARN: open(%s) failed: %s", mig, strerror(errno));
        return;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 65536) {
        close(fd);
        return;
    }
    uint8_t *buf = malloc((size_t)st.st_size);
    if (!buf) { close(fd); return; }
    ssize_t n = pread(fd, buf, (size_t)st.st_size, 0);
    int patched = 0;
    if (n == st.st_size) {
        for (ssize_t i = 0; i + 5 <= n; i++) {
            if (memcmp(buf + i, "24C69", 5) == 0) {
                buf[i + 4] = '8';
                patched++;
            }
        }
        if (patched > 0) {
            if (pwrite(fd, buf, (size_t)st.st_size, 0) == st.st_size) {
                fsync(fd);
                fb_log("Patched %s (%d build strings 24C69->24C68) for native boot progress bar",
                       mig, patched);
            }
        }
    }
    free(buf);
    close(fd);
}

static int register_cmiremote_app(void) {
    const char *app = "/Applications/CMIRemote.app";
    const char *ctl = "/private/var/local/bin/cmi-ir-ctl";
    if (access(app, F_OK) != 0) {
        fb_log("CMIRemote.app not present at %s, skipping", app);
        return 0;
    }
    if (access(ctl, X_OK) != 0) {
        fb_log("WARN: %s not executable, cannot register CMIRemote.app", ctl);
        return -1;
    }

    // Use entitled cmi-ir-ctl (has rebuildappdatabases + mobileinstall SPI)
    // which calls registerApplicationDictionary: (ApplicationType=System) +
    // _LSPrivateRebuildApplicationDatabasesForSystemApps:YES internal:YES user:NO
    bool ok = false;
    for (int attempt = 0; attempt < 5; attempt++) {
        pid_t pid = -1;
        char *argv_ctl[] = { (char *)ctl, "register", (char *)app, NULL };
        int rc = posix_spawn(&pid, ctl, NULL, NULL, argv_ctl, environ);
        if (rc == 0 && pid > 0) {
            int status = 0;
            waitpid(pid, &status, 0);
            int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            fb_log("cmi-ir-ctl register %s attempt %d -> exit=%d", app, attempt + 1, code);
            if (code == 0) { ok = true; break; }
        } else {
            fb_log("WARN: posix_spawn(%s) attempt %d failed rc=%d", ctl, attempt + 1, rc);
        }
        sleep(5);
    }

    if (ok) {
        int fd = open(IR_REG_MARKER, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { write(fd, "ok\n", 3); close(fd); }
    }
    return ok ? 0 : -1;
}

int main(int argc, char **argv) {
    bool resize_only = false;
    bool import_only = false;
    bool register_ir = false;
    bool force = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--resize-only") == 0) resize_only = true;
        else if (strcmp(argv[i], "--import-only") == 0) import_only = true;
        else if (strcmp(argv[i], "--register-ir") == 0) register_ir = true;
        else if (strcmp(argv[i], "--force") == 0) force = true;
    }

    g_log = fopen(LOG_PATH, "a");
    fb_log("=== cmi-firstboot start (pid=%d) ===", getpid());

    if (register_ir) {
        int r = register_cmiremote_app();
        if (g_log) fclose(g_log);
        return (r == 0) ? 0 : 1;
    }

    if (!resize_only && !import_only && !force && access(DONE_MARKER, F_OK) == 0) {
        if (access(IR_REG_MARKER, F_OK) != 0) {
            // Second boot (after firstboot reboot): wait for lsd & register CMIRemote.app
            sleep(18);
            register_cmiremote_app();
        }
        fb_log("Already provisioned (%s exists). Exiting.", DONE_MARKER);
        if (g_log) fclose(g_log);
        return 0;
    }

    set_boot_progress(5);
    int rc1 = 0, rc2 = 0;
    if (!resize_only) rc1 = import_tail_firmware();
    set_boot_progress(82);
    if (!import_only) rc2 = resize_root_apfs();
    set_boot_progress(96);

    bool ok1 = (rc1 >= 0);
    bool freshly_imported = (rc1 == 1);

    if (!resize_only && !import_only && ok1 && rc2 == 0) {
        int mfd = open(DONE_MARKER, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (mfd >= 0) {
            write(mfd, "ok\n", 3);
            close(mfd);
        }
        sync();
    }

    set_boot_progress(100);
    fb_log("=== cmi-firstboot done (rc1=%d rc2=%d freshly_imported=%d) ===", rc1, rc2, freshly_imported ? 1 : 0);
    if (g_log) fclose(g_log);

    if (freshly_imported && !import_only && !resize_only && rc2 == 0) {
        prepare_first_boot_migration_and_lsd();
        // Reboot once cleanly so all kernel drivers (Wi-Fi/BT/SDX55M) and daemons
        // (adspd/slpid/cellulard) boot from second 0 with full extracted firmware.
        sync();
        sleep(2);
        reboot(RB_AUTOBOOT);
    }
    return (ok1 && rc2 == 0) ? 0 : 1;
}
