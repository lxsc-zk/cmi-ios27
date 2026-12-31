#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>

int main(void) {
    @autoreleasepool {
        AVAudioSession *s = [AVAudioSession sharedInstance];
        [s setCategory:AVAudioSessionCategoryPlayback error:nil];
        [s setActive:YES error:nil];
        NSURL *url = [NSURL fileURLWithPath:@"/Library/Ringtones/Opening.m4r"];
        AVPlayerItem *item = [AVPlayerItem playerItemWithURL:url];
        AVPlayer *p = [AVPlayer playerWithPlayerItem:item];
        p.volume = 1.0;
        [p play];
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:3.5]];
        printf("item.status=%ld time=%.2fs rate=%.1f err=%s\n",
               (long)item.status, CMTimeGetSeconds(p.currentTime), p.rate,
               item.error ? item.error.description.UTF8String : "nil");
        fflush(stdout);
    }
    return 0;
}
