#include "adspd.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>

struct adsp_status g_status;
volatile int g_stop_requested = 0;
struct hot_audio_shm *g_shm = NULL;

static FILE *g_logf = NULL;

void adsp_log(const char *fmt, ...) {
    if (!g_logf) {
        g_logf = fopen(ADSP_LOG_PATH, "w");
        if (g_logf) setvbuf(g_logf, NULL, _IOLBF, 0);
    }
    va_list ap;
    va_start(ap, fmt);
    if (g_logf) {
        fprintf(g_logf, "[%llu] ", (unsigned long long)now_ms());
        vfprintf(g_logf, fmt, ap);
        fputc('\n', g_logf);
    }
    va_end(ap);
}

void adsp_status_write(void) {}
void adsp_apr_rx(const uint8_t *data, uint32_t len) { (void)data; (void)len; }

static void on_sig(int sig) { (void)sig; g_stop_requested = 1; }

extern void sns_requery_suids(void);
#include <sys/sysctl.h>
int main(int argc, char **argv) {
    if (argc >= 4 && strcmp(argv[1], "--sysctl") == 0) {
        int v = atoi(argv[3]);
        int rc = sysctlbyname(argv[2], NULL, NULL, &v, sizeof(v));
        printf("sysctl %s=%d -> rc=%d\n", argv[2], v, rc);
        return rc != 0;
    }
    int nowait = (argc >= 2 && strcmp(argv[1], "--nowait") == 0);
    unlink("/private/var/local/fw_slpi/temp.json");
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    if (!nowait) {
        adsp_log("cmi-slpid: starting (waiting 10s for adspd/wland)");
        sleep(10);
    } else {
        adsp_log("cmi-slpid: starting immediately (--nowait)");
    }
    if (pm_open_dev() != 0) {
        adsp_log("polaris-slpid: /dev/pmem open failed");
        return 1;
    }
    if (smem_init_adsp() != 0) {
        adsp_log("polaris-slpid: smem_init failed");
        return 1;
    }
    adsp_log("polaris-slpid: smem ready, prepping GLINK + SMP2P for SLPI (host=3)");
    (void)adsp_glink_prepare();
    if (adsp_pas_boot() != 0) {
        adsp_log("polaris-slpid: SLPI PAS boot failed: %s", g_status.last_error);
        return 1;
    }
    adsp_log("polaris-slpid: SLPI PAS boot OK! Bringing up GLINK IPCRTR...");
    (void)adsp_glink_bringup(5000);
    adsp_log("polaris-slpid: hyp_assigning SLPI FastRPC 4MiB window...");
    if (adsp_hyp_assign_fastrpc_heap() == 0) {
        (void)adsp_fastrpc_spawn_audiopd();
    } else {
        adsp_log("polaris-slpid: hyp_assign failed, skipping FastRPC safely");
    }
    adsp_log("polaris-slpid: entering QRTR service loop");
    uint64_t next_q = now_ms() + 5000ULL; int q_cnt = 0;
    while (!g_stop_requested) {
        if (q_cnt < 30 && now_ms() >= next_q) { sns_requery_suids(); q_cnt++; next_q = now_ms() + 5000ULL; }
        (void)adsp_glink_poll(20);
        smp2p_adsp_service();
    }
    return 0;
}
int max98927_init_stereo(void) { return 0; }
