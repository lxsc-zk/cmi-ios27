#include <dirent.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void ls(const char *p) {
	DIR *d = opendir(p);
	printf("%s:", p);
	if (d) { struct dirent *e; while ((e = readdir(d))) printf(" %s", e->d_name); closedir(d); }
	else printf(" (ENOENT)");
	printf("\n");
}

int main(void) {
	ls("/Library/Audio/Plug-Ins");
	ls("/Library/Audio/Plug-Ins/HAL.disabled");
	if (rename("/Library/Audio/Plug-Ins/HAL.disabled/VirtualAudio.plugin",
	           "/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin") == 0) {
		printf("RESTORED VirtualAudio.plugin!\n");
		int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
		size_t sz = 0; sysctl(mib, 4, NULL, &sz, NULL, 0);
		struct kinfo_proc *kp = malloc(sz);
		if (kp && sysctl(mib, 4, kp, &sz, NULL, 0) == 0) {
			int cnt = (int)(sz / sizeof(*kp));
			for (int i = 0; i < cnt; i++) {
				if (strcmp(kp[i].kp_proc.p_comm, "audiomxd") == 0) {
					printf("killing audiomxd pid=%d\n", kp[i].kp_proc.p_pid);
					kill(kp[i].kp_proc.p_pid, SIGKILL);
				}
			}
		}
	}
	fflush(stdout);
	return 0;
}
