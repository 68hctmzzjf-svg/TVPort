// Wireless iPhone/Android controller server + Siri Remote QR overlay for tvOS (TVPort).
// - HTTP + RFC 6455 WebSocket on port 8765: zero-install guest web controller (QR code right on TV).
// - Raw UDP ("NXPD" 56-byte packets) on port 8767 + Bonjour "_nxpad._udp": 1-tap auto-discovery,
//   100 Hz CoreMotion gyro, and real-time CoreHaptics rumble for the native NxPhonePad iOS app.
#pragma once
#include <stdint.h>
#include "dm_input.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct tv_phone_pad {
    struct tv_phone_pad *next;
    char     name[64];
    char     transport[8];   // "WS" or "UDP"
    uint32_t client_id;
    uint64_t buttons;        // DM_BTN_* bitmask (including DM_BTN_SHAKE)
    int32_t  sticks[4];      // lx, ly, rx, ry in [-32767, 32767]
    float    acc[3];         // Switch-frame acceleration in G
    float    rot[3];         // Switch-frame rotation rate in rad/s
    int      has_motion;
    uint64_t last_motion_ns;
    uint64_t last_seen_ns;
    uint32_t pkts_this_sec;
    uint32_t hz;
    int      slot;           // cached player slot 0..DM_PLAYERS-1 or -1 for lock-free net-thread reads
    void    *impl;
} tv_phone_pad;

typedef struct {
    void (*attach)(tv_phone_pad *d);
    void (*detach)(tv_phone_pad *d);
    void (*read)(tv_phone_pad *d);
    void (*motion)(tv_phone_pad *d, const float acc[3], const float rot[3], uint64_t sample_ns);
    int  (*player)(tv_phone_pad *d);   // 0..DM_PLAYERS-1 or -1
    int  (*physical_count)(void);      // number of connected physical GCControllers
} tv_phone_front;

int  tv_phone_start(const tv_phone_front *front);
void tv_phone_stop(void);
void tv_phone_suspend(int suspended);
void tv_phone_active(int active);
void tv_phone_rumble(int player, float lo, float hi);
void tv_phone_notify_changed(void);
tv_phone_pad *tv_phone_pads(void);

#ifdef __OBJC__
@class UIView;
void tv_phone_attach_overlay(UIView *hostView);
#endif
void tv_phone_toggle_overlay(void);
void tv_phone_set_overlay_visible(int visible);
int  tv_phone_overlay_visible(void);

#ifdef __cplusplus
}
#endif
