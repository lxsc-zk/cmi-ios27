#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/sysctl.h>
int main(void) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t sz = 0; sysctl(mib, 4, NULL, &sz, NULL, 0);
    struct kinfo_proc *kp = malloc(sz);
    if (kp && sysctl(mib, 4, kp, &sz, NULL, 0) == 0) {
        int cnt = (int)(sz / sizeof(*kp));
        for (int i = 0; i < cnt; i++)
            if (strcmp(kp[i].kp_proc.p_comm, "audiomxd") == 0) {
                printf("restarting audiomxd pid=%d\n", kp[i].kp_proc.p_pid);
                kill(kp[i].kp_proc.p_pid, SIGKILL);
            }
    }
    return 0;
}
