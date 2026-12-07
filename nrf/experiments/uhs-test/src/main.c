#include <zephyr/kernel.h>
#include <string.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/shell/shell.h>

/* Raw SPI check of the MAX3421E before the USB host stack takes it over: run "rev" BEFORE "usbh init".
 * Command byte = (register << 3) | (write ? 2 : 0). REVISION is register 18 (read gives 0x01, 0x12 or 0x13). PINCTL is register 17. */
#define N DT_NODELABEL(zephyr_uhc0)
static const struct spi_dt_spec m0 = SPI_DT_SPEC_GET(N, SPI_WORD_SET(8) | SPI_TRANSFER_MSB, 0);
static const struct spi_dt_spec m3 = SPI_DT_SPEC_GET(N, SPI_WORD_SET(8) | SPI_TRANSFER_MSB | SPI_MODE_CPOL | SPI_MODE_CPHA, 0);

static int xfer(const struct spi_dt_spec *s, uint8_t *tx, uint8_t *rx, int n)
{
    struct spi_buf tb = { .buf = tx, .len = n }, rb = { .buf = rx, .len = n };
    struct spi_buf_set ts = { &tb, 1 }, rs = { &rb, 1 };
    return spi_transceive_dt(s, &ts, &rs);
}

static int cmd_rev(const struct shell *sh, size_t argc, char **argv)
{
    const struct spi_dt_spec *m[2] = { &m0, &m3 };
    for (int k = 0; k < 2; k++) {
        uint8_t tx[2] = { 18 << 3, 0 }, rx[2] = { 0xEE, 0xEE };
        int rc = xfer(m[k], tx, rx, 2);
        shell_print(sh, "mode %d: read REVISION rc=%d rx=%02x %02x   (want 01/12/13 in the 2nd byte)", k ? 3 : 0, rc, rx[0], rx[1]);
        uint8_t w[2] = { (17 << 3) | 2, 0x13 }, r[2];
        xfer(m[k], w, r, 2);
        uint8_t t2[2] = { 17 << 3, 0 }, r2[2] = { 0xEE, 0xEE };
        rc = xfer(m[k], t2, r2, 2);
        shell_print(sh, "mode %d: wrote PINCTL=13, read back rc=%d %02x %02x   (want 13)", k ? 3 : 0, rc, r2[0], r2[1]);
    }
    return 0;
}
/* "spam": sends 0xFF bytes for 30 s with SS held low, so a meter shows which hole carries which signal:
 * SS about 0 V, MOSI about 3.3 V, CLK about 1.6 V (clock toggles), MISO floating or driven by the chip. */
static int cmd_spam(const struct shell *sh, size_t argc, char **argv)
{
    static const struct spi_dt_spec hold = SPI_DT_SPEC_GET(N, SPI_WORD_SET(8) | SPI_TRANSFER_MSB | SPI_HOLD_ON_CS | SPI_LOCK_ON, 0);
    uint8_t tx[64], rx[64];
    memset(tx, 0xFF, sizeof(tx));
    shell_print(sh, "spamming 30 s: measure SS, MOSI, CLK, MISO holes against GND now");
    for (int64_t end = k_uptime_get() + 30000; k_uptime_get() < end;) xfer(&hold, tx, rx, sizeof(tx));
    spi_release_dt(&hold);
    shell_print(sh, "done");
    return 0;
}
SHELL_CMD_REGISTER(spam, NULL, "hold SS low and clock 0xFF for 30 s (meter test)", cmd_spam);
SHELL_CMD_REGISTER(rev, NULL, "raw SPI read of the MAX3421E revision", cmd_rev);


/* ---- raw MAX3421E full-speed host (no Zephyr host stack). Commands: ls, ctl, poll, boot ---- */
#include <stdlib.h>
#include <nrfx.h>
#include <zephyr/sys/reboot.h>
enum { R_RCVFIFO = 1, R_SNDFIFO = 2, R_SUDFIFO = 4, R_RCVBC = 6, R_SNDBC = 7, R_HIRQ = 25, R_MODE = 27, R_PERADDR = 28, R_HCTL = 29, R_HXFR = 30, R_HRSL = 31 };
static uint8_t rd(uint8_t r) { uint8_t t[2] = { r << 3, 0 }, x[2]; xfer(&m0, t, x, 2); return x[1]; }
static void wr(uint8_t r, uint8_t v) { uint8_t t[2] = { (r << 3) | 2, v }, x[2]; xfer(&m0, t, x, 2); }
static void wrn(uint8_t r, const uint8_t *d, int n) { uint8_t t[66], x[66]; t[0] = (r << 3) | 2; memcpy(t + 1, d, n); xfer(&m0, t, x, n + 1); }
static void rdn(uint8_t r, uint8_t *d, int n) { uint8_t t[66] = { r << 3 }, x[66]; xfer(&m0, t, x, n + 1); memcpy(d, x + 1, n); }

static int token1(uint8_t hxfr)               /* one try; returns HRSLT */
{
    wr(R_HXFR, hxfr);
    for (int j = 0; j < 500 && !(rd(R_HIRQ) & 0x80); j++) k_usleep(100);
    wr(R_HIRQ, 0x80);
    return rd(R_HRSL) & 0x0F;
}
static int token(uint8_t hxfr)                /* retries NAK and BUSY for up to 300 ms */
{
    int res = 1;
    for (int i = 0; i < 300; i++) {
        res = token1(hxfr);
        if (res != 4 && res != 1) break;
        k_msleep(1);
    }
    return res;
}

static uint8_t tog[16];                       /* receive data toggle per endpoint (the chip has only one bit, we set it before each IN) */

/* control transfer on the current address. dir_in from bmRequestType bit 7. Returns bytes read (IN), 0 (OUT/no data) or -HRSLT. */
static int ctl(const struct shell *sh, const uint8_t su[8], uint8_t *buf, int len)
{
    wrn(R_SUDFIFO, su, 8);
    int r = token(0x10);
    if (r) { shell_print(sh, "  SETUP failed: HRSLT %d", r); return -r; }
    int got = 0;
    bool in = su[0] & 0x80;
    if (len && in) {
        wr(R_HCTL, 0x20);
        while (got < len) {
            r = token(0x00);
            if (r) { shell_print(sh, "  IN failed: HRSLT %d", r); return -r; }
            int n = rd(R_RCVBC);
            if (n > 64) n = 64;
            if (got + n > 256) n = 256 - got;
            rdn(R_RCVFIFO, buf + got, n);
            wr(R_HIRQ, 0x04);
            got += n;
            if (n < 8) break;
        }
        wr(R_HCTL, 0x80);
        r = token(0xA0);
    } else if (len) {
        for (int off = 0; off < len; off += 8) {
            int n = len - off > 8 ? 8 : len - off;
            wrn(R_SNDFIFO, buf + off, n);
            wr(R_SNDBC, n);
            wr(R_HCTL, off ? 0x40 + 0 : 0x80);       /* first OUT data is DATA1 */
            r = token(0x20);
            if (r) { shell_print(sh, "  OUT failed: HRSLT %d", r); return -r; }
        }
        wr(R_HCTL, 0x20);
        r = token(0x80);
    } else {
        wr(R_HCTL, 0x20);
        r = token(0x80);
    }
    if (r) shell_print(sh, "  status stage failed: HRSLT %d", r);
    return r ? -r : got;
}

static int cmd_ls(const struct shell *sh, size_t argc, char **argv)
{
    wr(R_MODE, 0xE1);
    wr(R_HIRQ, 0x20);
    wr(R_HCTL, 0x04);
    k_msleep(5);
    uint8_t jk = rd(R_HRSL) & 0xC0;
    shell_print(sh, "bus idle state: %s", jk == 0x80 ? "J (full speed)" : jk == 0x40 ? "K (LOW speed)" : jk ? "J+K?" : "SE0 (nothing plugged)");
    if (jk == 0x40) wr(R_MODE, 0xE1 | 0x02);
    uint8_t d[256] = {0};
    const uint8_t gd8[8] = { 0x80, 6, 0, 1, 0, 0, 8, 0 };
    const uint8_t sa[8] = { 0x00, 5, 1, 0, 0, 0, 0, 0 };
    bool ok = false;
    for (int attempt = 0; attempt < 4 && !ok; attempt++) {
        int order = argc > 1 ? atoi(argv[1]) : 0, settle = argc > 2 ? atoi(argv[2]) : 250;
        if (order == 1) wr(R_MODE, rd(R_MODE) | 0x08);
        wr(R_HCTL, 0x01);
        for (int i = 0; i < 200 && (rd(R_HCTL) & 1); i++) k_msleep(1);
        if (order != 1) wr(R_MODE, rd(R_MODE) | 0x08);
        k_msleep(settle);
        wr(R_HCTL, 0x04); k_msleep(1);
        shell_print(sh, "after reset: MODE %02x HRSL %02x HIRQ %02x", rd(R_MODE), rd(R_HRSL), rd(R_HIRQ));
        memset(tog, 0, sizeof(tog));
        wr(R_PERADDR, 0);
        if (ctl(sh, gd8, d, 8) >= 8) {
            if (ctl(sh, sa, NULL, 0) < 0) continue;
            k_msleep(10);
            wr(R_PERADDR, 1);
            ok = true;
        } else {
            wr(R_PERADDR, 1);                         /* maybe it kept address 1 */
            if (ctl(sh, gd8, d, 8) >= 8) ok = true;
        }
    }
    if (!ok) { shell_print(sh, "enumeration failed"); return 0; }
    const uint8_t gd[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    int n = ctl(sh, gd, d, 18);
    if (n >= 18) shell_print(sh, "DEVICE: class %02x mps0 %u VID %02x%02x PID %02x%02x, %u configs", d[4], d[7], d[9], d[8], d[11], d[10], d[17]);
    uint8_t gc9[8] = { 0x80, 6, 0, 2, 0, 0, 9, 0 };
    n = ctl(sh, gc9, d, 9);
    if (n >= 9) {
        int tot = d[2] | (d[3] << 8);
        if (tot > 128) tot = 128;
        uint8_t gc[8] = { 0x80, 6, 0, 2, 0, 0, tot, 0 };
        n = ctl(sh, gc, d, tot);
        shell_print(sh, "CONFIG DESCRIPTOR (%d bytes):", n);
        if (n > 0) shell_hexdump(sh, d, n);
    }
    const uint8_t sc[8] = { 0x00, 9, 1, 0, 0, 0, 0, 0 };
    ctl(sh, sc, NULL, 0);
    shell_print(sh, "configured; address 1");
    return 0;
}
static int cmd_reg(const struct shell *sh, size_t argc, char **argv)
{
    uint8_t r = strtoul(argv[1], NULL, 0);
    if (argc > 2) wr(r, strtoul(argv[2], NULL, 16));
    shell_print(sh, "reg %u = %02x", r, rd(r));
    return 0;
}
SHELL_CMD_REGISTER(reg, NULL, "reg <n> [hexval]: read/write MAX3421E register", cmd_reg);
SHELL_CMD_REGISTER(ls, NULL, "reset bus, enumerate device, dump config descriptor, set config 1", cmd_ls);

/* ctl <8 setup bytes in hex> [out data bytes in hex]  (current address; use after ls) */
static int cmd_ctl(const struct shell *sh, size_t argc, char **argv)
{
    if (argc < 9) { shell_print(sh, "ctl bm br wvL wvH wiL wiH wlL wlH [data...]"); return 0; }
    uint8_t su[8], buf[256] = {0};
    for (int i = 0; i < 8; i++) su[i] = strtoul(argv[1 + i], NULL, 16);
    int len = su[6] | (su[7] << 8);
    if (len > 256) len = 256;
    if (!(su[0] & 0x80)) for (int i = 0; i < len && 9 + i < argc; i++) buf[i] = strtoul(argv[9 + i], NULL, 16);
    int n = ctl(sh, su, buf, len);
    shell_print(sh, "result %d", n);
    if (n > 0) shell_hexdump(sh, buf, n);
    return 0;
}
SHELL_CMD_REGISTER(ctl, NULL, "control transfer: ctl bm br wvL wvH wiL wiH wlL wlH [data...]", cmd_ctl);

/* poll <ep> <seconds>: interrupt IN on one endpoint, print every report */
static int cmd_poll(const struct shell *sh, size_t argc, char **argv)
{
    int ep = argc > 1 ? atoi(argv[1]) : 1, secs = argc > 2 ? atoi(argv[2]) : 5, cnt = 0;
    for (int64_t end = k_uptime_get() + secs * 1000; k_uptime_get() < end;) {
        wr(R_HCTL, tog[ep] ? 0x20 : 0x10);
        int r = token1(ep);
        if (r == 0) {
            uint8_t b[64]; int n = rd(R_RCVBC); if (n > 64) n = 64;
            rdn(R_RCVFIFO, b, n); wr(R_HIRQ, 0x04); tog[ep] ^= 1; cnt++;
            shell_hexdump(sh, b, n);
        } else if (r == 6) tog[ep] ^= 1;
        else if (r != 4) { shell_print(sh, "ep %d HRSLT %d", ep, r); k_msleep(50); }
        k_msleep(2);
    }
    shell_print(sh, "ep %d: %d reports", ep, cnt);
    return 0;
}
SHELL_CMD_REGISTER(poll, NULL, "poll interrupt IN endpoint: poll <ep> <seconds>", cmd_poll);

/* boot: reboot into the UF2 bootloader without double-tap */
static int cmd_boot(const struct shell *sh, size_t argc, char **argv)
{
    shell_print(sh, "rebooting into bootloader");
    k_msleep(100);
    NRF_POWER->GPREGRET = 0x57;
    sys_reboot(SYS_REBOOT_COLD);
    return 0;
}
SHELL_CMD_REGISTER(boot, NULL, "reboot into the UF2 bootloader (no double-tap needed)", cmd_boot);

/* The board has no pull-up on MAX_RST (it floats at 1.3 V, so the chip stays in reset): drive it high ourselves (XIAO D2). */
static const struct gpio_dt_spec rst = GPIO_DT_SPEC_GET(N, reset_gpios);

int main(void)
{
    if (gpio_is_ready_dt(&rst)) {
        gpio_pin_configure_dt(&rst, GPIO_OUTPUT_INACTIVE);      /* inactive = not in reset = pin high */
        k_msleep(50);
    }
    return 0;
}
