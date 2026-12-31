#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#include <dlfcn.h>

int main(void) {
    @autoreleasepool {
        void *h = dlopen("/System/Library/PrivateFrameworks/MediaExperience.framework/MediaExperience", RTLD_NOW);
        if (!h) h = dlopen("/System/Library/PrivateFrameworks/Celestial.framework/Celestial", RTLD_NOW);
        Class cls = NSClassFromString(@"AVSystemController");
        printf("AVSystemController=%p\n", (__bridge void *)cls);
        if (cls) {
            id sc = [cls performSelector:@selector(sharedAVSystemController)];
            NSArray *keys = @[@"ActiveAudioRoute", @"PickableRoutes", @"HeadphoneJackIsConnected", @"CurrentExternalScreen", @"FullMute"];
            for (NSString *k in keys) {
                id v = [sc performSelector:@selector(attributeForKey:) withObject:k];
                printf("%s = %s\n", k.UTF8String, v ? [v description].UTF8String : "(nil)");
            }
        }
        AVAudioSession *s = [AVAudioSession sharedInstance];
        NSError *err = nil;
        BOOL ok = [s setCategory:AVAudioSessionCategoryPlayback error:&err];
        printf("setCategory=%d err=%s\n", ok, err ? err.description.UTF8String : "nil");
        err = nil;
        ok = [s overrideOutputAudioPort:AVAudioSessionPortOverrideSpeaker error:&err];
        printf("overrideSpeaker=%d err=%s\n", ok, err ? err.description.UTF8String : "nil");
        fflush(stdout);
    }
    return 0;
}
