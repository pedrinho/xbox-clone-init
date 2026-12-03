// gipprobe: raw-USB diagnostic for Xbox One (GIP) clone controllers on macOS.
//
// Captures the controller away from Apple's XboxGamepad driver (requires root), logs every
// packet, optionally runs an init handshake, then hands the device back to Apple's driver.
// Reads use long-lived async transfers: polling with short timeouts makes libusb on macOS send
// CLEAR_FEATURE(ENDPOINT_HALT) to the device on every cancel, which can hide packets.
//
// Build: clang -O2 -o gipprobe gipprobe.c $(pkg-config --cflags --libs libusb-1.0)
// Usage: sudo ./gipprobe <mode>
//   listen   send nothing; show what the controller sends by itself (announce = 02 20 ...)
//   linux    xpad "zeroplus" init sent raw (power-on, s-init, identify, ACK)
//   windows  MS OS descriptor queries + identify/power-on/LED handshake with auto-ACKs
//   handoff  zeroplus init, then give the device back to Apple's driver
// Note: the clone only announces after a power cycle (unplug/replug). Run one mode per replug.
#include <libusb.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VID 0x045e
#define PID 0x02ea

static libusb_device_handle *h;
static unsigned char ep_in, ep_out;
static struct timespec t0;
static volatile sig_atomic_t stop_flag = 0;
static int gone = 0, auto_ack = 0, inflight = 0;
static unsigned char out_seq = 1;
static int counts[256], total_in = 0, input_packets = 0, lines = 0;
static uint32_t chunk_total[256];
static unsigned char last_input[64];
static int last_input_len = 0;
static unsigned char ackq[32][13];
static int ackq_n = 0;
static struct libusb_transfer *xfers[2];
static int needs_resubmit[2];

static const char *status_name(int s) {
    static const char *n[] = {"COMPLETED", "ERROR", "TIMED_OUT", "CANCELLED", "STALL", "NO_DEVICE", "OVERFLOW"};
    return (s >= 0 && s <= 6) ? n[s] : "?";
}
static double now(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
}
static void on_sigint(int s) { (void)s; stop_flag = 1; }
static void print_hex(const char *tag, const unsigned char *b, int n) {
    if (lines++ > 300) return;
    printf("%6.2fs %s", now(), tag);
    for (int i = 0; i < n; i++) printf(" %02x", b[i]);
    printf("\n");
}
static int send_raw(const char *name, const unsigned char *src, int n, int set_seq) {
    if (gone) return LIBUSB_ERROR_NO_DEVICE;
    unsigned char b[64]; memcpy(b, src, n);
    if (set_seq) { b[2] = out_seq++; if (!out_seq) out_seq = 1; }
    int x = 0, r = libusb_interrupt_transfer(h, ep_out, b, n, &x, 1000);
    if (lines++ <= 300) {
        printf("%6.2fs OUT %-15s", now(), name);
        for (int i = 0; i < n; i++) printf(" %02x", b[i]);
        printf("  -> %s\n", r == 0 ? "ok" : libusb_error_name(r));
    }
    if (r == LIBUSB_ERROR_NO_DEVICE) gone = 1;
    return r;
}
static int read_varint(const unsigned char *b, int n, int *i, uint32_t *v) {
    *v = 0; int shift = 0;
    while (*i < n) {
        unsigned char c = b[(*i)++];
        *v |= (uint32_t)(c & 0x7f) << shift; shift += 7;
        if (!(c & 0x80)) return 1;
    }
    return 0;
}
static void queue_ack(unsigned char cmd, unsigned char seq, uint16_t rcv, uint16_t rem) {
    if (ackq_n >= 32) return;
    unsigned char a[13] = {0x01, 0x20, seq, 0x09, 0x00, cmd, 0x20, rcv & 0xff, rcv >> 8, 0, 0, rem & 0xff, rem >> 8};
    memcpy(ackq[ackq_n++], a, 13);
}
static void decode_input(const unsigned char *p, int n) {
    if (n < 14 || lines++ > 300) return;
    static const char *b0[] = {"sync", "?", "MENU", "VIEW", "A", "B", "X", "Y"};
    static const char *b1[] = {"UP", "DOWN", "LEFT", "RIGHT", "LB", "RB", "LS", "RS"};
    printf("%6.2fs   INPUT buttons:", now());
    int any = 0;
    for (int i = 0; i < 8; i++) if (p[0] & (1 << i)) { printf(" %s", b0[i]); any = 1; }
    for (int i = 0; i < 8; i++) if (p[1] & (1 << i)) { printf(" %s", b1[i]); any = 1; }
    if (!any) printf(" (none)");
    printf(" | LT=%d RT=%d L=(%d,%d) R=(%d,%d)\n", p[2] | p[3] << 8, p[4] | p[5] << 8,
           (int16_t)(p[6] | p[7] << 8), (int16_t)(p[8] | p[9] << 8),
           (int16_t)(p[10] | p[11] << 8), (int16_t)(p[12] | p[13] << 8));
}
static void handle_packet(const unsigned char *b, int n) {
    total_in++;
    if (n < 4) { print_hex("IN (short)", b, n); return; }
    unsigned char cmd = b[0], opt = b[1], seq = b[2];
    int i = 3; uint32_t len = 0, off = 0;
    read_varint(b, n, &i, &len);
    int chunked = (opt & 0x80) != 0;
    if (chunked) read_varint(b, n, &i, &off);
    counts[cmd]++;
    if (cmd == 0x20) {
        input_packets++;
        int pl = n - i; if (pl > 64) pl = 64;
        if (pl != last_input_len || memcmp(last_input, b + i, pl)) {
            memcpy(last_input, b + i, pl); last_input_len = pl;
            print_hex("IN ", b, n); decode_input(b + i, pl);
        }
    } else print_hex("IN ", b, n);
    if (auto_ack && (opt & 0x10)) {
        if (chunked) {
            uint32_t rcv, rem;
            if (opt & 0x40) { chunk_total[cmd] = off; rcv = len; }
            else rcv = (len == 0) ? off : off + len;
            rem = chunk_total[cmd] > rcv ? chunk_total[cmd] - rcv : 0;
            queue_ack(cmd, seq, (uint16_t)rcv, (uint16_t)rem);
        } else queue_ack(cmd, seq, (uint16_t)len, 0);
    }
}
static void LIBUSB_CALL in_cb(struct libusb_transfer *t) {
    int idx = (int)(intptr_t)t->user_data;
    if (t->status == LIBUSB_TRANSFER_COMPLETED) {
        if (t->actual_length > 0) handle_packet(t->buffer, t->actual_length);
    } else if (t->status == LIBUSB_TRANSFER_NO_DEVICE) {
        if (!gone) printf("%6.2fs controller DISCONNECTED (USB)\n", now());
        gone = 1; inflight--; return;
    } else if (t->status == LIBUSB_TRANSFER_CANCELLED) {
        inflight--; return;
    } else {
        printf("%6.2fs IN transfer %s\n", now(), status_name(t->status));
        needs_resubmit[idx] = 1; inflight--; return;
    }
    if (stop_flag || gone || libusb_submit_transfer(t) != 0) inflight--;
}
static void start_reading(void) {
    for (int i = 0; i < 2; i++) {
        xfers[i] = libusb_alloc_transfer(0);
        libusb_fill_interrupt_transfer(xfers[i], h, ep_in, malloc(64), 64, in_cb, (void *)(intptr_t)i, 0);
        if (libusb_submit_transfer(xfers[i]) == 0) inflight++;
    }
}
static void pump(double s) {
    double end = now() + s;
    while (!stop_flag && !gone && now() < end) {
        struct timeval tv = {0, 100000};
        libusb_handle_events_timeout_completed(NULL, &tv, NULL);
        if (ackq_n) {
            unsigned char q[32][13]; int n = ackq_n;
            memcpy(q, ackq, sizeof q); ackq_n = 0;
            for (int i = 0; i < n; i++) send_raw("auto-ack", q[i], 13, 0);
        }
        for (int i = 0; i < 2; i++) if (needs_resubmit[i] && !gone) {
            needs_resubmit[i] = 0;
            libusb_clear_halt(h, ep_in);
            if (libusb_submit_transfer(xfers[i]) == 0) inflight++;
        }
    }
}
static void ms_os_descriptors(void) {
    unsigned char buf[256];
    int r = libusb_get_string_descriptor(h, 0xEE, 0, buf, sizeof buf);
    printf("%6.2fs MS OS string 0xEE: ", now());
    if (r < 0) { printf("%s\n", libusb_error_name(r)); return; }
    for (int i = 0; i < r; i++) printf("%02x ", buf[i]);
    printf("\n");
    if (r < 18) return;
    unsigned char vendor = buf[16];
    r = libusb_control_transfer(h, 0xC0, vendor, 0, 4, buf, sizeof buf, 1000);
    printf("%6.2fs MS compat ID (vendor req 0x%02x, idx 4): ", now(), vendor);
    if (r < 0) printf("%s\n", libusb_error_name(r));
    else { for (int i = 0; i < r; i++) printf("%c", (buf[i] >= 32 && buf[i] < 127) ? buf[i] : '.'); printf("\n"); }
    r = libusb_control_transfer(h, 0xC1, vendor, 0, 5, buf, sizeof buf, 1000);
    printf("%6.2fs MS ext properties (idx 5): %s (%d bytes)\n", now(), r < 0 ? libusb_error_name(r) : "ok", r < 0 ? 0 : r);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGINT, on_sigint);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const char *mode = argc > 1 ? argv[1] : "listen";
    printf("\n################ MODE: %s ################\n", mode);
    if (geteuid() != 0) printf("WARNING: not root; capture will fail.\n");
    if (libusb_init_context(NULL, NULL, 0) != 0) { printf("libusb init failed\n"); return 1; }
    for (int tries = 0; !h && tries < 30; tries++) {
        h = libusb_open_device_with_vid_pid(NULL, VID, PID);
        if (!h) usleep(500000);
    }
    if (!h) { printf("controller 045e:02ea not found\n"); return 1; }
    struct libusb_config_descriptor *cfg;
    if (libusb_get_active_config_descriptor(libusb_get_device(h), &cfg) == 0) {
        const struct libusb_interface_descriptor *id = &cfg->interface[0].altsetting[0];
        for (int e = 0; e < id->bNumEndpoints; e++) {
            unsigned char a = id->endpoint[e].bEndpointAddress;
            if (a & 0x80) ep_in = a; else ep_out = a;
        }
        libusb_free_config_descriptor(cfg);
    }
    int r = libusb_detach_kernel_driver(h, 0);
    printf("%6.2fs detach Apple driver (capture, resets controller): %s\n", now(), r == 0 ? "ok" : libusb_error_name(r));
    if (r != 0 && r != LIBUSB_ERROR_NOT_FOUND) { libusb_close(h); return 1; }
    r = libusb_claim_interface(h, 0);
    printf("%6.2fs claim interface 0: %s (IN 0x%02x, OUT 0x%02x)\n", now(), r == 0 ? "ok" : libusb_error_name(r), ep_in, ep_out);
    if (r != 0) goto done;
    start_reading();

    if (!strcmp(mode, "listen")) {
        printf("%6.2fs listening only, NO commands sent >>> PRESS BUTTONS / MOVE STICK <<<\n", now());
        pump(25);
    } else if (!strcmp(mode, "linux")) {
        printf("%6.2fs listening 4 s for announce...\n", now());
        pump(4);
        printf("%6.2fs xpad 'zeroplus' init, exactly as the Linux fix >>> PRESS BUTTONS / MOVE STICK <<<\n", now());
        { unsigned char p[] = {0x05, 0x20, 0x00, 0x01, 0x00}; send_raw("power-on", p, 5, 1); }
        { unsigned char p[] = {0x05, 0x20, 0x00, 0x0f, 0x06}; send_raw("s-init", p, 5, 1); }
        { unsigned char p[] = {0x04, 0x20, 0x01, 0x00}; send_raw("zeroplus-init1", p, 4, 0); }
        pump(0.2);
        { unsigned char p[] = {0x01, 0x20, 0x01, 0x09, 0x00, 0x1e, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00};
          send_raw("zeroplus-init2", p, 13, 0); }
        pump(20);
    } else if (!strcmp(mode, "handoff")) {
        printf("%6.2fs waiting for announce...\n", now());
        pump(1.5);
        { unsigned char p[] = {0x05, 0x20, 0x00, 0x01, 0x00}; send_raw("power-on", p, 5, 1); }
        { unsigned char p[] = {0x05, 0x20, 0x00, 0x0f, 0x06}; send_raw("s-init", p, 5, 1); }
        { unsigned char p[] = {0x04, 0x20, 0x01, 0x00}; send_raw("zeroplus-init1", p, 4, 0); }
        pump(0.2);
        { unsigned char p[] = {0x01, 0x20, 0x01, 0x09, 0x00, 0x1e, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00};
          send_raw("zeroplus-init2", p, 13, 0); }
        pump(2.5);
        printf("%6.2fs controller initialised: %s  -> handing it to Apple's driver now\n", now(),
               (counts[0x03] || counts[0x20]) ? "YES" : "NO");
    } else if (!strcmp(mode, "windows")) {
        ms_os_descriptors();
        printf("%6.2fs listening 3 s for announce...\n", now());
        pump(3);
        auto_ack = 1;
        printf("%6.2fs Windows-style handshake >>> PRESS BUTTONS / MOVE STICK <<<\n", now());
        { unsigned char p[] = {0x04, 0x20, 0x00, 0x00}; send_raw("identify", p, 4, 1); }
        pump(2);
        { unsigned char p[] = {0x05, 0x20, 0x00, 0x01, 0x00}; send_raw("power-on", p, 5, 1); }
        pump(0.3);
        { unsigned char p[] = {0x0a, 0x20, 0x00, 0x03, 0x00, 0x01, 0x14}; send_raw("led-on", p, 7, 1); }
        pump(20);
    }

    printf("%6.2fs --- summary [%s]: packets from controller=%d, input(0x20)=%d, disconnected=%s\n",
           now(), mode, total_in, input_packets, gone ? "yes" : "no");
    for (int c = 0; c < 256; c++) if (counts[c]) printf("        cmd 0x%02x: %d\n", c, counts[c]);
    if (!gone) {
        for (int i = 0; i < 2; i++) if (xfers[i]) libusb_cancel_transfer(xfers[i]);
        for (int i = 0; i < 20 && inflight > 0; i++) { struct timeval tv = {0, 50000}; libusb_handle_events_timeout_completed(NULL, &tv, NULL); }
        libusb_release_interface(h, 0);
    }
done:
    r = libusb_attach_kernel_driver(h, 0);
    printf("%6.2fs hand back to Apple driver: %s\n", now(), r == 0 ? "ok" : (gone ? "controller had reset; Apple driver re-attaches by itself" : libusb_error_name(r)));
    libusb_close(h);
    libusb_exit(NULL);
    return 0;
}
