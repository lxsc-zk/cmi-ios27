#include <dlfcn.h>
#include <stdio.h>
int main(void) {
	void *h = dlopen("/System/Library/Audio/Plug-Ins/HAL/HotAudio.driver/HotAudio", RTLD_NOW);
	printf("dlopen=%p err=%s\n", h, h ? "OK" : dlerror());
	if (h) {
		void *sym = dlsym(h, "HotAudio_Create");
		printf("HotAudio_Create=%p\n", sym);
	}
	fflush(stdout);
	return 0;
}
