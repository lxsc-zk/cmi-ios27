#include <stdlib.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int cp(const char *src, const char *dst, mode_t m) {
	int in = open(src, O_RDONLY), out = open(dst, O_WRONLY|O_CREAT|O_TRUNC, m);
	if (in < 0 || out < 0) { perror(dst); return -1; }
	char buf[8192]; ssize_t n;
	while ((n = read(in, buf, sizeof(buf))) > 0) write(out, buf, (size_t)n);
	fchmod(out, m); close(in); close(out); return 0;
}

int main(void) {
	mkdir("/System/Library/Audio", 0755);
	mkdir("/System/Library/Audio/Plug-Ins", 0755);
	mkdir("/System/Library/Audio/Plug-Ins/HAL", 0755);
	mkdir("/System/Library/Audio/Plug-Ins/HAL/HotAudio.driver", 0755);
	mkdir("/System/Library/Audio/Plug-Ins/HAL/HotAudio.driver/_CodeSignature", 0755);
	int r = 0;
	r |= cp("/tmp/HotAudio", "/System/Library/Audio/Plug-Ins/HAL/HotAudio.driver/HotAudio", 0755);
	r |= cp("/tmp/HotAudio.plist", "/System/Library/Audio/Plug-Ins/HAL/HotAudio.driver/Info.plist", 0644);
	r |= cp("/tmp/HotAudio.cr", "/System/Library/Audio/Plug-Ins/HAL/HotAudio.driver/_CodeSignature/CodeResources", 0644);
	printf("install rc=%d\n", r);

	/* Restart mediaserverd / coreaudiod / audiomxd so CoreAudio loads HotAudio.driver */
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
	return r;
}
