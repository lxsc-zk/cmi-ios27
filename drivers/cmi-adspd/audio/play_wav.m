#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *path = argc > 1 ? argv[1] : "/private/var/mobile/Media/test_music.wav";
        AVAudioSession *s = [AVAudioSession sharedInstance];
        NSError *err = nil;
        [s setCategory:AVAudioSessionCategoryPlayback error:&err];
        [s setActive:YES error:&err];
        NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
        AVAudioPlayer *p = [[AVAudioPlayer alloc] initWithContentsOfURL:url error:&err];
        if (!p) { printf("AVAudioPlayer err: %s\n", err.description.UTF8String); return 1; }
        p.volume = 1.0;
        [p prepareToPlay];
        BOOL ok = [p play];
        printf("AVAudioPlayer playing %s (dur=%.1fs, ok=%d)\n", path, p.duration, ok);
        fflush(stdout);
        sleep((unsigned)(p.duration + 1));
    }
    return 0;
}
