// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <AppKit/AppKit.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <string.h>
#include <sys/sysctl.h>

#include "Tb710fuBacklightControl.h"

@interface BrightnessPanel : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(nonatomic, strong) NSWindow *window;
@property(nonatomic, strong) NSSlider *slider;
@property(nonatomic, strong) NSTextField *status;
@property(nonatomic) BOOL updating;
@end

@implementation BrightnessPanel

- (void)showReadResult:(int)error percent:(int)percent
{
    self.updating = NO;
    self.slider.enabled = error == 0 || error == EIO;
    if (error == 0) {
        self.slider.integerValue = percent;
        self.status.stringValue = [NSString stringWithFormat:@"%d%%", percent];
    } else if (error == EIO) {
        self.status.stringValue = @"双路背光读数不一致，可以重新设置亮度。";
    } else {
        self.status.stringValue = [NSString stringWithFormat:@"无法读取背光（%s）",
                                   strerror(error)];
    }
}

- (void)refreshBrightness
{
    if (self.updating) return;
    self.updating = YES;
    self.slider.enabled = NO;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int percent = 0;
        size_t size = sizeof(percent);
        int error = 0;
        if (sysctlbyname(TB710FU_BACKLIGHT_SYSCTL, &percent, &size, NULL, 0) != 0) {
            error = errno;
        } else if (size != sizeof(percent) || percent < 1 || percent > 100) {
            error = EPROTO;
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            [self showReadResult:error percent:percent];
        });
    });
}

- (void)changeBrightness:(NSSlider *)sender
{
    if (self.updating) return;
    const int requested = (int)sender.integerValue;
    self.updating = YES;
    self.slider.enabled = NO;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int percent = requested;
        const int result = sysctlbyname(TB710FU_BACKLIGHT_SYSCTL, NULL, NULL,
                                        &percent, sizeof(percent));
        const int error = result == 0 ? 0 : errno;
        dispatch_async(dispatch_get_main_queue(), ^{
            self.updating = NO;
            if (error == 0) {
                [self showReadResult:0 percent:percent];
            } else {
                self.status.stringValue = [NSString stringWithFormat:@"亮度未能确认（%s）",
                                           strerror(error)];
                self.slider.enabled = YES;
            }
        });
    });
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification
{
    (void)notification;
    self.slider = [NSSlider sliderWithValue:50 minValue:1 maxValue:100 target:self
                                    action:@selector(changeBrightness:)];
    self.slider.continuous = NO;
    self.slider.enabled = NO;
    [self.slider setAccessibilityLabel:@"屏幕亮度"];

    self.status = [NSTextField wrappingLabelWithString:@"正在读取背光…"];
    NSStackView *content = [NSStackView stackViewWithViews:@[self.slider, self.status]];
    content.orientation = NSUserInterfaceLayoutOrientationVertical;
    content.alignment = NSLayoutAttributeLeading;
    content.spacing = 12;
    content.edgeInsets = NSEdgeInsetsMake(22, 22, 22, 22);
    [self.slider.widthAnchor constraintEqualToConstant:320].active = YES;
    [self.status.widthAnchor constraintEqualToAnchor:self.slider.widthAnchor].active = YES;

    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 364, 110)
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                backing:NSBackingStoreBuffered defer:NO];
    self.window.releasedWhenClosed = NO;
    self.window.title = @"TB710FU 屏幕亮度";
    self.window.contentView = content;
    self.window.delegate = self;
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [self refreshBrightness];
}

- (void)windowDidBecomeKey:(NSNotification *)notification
{
    (void)notification;
    [self refreshBrightness];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender
{
    (void)sender;
    return YES;
}

@end

int main(void)
{
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        __attribute__((objc_precise_lifetime)) BrightnessPanel *panel = [BrightnessPanel new];
        app.delegate = panel;
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        [app run];
    }
    return 0;
}
