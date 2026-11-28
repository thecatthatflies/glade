// Keep macOS from putting the game in App Nap. A napping app has its timers coalesced, and with a
// frame rate cap the player waits on a timer between frames, so after about 30 seconds without
// focus a capped game drops to under 20 fps (uncapped it never waits, so it was not affected).
#import <Foundation/Foundation.h>

void glade_no_app_nap(void) {
    static id activity;
    if (activity) return;
    activity = [[NSProcessInfo processInfo] beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical
                                                              reason:@"Game running"];
}
