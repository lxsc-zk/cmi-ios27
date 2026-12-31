#import <Foundation/Foundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AVFoundation/AVFoundation.h>

int main(void) {
    @autoreleasepool {
        printf("Playing AudioServicesPlaySystemSound(1007)...\n");
        fflush(stdout);
        AudioServicesPlaySystemSound(1007);
        sleep(2);
        NSString *p = @"/Library/Ringtones/Opening.m4r";
        if (![[NSFileManager defaultManager] fileExistsAtPath:p])
            p = @"/System/Library/Audio/UISounds/sms-received1.caf";
        NSError *err = nil;
        AVAudioSession *s = [AVAudioSession sharedInstance];
        [s setCategory:AVAudioSessionCategoryPlayback error:&err];
        [s setActive:YES error:&err];
        AVAudioPlayer *ap = [[AVAudioPlayer alloc] initWithContentsOfURL:[NSURL fileURLWithPath:p] error:&err];
        printf("AVAudioPlayer(%s): ap=%p dur=%.1fs err=%s\n",
               p.UTF8String, (__bridge void *)ap, ap ? ap.duration : 0.0,
               err ? err.description.UTF8String : "nil");
        fflush(stdout);
        if (ap) { [ap play]; sleep(3); }
    }
    return 0;
}
