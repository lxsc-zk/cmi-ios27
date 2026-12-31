#import <Foundation/Foundation.h>
#include <dlfcn.h>

@interface NSObject (TM)
+ (id)sharedToneManager;
- (NSString *)currentToneIdentifierForAlertType:(NSInteger)t;
- (NSString *)filePathForToneIdentifier:(NSString *)tid;
- (BOOL)toneWithIdentifierIsValid:(NSString *)tid;
@end

int main(void) {
    @autoreleasepool {
        dlopen("/System/Library/PrivateFrameworks/ToneLibrary.framework/ToneLibrary", RTLD_NOW);
        Class tmCls = NSClassFromString(@"TLToneManager");
        id tm = [tmCls sharedToneManager];
        NSString *tid = [tm currentToneIdentifierForAlertType:1];
        NSString *fp = [tm filePathForToneIdentifier:tid];
        BOOL valid = [tm toneWithIdentifierIsValid:tid];
        printf("currentTone(1)=%s valid=%d path=%s\n",
               tid ? tid.UTF8String : "(nil)", valid, fp ? fp.UTF8String : "(nil)");
        fflush(stdout);
    }
    return 0;
}
