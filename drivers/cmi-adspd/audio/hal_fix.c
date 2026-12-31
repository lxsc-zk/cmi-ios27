#include <dirent.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

int main(void) {
	/* Remove duplicate /Library/Audio/Plug-Ins/HAL/HotAudio.driver */
	unlink("/Library/Audio/Plug-Ins/HAL/HotAudio.driver/_CodeSignature/CodeResources");
	rmdir("/Library/Audio/Plug-Ins/HAL/HotAudio.driver/_CodeSignature");
	unlink("/Library/Audio/Plug-Ins/HAL/HotAudio.driver/HotAudio");
	unlink("/Library/Audio/Plug-Ins/HAL/HotAudio.driver/Info.plist");
	rmdir("/Library/Audio/Plug-Ins/HAL/HotAudio.driver");

	DIR *d = opendir("/Library/Audio/Plug-Ins/HAL");
	printf("/Library/Audio/Plug-Ins/HAL:");
	if (d) { struct dirent *e; while ((e = readdir(d))) printf(" %s", e->d_name); closedir(d); }
	printf("\n/System/Library/Audio/Plug-Ins/HAL:");
	d = opendir("/System/Library/Audio/Plug-Ins/HAL");
	if (d) { struct dirent *e; while ((e = readdir(d))) printf(" %s", e->d_name); closedir(d); }
	printf("\n");

	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
	size_t sz = 0; sysctl(mib, 4, NULL, &sz, NULL, 0);
	struct kinfo_proc *kp = malloc(sz);
	if (kp && sysctl(mib, 4, kp, &sz, NULL, 0) == 0) {
		int cnt = (int)(sz / sizeof(*kp));
		for (int i = 0; i < cnt; i++) {
			const char *nm = kp[i].kp_proc.p_comm;
			if (strcmp(nm, "mediaserverd") == 0 || strcmp(nm, "coreaudiod") == 0 || strcmp(nm, "audiomxd") == 0) {
				printf("killing %s pid=%d\n", nm, kp[i].kp_proc.p_pid);
				kill(kp[i].kp_proc.p_pid, SIGKILL);
			}
		}
	}
	fflush(stdout);
	return 0;
}
