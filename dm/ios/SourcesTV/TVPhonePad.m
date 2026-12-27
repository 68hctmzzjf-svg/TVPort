// Wireless iPhone/Android controller server + floating Apple TV QR overlay for TVPort.
// All front-end callbacks run on the main queue to stay synchronized with DmGamepad.m (pad_slots).
#import "TVPhonePad.h"
#import "pad_phone_proto.h"
#import "pad_phone_html.h"
#import <UIKit/UIKit.h>
#import <CoreImage/CoreImage.h>
#import <GameController/GameController.h>
#import <Network/Network.h>
#include <arpa/inet.h>
#include <dns_sd.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <os/lock.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "dm.h"

static tv_phone_front g_front;
static int g_started;
static int g_active = 1;
static int g_net_suspended;
static int g_http_port = 8765;
static int g_udp_port  = 8767;
static char g_lan_ip[64] = "0.0.0.0";

static dispatch_queue_t g_net_q;
static nw_listener_t g_http_listener;
static int g_udp_fd = -1;
static dispatch_source_t g_udp_src;
static dispatch_source_t g_tick_timer;
static DNSServiceRef g_bonjour;

static tv_phone_pad *g_pads;           // main queue
static NSMutableArray *g_ws_clients;   // g_net_q
static NSMutableArray *g_udp_clients;  // g_net_q

static float g_rumble_lo[DM_PLAYERS];
static float g_rumble_hi[DM_PLAYERS];
static uint64_t g_rumble_push_ns[DM_PLAYERS];
static os_unfair_lock g_rumble_lock = OS_UNFAIR_LOCK_INIT;

static void overlay_refresh_async(void);
static void overlay_note_paired(void);

// ---- LAN IP detection (prefers Ethernet / Wi-Fi en0/en1 RFC1918) ----
static void detect_lan_ip(void) {
    struct ifaddrs *ifas = NULL;
    if (getifaddrs(&ifas) != 0) return;
    char best[64] = {0};
    int best_score = -1;
    for (struct ifaddrs *ifa = ifas; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        unsigned int f = ifa->ifa_flags;
        if (!(f & IFF_UP) || !(f & IFF_RUNNING) || (f & IFF_LOOPBACK)) continue;
        struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
        char ip[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof ip)) continue;
        if (strncmp(ip, "169.254.", 8) == 0) continue;
        int score = 10;
        if (strcmp(ifa->ifa_name, "en0") == 0) score = 100;
        else if (strcmp(ifa->ifa_name, "en1") == 0) score = 90;
        else if (strncmp(ifa->ifa_name, "en", 2) == 0) score = 80;
        if (strncmp(ip, "192.168.", 8) == 0 || strncmp(ip, "10.", 3) == 0 || strncmp(ip, "172.", 4) == 0) score += 20;
        if (score > best_score) {
            best_score = score;
            snprintf(best, sizeof best, "%s", ip);
        }
    }
    freeifaddrs(ifas);
    if (best[0]) snprintf(g_lan_ip, sizeof g_lan_ip, "%s", best);
}

static void pad_list_add(tv_phone_pad *p) {
    p->next = g_pads;
    g_pads = p;
}

static void pad_list_remove(tv_phone_pad *p) {
    tv_phone_pad **cur = &g_pads;
    while (*cur) {
        if (*cur == p) { *cur = p->next; p->next = NULL; return; }
        cur = &(*cur)->next;
    }
}

static void pad_apply_pkt_direct(tv_phone_pad *p, const dm_phone_pkt *pkt, uint64_t sample_ns) {
    if (!p || !pkt) return;
    if (pkt->name[0]) snprintf(p->name, sizeof p->name, "%s", pkt->name);
    if (pkt->type == DM_PHONE_TYPE_STATE) {
        uint64_t btns = pkt->buttons & ~(uint64_t)DM_BTN_SHAKE;
        if (pkt->flags & DM_PHONE_FLAG_SHAKE) btns |= DM_BTN_SHAKE;
        p->buttons = btns;
        p->sticks[0] = pkt->lx;
        p->sticks[1] = pkt->ly;
        p->sticks[2] = pkt->rx;
        p->sticks[3] = pkt->ry;
        p->last_seen_ns = sample_ns;
        __atomic_fetch_add(&p->pkts_this_sec, 1u, __ATOMIC_RELAXED);
        int slot = __atomic_load_n(&p->slot, __ATOMIC_ACQUIRE);
        if (g_active && slot >= 0) {
            dm_pad_set_player(slot, btns, pkt->lx, pkt->ly, pkt->rx, pkt->ry);
            if (pkt->flags & DM_PHONE_FLAG_MOTION) {
                memcpy(p->acc, pkt->acc, sizeof p->acc);
                memcpy(p->rot, pkt->rot, sizeof p->rot);
                p->has_motion = 1;
                p->last_motion_ns = sample_ns;
                dm_motion_set_hid(slot, pkt->acc, pkt->rot, sample_ns);
            } else if (p->has_motion && sample_ns - p->last_motion_ns > 500000000ull) {
                p->has_motion = 0;
            }
        }
    }
}

// ---- WebSocket Session (HTTP :8765) ----
@interface TVPhoneWSClient : NSObject
@property (nonatomic, strong) nw_connection_t conn;
@property (nonatomic, strong) NSMutableData *rxBuf;
@property (nonatomic) BOOL upgraded;
@property (nonatomic) BOOL closed;
@property (nonatomic) tv_phone_pad *pad;
@property (nonatomic) int lastNotifiedPlayer;
@end

@implementation TVPhoneWSClient
- (void)sendBytes:(const void *)bytes length:(size_t)len closeAfter:(BOOL)closeAfter {
    if (self.closed || !self.conn) return;
    dispatch_data_t dd = dispatch_data_create(bytes, len, g_net_q, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    __weak TVPhoneWSClient *weakSelf = self;
    nw_connection_send(self.conn, dd, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT, true, ^(nw_error_t err) {
        (void)err;
        if (closeAfter) {
            TVPhoneWSClient *s = weakSelf;
            if (s && !s.closed) { s.closed = YES; nw_connection_cancel(s.conn); }
        }
    });
}
- (void)sendWSText:(NSString *)text {
    if (!self.upgraded || self.closed) return;
    NSData *d = [text dataUsingEncoding:NSUTF8StringEncoding];
    uint8_t frame[1024];
    size_t n = dm_phone_ws_build(0x1, d.bytes, d.length, frame, sizeof frame);
    if (n > 0) [self sendBytes:frame length:n closeAfter:NO];
}
- (void)pushPlayerStatus:(int)player1Based rumble:(float)rumble {
    if (!self.upgraded || self.closed) return;
    self.lastNotifiedPlayer = player1Based;
    NSString *msg = [NSString stringWithFormat:@"{\"player\":%d,\"rumble\":%.3f}", player1Based, rumble];
    [self sendWSText:msg];
}
- (void)closeAndCleanup {
    if (self.closed) return;
    self.closed = YES;
    if (self.conn) nw_connection_cancel(self.conn);
    [g_ws_clients removeObject:self];
    tv_phone_pad *p = self.pad;
    self.pad = NULL;
    if (p) {
        dispatch_async(dispatch_get_main_queue(), ^{
            pad_list_remove(p);
            if (g_front.detach) g_front.detach(p);
            free(p);
            overlay_refresh_async();
        });
    }
}
@end

static void ws_handle_http(TVPhoneWSClient *c, const uint8_t *hdrBytes, size_t hdrLen) {
    NSString *req = [[NSString alloc] initWithBytes:hdrBytes length:hdrLen encoding:NSUTF8StringEncoding];
    if (!req) { [c closeAndCleanup]; return; }
    NSArray<NSString *> *lines = [req componentsSeparatedByString:@"\r\n"];
    if (lines.count == 0) { [c closeAndCleanup]; return; }

    NSString *wsKey = nil;
    BOOL isUpgrade = NO;
    for (NSUInteger i = 1; i < lines.count; i++) {
        NSRange col = [lines[i] rangeOfString:@":"];
        if (col.location == NSNotFound) continue;
        NSString *k = [[lines[i] substringToIndex:col.location] lowercaseString];
        NSString *v = [[lines[i] substringFromIndex:col.location + 1] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if ([k isEqualToString:@"upgrade"] && [[v lowercaseString] containsString:@"websocket"]) isUpgrade = YES;
        else if ([k isEqualToString:@"sec-websocket-key"]) wsKey = v;
    }

    if (isUpgrade && wsKey) {
        char accept[29];
        if (!dm_phone_ws_accept_key(wsKey.UTF8String, accept)) { [c closeAndCleanup]; return; }
        NSString *resp = [NSString stringWithFormat:
            @"HTTP/1.1 101 Switching Protocols\r\n"
            @"Upgrade: websocket\r\n"
            @"Connection: Upgrade\r\n"
            @"Sec-WebSocket-Accept: %s\r\n\r\n", accept];
        NSData *rd = [resp dataUsingEncoding:NSUTF8StringEncoding];
        c.upgraded = YES;
        [c sendBytes:rd.bytes length:rd.length closeAfter:NO];

        tv_phone_pad *p = (tv_phone_pad *)calloc(1, sizeof *p);
        snprintf(p->name, sizeof p->name, "Phone (Web)");
        snprintf(p->transport, sizeof p->transport, "WS");
        p->slot = -1;
        p->last_seen_ns = now_ns();
        p->impl = (__bridge void *)c;
        c.pad = p;

        dispatch_async(dispatch_get_main_queue(), ^{
            pad_list_add(p);
            if (g_front.attach) g_front.attach(p);
            int pl = g_front.player ? g_front.player(p) : -1;
            __atomic_store_n(&p->slot, pl, __ATOMIC_RELEASE);
            dispatch_async(g_net_q, ^{ [c pushPlayerStatus:(pl >= 0 ? pl + 1 : 0) rumble:0.f]; });
            overlay_note_paired();
            overlay_refresh_async();
        });
        return;
    }

    // Serve zero-install mobile web controller HTML
    NSData *body = [NSData dataWithBytes:DM_PHONE_HTML length:strlen(DM_PHONE_HTML)];
    NSString *hdr = [NSString stringWithFormat:
        @"HTTP/1.1 200 OK\r\n"
        @"Content-Type: text/html; charset=utf-8\r\n"
        @"Cache-Control: no-store\r\n"
        @"Content-Length: %lu\r\nConnection: close\r\n\r\n", (unsigned long)body.length];
    NSMutableData *out = [NSMutableData dataWithData:[hdr dataUsingEncoding:NSUTF8StringEncoding]];
    [out appendData:body];
    [c sendBytes:out.bytes length:out.length closeAfter:YES];
}

static void ws_drain_frames(TVPhoneWSClient *c) {
    while (!c.closed && c.rxBuf.length > 0) {
        if (!c.upgraded) {
            const uint8_t *b = (const uint8_t *)c.rxBuf.bytes;
            size_t len = c.rxBuf.length;
            const uint8_t *eoh = NULL;
            for (size_t i = 0; i + 3 < len; i++) {
                if (b[i] == '\r' && b[i + 1] == '\n' && b[i + 2] == '\r' && b[i + 3] == '\n') {
                    eoh = b + i + 4;
                    break;
                }
            }
            if (!eoh) {
                if (len > 16384) [c closeAndCleanup];
                return;
            }
            size_t hdrLen = (size_t)(eoh - b);
            NSData *hdrCopy = [NSData dataWithBytes:b length:hdrLen];
            [c.rxBuf replaceBytesInRange:NSMakeRange(0, hdrLen) withBytes:NULL length:0];
            ws_handle_http(c, hdrCopy.bytes, hdrCopy.length);
            if (!c.upgraded) return;
            continue;
        }

        dm_ws_frame f;
        int rc = dm_phone_ws_peek((const uint8_t *)c.rxBuf.bytes, c.rxBuf.length, &f);
        if (rc == 0) return;
        if (rc < 0) { [c closeAndCleanup]; return; }

        uint8_t stack_pl[512];
        uint8_t *pl = f.payload_len <= sizeof stack_pl ? stack_pl : (uint8_t *)malloc(f.payload_len + 1);
        if (!pl) { [c closeAndCleanup]; return; }
        dm_phone_ws_unmask(&f, (const uint8_t *)c.rxBuf.bytes + f.header_len, pl);
        pl[f.payload_len] = 0;
        [c.rxBuf replaceBytesInRange:NSMakeRange(0, f.header_len + f.payload_len) withBytes:NULL length:0];

        if (f.opcode == 0x8) {
            uint8_t cf[4];
            size_t n = dm_phone_ws_build(0x8, NULL, 0, cf, sizeof cf);
            if (n) [c sendBytes:cf length:n closeAfter:YES];
            if (pl != stack_pl) free(pl);
            [c closeAndCleanup];
            return;
        } else if (f.opcode == 0x9) {
            uint8_t pf[256];
            size_t n = dm_phone_ws_build(0xA, pl, f.payload_len < 125 ? f.payload_len : 125, pf, sizeof pf);
            if (n) [c sendBytes:pf length:n closeAfter:NO];
        } else if (f.opcode == 0x2 || f.opcode == 0x1) {
            dm_phone_pkt pkt;
            int ok = (f.opcode == 0x2) ? dm_phone_parse_bin(pl, f.payload_len, &pkt)
                                       : dm_phone_parse_json((const char *)pl, f.payload_len, &pkt);
            if (ok && c.pad) {
                if (pkt.type == DM_PHONE_TYPE_BYE) {
                    if (pl != stack_pl) free(pl);
                    [c closeAndCleanup];
                    return;
                }
                tv_phone_pad *p = c.pad;
                uint64_t t = now_ns();
                pad_apply_pkt_direct(p, &pkt, t);
                int plIdx = __atomic_load_n(&p->slot, __ATOMIC_ACQUIRE);
                int p1 = plIdx >= 0 ? plIdx + 1 : 0;
                if (p1 != c.lastNotifiedPlayer) {
                    [c pushPlayerStatus:p1 rumble:0.f];
                }
            }
        }
        if (pl != stack_pl) free(pl);
    }
}

static void ws_schedule_recv(TVPhoneWSClient *c) {
    if (c.closed || !c.conn) return;
    nw_connection_receive(c.conn, 1, 16384, ^(dispatch_data_t content, nw_content_context_t ctx, bool is_complete, nw_error_t err) {
        (void)ctx;
        if (c.closed) return;
        if (content) {
            dispatch_data_apply(content, ^bool(dispatch_data_t region, size_t offset, const void *buf, size_t size) {
                (void)region; (void)offset;
                [c.rxBuf appendBytes:buf length:size];
                return true;
            });
            ws_drain_frames(c);
        }
        if (err || is_complete) { [c closeAndCleanup]; return; }
        ws_schedule_recv(c);
    });
}

static void start_http_listener(int port) {
    nw_parameters_t params = nw_parameters_create_secure_tcp(NW_PARAMETERS_DISABLE_PROTOCOL, NW_PARAMETERS_DEFAULT_CONFIGURATION);
    nw_parameters_set_reuse_local_address(params, true);
    char pstr[16];
    snprintf(pstr, sizeof pstr, "%d", port);
    g_http_listener = nw_listener_create_with_port(pstr, params);
    if (!g_http_listener) { LOG("phone pad: HTTP listener create failed on port %d", port); return; }
    nw_listener_set_queue(g_http_listener, g_net_q);
    nw_listener_set_new_connection_handler(g_http_listener, ^(nw_connection_t conn) {
        TVPhoneWSClient *c = [TVPhoneWSClient new];
        c.conn = conn;
        c.rxBuf = [NSMutableData data];
        [g_ws_clients addObject:c];
        nw_connection_set_queue(conn, g_net_q);
        nw_connection_set_state_changed_handler(conn, ^(nw_connection_state_t st, nw_error_t err) {
            (void)err;
            if (st == nw_connection_state_ready) ws_schedule_recv(c);
            else if (st == nw_connection_state_failed || st == nw_connection_state_cancelled) [c closeAndCleanup];
        });
        nw_connection_start(conn);
    });
    nw_listener_set_state_changed_handler(g_http_listener, ^(nw_listener_state_t st, nw_error_t err) {
        if (st == nw_listener_state_failed) LOG("phone pad: HTTP listener failed (err=%d)", err ? (int)nw_error_get_error_code(err) : 0);
    });
    nw_listener_start(g_http_listener);
}

// ---- Raw UDP Session (:8767 + Bonjour _nxpad._udp) ----
@interface TVPhoneUDPClient : NSObject
@property (nonatomic) struct sockaddr_in addr;
@property (nonatomic) uint32_t clientID;
@property (nonatomic) uint64_t lastSeenNs;
@property (nonatomic) int playerIdx;   // cached 0..7 or -1 for fast rumble push on g_net_q
@property (nonatomic) tv_phone_pad *pad;
@end
@implementation TVPhoneUDPClient
@end

static void udp_remove_client(TVPhoneUDPClient *uc) {
    [g_udp_clients removeObject:uc];
    tv_phone_pad *p = uc.pad;
    uc.pad = NULL;
    if (p) {
        dispatch_async(dispatch_get_main_queue(), ^{
            pad_list_remove(p);
            if (g_front.detach) g_front.detach(p);
            free(p);
            overlay_refresh_async();
        });
    }
}

static void udp_send_ack_on_netq(struct sockaddr_in addr, uint32_t cid, int playerIdx, float lo, float hi) {
    if (g_udp_fd < 0) return;
    uint8_t ack[DM_PHONE_ACK_SIZE];
    dm_phone_encode_ack(ack, (uint8_t)(playerIdx >= 0 ? playerIdx + 1 : 0), 0, cid, lo, hi);
    sendto(g_udp_fd, ack, sizeof ack, 0, (const struct sockaddr *)&addr, sizeof addr);
}

static void udp_handle_readable(void) {
    uint8_t buf[256];
    struct sockaddr_in from;
    socklen_t flen = sizeof from;
    ssize_t n;
    while ((n = recvfrom(g_udp_fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen)) > 0) {
        dm_phone_pkt pkt;
        if (!dm_phone_parse_bin(buf, (size_t)n, &pkt)) { flen = sizeof from; continue; }

        TVPhoneUDPClient *found = nil;
        for (TVPhoneUDPClient *uc in g_udp_clients) {
            if (uc.clientID == pkt.client_id && uc.addr.sin_addr.s_addr == from.sin_addr.s_addr) {
                found = uc;
                uc.addr = from;
                break;
            }
        }
        if (pkt.type == DM_PHONE_TYPE_BYE) {
            if (found) udp_remove_client(found);
            flen = sizeof from;
            continue;
        }
        uint64_t t = now_ns();
        if (!found) {
            if (g_udp_clients.count >= DM_PLAYERS) { flen = sizeof from; continue; }
            found = [TVPhoneUDPClient new];
            found.addr = from;
            found.clientID = pkt.client_id;
            found.lastSeenNs = t;
            found.playerIdx = -1;
            tv_phone_pad *p = (tv_phone_pad *)calloc(1, sizeof *p);
            if (pkt.name[0]) {
                snprintf(p->name, sizeof p->name, "%s", pkt.name);
            } else {
                char ipstr[INET_ADDRSTRLEN] = "";
                inet_ntop(AF_INET, &from.sin_addr, ipstr, sizeof ipstr);
                snprintf(p->name, sizeof p->name, "iPhone (%s)", ipstr);
            }
            snprintf(p->transport, sizeof p->transport, "UDP");
            p->slot = -1;
            p->client_id = pkt.client_id;
            p->last_seen_ns = t;
            p->impl = (__bridge void *)found;
            found.pad = p;
            [g_udp_clients addObject:found];
            dispatch_async(dispatch_get_main_queue(), ^{
                pad_list_add(p);
                if (g_front.attach) g_front.attach(p);
                int pl = g_front.player ? g_front.player(p) : -1;
                __atomic_store_n(&p->slot, pl, __ATOMIC_RELEASE);
                dispatch_async(g_net_q, ^{ found.playerIdx = pl; });
                overlay_note_paired();
                overlay_refresh_async();
            });
        }
        found.lastSeenNs = t;
        tv_phone_pad *p = found.pad;
        pad_apply_pkt_direct(p, &pkt, t);
        int pl = __atomic_load_n(&p->slot, __ATOMIC_ACQUIRE);
        found.playerIdx = pl;
        float rlo = 0.f, rhi = 0.f;
        if (pl >= 0 && pl < DM_PLAYERS) {
            os_unfair_lock_lock(&g_rumble_lock);
            rlo = g_rumble_lo[pl]; rhi = g_rumble_hi[pl];
            os_unfair_lock_unlock(&g_rumble_lock);
        }
        udp_send_ack_on_netq(from, pkt.client_id, pl, rlo, rhi);
        flen = sizeof from;
    }
}

static void start_udp_listener(int port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    sin.sin_port = htons((uint16_t)port);
    if (bind(fd, (const struct sockaddr *)&sin, sizeof sin) != 0) {
        LOG("phone pad: UDP bind port %d failed (%d)", port, errno);
        close(fd);
        return;
    }
    g_udp_fd = fd;
    g_udp_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, g_net_q);
    dispatch_source_set_event_handler(g_udp_src, ^{ udp_handle_readable(); });
    int close_fd = fd;
    dispatch_source_set_cancel_handler(g_udp_src, ^{ close(close_fd); });
    dispatch_resume(g_udp_src);

    // Advertise _nxpad._udp via Bonjour so NxPhonePad on iPhone auto-discovers this Apple TV
    TXTRecordRef txt;
    TXTRecordCreate(&txt, 0, NULL);
    char httpStr[16];
    snprintf(httpStr, sizeof httpStr, "%d", g_http_port);
    TXTRecordSetValue(&txt, "ver", 1, "1");
    TXTRecordSetValue(&txt, "http", (uint8_t)strlen(httpStr), httpStr);
    TXTRecordSetValue(&txt, "plat", 4, "tvos");
    NSString *game = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleDisplayName"] ?: @"TVPort";
    const char *gutf = game.UTF8String ?: "TVPort";
    size_t glen = strlen(gutf);
    if (glen > 48) glen = 48;
    TXTRecordSetValue(&txt, "game", (uint8_t)glen, gutf);
    DNSServiceRegister(&g_bonjour, 0, 0, NULL, "_nxpad._udp", NULL, NULL,
                       htons((uint16_t)port), TXTRecordGetLength(&txt), TXTRecordGetBytesPtr(&txt), NULL, NULL);
    TXTRecordDeallocate(&txt);
}

// ---- CoreImage QR Code ----
static UIImage *make_qr_image(NSString *url, CGFloat size) {
    if (!url.length) return nil;
    CIFilter *f = [CIFilter filterWithName:@"CIQRCodeGenerator"];
    if (!f) return nil;
    [f setValue:[url dataUsingEncoding:NSUTF8StringEncoding] forKey:@"inputMessage"];
    [f setValue:@"M" forKey:@"inputCorrectionLevel"];
    CIImage *ci = f.outputImage;
    if (!ci) return nil;
    CGFloat scale = floor(size / MAX(ci.extent.size.width, 1.0));
    if (scale < 1.0) scale = 1.0;
    CIImage *scaled = [ci imageByApplyingTransform:CGAffineTransformMakeScale(scale, scale)];
    CIContext *ctx = [CIContext contextWithOptions:nil];
    CGImageRef cg = [ctx createCGImage:scaled fromRect:scaled.extent];
    if (!cg) return nil;
    UIImage *img = [UIImage imageWithCGImage:cg];
    CGImageRelease(cg);
    return img;
}

// ---- Floating Apple TV Pairing & Connected Controllers Overlay ----
@interface TVPhoneOverlayView : UIView
@property (nonatomic, strong) UIView *card;
@property (nonatomic, strong) UIImageView *qrView;
@property (nonatomic, strong) UILabel *titleLabel;
@property (nonatomic, strong) UILabel *subLabel;
@property (nonatomic, strong) UILabel *appHintLabel;
@property (nonatomic, strong) UILabel *urlLabel;
@property (nonatomic, strong) UILabel *playersLabel;
@property (nonatomic, strong) UILabel *footerLabel;
@property (nonatomic, copy) NSString *lastURL;
@property (nonatomic) BOOL autoShown;
@property (nonatomic) BOOL pairedDismissPending;
- (void)refresh;
@end

static TVPhoneOverlayView *g_overlay;
static __weak UIView *g_host_view;

@implementation TVPhoneOverlayView
- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        self.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        self.backgroundColor = [UIColor colorWithWhite:0.0 alpha:0.62];
        self.userInteractionEnabled = NO;
        self.hidden = YES;
        self.alpha = 0.0;

        self.card = [[UIView alloc] initWithFrame:CGRectZero];
        self.card.backgroundColor = [UIColor colorWithRed:0.09 green:0.11 blue:0.16 alpha:0.96];
        self.card.layer.cornerRadius = 32;
        self.card.layer.borderWidth = 2;
        self.card.layer.borderColor = [UIColor colorWithRed:0.25 green:0.35 blue:0.55 alpha:0.85].CGColor;
        self.card.layer.shadowColor = UIColor.blackColor.CGColor;
        self.card.layer.shadowOpacity = 0.65;
        self.card.layer.shadowRadius = 36;
        self.card.layer.shadowOffset = CGSizeMake(0, 14);
        [self addSubview:self.card];

        UIView *qrBox = [[UIView alloc] initWithFrame:CGRectZero];
        qrBox.tag = 101;
        qrBox.backgroundColor = UIColor.whiteColor;
        qrBox.layer.cornerRadius = 22;
        [self.card addSubview:qrBox];

        self.qrView = [[UIImageView alloc] initWithFrame:CGRectZero];
        self.qrView.contentMode = UIViewContentModeScaleAspectFit;
        self.qrView.layer.magnificationFilter = kCAFilterNearest;
        [qrBox addSubview:self.qrView];

        self.titleLabel = [UILabel new];
        self.titleLabel.font = [UIFont systemFontOfSize:44 weight:UIFontWeightBold];
        self.titleLabel.textColor = UIColor.whiteColor;
        self.titleLabel.text = @"Pair iPhone Controllers";
        [self.card addSubview:self.titleLabel];

        self.subLabel = [UILabel new];
        self.subLabel.font = [UIFont systemFontOfSize:24 weight:UIFontWeightMedium];
        self.subLabel.textColor = [UIColor colorWithRed:0.58 green:0.68 blue:0.85 alpha:1.0];
        [self.card addSubview:self.subLabel];

        self.appHintLabel = [UILabel new];
        self.appHintLabel.font = [UIFont systemFontOfSize:24 weight:UIFontWeightSemibold];
        self.appHintLabel.textColor = [UIColor colorWithRed:0.42 green:0.82 blue:1.0 alpha:1.0];
        self.appHintLabel.numberOfLines = 2;
        self.appHintLabel.text = @"1. Best (100 Hz Gyro + Rumble): Open NxPhonePad on iPhone — auto-discovers this Apple TV.";
        [self.card addSubview:self.appHintLabel];

        self.urlLabel = [UILabel new];
        self.urlLabel.font = [UIFont monospacedSystemFontOfSize:24 weight:UIFontWeightSemibold];
        self.urlLabel.textColor = [UIColor colorWithWhite:0.90 alpha:1.0];
        self.urlLabel.numberOfLines = 2;
        [self.card addSubview:self.urlLabel];

        self.playersLabel = [UILabel new];
        self.playersLabel.font = [UIFont monospacedSystemFontOfSize:22 weight:UIFontWeightMedium];
        self.playersLabel.textColor = [UIColor colorWithRed:0.78 green:0.95 blue:0.82 alpha:1.0];
        self.playersLabel.numberOfLines = 6;
        [self.card addSubview:self.playersLabel];

        self.footerLabel = [UILabel new];
        self.footerLabel.font = [UIFont systemFontOfSize:21 weight:UIFontWeightMedium];
        self.footerLabel.textColor = [UIColor colorWithWhite:0.62 alpha:1.0];
        self.footerLabel.text = @"Press Play/Pause on Siri Remote anytime to toggle · Press Back to hide";
        [self.card addSubview:self.footerLabel];
    }
    return self;
}

- (void)layoutSubviews {
    [super layoutSubviews];
    CGFloat W = self.bounds.size.width, H = self.bounds.size.height;
    CGFloat cw = MIN(1240, W - 120), ch = MIN(620, H - 120);
    self.card.frame = CGRectMake(floor((W - cw) / 2), floor((H - ch) / 2), cw, ch);

    CGFloat pad = 48;
    CGFloat qrOuter = 360;
    UIView *qrBox = [self.card viewWithTag:101];
    qrBox.frame = CGRectMake(pad, floor((ch - qrOuter - 36) / 2), qrOuter, qrOuter);
    self.qrView.frame = CGRectInset(qrBox.bounds, 22, 22);

    CGFloat rx = pad + qrOuter + 44;
    CGFloat rw = cw - rx - pad;
    self.titleLabel.frame   = CGRectMake(rx, 42, rw, 54);
    self.subLabel.frame     = CGRectMake(rx, 98, rw, 34);
    self.appHintLabel.frame = CGRectMake(rx, 148, rw, 70);
    self.urlLabel.frame     = CGRectMake(rx, 228, rw, 68);
    self.playersLabel.frame = CGRectMake(rx, 308, rw, 224);
    self.footerLabel.frame  = CGRectMake(pad, ch - 52, cw - pad * 2, 30);
}

- (void)refresh {
    detect_lan_ip();
    NSString *game = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleDisplayName"] ?: @"TVPort";
    NSString *url = [NSString stringWithFormat:@"http://%s:%d/", g_lan_ip, g_http_port];
    self.subLabel.text = [NSString stringWithFormat:@"%@  ·  Apple TV %s  ·  UDP :%d", game, g_lan_ip, g_udp_port];
    self.urlLabel.text = [NSString stringWithFormat:@"2. Guest Browser (No App): Scan QR or open\n%@", url];

    if (![self.lastURL isEqualToString:url]) {
        self.lastURL = url;
        self.qrView.image = make_qr_image(url, 320);
    }

    NSMutableString *rows = [NSMutableString string];
    int count = 0;
    for (GCController *c in GCController.controllers) {
        if (!c.extendedGamepad) continue;
        count++;
        [rows appendFormat:@"• %s  [Bluetooth]\n", c.vendorName.UTF8String ?: "Controller"];
    }
    for (tv_phone_pad *p = g_pads; p; p = p->next) {
        count++;
        int pl = g_front.player ? g_front.player(p) : -1;
        [rows appendFormat:@"• P%d  %s  [%s%s · %u Hz]\n",
            pl >= 0 ? pl + 1 : 0, p->name, p->transport, p->has_motion ? " + GYRO" : "", p->hz];
    }
    if (count == 0) {
        self.playersLabel.textColor = [UIColor colorWithWhite:0.74 alpha:1.0];
        self.playersLabel.text = @"Waiting for controllers...\nOpen NxPhonePad on your iPhone or scan the QR code.";
    } else if (self.pairedDismissPending) {
        self.playersLabel.textColor = [UIColor colorWithRed:0.35 green:0.95 blue:0.55 alpha:1.0];
        self.playersLabel.text = [NSString stringWithFormat:@"Connected! Starting game...\n%@", rows];
    } else {
        self.playersLabel.textColor = [UIColor colorWithRed:0.78 green:0.95 blue:0.82 alpha:1.0];
        self.playersLabel.text = [NSString stringWithFormat:@"Connected (%d):\n%@", count, rows];
    }
}
@end

static int total_connected_controllers(void) {
    int n = g_front.physical_count ? g_front.physical_count() : 0;
    for (tv_phone_pad *p = g_pads; p; p = p->next) n++;
    return n;
}

static void overlay_refresh_async(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (g_overlay && !g_overlay.hidden) [g_overlay refresh];
    });
}

static void overlay_set_visible_main(BOOL visible, BOOL isAuto) {
    if (!g_overlay && visible && g_host_view) {
        g_overlay = [[TVPhoneOverlayView alloc] initWithFrame:g_host_view.bounds];
        [g_host_view addSubview:g_overlay];
    }
    if (!g_overlay) return;
    if (visible) {
        g_overlay.autoShown = isAuto;
        g_overlay.pairedDismissPending = NO;
        [g_overlay.superview bringSubviewToFront:g_overlay];
        [g_overlay refresh];
        g_overlay.hidden = NO;
        [UIView animateWithDuration:0.22 animations:^{ g_overlay.alpha = 1.0; }];
    } else {
        g_overlay.autoShown = NO;
        g_overlay.pairedDismissPending = NO;
        [UIView animateWithDuration:0.22 animations:^{ g_overlay.alpha = 0.0; } completion:^(BOOL finished) {
            (void)finished;
            if (g_overlay.alpha < 0.05) g_overlay.hidden = YES;
        }];
    }
}

static void overlay_note_paired(void) {
    if (g_overlay && !g_overlay.hidden && g_overlay.autoShown && !g_overlay.pairedDismissPending) {
        g_overlay.pairedDismissPending = YES;
        [g_overlay refresh];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.2 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            if (g_overlay && g_overlay.pairedDismissPending) overlay_set_visible_main(NO, NO);
        });
    }
}

static void stop_listeners_on_netq(void) {
    for (TVPhoneWSClient *c in [g_ws_clients copy]) [c closeAndCleanup];
    for (TVPhoneUDPClient *uc in [g_udp_clients copy]) udp_remove_client(uc);
    if (g_http_listener) { nw_listener_cancel(g_http_listener); g_http_listener = nil; }
    if (g_udp_src) { g_udp_fd = -1; dispatch_source_cancel(g_udp_src); g_udp_src = nil; }
    else if (g_udp_fd >= 0) { close(g_udp_fd); g_udp_fd = -1; }
    if (g_bonjour) { DNSServiceRefDeallocate(g_bonjour); g_bonjour = NULL; }
}

static void start_listeners_on_netq(void) {
    if (!g_started || g_net_suspended) return;
    if (!g_http_listener) start_http_listener(g_http_port);
    if (g_udp_fd < 0) start_udp_listener(g_udp_port);
}

// ---- Public API ----
int tv_phone_start(const tv_phone_front *front) {
    if (front) g_front = *front;
    if (g_started) return 1;
    const char *en = getenv("DM_PHONE_PAD");
    if (en && atoi(en) == 0) { LOG("phone pad: disabled (DM_PHONE_PAD=0)"); return 0; }
    g_started = 1;
    g_net_suspended = 0;

    const char *pe = getenv("DM_PHONE_PAD_PORT");
    if (pe && atoi(pe) > 1024 && atoi(pe) < 65000) {
        g_http_port = atoi(pe);
        g_udp_port  = g_http_port + 2;
    }
    detect_lan_ip();

    dispatch_queue_attr_t qattr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    g_net_q = dispatch_queue_create("dm.tvphone.net", qattr);
    g_ws_clients = [NSMutableArray array];
    g_udp_clients = [NSMutableArray array];

    dispatch_async(g_net_q, ^{ start_listeners_on_netq(); });

    g_tick_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(g_tick_timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(g_tick_timer, ^{
        uint64_t now = now_ns();
        for (tv_phone_pad *p = g_pads; p; p = p->next) {
            p->hz = __atomic_exchange_n(&p->pkts_this_sec, 0u, __ATOMIC_RELAXED);
            if (p->has_motion && now - p->last_motion_ns > 1500000000ull) p->has_motion = 0;
        }
        dispatch_async(g_net_q, ^{
            uint64_t t = now_ns();
            NSMutableArray *stale = [NSMutableArray array];
            for (TVPhoneUDPClient *uc in g_udp_clients) {
                if (t - uc.lastSeenNs > 5000000000ull) [stale addObject:uc];
            }
            for (TVPhoneUDPClient *uc in stale) udp_remove_client(uc);
        });
        if (g_overlay && !g_overlay.hidden) [g_overlay refresh];
    });
    dispatch_resume(g_tick_timer);

    LOG("phone pad: Apple TV listening on http://%s:%d/ (QR web) and udp://%s:%d (_nxpad._udp)", g_lan_ip, g_http_port, g_lan_ip, g_udp_port);
    return 1;
}

void tv_phone_stop(void) {
    if (!g_started) return;
    g_started = 0;
    if (g_tick_timer) { dispatch_source_cancel(g_tick_timer); g_tick_timer = nil; }
    if (g_net_q) {
        dispatch_sync(g_net_q, ^{ stop_listeners_on_netq(); });
        dispatch_sync(g_net_q, ^{});
    }
}

void tv_phone_suspend(int suspended) {
    if (!g_started || !g_net_q) return;
    if (suspended) {
        g_net_suspended = 1;
        dispatch_sync(g_net_q, ^{ stop_listeners_on_netq(); });
        dispatch_sync(g_net_q, ^{});   // drain cancel handler so UDP fd is closed before suspension
    } else {
        g_net_suspended = 0;
        detect_lan_ip();
        dispatch_async(g_net_q, ^{ start_listeners_on_netq(); });
    }
}

void tv_phone_active(int active) { g_active = !!active; }
tv_phone_pad *tv_phone_pads(void) { return g_pads; }

void tv_phone_rumble(int player, float lo, float hi) {
    if (player < 0 || player >= DM_PLAYERS) return;
    if (!isfinite(lo)) lo = 0.f;
    if (!isfinite(hi)) hi = 0.f;
    if (lo < 0.f) lo = 0.f; else if (lo > 1.f) lo = 1.f;
    if (hi < 0.f) hi = 0.f; else if (hi > 1.f) hi = 1.f;

    uint64_t t = now_ns();
    BOOL shouldPush = NO;
    os_unfair_lock_lock(&g_rumble_lock);
    float oldLo = g_rumble_lo[player], oldHi = g_rumble_hi[player];
    g_rumble_lo[player] = lo;
    g_rumble_hi[player] = hi;
    BOOL stopping = (lo == 0.f && hi == 0.f && (oldLo > 0.f || oldHi > 0.f));
    if (stopping || ((fabsf(lo - oldLo) > 0.03f || fabsf(hi - oldHi) > 0.03f) && t - g_rumble_push_ns[player] >= 15000000ull)) {
        g_rumble_push_ns[player] = t;
        shouldPush = YES;
    }
    os_unfair_lock_unlock(&g_rumble_lock);

    if (shouldPush && g_started && g_net_q) {
        dispatch_async(g_net_q, ^{
            for (TVPhoneUDPClient *uc in g_udp_clients) {
                if (uc.playerIdx == player) udp_send_ack_on_netq(uc.addr, uc.clientID, player, lo, hi);
            }
        });
    }
}

void tv_phone_notify_changed(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (total_connected_controllers() > 0) overlay_note_paired();
        if (g_overlay && !g_overlay.hidden) [g_overlay refresh];
    });
}

void tv_phone_attach_overlay(UIView *hostView) {
    dispatch_async(dispatch_get_main_queue(), ^{
        g_host_view = hostView;
        if (!g_overlay && hostView) {
            g_overlay = [[TVPhoneOverlayView alloc] initWithFrame:hostView.bounds];
            [hostView addSubview:g_overlay];
        }
        // Auto-show pairing overlay 1.5s after boot if no controller is connected yet
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            if (g_started && total_connected_controllers() == 0 && g_overlay && g_overlay.hidden) {
                overlay_set_visible_main(YES, YES);
            }
        });
    });
}

void tv_phone_toggle_overlay(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        BOOL show = (!g_overlay || g_overlay.hidden);
        overlay_set_visible_main(show, NO);
    });
}

void tv_phone_set_overlay_visible(int visible) {
    dispatch_async(dispatch_get_main_queue(), ^{
        overlay_set_visible_main(visible != 0, NO);
    });
}

int tv_phone_overlay_visible(void) {
    return (g_overlay && !g_overlay.hidden) ? 1 : 0;
}
