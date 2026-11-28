// The main display's sizes, for Screen.resolutions (moon_icalls.c): every mode macOS offers, in
// points and in pixels, and the panel's native pixel size (the mode macOS flags as native).
#import <ApplicationServices/ApplicationServices.h>

// Fills sizes[] (width, height pairs, deduplicated) and returns how many; *native_w/h get the
// native pixel size (the largest pixel size if no mode is flagged native).
int glade_display_sizes(int (*sizes)[2], int max, int *native_w, int *native_h) {
    CGDirectDisplayID d = CGMainDisplayID();
    const void *k[] = {kCGDisplayShowDuplicateLowResolutionModes}, *v[] = {kCFBooleanTrue};
    CFDictionaryRef opt = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, opt);
    CFRelease(opt);
    int n = 0, nw = 0, nh = 0, big_w = 0, big_h = 0;
    for (CFIndex i = 0; modes && i < CFArrayGetCount(modes); i++) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        if (!CGDisplayModeIsUsableForDesktopGUI(m)) continue;
        int pw = (int)CGDisplayModeGetPixelWidth(m), ph = (int)CGDisplayModeGetPixelHeight(m);
        if (CGDisplayModeGetIOFlags(m) & 0x02000000) { nw = pw; nh = ph; }      // kDisplayModeNativeFlag
        if (pw * ph > big_w * big_h) { big_w = pw; big_h = ph; }
        int cand[2][2] = {{(int)CGDisplayModeGetWidth(m), (int)CGDisplayModeGetHeight(m)}, {pw, ph}};
        for (int c = 0; c < 2; c++) {
            int dup = 0;
            for (int j = 0; j < n; j++) dup |= sizes[j][0] == cand[c][0] && sizes[j][1] == cand[c][1];
            if (!dup && n < max) { sizes[n][0] = cand[c][0]; sizes[n][1] = cand[c][1]; n++; }
        }
    }
    if (modes) CFRelease(modes);
    *native_w = nw ? nw : big_w;
    *native_h = nh ? nh : big_h;
    return n;
}

// What fullscreen actually gets: the main screen's area below the notch (macOS runs older apps'
// fullscreen there), in points and in backing pixels. With a scaled desktop mode the backing
// size is larger than the panel (1800x1125 points = 3600x2250 pixels on a 14" MacBook Pro set to
// more space), and rendering at it leaves only macOS's own downsampling, as for any Mac app.
#import <AppKit/AppKit.h>
void glade_fullscreen_size(int *pt_w, int *pt_h, int *px_w, int *px_h) {
    *pt_w = *pt_h = *px_w = *px_h = 0;
    NSScreen *s = NSScreen.mainScreen;
    if (!s) return;
    NSRect f = s.frame;
    CGFloat top = 0;
    if (@available(macOS 12.0, *)) top = s.safeAreaInsets.top;
    *pt_w = (int)f.size.width;
    *pt_h = (int)(f.size.height - top);
    *px_w = (int)(f.size.width * s.backingScaleFactor);
    *px_h = (int)((f.size.height - top) * s.backingScaleFactor);
}
