// WISPS_PRESS_KEY="<frame>:<mac key code>[:<frames held>][,...]": debugging, press and release a
// key at those frames (held 6 frames unless given) by posting key events into the player's own AppKit event queue, so input
// can be tested without the window having focus or anything touching the user's keyboard.
// Key codes are macOS virtual key codes (36 Return, 49 Space, 53 Escape, 123-126 arrows).
#import <AppKit/AppKit.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void post(unsigned short code, BOOL down) {
    NSWindow *w = NSApp.keyWindow ? NSApp.keyWindow : NSApp.mainWindow ? NSApp.mainWindow : NSApp.windows.firstObject;
    NSEvent *e = [NSEvent keyEventWithType:down ? NSEventTypeKeyDown : NSEventTypeKeyUp location:NSZeroPoint modifierFlags:0
                                 timestamp:[NSProcessInfo processInfo].systemUptime windowNumber:w.windowNumber context:nil
                                characters:code == 36 ? @"\r" : code == 49 ? @" " : @"" charactersIgnoringModifiers:code == 36 ? @"\r" : code == 49 ? @" " : @""
                                 isARepeat:NO keyCode:code];
    [NSApp postEvent:e atStart:NO];
}

void wisps_keys_tick(int frame) {
    const char *spec = getenv("WISPS_PRESS_KEY");
    if (!spec) return;
    for (const char *q = spec; q && *q; q = strchr(q, ',') ? strchr(q, ',') + 1 : NULL) {
        int f = atoi(q);
        const char *colon = strchr(q, ':');
        if (!colon) break;
        unsigned short code = (unsigned short)atoi(colon + 1);
        const char *colon2 = strchr(colon + 1, ':'), *comma = strchr(colon + 1, ',');
        int hold = colon2 && (!comma || colon2 < comma) ? atoi(colon2 + 1) : 6;   // optional :<frames held>
        if (frame == f) { post(code, YES); fprintf(stderr, "[keys] frame %d: key %u down\n", frame, code); }
        if (frame == f + hold) { post(code, NO); fprintf(stderr, "[keys] frame %d: key %u up\n", frame, code); }
    }
}
