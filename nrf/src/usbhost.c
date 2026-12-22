#include <zephyr/kernel.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include "usbhost.h"

LOG_MODULE_REGISTER(usbhost, LOG_LEVEL_INF);

// MAX3421E registers and bits (datasheet). SPI command byte = (register << 3) | (write ? 2 : 0).
enum { R_RCVFIFO = 1, R_SNDFIFO = 2, R_SUDFIFO = 4, R_RCVBC = 6, R_SNDBC = 7, R_HIRQ = 25, R_MODE = 27, R_PERADDR = 28, R_HCTL = 29, R_HXFR = 30, R_HRSL = 31 };
#define MODE_HOST      0x01
#define MODE_SOFKAENAB 0x08
#define MODE_DELAYISO  0x20
#define MODE_DMPULLDN  0x40
#define MODE_DPPULLDN  0x80
#define HIRQ_RCVDAV    0x04
#define HIRQ_HXFRDN    0x80
#define HCTL_BUSRST    0x01
#define HCTL_SAMPLEBUS 0x04
#define HCTL_RCVTOG0   0x10
#define HCTL_RCVTOG1   0x20
#define HCTL_SNDTOG1   0x80
#define TOK_SETUP      0x10
#define TOK_IN         0x00
#define TOK_OUT        0x20
#define TOK_INHS       0x80
#define TOK_OUTHS      0xA0

#define N DT_NODELABEL(usbhost)
static const struct spi_dt_spec spi = SPI_DT_SPEC_GET(N, SPI_WORD_SET(8) | SPI_TRANSFER_MSB, 0);
static const struct gpio_dt_spec rst = GPIO_DT_SPEC_GET(N, reset_gpios);   // the board has no pull-up on MAX_RST: we drive it

static volatile bool up;
bool usbhost_up(void) { return up; }

static int xfer(uint8_t *tx, uint8_t *rx, int n)
{
    struct spi_buf tb = { .buf = tx, .len = n }, rb = { .buf = rx, .len = n };
    struct spi_buf_set ts = { &tb, 1 }, rs = { &rb, 1 };
    return spi_transceive_dt(&spi, &ts, &rs);
}
static uint8_t rd(uint8_t r) { uint8_t t[2] = { r << 3, 0 }, x[2]; xfer(t, x, 2); return x[1]; }
static void wr(uint8_t r, uint8_t v) { uint8_t t[2] = { (r << 3) | 2, v }, x[2]; xfer(t, x, 2); }
static void wrn(uint8_t r, const uint8_t *d, int n) { uint8_t t[66], x[66]; t[0] = (r << 3) | 2; memcpy(t + 1, d, n); xfer(t, x, n + 1); }
static void rdn(uint8_t r, uint8_t *d, int n) { uint8_t t[66] = { r << 3 }, x[66]; xfer(t, x, n + 1); memcpy(d, x + 1, n); }

static int token1(uint8_t hxfr)               // one try; returns the result code (0 ok, 4 NAK, 13/15 line errors ...)
{
    wr(R_HXFR, hxfr);
    for (int j = 0; j < 500 && !(rd(R_HIRQ) & HIRQ_HXFRDN); j++) k_usleep(100);
    wr(R_HIRQ, HIRQ_HXFRDN);
    return rd(R_HRSL) & 0x0F;
}
static int token(uint8_t hxfr)                // retries NAK and BUSY for up to 300 ms
{
    int res = 1;
    for (int i = 0; i < 300; i++) {
        res = token1(hxfr);
        if (res != 4 && res != 1) break;
        k_msleep(1);
    }
    return res;
}

static uint8_t tog[16];                       // receive data toggle per endpoint (the chip has one bit: set before each IN)

// control transfer on the current address; returns bytes read or a negative result code
static int ctl(const uint8_t su[8], uint8_t *buf, int len)
{
    wrn(R_SUDFIFO, su, 8);
    int r = token(TOK_SETUP);
    if (r) return -r;
    int got = 0;
    if (len) {
        wr(R_HCTL, HCTL_RCVTOG1);
        while (got < len) {
            r = token(TOK_IN);
            if (r) return -r;
            int n = rd(R_RCVBC);
            if (n > 64) n = 64;
            if (got + n > len) n = len - got;
            rdn(R_RCVFIFO, buf + got, n);
            wr(R_HIRQ, HIRQ_RCVDAV);
            got += n;
            if (n < 8) break;
        }
        wr(R_HCTL, HCTL_SNDTOG1);
        r = token(TOK_OUTHS);
    } else {
        wr(R_HCTL, HCTL_RCVTOG1);
        r = token(TOK_INHS);
    }
    return r ? -r : got;
}

// control transfer with a data stage going out (SET_REPORT); returns 0 or a negative result code
static int ctl_out(const uint8_t su[8], const uint8_t *data, int len)
{
    wrn(R_SUDFIFO, su, 8);
    int r = token(TOK_SETUP);
    if (r) return -r;
    wrn(R_SNDFIFO, data, len);
    wr(R_SNDBC, len);
    wr(R_HCTL, HCTL_SNDTOG1);
    r = token(TOK_OUT);
    if (r) return -r;
    wr(R_HCTL, HCTL_RCVTOG1);
    r = token(TOK_INHS);
    return r ? -r : 0;
}

// ---- HID++ 1.0 to the receiver (interface 2): short report 0x10, device 0xFF = the receiver itself, 0x80 = write register
K_MSGQ_DEFINE(hpp_q, 7, 8, 1);
static volatile uint8_t lock_open, last_err, joined, kbd_dev;
static volatile bool want_mac;
void usbhost_set_mac(void) { want_mac = true; }

static void hpp_queue(uint8_t reg, uint8_t a, uint8_t b, uint8_t c)
{
    const uint8_t r[7] = { 0x10, 0xFF, 0x80, reg, a, b, c };
    if (k_msgq_put(&hpp_q, r, K_NO_WAIT)) LOG_WRN("receiver command queue full");
}
void usbhost_pair(bool open)
{
    if (open) { last_err = 0; joined = 0; }
    hpp_queue(0xB2, open ? 1 : 2, 0, 60);                   // pairing register: 1 = open the lock (60 s), 2 = close it
}
void usbhost_unpair(int idx)
{
    for (int i = idx ? idx : 1; i <= (idx ? idx : 6); i++) hpp_queue(0xB2, 3, i, 0);   // 3 = unpair device i (0 = all six)
}
void usbhost_state(uint8_t out[4]) { out[0] = up; out[1] = lock_open; out[2] = last_err; out[3] = joined; }

static void hpp_send_pending(void)               // one command per 150 ms: the receiver drops commands that arrive while it is still busy with the last one
{
    static int64_t next_ok;
    uint8_t r[7];
    if (k_uptime_get() < next_ok || k_msgq_get(&hpp_q, r, K_NO_WAIT)) return;
    static const uint8_t su[8] = { 0x21, 0x09, 0x10, 0x02, 0x02, 0x00, 0x07, 0x00 };   // SET_REPORT, output report 0x10, interface 2
    int rc = ctl_out(su, r, 7);
    LOG_INF("receiver command %02x %02x %02x %02x: rc %d", r[3], r[4], r[5], r[6], rc);
    next_ok = k_uptime_get() + 150;
}

static void hpp_in(const uint8_t *b, int n)
{
    LOG_INF("receiver says %02x %02x %02x %02x %02x %02x %02x (%d bytes)", b[0], n > 1 ? b[1] : 0, n > 2 ? b[2] : 0, n > 3 ? b[3] : 0,
            n > 4 ? b[4] : 0, n > 5 ? b[5] : 0, n > 6 ? b[6] : 0, n);
    if (n < 7) return;
    if (b[0] == 0x10 && b[2] == 0x41 && b[1] >= 1 && b[1] <= 6 && (b[4] & 0x0F) == 1) {            // a keyboard sits in this slot
        kbd_dev = b[1];
        if (!(b[4] & 0x40)) want_mac = true;                                  // it just connected: set macOS layout (the receiver cannot tell the keyboard which OS this is)
    }
    if (b[0] != 0x10) return;
    if (b[2] == 0x4A && b[1] == 0xFF) {                                          // pairing lock opened / closed (b[4] = reason: 1 = timed out)
        lock_open = b[3] & 1;
        if (b[4] && !joined) last_err = b[4];
    } else if (b[2] == 0x41 && b[1] >= 1 && b[1] <= 6 && lock_open && !(b[4] & 0x40)) {   // a device connected while the lock was open: it paired
        joined++;
        last_err = 0;
        hpp_queue(0xB2, 2, 0, 0);                                                // one device per press: close the lock now
    }
    else if (b[2] == 0x8F) last_err = 100 + b[5];                                              // a register write was refused
}

static uint8_t bus_state(void)               // 0x80 J (full speed idle), 0x40 K (low speed), 0 = nothing plugged
{
    wr(R_HCTL, HCTL_SAMPLEBUS);
    k_msleep(2);
    return rd(R_HRSL) & 0xC0;
}

static bool enumerate(void)
{
    wr(R_MODE, MODE_DPPULLDN | MODE_DMPULLDN | MODE_DELAYISO | MODE_HOST);
    wr(R_HIRQ, 0x20);
    for (int ok = 0; ok < 2;) {                // wait for a full-speed device on the port (twice in a row)
        uint8_t jk = bus_state();
        if (jk == 0x80) ok++; else { ok = 0; k_msleep(500); }
    }
    uint8_t d[96] = {0};
    static const uint8_t gd8[8] = { 0x80, 6, 0, 1, 0, 0, 8, 0 };
    static const uint8_t sa[8] = { 0x00, 5, 1, 0, 0, 0, 0, 0 };
    bool ok = false;
    for (int attempt = 0; attempt < 4 && !ok; attempt++) {
        wr(R_MODE, rd(R_MODE) | MODE_SOFKAENAB);     // frames first, then the bus reset: this order was the reliable one
        wr(R_HCTL, HCTL_BUSRST);
        for (int i = 0; i < 200 && (rd(R_HCTL) & HCTL_BUSRST); i++) k_msleep(1);
        k_msleep(250);
        memset(tog, 0, sizeof(tog));
        wr(R_PERADDR, 0);
        if (ctl(gd8, d, 8) >= 8) {
            if (ctl(sa, NULL, 0) < 0) continue;
            k_msleep(10);
            wr(R_PERADDR, 1);
            ok = true;
        } else {
            wr(R_PERADDR, 1);                         // it may still have its address
            if (ctl(gd8, d, 8) >= 8) ok = true;
        }
    }
    if (!ok) { LOG_WRN("receiver did not answer"); return false; }
    static const uint8_t gd[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    if (ctl(gd, d, 18) < 18) { LOG_WRN("device descriptor failed"); return false; }
    LOG_INF("USB device %02x%02x:%02x%02x", d[9], d[8], d[11], d[10]);
    static const uint8_t gc9[8] = { 0x80, 6, 0, 2, 0, 0, 9, 0 };
    if (ctl(gc9, d, 9) < 9) return false;
    int tot = d[2] | (d[3] << 8);
    if (tot > (int)sizeof(d)) tot = sizeof(d);
    uint8_t gc[8] = { 0x80, 6, 0, 2, 0, 0, tot, 0 };
    if (ctl(gc, d, tot) < tot) { LOG_WRN("config descriptor failed"); return false; }
    bool ep1 = false, ep2 = false;
    for (int i = 0; i + 6 < tot && d[i] >= 2; i += d[i])
        if (d[i + 1] == 5) { if (d[i + 2] == 0x81) ep1 = true; if (d[i + 2] == 0x82) ep2 = true; }
    if (!ep1 || !ep2) { LOG_WRN("not a keyboard and mouse receiver (interrupt endpoints 1 and 2 missing)"); return false; }
    static const uint8_t sc[8] = { 0x00, 9, 1, 0, 0, 0, 0, 0 };
    if (ctl(sc, NULL, 0) < 0) { LOG_WRN("set configuration failed"); return false; }
    return true;
}

// one interrupt IN poll: report bytes, 0 = nothing (NAK), negative = error code
static int poll_ep(int ep, uint8_t *b, int max)
{
    wr(R_HCTL, tog[ep] ? HCTL_RCVTOG1 : HCTL_RCVTOG0);
    int r = token1(TOK_IN | ep);
    if (r == 0) {
        int n = rd(R_RCVBC);
        if (n > max) n = max;
        if (n) rdn(R_RCVFIFO, b, n);
        wr(R_HIRQ, HIRQ_RCVDAV);
        tog[ep] ^= 1;
        return n;
    }
    if (r == 4) return 0;
    if (r == 6) tog[ep] ^= 1;
    return -r;
}

// HID++ 2.0 request to a device through the receiver; waits up to 600 ms for the answer (r = the 20-byte reply)
static bool hpp2(uint8_t dev, uint8_t idx, uint8_t fn, const uint8_t *p, int plen, uint8_t *resp)
{
    uint8_t r[7] = { 0x10, dev, idx, (uint8_t)((fn << 4) | 0x08) };                      // the short form, as Solaar sends these requests
    memcpy(r + 4, p, plen > 3 ? 3 : plen);
    static const uint8_t su[8] = { 0x21, 0x09, 0x10, 0x02, 0x02, 0x00, 0x07, 0x00 };      // SET_REPORT, output report 0x10 (7 bytes), interface 2
    int rc = ctl_out(su, r, 7);
    if (rc < 0) { LOG_WRN("HID++ request failed on the bus (%d)", rc); return false; }
    int64_t until = k_uptime_get() + 600;
    while (k_uptime_get() < until) {
        uint8_t h[32];
        int n = poll_ep(3, h, 32);
        if (n >= 7 && (h[0] == 0x11 || h[0] == 0x10) && h[1] == dev) {
            if (h[2] == idx && h[3] == r[3]) { memcpy(resp, h, n > 20 ? 20 : n); return true; }
            if (h[2] == 0xFF && h[3] == idx) { LOG_WRN("keyboard refused feature %u fn %u: error %02x", idx, fn, h[5]); return false; }
            hpp_in(h, n);
        } else if (n > 0) hpp_in(h, n);
        k_msleep(2);
    }
    return false;
}

// Put the keyboard into macOS layout (feature 0x4531, the one behind Fn+O): the receiver cannot detect the OS, so it types as Windows
static void do_mac(void)
{
    uint8_t dev = kbd_dev ? kbd_dev : 1, p[4] = { 0x45, 0x31 }, r[20] = {0};
    if (!hpp2(dev, 0, 0, p, 2, r)) { LOG_WRN("keyboard (slot %u) did not answer the feature lookup: switch it on and press a key", dev); return; }
    uint8_t fi = r[4];
    if (!fi) { LOG_WRN("this keyboard has no multi-platform feature"); return; }
    if (!hpp2(dev, fi, 0, p, 0, r)) { LOG_WRN("multi-platform info failed"); return; }
    int cnt = r[6];
    LOG_INF("multi-platform feature at %u: flags %02x, %d platforms", fi, r[4], cnt);
    uint8_t plat = 0xFF;
    for (int i = 0; i < cnt && i < 8; i++) {
        p[0] = i;
        if (!hpp2(dev, fi, 1, p, 1, r)) continue;
        unsigned osf = (r[6] << 8) | r[7];
        LOG_INF("platform %u: id %u, OS flags %04x", i, r[4], osf);
        if ((osf & 0x2000) && plat == 0xFF) plat = r[4];                                  // 0x2000 = macOS
    }
    if (plat == 0xFF) { LOG_WRN("no macOS platform in the list"); return; }
    p[0] = 0xFF; p[1] = plat;                                                              // 0xFF = the current host
    if (hpp2(dev, fi, 3, p, 2, r)) LOG_INF("keyboard set to macOS layout (platform %u)", plat);
    else LOG_WRN("setting the platform failed");
}

static void host_thread(void *a, void *b, void *c)
{
    k_msleep(4000);                                // the Bluetooth side starts first
    if (!gpio_is_ready_dt(&rst) || !spi_is_ready_dt(&spi)) { LOG_ERR("USB host board not ready"); return; }
    gpio_pin_configure_dt(&rst, GPIO_OUTPUT_ACTIVE);     // reset the chip first: it must start from a known state (the pin has no pull-up)
    k_msleep(10);
    gpio_pin_set_dt(&rst, 0);                            // released = pin high
    k_msleep(50);
    for (;;) {
        wr(17, 0x13);                              // PINCTL: full-duplex SPI (the chip forgets this when it loses power or is reset)
        if ((rd(18) & 0xF0) != 0x10) {             // REVISION 0x01/0x12/0x13: the chip answers
            static int warned;
            if (!(warned++ % 3)) LOG_WRN("MAX3421E not answering (wiring?), REVISION read 0x%02x", rd(18));
            k_msleep(3000);
            continue;
        }
        if (!enumerate()) { k_msleep(2000); continue; }
        LOG_INF("receiver ready");
        up = true;
        int errs = 0;
        int64_t next1 = 0, next2 = 0, next3 = 0, check = k_uptime_get() + 500;
        lock_open = 0;
        hpp_queue(0x00, 0x00, 0x01, 0x00);        // notifications on: wireless devices only ("software present" 0x08 made the keyboard hand Fn+O/P to the host)
        hpp_queue(0x02, 0x02, 0x00, 0x00);        // announce the devices that are connected
        for (;;) {
            int64_t now = k_uptime_get();
            uint8_t rep[8];
            if (now >= next2) {
                next2 = now + 2;
                int n = poll_ep(2, rep, 8);
                if (n > 0) { usb_input(2, rep, n); errs = 0; } else if (n < 0) errs++; else errs = 0;
            }
            if (now >= next1) {
                next1 = now + 8;
                int n = poll_ep(1, rep, 8);
                if (n > 0) { usb_input(1, rep, n); errs = 0; } else if (n < 0) errs++;
            }
            if (now >= next3) {
                next3 = now + 20;
                uint8_t h[32];
                int n = poll_ep(3, h, 32);
                if (n > 0) { hpp_in(h, n); errs = 0; } else if (n < 0) errs++;
                hpp_send_pending();
                if (want_mac) { want_mac = false; do_mac(); }
            }
            if (now >= check) {
                check = now + 500;
                if (bus_state() == 0) { LOG_WRN("receiver unplugged"); break; }
            }
            if (errs > 40) { LOG_WRN("too many bus errors, starting over"); break; }
            k_usleep(300);
        }
        up = false;
        lock_open = 0;
        usb_input(0, NULL, 0);
        k_msleep(1000);
    }
}

K_THREAD_STACK_DEFINE(host_stack, 3072);
static struct k_thread host_thr;
void usbhost_start(void)
{
    k_thread_create(&host_thr, host_stack, K_THREAD_STACK_SIZEOF(host_stack), host_thread, NULL, NULL, NULL, 7, 0, K_NO_WAIT);
    k_thread_name_set(&host_thr, "usbhost");
}
