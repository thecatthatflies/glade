// XInput (the game reads controllers through it) backed by macOS's GameController framework:
// Xbox, PlayStation, Switch Pro and Joy-Con pairs, anything with an extended gamepad profile.
// Controllers are XInput slots 0-3 in the order macOS lists them. Rumble is accepted and dropped.
// GLADE_FAKE_PAD="<buttons hex>[,<lx>,<ly>]": debugging, a connected pad in slot 0 that holds
// those buttons / stick values, for automated runs without hardware.
#import <Foundation/Foundation.h>
#import <GameController/GameController.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WINAPI __attribute__((ms_abi))
typedef uint32_t DWORD;
#define ERROR_SUCCESS 0
#define ERROR_DEVICE_NOT_CONNECTED 1167

#pragma pack(push, 1)
typedef struct { uint16_t buttons; uint8_t left_trigger, right_trigger; int16_t lx, ly, rx, ry; } XINPUT_GAMEPAD;
typedef struct { DWORD packet; XINPUT_GAMEPAD pad; } XINPUT_STATE;
typedef struct { uint8_t type, sub_type; uint16_t flags; XINPUT_GAMEPAD pad; uint16_t left_motor, right_motor; } XINPUT_CAPABILITIES;
#pragma pack(pop)

enum {
    DPAD_UP = 0x1, DPAD_DOWN = 0x2, DPAD_LEFT = 0x4, DPAD_RIGHT = 0x8, START = 0x10, BACK = 0x20,
    LEFT_THUMB = 0x40, RIGHT_THUMB = 0x80, LEFT_SHOULDER = 0x100, RIGHT_SHOULDER = 0x200,
    BTN_A = 0x1000, BTN_B = 0x2000, BTN_X = 0x4000, BTN_Y = 0x8000,
};

static int16_t axis(float v) {
    if (v > 1) v = 1;
    if (v < -1) v = -1;
    return (int16_t)(v < 0 ? v * 32768.0f : v * 32767.0f);
}

static GCController *pad_at(DWORD i) {
    static int setup;
    if (!setup) {
        setup = 1;
        if (@available(macOS 11.3, *)) GCController.shouldMonitorBackgroundEvents = YES;   // input without focus too
        [[NSNotificationCenter defaultCenter] addObserverForName:GCControllerDidConnectNotification object:nil queue:nil
                                                      usingBlock:^(NSNotification *n) {
            GCController *c = n.object;
            fprintf(stderr, "[xinput] controller connected: %s\n", c.vendorName.UTF8String ?: "?");
        }];
    }
    NSArray<GCController *> *all = GCController.controllers;
    NSUInteger k = 0;
    for (GCController *c in all) {
        if (!c.extendedGamepad) continue;           // skip remotes and micro gamepads
        if (k++ == i) return c;
    }
    return nil;
}

static int fake_pad(DWORD i, XINPUT_GAMEPAD *g) {
    const char *f = getenv("GLADE_FAKE_PAD");
    if (!f || i != 0) return 0;
    memset(g, 0, sizeof *g);
    g->buttons = (uint16_t)strtoul(f, NULL, 16);
    const char *c = strchr(f, ',');
    if (c) { g->lx = (int16_t)atoi(c + 1); c = strchr(c + 1, ','); if (c) g->ly = (int16_t)atoi(c + 1); }
    return 1;
}

WINAPI DWORD s_XInputGetState(DWORD i, XINPUT_STATE *state) {
    if (i > 3 || !state) return ERROR_DEVICE_NOT_CONNECTED;
    static DWORD packet[4];
    XINPUT_GAMEPAD g = {0};
    if (!fake_pad(i, &g)) {
        @autoreleasepool {
            GCController *c = pad_at(i);
            if (!c) return ERROR_DEVICE_NOT_CONNECTED;
            GCExtendedGamepad *e = c.extendedGamepad;
            uint16_t b = 0;
            if (e.dpad.up.pressed) b |= DPAD_UP;
            if (e.dpad.down.pressed) b |= DPAD_DOWN;
            if (e.dpad.left.pressed) b |= DPAD_LEFT;
            if (e.dpad.right.pressed) b |= DPAD_RIGHT;
            if (e.buttonMenu.pressed) b |= START;
            if (e.buttonOptions.pressed) b |= BACK;
            if (e.leftThumbstickButton.pressed) b |= LEFT_THUMB;
            if (e.rightThumbstickButton.pressed) b |= RIGHT_THUMB;
            if (e.leftShoulder.pressed) b |= LEFT_SHOULDER;
            if (e.rightShoulder.pressed) b |= RIGHT_SHOULDER;
            if (e.buttonA.pressed) b |= BTN_A;         // the bottom face button on every layout
            if (e.buttonB.pressed) b |= BTN_B;
            if (e.buttonX.pressed) b |= BTN_X;
            if (e.buttonY.pressed) b |= BTN_Y;
            g.buttons = b;
            g.left_trigger = (uint8_t)(e.leftTrigger.value * 255.0f);
            g.right_trigger = (uint8_t)(e.rightTrigger.value * 255.0f);
            g.lx = axis(e.leftThumbstick.xAxis.value);
            g.ly = axis(e.leftThumbstick.yAxis.value);     // up is positive in both
            g.rx = axis(e.rightThumbstick.xAxis.value);
            g.ry = axis(e.rightThumbstick.yAxis.value);
        }
    }
    if (memcmp(&g, &state->pad, sizeof g)) packet[i]++;
    state->packet = packet[i];
    state->pad = g;
    return ERROR_SUCCESS;
}

WINAPI DWORD s_XInputSetState(DWORD i, void *vibration) {
    (void)vibration;
    XINPUT_GAMEPAD g;
    if (i > 3) return ERROR_DEVICE_NOT_CONNECTED;
    if (fake_pad(i, &g)) return ERROR_SUCCESS;
    @autoreleasepool { return pad_at(i) ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED; }
}

WINAPI DWORD s_XInputGetCapabilities(DWORD i, DWORD flags, XINPUT_CAPABILITIES *caps) {
    (void)flags;
    XINPUT_GAMEPAD g;
    if (i > 3 || !caps) return ERROR_DEVICE_NOT_CONNECTED;
    int connected = fake_pad(i, &g);
    if (!connected) { @autoreleasepool { connected = pad_at(i) != nil; } }
    if (!connected) return ERROR_DEVICE_NOT_CONNECTED;
    memset(caps, 0, sizeof *caps);
    caps->type = 1;                                    // XINPUT_DEVTYPE_GAMEPAD
    caps->sub_type = 1;                                // XINPUT_DEVSUBTYPE_GAMEPAD
    caps->pad.buttons = 0xF3FF;
    caps->pad.left_trigger = caps->pad.right_trigger = 0xFF;
    caps->pad.lx = caps->pad.ly = caps->pad.rx = caps->pad.ry = (int16_t)0xFFC0;
    return ERROR_SUCCESS;
}
