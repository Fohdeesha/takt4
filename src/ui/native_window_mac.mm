// macOS's half of native_window.hpp: keeping the Mac and its screen awake.

#include "ui/native_window.hpp"

#import <Foundation/Foundation.h>

namespace takt4::ui {
namespace {

/// The activity macOS keeps the Mac awake for, held from `keepAwake(true)` to `keepAwake(false)`.
id<NSObject> activity = nil;

} // namespace

void keepAwake(bool on) noexcept {
    @autoreleasepool {
        if (on == (activity != nil)) {
            return;
        }
        NSProcessInfo* const process = [NSProcessInfo processInfo];
        if (on) {
            const NSActivityOptions options = NSActivityUserInitiated |
                                              NSActivityIdleSystemSleepDisabled |
                                              NSActivityIdleDisplaySleepDisabled;
            activity = [[process beginActivityWithOptions:options
                                                   reason:@"takt4 is following the music"] retain];
        } else {
            [process endActivity:activity];
            [activity release];
            activity = nil;
        }
    }
}

bool keptAwake() noexcept {
    return activity != nil;
}

} // namespace takt4::ui
