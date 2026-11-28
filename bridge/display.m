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
