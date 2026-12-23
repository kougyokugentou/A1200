/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (c) 2026 kougyokugentou */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fb.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stopped;

static void on_signal(int signo)
{
    (void)signo;
    stopped = 1;
}

static int field_ok(struct fb_bitfield f)
{
    return f.length <= 8 && f.offset < 32 &&
           f.length <= 32 - f.offset && f.msb_right == 0;
}

static uint32_t component(unsigned value, struct fb_bitfield f)
{
    if (!f.length)
        return 0;
    return (uint32_t)((value * ((1u << f.length) - 1u) + 127u) / 255u)
           << f.offset;
}

static uint32_t pixel(const struct fb_var_screeninfo *v,
                      unsigned r, unsigned g, unsigned b)
{
    return component(r, v->red) | component(g, v->green) |
           component(b, v->blue) | component(255, v->transp);
}

static void print_info(const struct fb_fix_screeninfo *f,
                       const struct fb_var_screeninfo *v)
{
    printf("Framebuffer ID: %.16s\n", f->id);
    printf("Visible: %" PRIu32 "x%" PRIu32 "\n", v->xres, v->yres);
    printf("Virtual: %" PRIu32 "x%" PRIu32 "\n", v->xres_virtual, v->yres_virtual);
    printf("Offset: %" PRIu32 ",%" PRIu32 "\n", v->xoffset, v->yoffset);
    printf("Depth: %" PRIu32 " bpp; stride: %" PRIu32 " bytes\n",
           v->bits_per_pixel, f->line_length);
    printf("Memory: %" PRIu32 " bytes; type: %" PRIu32 "; visual: %" PRIu32 "\n",
           f->smem_len, f->type, f->visual);
    printf("RGBA bitfields (length/offset): %" PRIu32 "/%" PRIu32
           ", %" PRIu32 "/%" PRIu32 ", %" PRIu32 "/%" PRIu32
           ", %" PRIu32 "/%" PRIu32 "\n",
           v->red.length, v->red.offset, v->green.length, v->green.offset,
           v->blue.length, v->blue.offset, v->transp.length, v->transp.offset);
}

int main(int argc, char **argv)
{
    static const unsigned colors[][3] = {
        {255,255,255}, {255,255,0}, {0,255,255}, {0,255,0},
        {255,0,255}, {255,0,0}, {0,0,255}, {0,0,0}
    };
    struct fb_fix_screeninfo f;
    struct fb_var_screeninfo v, after;
    struct sigaction sa;
    struct timespec remaining = {5, 0};
    const char *device = "/dev/fb0";
    int draw = 0, fd = -1, rc = EXIT_FAILURE;
    unsigned char *map = MAP_FAILED, *backup = NULL;
    uint64_t row_bytes, first, last, snapshot_bytes;
    size_t y, x;

    if (argc > 1 && strcmp(argv[1], "--draw") == 0) {
        draw = 1;
        --argc;
        ++argv;
    } else if (argc > 1 && strcmp(argv[1], "--probe") == 0) {
        --argc;
        ++argv;
    }
    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        fprintf(stderr, "Usage: fb-test [--probe|--draw] [/dev/fbN]\n");
        return EXIT_FAILURE;
    }
    if (argc == 2)
        device = argv[1];

    fd = open(device, draw ? O_RDWR : O_RDONLY);
    if (fd < 0) {
        perror(device);
        return EXIT_FAILURE;
    }
    if (ioctl(fd, FBIOGET_FSCREENINFO, &f) < 0 ||
        ioctl(fd, FBIOGET_VSCREENINFO, &v) < 0) {
        perror("framebuffer info");
        goto out;
    }
    print_info(&f, &v);
    if (!draw) {
        rc = EXIT_SUCCESS;
        goto out;
    }

    if (v.bits_per_pixel != 32 || f.type != FB_TYPE_PACKED_PIXELS ||
        f.visual != FB_VISUAL_TRUECOLOR || v.grayscale ||
        !field_ok(v.red) || !field_ok(v.green) ||
        !field_ok(v.blue) || !field_ok(v.transp) ||
        !v.red.length || !v.green.length || !v.blue.length ||
        !v.xres || !v.yres || !f.line_length || !f.smem_len ||
        (uint64_t)v.xoffset + v.xres > v.xres_virtual ||
        (uint64_t)v.yoffset + v.yres > v.yres_virtual) {
        fprintf(stderr, "Unsupported framebuffer format or geometry; no pixels written.\n");
        goto out;
    }

    row_bytes = (uint64_t)v.xres * 4;
    if ((uint64_t)v.xoffset * 4 + row_bytes > f.line_length) {
        fprintf(stderr, "Invalid stride; no pixels written.\n");
        goto out;
    }
    first = (uint64_t)v.yoffset * f.line_length + (uint64_t)v.xoffset * 4;
    if (first > f.smem_len ||
        (uint64_t)(v.yres - 1) * f.line_length > f.smem_len - first) {
        fprintf(stderr, "Framebuffer offsets are outside mapped memory.\n");
        goto out;
    }
    last = first + (uint64_t)(v.yres - 1) * f.line_length;
    if (row_bytes > f.smem_len - last) {
        fprintf(stderr, "Visible pixel region extends outside mapped memory.\n");
        goto out;
    }
    snapshot_bytes = row_bytes * v.yres;
    if (snapshot_bytes > SIZE_MAX) {
        fprintf(stderr, "Snapshot too large.\n");
        goto out;
    }
    backup = malloc((size_t)snapshot_bytes);
    if (!backup) {
        perror("malloc");
        goto out;
    }

    map = mmap(NULL, f.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        perror("mmap");
        goto out;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) < 0 ||
        sigaction(SIGTERM, &sa, NULL) < 0 ||
        sigaction(SIGHUP, &sa, NULL) < 0) {
        perror("sigaction");
        goto out;
    }

    for (y = 0; y < v.yres; ++y)
        memcpy(backup + y * (size_t)row_bytes,
               map + (size_t)first + y * (size_t)f.line_length,
               (size_t)row_bytes);

    printf("Drawing eight color bars for five seconds (Ctrl-C restores sooner).\n");
    fflush(stdout);
    for (y = 0; y < v.yres && !stopped; ++y) {
        unsigned char *row = map + (size_t)first + y * (size_t)f.line_length;
        for (x = 0; x < v.xres; ++x) {
            size_t bar = (size_t)(((uint64_t)x * 8) / v.xres);
            uint32_t p = pixel(&v, colors[bar][0], colors[bar][1], colors[bar][2]);
            memcpy(row + x * 4, &p, sizeof(p));
        }
    }
    while (!stopped && nanosleep(&remaining, &remaining) < 0 && errno == EINTR)
        ;

    if (ioctl(fd, FBIOGET_VSCREENINFO, &after) < 0 ||
        after.xres != v.xres || after.yres != v.yres ||
        after.xoffset != v.xoffset || after.yoffset != v.yoffset ||
        after.bits_per_pixel != v.bits_per_pixel) {
        fprintf(stderr, "Display mode or page changed; skipping stale snapshot restoration.\n");
        goto out;
    }
    for (y = 0; y < v.yres; ++y)
        memcpy(map + (size_t)first + y * (size_t)f.line_length,
               backup + y * (size_t)row_bytes, (size_t)row_bytes);

    puts("Visible framebuffer restored.");
    rc = EXIT_SUCCESS;

out:
    if (map != MAP_FAILED)
        munmap(map, f.smem_len);
    free(backup);
    close(fd);
    return rc;
}
