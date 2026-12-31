#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

static void copy_file(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    int out = open(dst, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (in < 0 || out < 0) { perror(dst); return; }
    char buf[65536];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0) write(out, buf, n);
    close(in); close(out);
    chown(dst, 501, 501);
    printf("COPIED to %s\n", dst);
}

int main(void) {
    const char *base = "/private/var/mobile/Containers/Shared/AppGroup";
    DIR *d = opendir(base);
    if (!d) { perror(base); return 1; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[512];
        snprintf(p, sizeof(p), "%s/%s/File Provider Storage", base, e->d_name);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
            char dst[600];
            snprintf(dst, sizeof(dst), "%s/test_music.wav", p);
            copy_file("/private/var/mobile/Media/test_music.wav", dst);
        }
    }
    closedir(d);
    fflush(stdout);
    return 0;
}
