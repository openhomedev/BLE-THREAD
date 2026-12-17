/*
 * esp-flash - minimal, dependency-free ESP32-C6 flasher for Linux (UART + GPIO reset).
 *
 * One static binary: no Python, no esptool, no libgpiod. It talks the ESP32-C6 ROM
 * bootloader protocol (SLIP framed, same as esptool's --no-stub mode) and drives the
 * EN / BOOT lines through the kernel GPIO character device (uAPI v2, Linux >= 5.10).
 *
 * Protocol details follow esptool (loader.py): SYNC, SPI_ATTACH, SPI_SET_PARAMS,
 * FLASH_BEGIN, FLASH_DATA, SPI_FLASH_MD5, CHANGE_BAUDRATE.
 *
 * Reset lines are only ever pulled LOW or released (line closed = input), never driven
 * high, so the board's pull-ups on EN and GPIO9 set the idle level.
 *
 * Build:  make            (or: cc -O2 -static -o esp-flash esp-flash.c)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define BLOCK_SIZE 0x400 /* ROM flash write block (esptool FLASH_WRITE_SIZE) */
#define CHECKSUM_MAGIC 0xEF

enum { CMD_FLASH_BEGIN = 0x02, CMD_FLASH_DATA = 0x03, CMD_SYNC = 0x08, CMD_SPI_SET_PARAMS = 0x0B,
       CMD_SPI_ATTACH = 0x0D, CMD_CHANGE_BAUD = 0x0F, CMD_MD5 = 0x13 };

static int ser = -1;
static int verbose;

/* ---------------------------------------------------------------- utilities */
static uint64_t now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void msleep(unsigned ms) { usleep(ms * 1000u); }
static void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void die(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fputs("esp-flash: ERROR: ", stderr); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    va_end(ap); exit(1);
}
static void le16(uint8_t *p, unsigned v) { p[0] = v; p[1] = v >> 8; }
static void le32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* --------------------------------------------------------------------- MD5 */
typedef struct { uint32_t s[4]; uint64_t n; uint8_t buf[64]; } md5_t;
#define ROL(x, c) (((x) << (c)) | ((x) >> (32 - (c))))
static void md5_block(md5_t *m, const uint8_t *p) {
    static const uint32_t K[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391 };
    static const uint8_t R[64] = {7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,5,9,14,20,5,9,14,20,
        5,9,14,20,5,9,14,20,4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,6,10,15,21,6,10,15,21,
        6,10,15,21,6,10,15,21};
    uint32_t w[16], a = m->s[0], b = m->s[1], c = m->s[2], d = m->s[3];
    for (int i = 0; i < 16; i++) w[i] = rd32(p + 4 * i);
    for (int i = 0; i < 64; i++) {
        uint32_t f; int g;
        if (i < 16)      { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d;          g = (3 * i + 5) & 15; }
        else             { f = c ^ (b | ~d);       g = (7 * i) & 15; }
        uint32_t t = d; d = c; c = b;
        b = b + ROL(a + f + K[i] + w[g], R[i]); a = t;
    }
    m->s[0] += a; m->s[1] += b; m->s[2] += c; m->s[3] += d;
}
static void md5_init(md5_t *m) { m->s[0]=0x67452301; m->s[1]=0xefcdab89; m->s[2]=0x98badcfe; m->s[3]=0x10325476; m->n=0; }
static void md5_update(md5_t *m, const uint8_t *p, size_t len) {
    while (len--) { m->buf[m->n++ & 63] = *p++; if ((m->n & 63) == 0) md5_block(m, m->buf); }
}
static void md5_hex(md5_t *m, char out[33]) {
    uint64_t bits = m->n * 8; uint8_t pad = 0x80;
    md5_update(m, &pad, 1); pad = 0;
    while ((m->n & 63) != 56) md5_update(m, &pad, 1);
    uint8_t l[8]; for (int i = 0; i < 8; i++) l[i] = bits >> (8 * i);
    md5_update(m, l, 8);
    for (int i = 0; i < 16; i++) sprintf(out + 2 * i, "%02x", (m->s[i / 4] >> (8 * (i % 4))) & 0xff);
}

/* ------------------------------------------------------------------ serial */
static speed_t baud_const(int b) {
    switch (b) {
    case 9600: return B9600;       case 19200: return B19200;     case 38400: return B38400;
    case 57600: return B57600;     case 115200: return B115200;   case 230400: return B230400;
    case 460800: return B460800;   case 921600: return B921600;   case 1000000: return B1000000;
    case 1500000: return B1500000; case 2000000: return B2000000; default: return 0; }
}
static void serial_set_baud(int baud) {
    struct termios t; speed_t s = baud_const(baud);
    if (!s) die("unsupported baud rate %d", baud);
    if (tcgetattr(ser, &t)) die("tcgetattr: %s", strerror(errno));
    cfmakeraw(&t);
    t.c_cflag |= CLOCAL | CREAD; t.c_cflag &= ~(CRTSCTS | CSTOPB | PARENB);
    t.c_cc[VMIN] = 0; t.c_cc[VTIME] = 0;
    cfsetispeed(&t, s); cfsetospeed(&t, s);
    if (tcsetattr(ser, TCSANOW, &t)) die("tcsetattr: %s", strerror(errno));
}
static void serial_open(const char *dev, int baud) {
    ser = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (ser < 0) die("cannot open %s: %s (serial console/getty holding it? permissions?)", dev, strerror(errno));
    serial_set_baud(baud);
    tcflush(ser, TCIOFLUSH);
}
static void serial_write_all(const uint8_t *p, size_t n) {
    while (n) {
        ssize_t w = write(ser, p, n);
        if (w < 0) { if (errno == EAGAIN) { struct pollfd pf = {ser, POLLOUT, 0}; poll(&pf, 1, 100); continue; }
                     die("serial write: %s", strerror(errno)); }
        p += w; n -= w;
    }
    tcdrain(ser);
}
/* read one byte, <0 on timeout */
static int serial_getc(uint64_t deadline) {
    for (;;) {
        uint8_t c; ssize_t r = read(ser, &c, 1);
        if (r == 1) return c;
        uint64_t n = now_ms(); if (n >= deadline) return -1;
        struct pollfd pf = {ser, POLLIN, 0}; poll(&pf, 1, (int)(deadline - n));
    }
}

/* ------------------------------------------------------------ SLIP / ROM cmd */
static void slip_send(const uint8_t *d, size_t n) {
    uint8_t *o = malloc(2 * n + 2); size_t k = 0;
    o[k++] = 0xC0;
    for (size_t i = 0; i < n; i++) {
        if (d[i] == 0xC0) { o[k++] = 0xDB; o[k++] = 0xDC; }
        else if (d[i] == 0xDB) { o[k++] = 0xDB; o[k++] = 0xDD; }
        else o[k++] = d[i];
    }
    o[k++] = 0xC0;
    serial_write_all(o, k); free(o);
}
/* returns frame length, or -1 on timeout */
static int slip_recv(uint8_t *buf, size_t max, uint64_t deadline) {
    int c; size_t k = 0; int started = 0, esc = 0;
    while ((c = serial_getc(deadline)) >= 0) {
        if (!started) { if (c == 0xC0) { started = 1; k = 0; } continue; }
        if (c == 0xC0) { if (k == 0) continue; return (int)k; }
        if (esc) { c = (c == 0xDC) ? 0xC0 : (c == 0xDD) ? 0xDB : c; esc = 0; }
        else if (c == 0xDB) { esc = 1; continue; }
        if (k < max) buf[k++] = c;
    }
    return -1;
}

typedef struct { uint32_t val; uint8_t data[1100]; int len; } resp_t;

/* send a command and wait for its response. returns 0, or -1 on timeout */
static int rom_command(uint8_t op, const uint8_t *data, size_t len, uint32_t chk, unsigned timeout_ms, resp_t *r) {
    uint8_t *pkt = malloc(8 + len);
    pkt[0] = 0; pkt[1] = op; le16(pkt + 2, len); le32(pkt + 4, chk);
    if (len) memcpy(pkt + 8, data, len);
    slip_send(pkt, 8 + len); free(pkt);
    uint64_t deadline = now_ms() + timeout_ms;
    for (int tries = 0; tries < 100; tries++) {
        uint8_t f[1200]; int n = slip_recv(f, sizeof f, deadline);
        if (n < 0) return -1;
        if (n < 8 || f[0] != 1) continue;
        if (f[1] != op) continue;
        r->val = rd32(f + 4); r->len = n - 8; memcpy(r->data, f + 8, r->len);
        return 0;
    }
    return -1;
}
/* command + status check. status bytes sit right after resp_data_len bytes of data. */
static int rom_check(const char *what, uint8_t op, const uint8_t *data, size_t len, uint32_t chk,
                     int resp_data_len, unsigned timeout_ms, resp_t *r) {
    resp_t local; if (!r) r = &local;
    if (rom_command(op, data, len, chk, timeout_ms, r) < 0) { fprintf(stderr, "  no response: %s\n", what); return -1; }
    if (r->len < resp_data_len + 2) { fprintf(stderr, "  short response: %s (%d bytes)\n", what, r->len); return -1; }
    if (r->data[resp_data_len] != 0) {
        fprintf(stderr, "  ROM error 0x%02x on %s\n", r->data[resp_data_len + 1], what); return -1; }
    return 0;
}

static uint32_t checksum(const uint8_t *d, size_t n) { uint32_t c = CHECKSUM_MAGIC; while (n--) c ^= *d++; return c; }

/* -------------------------------------------------------------- GPIO lines */
typedef struct { char chip[96]; unsigned line; int set; int is_rts; } line_t;
static int line_parse(const char *s, line_t *l) {
    memset(l, 0, sizeof *l);
    if (!strcmp(s, "rts")) { l->set = 1; l->is_rts = 1; return 0; }
    const char *c = strchr(s, ':');
    if (!c || c == s || (size_t)(c - s) >= 64) return -1;
    char name[64]; memcpy(name, s, c - s); name[c - s] = 0;
    snprintf(l->chip, sizeof l->chip, "%s%s", strncmp(name, "/dev/", 5) ? "/dev/" : "", name);
    char *end; l->line = strtoul(c + 1, &end, 10);
    if (*end || end == c + 1) return -1;
    l->set = 1; return 0;
}
/* pull a line low; returns an fd to hold (closing it releases the line to input). */
static int line_low(const line_t *l) {
    if (l->is_rts) { int bits = TIOCM_RTS; ioctl(ser, TIOCMBIS, &bits); return -2; }
    int cfd = open(l->chip, O_RDWR | O_CLOEXEC);
    if (cfd < 0) die("cannot open %s: %s", l->chip, strerror(errno));
    struct gpio_v2_line_request rq; memset(&rq, 0, sizeof rq);
    rq.offsets[0] = l->line; rq.num_lines = 1;
    strncpy(rq.consumer, "esp-flash", sizeof rq.consumer - 1);
    rq.config.flags = GPIO_V2_LINE_FLAG_OUTPUT; /* default output value is 0 (low) */
    if (ioctl(cfd, GPIO_V2_GET_LINE_IOCTL, &rq) < 0)
        die("cannot request %s line %u: %s (already owned by a driver?)", l->chip, l->line, strerror(errno));
    close(cfd);
    return rq.fd;
}
/* Release a line to a real input. Merely closing the output request is not enough: some GPIO
 * drivers (e.g. Raspberry Pi BCM2711) leave the pin driving low after the line is freed, which
 * would hold the chip in reset. So re-request it as an input (pull-up if supported), then close. */
static void line_release(const line_t *l, int fd) {
    if (l->is_rts) { int bits = TIOCM_RTS; ioctl(ser, TIOCMBIC, &bits); return; }
    if (fd >= 0) close(fd);
    int cfd = open(l->chip, O_RDWR | O_CLOEXEC);
    if (cfd < 0) return;
    struct gpio_v2_line_request rq; memset(&rq, 0, sizeof rq);
    rq.offsets[0] = l->line; rq.num_lines = 1;
    strncpy(rq.consumer, "esp-flash", sizeof rq.consumer - 1);
    rq.config.flags = GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP;
    if (ioctl(cfd, GPIO_V2_GET_LINE_IOCTL, &rq) < 0) {
        rq.config.flags = GPIO_V2_LINE_FLAG_INPUT; /* driver without bias control */
        ioctl(cfd, GPIO_V2_GET_LINE_IOCTL, &rq);
    }
    if (rq.fd > 0) close(rq.fd);
    close(cfd);
}

static line_t EN, BOOT;
static int dl_attempts; /* number of reset attempts done */

static void enter_download_mode(void) {
    if (!EN.set) return;
    int fb = BOOT.set ? line_low(&BOOT) : -1;
    int fe = line_low(&EN);
    msleep(100); line_release(&EN, fe);
    msleep(300); if (BOOT.set) line_release(&BOOT, fb);
    tcflush(ser, TCIFLUSH);
    dl_attempts++;
}
static void run_mode_reset(void) {
    if (!EN.set) return;
    int fe = line_low(&EN);
    msleep(100); line_release(&EN, fe);
}

/* --------------------------------------------------------------- flash flow */
static int sync_chip(int max_attempts) {
    uint8_t p[36]; p[0] = 0x07; p[1] = 0x07; p[2] = 0x12; p[3] = 0x20; memset(p + 4, 0x55, 32);
    for (int i = 0; i < max_attempts; i++) {
        resp_t r;
        if (rom_command(CMD_SYNC, p, sizeof p, 0, 100, &r) == 0 && r.val != 0) {
            msleep(60); tcflush(ser, TCIFLUSH); /* the ROM sends several sync replies */
            return 0;
        } else if (EN.set && i && i % 12 == 0 && dl_attempts < 4) {
            if (verbose) fprintf(stderr, "  retrying download-mode reset\n");
            enter_download_mode();
        }
        tcflush(ser, TCIFLUSH);
    }
    return -1;
}

static void usage(void) {
    puts("usage: esp-flash [options] <image.bin>\n"
"  -p, --port DEV         serial device               (default /dev/ttyS2)\n"
"  -b, --baud N           flash baud rate             (default 115200; 460800 recommended)\n"
"  -a, --address ADDR     flash offset                (default 0x0, merged images)\n"
"      --en CHIP:LINE|rts EN/reset line, e.g. gpiochip0:108 (Genio pin 13)\n"
"      --boot CHIP:LINE   GPIO9/BOOT line, e.g. gpiochip0:109 (Genio pin 15)\n"
"      --no-reset         chip already in download mode; do not touch reset lines\n"
"      --no-trim          also write trailing 0xFF padding (slow on padded images)\n"
"      --no-verify        skip flash MD5 check\n"
"      --console-baud N   app baud after flashing     (default 115200)\n"
"      --expect STR       after flashing, wait for STR on the UART (quick test)\n"
"      --expect-timeout S seconds to wait for --expect (default 8)\n"
"      --monitor S        after flashing, print UART output for S seconds\n"
"  -v, --verbose\n"
"With no --en line the chip must be put in download mode by hand (hold BOOT, tap EN).");
}

int main(int argc, char **argv) {
    const char *port = "/dev/ttyS2", *image = NULL, *expect = NULL;
    int baud = 115200, console_baud = 115200, verify = 1, trim = 1, no_reset = 0;
    unsigned addr = 0; int expect_to = 8, monitor = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
#define OPT(s, l) (!strcmp(a, s) || !strcmp(a, l))
#define ARG() (++i < argc ? argv[i] : (die("missing value for %s", a), (char *)0))
        if (OPT("-p", "--port")) port = ARG();
        else if (OPT("-b", "--baud")) baud = atoi(ARG());
        else if (OPT("-a", "--address")) addr = strtoul(ARG(), NULL, 0);
        else if (!strcmp(a, "--en")) { if (line_parse(ARG(), &EN)) die("bad --en (use gpiochip0:108 or rts)"); }
        else if (!strcmp(a, "--boot")) { if (line_parse(ARG(), &BOOT) || BOOT.is_rts) die("bad --boot (use gpiochip0:109)"); }
        else if (!strcmp(a, "--no-reset")) no_reset = 1;
        else if (!strcmp(a, "--no-trim")) trim = 0;
        else if (!strcmp(a, "--no-verify")) verify = 0;
        else if (!strcmp(a, "--console-baud")) console_baud = atoi(ARG());
        else if (!strcmp(a, "--expect")) expect = ARG();
        else if (!strcmp(a, "--expect-timeout")) expect_to = atoi(ARG());
        else if (!strcmp(a, "--monitor")) monitor = atoi(ARG());
        else if (OPT("-v", "--verbose")) verbose = 1;
        else if (OPT("-h", "--help")) { usage(); return 0; }
        else if (a[0] == '-') die("unknown option %s (try --help)", a);
        else image = a;
    }
    if (!image) { usage(); return 2; }
    if (no_reset) EN.set = BOOT.set = 0;

    /* ---- load image */
    FILE *f = fopen(image, "rb"); if (!f) die("cannot open %s: %s", image, strerror(errno));
    fseek(f, 0, SEEK_END); long fsz = ftell(f); fseek(f, 0, SEEK_SET);
    if (fsz <= 0) die("%s is empty", image);
    uint8_t *img = malloc(fsz); if (fread(img, 1, fsz, f) != (size_t)fsz) die("read error"); fclose(f);
    size_t size = fsz;
    if (addr == 0 && img[0] != 0xE9) die("%s does not start with 0xE9: not an ESP image for 0x0 (use the merged binary)", image);
    if (trim) { while (size > 0 && img[size - 1] == 0xFF) size--; size = (size + 0xFFF) & ~0xFFFu; if (size > (size_t)fsz) size = fsz; }
    if (size == 0) die("image contains only 0xFF");
    md5_t m; md5_init(&m); md5_update(&m, img, size); char want[33]; md5_hex(&m, want);
    static const unsigned fl_sizes[] = {1, 2, 4, 8, 16, 32, 64, 128};
    unsigned szcode = (fsz > 3 ? img[3] >> 4 : 0xFF), flash_mb = szcode < 8 ? fl_sizes[szcode] : 4;
    printf("image: %s  %ld bytes (writing %zu from 0x%x), flash %u MB per header, md5 %s\n", image, fsz, size, addr, flash_mb, want);

    /* ---- connect */
    serial_open(port, 115200);
    if (EN.set) { printf("resetting into download mode via GPIO...\n"); enter_download_mode(); }
    else if (!no_reset) printf("no --en line: put the chip in download mode by hand now (hold BOOT, tap EN)\n");
    printf("syncing with ROM bootloader on %s...\n", port);
    if (sync_chip(60) < 0) {
        fprintf(stderr, "esp-flash: no sync. Check: chip in download mode? ESP RX <- Pi/Genio TX, ESP TX -> RX, common GND,\n"
                        "           serial console/getty off this UART, correct EN/BOOT wiring.\n");
        return 1;
    }
    puts("connected.");

    uint8_t a8[8] = {0}; if (rom_check("SPI attach", CMD_SPI_ATTACH, a8, 8, 0, 0, 3000, NULL)) return 1;
    uint8_t sp[24]; le32(sp, 0); le32(sp + 4, flash_mb << 20); le32(sp + 8, 64 * 1024); le32(sp + 12, 4096);
    le32(sp + 16, 256); le32(sp + 20, 0xFFFF);
    if (rom_check("SPI set params", CMD_SPI_SET_PARAMS, sp, 24, 0, 0, 3000, NULL)) return 1;

    if (baud != 115200) {
        uint8_t b8[8]; le32(b8, baud); le32(b8 + 4, 0); resp_t r;
        if (rom_command(CMD_CHANGE_BAUD, b8, 8, 0, 3000, &r) < 0) die("baud change not acknowledged");
        serial_set_baud(baud); msleep(60); tcflush(ser, TCIOFLUSH); printf("baud rate -> %d\n", baud);
    }

    /* ---- erase + write */
    unsigned blocks = (size + BLOCK_SIZE - 1) / BLOCK_SIZE;
    uint8_t fb[20]; le32(fb, size); le32(fb + 4, blocks); le32(fb + 8, BLOCK_SIZE); le32(fb + 12, addr); le32(fb + 16, 0);
    unsigned erase_to = 3000 + (unsigned)(40.0 * size / 1e6 * 1000);
    printf("erasing %zu bytes...\n", size); fflush(stdout);
    if (rom_check("FLASH_BEGIN (erase)", CMD_FLASH_BEGIN, fb, sizeof fb, 0, 0, erase_to, NULL)) return 1;
    uint8_t blk[16 + BLOCK_SIZE]; uint64_t t0 = now_ms(); int lastpct = -1;
    for (unsigned s = 0; s < blocks; s++) {
        size_t off = (size_t)s * BLOCK_SIZE, n = size - off > BLOCK_SIZE ? BLOCK_SIZE : size - off;
        le32(blk, BLOCK_SIZE); le32(blk + 4, s); le32(blk + 8, 0); le32(blk + 12, 0);
        memset(blk + 16, 0xFF, BLOCK_SIZE); memcpy(blk + 16, img + off, n);
        int ok = 0;
        for (int t = 0; t < 3 && !ok; t++)
            ok = rom_check("FLASH_DATA", CMD_FLASH_DATA, blk, sizeof blk, checksum(blk + 16, BLOCK_SIZE), 0, 3000, NULL) == 0;
        if (!ok) die("write failed at block %u (offset 0x%zx)", s, off + addr);
        int pct = (int)((s + 1) * 100 / blocks);
        if (pct != lastpct && (pct % 5 == 0 || pct == 100)) { printf("\rwriting... %3d%%", pct); fflush(stdout); lastpct = pct; }
    }
    printf("\rwrote %zu bytes in %.1fs        \n", size, (now_ms() - t0) / 1000.0);

    if (verify) {
        uint8_t q[16]; le32(q, addr); le32(q + 4, size); le32(q + 8, 0); le32(q + 12, 0); resp_t r;
        if (rom_check("MD5", CMD_MD5, q, sizeof q, 0, 32, 3000 + (unsigned)(8000.0 * size / 1e6), &r)) return 1;
        char got[33]; memcpy(got, r.data, 32); got[32] = 0;
        if (strcmp(got, want)) { fprintf(stderr, "esp-flash: VERIFY FAILED: flash md5 %s != image md5 %s\n", got, want); return 1; }
        puts("verify OK (flash MD5 matches).");
    }

    /* ---- run the new firmware */
    if (EN.set) { puts("resetting into the new firmware..."); }
    else puts("flash complete. Tap EN to start the new firmware (staying in the bootloader otherwise).");
    serial_set_baud(console_baud); tcflush(ser, TCIOFLUSH);
    run_mode_reset();

    int rc = 0;
    if (expect || monitor) {
        int secs = expect ? expect_to : monitor; size_t el = strlen(expect ? expect : "");
        char *acc = calloc(1, 65536); size_t alen = 0;
        uint64_t end = now_ms() + (uint64_t)secs * 1000; int c; int found = 0;
        if (!expect || verbose) printf("--- UART output (%d s) ---\n", secs);
        while ((c = serial_getc(end)) >= 0) {
            if (monitor && !expect) { putchar(c); fflush(stdout); }
            if (alen < 65535) acc[alen++] = c;
            if (expect && !found && memmem(acc, alen, expect, el)) { found = 1; break; }
        }
        if (expect) {
            if (found) printf("TEST PASS: saw \"%s\" on %s @ %d baud\n", expect, port, console_baud);
            else { printf("TEST FAIL: \"%s\" not seen within %d s. Received %zu bytes:\n", expect, secs, alen);
                   fwrite(acc, 1, alen, stdout); putchar('\n'); rc = 3; }
        }
        free(acc);
    }
    return rc;
}
