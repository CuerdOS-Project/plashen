#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <errno.h>
#include <linux/fb.h>
#include <linux/kd.h>
#include <linux/vt.h>

#include <webp/decode.h>
#include <webp/demux.h>

/* Maximum time the splash may stay on screen before exiting by itself. */
#define SPLASH_TIMEOUT_SECONDS 60

/*
 * While an animation plays, only the part of the screen that changed is
 * redrawn. The whole RAM buffer is still sent to the framebuffer at this
 * interval, so the screen is repaired if something drew over it.
 */
#define FULL_REFRESH_MS 1000

/*
 * While waiting (static part of an animation, still image) the framebuffer
 * is probed this often. A driver handover is noticed within this time even
 * when there is nothing to draw, so the splash is back right away on the
 * new framebuffer instead of after the next full refresh.
 */
#define PROBE_MS 20

/*
 * How far behind the clock a frame may be before the animation slows down
 * instead of trying to catch up.
 */
#define MAX_LAG_MS 100

/*
 * The splash is cosmetic, so it runs at a lower priority and never competes
 * with the boot for the CPU. When the CPU is free it still gets all of it.
 */
#define SPLASH_NICE 10

/*
 * Diagnostic switches, read from the kernel command line (plashen.novt,
 * plashen.nokd, plashen.static, plashen.noreopen). All off by default.
 *
 *  novt      do not switch virtual terminal
 *  nokd      do not put the VT in KD_GRAPHICS mode
 *  static    draw the first frame once, then never touch the framebuffer
 *  noreopen  on a driver handover, close the old framebuffer and stop
 *            drawing instead of reopening the new driver's one
 */
static int opt_novt;
static int opt_nokd;
static int opt_static;
static int opt_noreopen;

static void parse_cmdline(void)
{
    char buf[4096];
    int fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);

    if (fd < 0)
        return;

    ssize_t n = read(fd, buf, sizeof(buf) - 2);
    close(fd);

    if (n <= 0)
        return;

    buf[n] = '\0';

    char *save = NULL;

    for (char *t = strtok_r(buf, " \t\n", &save); t;
         t = strtok_r(NULL, " \t\n", &save)) {

        if (!strcmp(t, "plashen.novt"))
            opt_novt = 1;
        else if (!strcmp(t, "plashen.nokd"))
            opt_nokd = 1;
        else if (!strcmp(t, "plashen.static"))
            opt_static = 1;
        else if (!strcmp(t, "plashen.noreopen"))
            opt_noreopen = 1;
    }

    fprintf(stderr, "plashen: options novt=%d nokd=%d static=%d noreopen=%d\n",
            opt_novt, opt_nokd, opt_static, opt_noreopen);
}

static volatile sig_atomic_t stop_requested = 0;
static volatile sig_atomic_t last_signal = 0;

static void handle_signal(int sig)
{
    last_signal = sig;
    stop_requested = 1;
}


/*
 * Mapping of one destination axis onto the source image.
 *
 * For every destination pixel it holds the two source pixels that get
 * blended (i0, i1) and the weight of the second one (frac, 0..255). It is
 * computed once per geometry instead of once per pixel and per frame, which
 * removes all the divisions from the drawing loop.
 */
struct axis_map {
    unsigned int n;
    uint32_t *i0;
    uint32_t *i1;
    uint16_t *frac;
};

static void axis_free(struct axis_map *m)
{
    free(m->i0);
    free(m->i1);
    free(m->frac);

    m->i0 = NULL;
    m->i1 = NULL;
    m->frac = NULL;
    m->n = 0;
}

static int axis_build(
    struct axis_map *m,
    unsigned int dst_len,
    int src_len,
    int *exact)
{
    axis_free(m);

    m->i0 = malloc((size_t)dst_len * sizeof(*m->i0));
    m->i1 = malloc((size_t)dst_len * sizeof(*m->i1));
    m->frac = malloc((size_t)dst_len * sizeof(*m->frac));

    if (!m->i0 || !m->i1 || !m->frac) {
        axis_free(m);
        return -1;
    }

    m->n = dst_len;

    const int64_t max_src = ((int64_t)src_len - 1) * 65536;

    for (unsigned int i = 0; i < dst_len; i++) {

        /* Map the destination pixel center to source coordinates (16.16). */
        uint64_t num = ((uint64_t)i * 2 + 1) * (uint64_t)src_len;

        int64_t src =
        (int64_t)((num * 32768ULL) / dst_len) - 32768;

        if (src < 0)
            src = 0;

        if (src > max_src)
            src = max_src;

        uint32_t i0 = (uint32_t)(src >> 16);

        m->i0[i] = i0;
        m->i1[i] = i0 + 1 < (uint32_t)src_len ? i0 + 1 : i0;
        m->frac[i] = (uint16_t)((src >> 8) & 0xff);

        if (m->frac[i] != 0)
            *exact = 0;
    }

    return 0;
}

/*
 * Everything that depends only on the screen size and the source size:
 * where the image goes on screen and how destination pixels map to source
 * pixels.
 */
struct scaler {
    int ready;
    unsigned int xres;
    unsigned int yres;
    int src_w;
    int src_h;
    unsigned int draw_w;
    unsigned int draw_h;
    unsigned int start_x;
    unsigned int start_y;

    /* Every destination pixel lands exactly on a source pixel (no blending). */
    int exact;

    struct axis_map xm;
    struct axis_map ym;
};

static void scaler_free(struct scaler *s)
{
    axis_free(&s->xm);
    axis_free(&s->ym);
    s->ready = 0;
}

/*
 * Returns 1 if the tables were (re)built, 0 if they were already valid,
 * -1 on error.
 */
static int scaler_prepare(
    struct scaler *s,
    const struct fb_var_screeninfo *var,
    int width,
    int height)
{
    if (s->ready &&
        s->xres == var->xres && s->yres == var->yres &&
        s->src_w == width && s->src_h == height)
        return 0;

    scaler_free(s);

    if (width <= 0 || height <= 0)
        return -1;

    /*
     * Stretch the image over the whole screen. The aspect ratio is not
     * preserved on purpose: on a 4:3 screen a 16:9 image fills it instead
     * of being letterboxed with black bars.
     */
    unsigned int draw_width = var->xres;
    unsigned int draw_height = var->yres;

    if (draw_width == 0)
        draw_width = 1;

    if (draw_height == 0)
        draw_height = 1;

    s->exact = 1;

    if (axis_build(&s->xm, draw_width, width, &s->exact) < 0 ||
        axis_build(&s->ym, draw_height, height, &s->exact) < 0) {

        scaler_free(s);
    return -1;
        }

        s->xres = var->xres;
        s->yres = var->yres;
        s->src_w = width;
        s->src_h = height;
        s->draw_w = draw_width;
        s->draw_h = draw_height;
        s->start_x = (var->xres - draw_width) / 2;
        s->start_y = (var->yres - draw_height) / 2;
        s->ready = 1;

        return 1;
}

/*
 * Render part of an image into the intermediate RAM buffer using bilinear
 * interpolation. The rectangle is given in image coordinates on screen
 * (relative to the top left corner of the drawn image), end exclusive.
 *
 * RGB values are premultiplied by alpha before interpolation to avoid
 * unwanted dark fringes around transparent pixels; the result is the image
 * composited over black.
 */
static void render_rect(
    uint32_t *buffer,
    const struct fb_var_screeninfo *var,
    const struct scaler *s,
    const unsigned char *image,
    unsigned int x_lo,
    unsigned int x_hi,
    unsigned int y_lo,
    unsigned int y_hi)
{
    const unsigned int red_shift = var->red.offset;
    const unsigned int green_shift = var->green.offset;
    const unsigned int blue_shift = var->blue.offset;

    const size_t stride = (size_t)s->src_w * 4;

    const uint32_t *xi0 = s->xm.i0;
    const uint32_t *xi1 = s->xm.i1;
    const uint16_t *xfrac = s->xm.frac;

    for (unsigned int y = y_lo; y < y_hi; y++) {

        uint32_t *out =
        buffer +
        (size_t)(s->start_y + y) * var->xres +
        s->start_x;

        const unsigned char *row0 = image + (size_t)s->ym.i0[y] * stride;

        if (s->exact) {

            /* No blending needed: only apply the alpha. */
            for (unsigned int x = x_lo; x < x_hi; x++) {

                const unsigned char *p = row0 + (size_t)xi0[x] * 4;

                uint32_t a = p[3];
                uint32_t r = p[0];
                uint32_t g = p[1];
                uint32_t b = p[2];

                if (a != 255) {
                    r = (r * a + 127) / 255;
                    g = (g * a + 127) / 255;
                    b = (b * a + 127) / 255;
                }

                out[x] =
                (r << red_shift) |
                (g << green_shift) |
                (b << blue_shift);
            }

            continue;
        }

        const unsigned char *row1 = image + (size_t)s->ym.i1[y] * stride;

        const uint32_t fy = s->ym.frac[y];
        const uint32_t wy0 = 256 - fy;

        for (unsigned int x = x_lo; x < x_hi; x++) {

            const uint32_t fx = xfrac[x];
            const uint32_t wx0 = 256 - fx;

            /* The four weights add up to 65536. */
            const uint32_t w00 = wx0 * wy0;
            const uint32_t w10 = fx * wy0;
            const uint32_t w01 = wx0 * fy;
            const uint32_t w11 = fx * fy;

            const unsigned char *p00 = row0 + (size_t)xi0[x] * 4;
            const unsigned char *p10 = row0 + (size_t)xi1[x] * 4;
            const unsigned char *p01 = row1 + (size_t)xi0[x] * 4;
            const unsigned char *p11 = row1 + (size_t)xi1[x] * 4;

            const uint32_t a00 = p00[3];
            const uint32_t a10 = p10[3];
            const uint32_t a01 = p01[3];
            const uint32_t a11 = p11[3];

            uint32_t red;
            uint32_t green;
            uint32_t blue;

            if ((a00 & a10 & a01 & a11) == 255) {

                /* Fully opaque neighbourhood: alpha cancels out. */
                red =
                (p00[0] * w00 + p10[0] * w10 +
                p01[0] * w01 + p11[0] * w11 + 32768) >> 16;

                green =
                (p00[1] * w00 + p10[1] * w10 +
                p01[1] * w01 + p11[1] * w11 + 32768) >> 16;

                blue =
                (p00[2] * w00 + p10[2] * w10 +
                p01[2] * w01 + p11[2] * w11 + 32768) >> 16;

            } else {

                /*
                 * Largest possible sum is 255 * 255 * 65536 plus the
                 * rounding term, which still fits in 32 bits.
                 */
                red =
                (p00[0] * a00 * w00 + p10[0] * a10 * w10 +
                p01[0] * a01 * w01 + p11[0] * a11 * w11 +
                8355840u) / 16711680u;

                green =
                (p00[1] * a00 * w00 + p10[1] * a10 * w10 +
                p01[1] * a01 * w01 + p11[1] * a11 * w11 +
                8355840u) / 16711680u;

                blue =
                (p00[2] * a00 * w00 + p10[2] * a10 * w10 +
                p01[2] * a01 * w01 + p11[2] * a11 * w11 +
                8355840u) / 16711680u;
            }

            out[x] =
            (red << red_shift) |
            (green << green_shift) |
            (blue << blue_shift);
        }
    }
}

static inline uint32_t load32(const unsigned char *p)
{
    uint32_t value;

    memcpy(&value, p, sizeof(value));
    return value;
}

/*
 * Bounding box (inclusive) of the pixels that differ between two RGBA
 * images of the same size. Returns 0 if they are identical.
 */
static int image_diff(
    const unsigned char *a,
    const unsigned char *b,
    int width,
    int height,
    unsigned int *x0,
    unsigned int *y0,
    unsigned int *x1,
    unsigned int *y1)
{
    const size_t stride = (size_t)width * 4;

    int top = -1;
    int bottom = -1;
    int left = width;
    int right = 0;

    for (int y = 0; y < height; y++) {

        const unsigned char *ra = a + (size_t)y * stride;
        const unsigned char *rb = b + (size_t)y * stride;

        if (memcmp(ra, rb, stride) == 0)
            continue;

        if (top < 0)
            top = y;

        bottom = y;

        /* Only look further out than the box found so far. */
        int x = 0;

        while (x < left &&
            load32(ra + (size_t)x * 4) == load32(rb + (size_t)x * 4))
            x++;

        if (x < left)
            left = x;

        x = width - 1;

        while (x > right &&
            load32(ra + (size_t)x * 4) == load32(rb + (size_t)x * 4))
            x--;

        if (x > right)
            right = x;
    }

    if (top < 0)
        return 0;

    *x0 = (unsigned int)left;
    *y0 = (unsigned int)top;
    *x1 = (unsigned int)right;
    *y1 = (unsigned int)bottom;

    return 1;
}

/*
 * Range [*lo, *hi) of destination pixels along one axis that read any of
 * the source pixels s0..s1 (inclusive). Returns 0 if there are none.
 */
static int axis_dirty(
    const struct axis_map *m,
    unsigned int s0,
    unsigned int s1,
    unsigned int *lo,
    unsigned int *hi)
{
    unsigned int a = 0;
    unsigned int b = m->n;

    while (a < m->n && m->i1[a] < s0)
        a++;

    while (b > a && m->i0[b - 1] > s1)
        b--;

    *lo = a;
    *hi = b;

    return a < b;
}


/*
 * Sleep while remaining responsive to termination signals.
 */
static int sleep_ms(int milliseconds)
{
    struct timespec req = {
        .tv_sec = milliseconds / 1000,
        .tv_nsec = (long)(milliseconds % 1000) * 1000000L
    };

    while (!stop_requested && nanosleep(&req, &req) < 0)
        ;

    return stop_requested ? -1 : 0;
}

static int64_t now_ms(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);

    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}


#define FB_DEVICE "/dev/fb0"

/* Virtual terminal used by the splash. */
#define SPLASH_VT 3

/* How long to wait for the framebuffer to come back after a driver handover. */
#define REOPEN_TIMEOUT_MS 30000

/*
 * Framebuffer state.
 *
 * Writes go through pwrite() instead of mmap(): when the kernel replaces
 * the firmware framebuffer (efifb/simpledrm) with the GPU driver's one
 * (amdgpu, i915...), a mapping of the old device becomes invalid, while a
 * write on the old file descriptor simply fails and can be recovered from.
 */
struct display {
    int fd;
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;
    uint32_t *buffer;

    struct scaler scaler;

    /*
     * Set while the RAM buffer may not reflect what is on screen (freshly
     * (re)opened framebuffer): the next draw must render and send everything.
     */
    int full_redraw;

    /* Handover seen with plashen.noreopen: no longer drawing. */
    int abandoned;
};

/*
 * Directory descriptor for /dev, opened at startup.
 *
 * We are started from the initramfs. After switch_root our root directory is
 * still the (now emptied) initramfs, so the path "/dev/fb0" no longer exists
 * for us, even though the real /dev - the same devtmpfs, moved to the new
 * root - keeps getting the new GPU driver's framebuffer. A descriptor opened
 * before the switch keeps pointing at the real one.
 */
static int dev_dir_fd = -1;

/* errno of the last failed open()/ioctl() in display_open(), for the log. */
static int open_errno = 0;

static void display_close(struct display *d)
{
    if (d->fd >= 0)
        close(d->fd);

    d->fd = -1;

    free(d->buffer);
    d->buffer = NULL;

    scaler_free(&d->scaler);
}

static int display_open(struct display *d)
{
    d->fd = -1;
    d->buffer = NULL;

    if (dev_dir_fd >= 0)
        d->fd = openat(dev_dir_fd, "fb0", O_RDWR | O_CLOEXEC);

    if (d->fd < 0)
        d->fd = open(FB_DEVICE, O_RDWR | O_CLOEXEC);

    if (d->fd < 0) {
        open_errno = errno;
        return -1;
    }

    if (ioctl(d->fd, FBIOGET_FSCREENINFO, &d->fix) < 0 ||
        ioctl(d->fd, FBIOGET_VSCREENINFO, &d->var) < 0) {
        open_errno = errno;
    display_close(d);
    return -1;
        }

        const struct fb_var_screeninfo *var = &d->var;
        const struct fb_fix_screeninfo *fix = &d->fix;

        if (var->bits_per_pixel != 32 ||
            fix->visual != FB_VISUAL_TRUECOLOR ||
            var->red.length != 8 ||
            var->green.length != 8 ||
            var->blue.length != 8 ||
            var->xres == 0 ||
            var->yres == 0) {

            fprintf(stderr, "Unsupported framebuffer format\n");
        display_close(d);
        return -1;
            }

            size_t required =
            (size_t)(var->yoffset + var->yres) * fix->line_length;

            if (required > fix->smem_len ||
                fix->line_length < (var->xoffset + var->xres) * 4ULL) {

                fprintf(stderr, "Invalid framebuffer dimensions\n");
            display_close(d);
            return -1;
                }

                size_t pixel_count = (size_t)var->xres * var->yres;

                if (pixel_count / var->xres != var->yres ||
                    pixel_count > SIZE_MAX / sizeof(uint32_t)) {

                    fprintf(stderr, "Backbuffer size overflow\n");
                display_close(d);
                return -1;
                    }

                    d->buffer = calloc(pixel_count, sizeof(uint32_t));

                    if (!d->buffer) {
                        perror("Framebuffer backbuffer allocation");
                        display_close(d);
                        return -1;
                    }

                    d->full_redraw = 1;

                    return 0;
}

/*
 * Reopen the framebuffer, waiting for it to reappear if needed.
 * Returns 0 on success, -1 on timeout or when a stop was requested.
 */
static int display_reopen(struct display *d, int timeout_ms)
{
    display_close(d);

    for (int waited = 0; !stop_requested; waited += 100) {
        if (display_open(d) == 0) {
            fprintf(stderr, "Framebuffer reopened after %d ms\n", waited);
            return 0;
        }

        if (waited >= timeout_ms) {
            fprintf(
                stderr,
                "Framebuffer did not come back: %s\n",
                strerror(open_errno)
            );
            break;
        }

        if (sleep_ms(100) < 0)
            break;
    }

    return -1;
}

/*
 * Cheap check that the framebuffer we hold is still the live one.
 *
 * Once the kernel replaces the firmware framebuffer, every call on the old
 * descriptor fails (ENODEV). This ioctl cannot fail on a live framebuffer
 * (display_open() already relies on it), so a failure means a handover.
 */
static int display_alive(const struct display *d)
{
    struct fb_var_screeninfo var;

    if (d->fd < 0)
        return 0;

    if (ioctl(d->fd, FBIOGET_VSCREENINFO, &var) == 0)
        return 1;

    return errno == EINTR;
}

static int write_all(int fd, const void *data, size_t size, off_t offset)
{
    const uint8_t *p = data;

    while (size > 0) {
        ssize_t n = pwrite(fd, p, size, offset);

        if (n < 0) {
            if (errno == EINTR)
                continue;

            return -1;
        }

        if (n == 0)
            return -1;

        p += n;
        size -= (size_t)n;
        offset += n;
    }

    return 0;
}

/*
 * Copy a rectangle of the RAM buffer (screen coordinates, end exclusive)
 * to the framebuffer.
 */
static int present_rect(
    struct display *d,
    unsigned int x0,
    unsigned int y0,
    unsigned int x1,
    unsigned int y1)
{
    const struct fb_fix_screeninfo *fix = &d->fix;
    const struct fb_var_screeninfo *var = &d->var;

    size_t row_size = (size_t)var->xres * sizeof(uint32_t);

    if (x0 >= x1 || y0 >= y1)
        return 0;

    /* A wide rectangle is cheaper to send as whole rows. */
    if ((uint64_t)(x1 - x0) * 2 >= var->xres) {
        x0 = 0;
        x1 = var->xres;
    }

    /* Fast path: whole rows of a contiguous framebuffer, one single write. */
    if (x0 == 0 && x1 == var->xres &&
        var->xoffset == 0 && fix->line_length == row_size) {

        return write_all(
            d->fd,
            d->buffer + (size_t)y0 * var->xres,
                         row_size * (y1 - y0),
                         (off_t)(y0 + var->yoffset) * fix->line_length
        );
        }

        for (unsigned int y = y0; y < y1; y++) {
            off_t offset =
            (off_t)(y + var->yoffset) * fix->line_length +
            (off_t)(x0 + var->xoffset) * sizeof(uint32_t);

            if (write_all(
                d->fd,
                d->buffer + (size_t)y * var->xres + x0,
                          (size_t)(x1 - x0) * sizeof(uint32_t),
                          offset) < 0)
                return -1;
        }

        return 0;
}

/*
 * Copy the completed RAM buffer to the framebuffer.
 */
static int present_frame(struct display *d)
{
    return present_rect(d, 0, 0, d->var.xres, d->var.yres);
}

/*
 * Called when the framebuffer is gone. Reopens it, or with plashen.noreopen
 * gives it up for good. Returns 0 on success, -1 if it could not be recovered.
 */
static int display_recover(struct display *d)
{
    if (opt_noreopen) {
        display_close(d);
        d->abandoned = 1;
        fprintf(stderr, "plashen: framebuffer lost, not reopening (noreopen)\n");
        return 0;
    }

    return display_reopen(d, REOPEN_TIMEOUT_MS);
}

/*
 * Draw an image; if the framebuffer disappeared (driver handover),
 * reopen it and try again. Returns 0 on success (or when stopping).
 *
 * If prev is not NULL it must be the image that was drawn last. Then only
 * the area that differs from it is rendered and sent, which is what makes
 * animations cheap when most of the picture does not change.
 */
static int draw_frame(
    struct display *d,
    const unsigned char *image,
    int width,
    int height,
    const unsigned char *prev)
{
    for (int attempt = 0; attempt < 3 && !stop_requested; attempt++) {

        if (d->abandoned)
            return 0;

        int rebuilt = scaler_prepare(&d->scaler, &d->var, width, height);

        if (rebuilt < 0)
            return -1;

        if (rebuilt)
            d->full_redraw = 1;

        const struct scaler *s = &d->scaler;
        const struct fb_var_screeninfo *var = &d->var;

        /* Area to send, in screen coordinates, end exclusive. */
        unsigned int x0;
        unsigned int y0;
        unsigned int x1;
        unsigned int y1;

        if (d->full_redraw || !prev) {

            memset(
                d->buffer,
                0,
                (size_t)var->xres * var->yres * sizeof(uint32_t)
            );

            render_rect(d->buffer, var, s, image, 0, s->draw_w, 0, s->draw_h);

            x0 = 0;
            y0 = 0;
            x1 = var->xres;
            y1 = var->yres;

        } else {

            unsigned int sx0, sy0, sx1, sy1;
            unsigned int dx0, dx1, dy0, dy1;

            if (!image_diff(prev, image, width, height,
                &sx0, &sy0, &sx1, &sy1))
                return 0;

            if (!axis_dirty(&s->xm, sx0, sx1, &dx0, &dx1) ||
                !axis_dirty(&s->ym, sy0, sy1, &dy0, &dy1))
                return 0;

            render_rect(d->buffer, var, s, image, dx0, dx1, dy0, dy1);

            x0 = s->start_x + dx0;
            x1 = s->start_x + dx1;
            y0 = s->start_y + dy0;
            y1 = s->start_y + dy1;
        }

        if (present_rect(d, x0, y0, x1, y1) == 0) {
            d->full_redraw = 0;
            return 0;
        }

        fprintf(
            stderr,
            "Framebuffer write failed (%s), reopening\n",
                strerror(errno)
        );

        if (display_recover(d) < 0)
            break;
    }

    return stop_requested ? 0 : -1;
}

/* Draw a complete image, without any assumption about the screen content. */
static int draw_image(
    struct display *d,
    const unsigned char *image,
    int width,
    int height)
{
    return draw_frame(d, image, width, height, NULL);
}

/*
 * Wait until the given time, re-sending the whole RAM buffer to the
 * framebuffer once per FULL_REFRESH_MS and checking every PROBE_MS that the
 * framebuffer has not been replaced. shown is the image that is on screen.
 * Returns -1 if the display could not be recovered.
 */
static int wait_until(
    struct display *d,
    int64_t deadline,
    const unsigned char *shown,
    int width,
    int height,
    int64_t *last_refresh)
{
    for (;;) {
        int64_t now = now_ms();

        if (!d->abandoned && !opt_static && !display_alive(d)) {
            fprintf(stderr, "Framebuffer lost, reopening\n");

            if (display_recover(d) < 0)
                return stop_requested ? 0 : -1;

            /* The new framebuffer is empty: draw everything again. */
            if (!d->abandoned && draw_image(d, shown, width, height) < 0)
                return -1;

            now = now_ms();
            *last_refresh = now;
        }

        if (!d->abandoned && !opt_static &&
            now - *last_refresh >= FULL_REFRESH_MS) {
            *last_refresh = now;

            if (present_frame(d) < 0 &&
                draw_image(d, shown, width, height) < 0)
                return -1;
        }

        if (stop_requested || now >= deadline)
            return 0;

        int64_t wake = *last_refresh + FULL_REFRESH_MS;

        if (wake > deadline)
            wake = deadline;

        if (wake > now + PROBE_MS)
            wake = now + PROBE_MS;

        /* Nothing to probe or refresh: sleep until the deadline. */
        if (d->abandoned || opt_static)
            wake = deadline < now + 1000 ? deadline : now + 1000;

        if (sleep_ms((int)(wake - now)) < 0)
            return 0;
    }
}

/*
 * Decode and display an animated WebP.
 *
 * Every frame is drawn; none is ever skipped. Frames are paced by the clock
 * while the machine keeps up. If it cannot (slow CPU, or the boot taking the
 * CPU for a while) the animation simply plays slower, and after a stall it
 * carries on from where it was instead of jumping ahead or rushing through
 * the missed frames.
 */
static int show_webp(
    const char *path,
    struct display *display)
{
    int result = -1;
    uint8_t *data = NULL;
    uint8_t *shown = NULL;
    WebPAnimDecoder *decoder = NULL;

    FILE *file = fopen(path, "rb");

    if (!file) {
        perror("Cannot open WebP");
        return -1;
    }

    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return -1;
    }

    long file_size = ftell(file);

    if (file_size <= 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        fprintf(stderr, "Invalid WebP file\n");
        return -1;
    }

    data = malloc((size_t)file_size);

    if (!data) {
        fclose(file);
        perror("WebP allocation");
        return -1;
    }

    if (fread(data, 1, (size_t)file_size, file) !=
        (size_t)file_size) {

        fclose(file);
    free(data);

    fprintf(stderr, "Cannot read WebP file\n");
    return -1;
        }

        fclose(file);

        WebPData webp_data = {
            .bytes = data,
            .size = (size_t)file_size
        };

        WebPAnimDecoderOptions options;

        if (!WebPAnimDecoderOptionsInit(&options)) {
            fprintf(stderr, "WebP decoder initialization failed\n");
            goto out;
        }

        options.color_mode = MODE_RGBA;

        decoder = WebPAnimDecoderNew(&webp_data, &options);

        if (!decoder) {
            fprintf(stderr, "Cannot decode animated WebP\n");
            goto out;
        }

        WebPAnimInfo info;

        if (!WebPAnimDecoderGetInfo(decoder, &info)) {
            fprintf(stderr, "Cannot read WebP information\n");
            goto out;
        }

        printf(
            "WebP animation: %u x %u, %u frames\n",
            info.canvas_width,
            info.canvas_height,
            info.frame_count
        );

        const int width = (int)info.canvas_width;
        const int height = (int)info.canvas_height;
        const size_t canvas_bytes = (size_t)width * height * 4;

        /* Copy of the canvas that was drawn last. */
        shown = malloc(canvas_bytes);

        if (!shown) {
            perror("WebP canvas allocation");
            goto out;
        }

        int have_shown = 0;
        int passes = 0;

        int64_t last_refresh = now_ms();
        int64_t pass_start = last_refresh;

        while (!stop_requested) {
            int previous_timestamp = 0;
            int frames_played = 0;

            const int64_t pass_wall_start = now_ms();

            /* End of the last frame, in ms from the start of the pass. */
            int64_t pass_end = 0;

            while (!stop_requested &&
                WebPAnimDecoderHasMoreFrames(decoder)) {

                uint8_t *frame = NULL;
            int timestamp = 0;

            if (!WebPAnimDecoderGetNext(
                decoder, &frame, &timestamp)) {

                fprintf(stderr, "WebP frame decoding failed\n");
            goto out;
                }

                int delay = timestamp - previous_timestamp;
                previous_timestamp = timestamp;

                if (delay < 1)
                    delay = 1;

                pass_end += delay;
                frames_played++;

                const int64_t deadline = pass_start + pass_end;

                if (draw_frame(
                    display,
                    frame,
                    width,
                    height,
                    have_shown ? shown : NULL) < 0) {

                    fprintf(stderr, "Cannot draw WebP frame\n");
                goto out;
                    }

                    memcpy(shown, frame, canvas_bytes);
                    have_shown = 1;

                    /* plashen.static: first frame only, then leave the screen alone. */
                    if (opt_static) {
                        while (sleep_ms(1000) == 0)
                            ;

                        result = 0;
                        goto out;
                    }

                    /*
                     * Running late by a few frames is caught up by not sleeping.
                     * Anything beyond that is not: the clock is moved forward, so
                     * the animation slows down instead of fast-forwarding.
                     */
                    const int64_t late = now_ms() - deadline;

                    if (late > MAX_LAG_MS)
                        pass_start += late;

                if (wait_until(
                    display, deadline, shown, width, height,
                    &last_refresh) < 0) {

                    fprintf(stderr, "Cannot refresh WebP frame\n");
                goto out;
                    }
                }

                if (stop_requested)
                    break;

            if (frames_played == 0) {
                fprintf(stderr, "WebP animation contains no frames\n");
                goto out;
            }

            passes++;

            if (passes <= 10)
                fprintf(
                    stderr,
                    "plashen: animation pass %d done in %ld ms (nominal %ld ms)\n",
                        passes,
                        (long)(now_ms() - pass_wall_start),
                        (long)pass_end
                );

            WebPAnimDecoderReset(decoder);

            /* Keep the loop period exact, unless we are far behind. */
            int64_t next_start = pass_start + pass_end;
            int64_t now = now_ms();

            pass_start = now - next_start > MAX_LAG_MS ? now : next_start;
        }

        result = 0;

        out:

        free(shown);

        if (decoder)
            WebPAnimDecoderDelete(decoder);

    free(data);

    return result;
}

/*
 * Virtual terminal handling.
 *
 * The splash switches to its own VT so the console does not show through.
 * The VT that was active before is remembered and made active again on exit:
 * otherwise the system keeps running with VT3 in the foreground while the
 * display manager / compositor session lives on another VT, which is not
 * the VT the rest of the system (greetd, seatd/logind, Sway) expects.
 */
static int vt_active(int tty_fd)
{
    struct vt_stat st;

    if (ioctl(tty_fd, VT_GETSTATE, &st) < 0)
        return -1;

    return st.v_active;
}

/* Give the console back: text mode first, then the previous VT. */
static void console_restore(
    int tty_fd,
    int kd_mode_changed,
    int original_kd_mode,
    int previous_vt)
{
    if (tty_fd < 0)
        return;

    if (kd_mode_changed)
        ioctl(tty_fd, KDSETMODE, original_kd_mode);

    /*
     * Only go back if nobody else has moved to another VT in the meantime
     * (a display manager that already took over must not be yanked away).
     */
    if (previous_vt > 0 && previous_vt != SPLASH_VT &&
        vt_active(tty_fd) == SPLASH_VT)
        ioctl(tty_fd, VT_ACTIVATE, previous_vt);
}

int main(int argc, char **argv)
{
    int tty_fd = -1;

    int original_kd_mode = KD_TEXT;
    int kd_mode_changed = 0;
    int previous_vt = -1;

    struct display display = { .fd = -1, .buffer = NULL };

    unsigned char *image = NULL;

    if (argc != 2) {
        fprintf(
            stderr,
            "Usage: %s image.png|image.webp\n",
            argv[0]
        );

        return EXIT_FAILURE;
    }

    /* Messages must reach the log even if we get killed. */
    setvbuf(stdout, NULL, _IOLBF, 0);

    parse_cmdline();

    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));

    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);

    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGALRM, &sa, NULL);

    if (setpriority(PRIO_PROCESS, 0, SPLASH_NICE) < 0)
        perror("setpriority");

    /* Shut down cleanly (restoring the console) after the timeout. */
    alarm(SPLASH_TIMEOUT_SECONDS);

    dev_dir_fd = open("/dev", O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    /* O_NOCTTY: never become the controlling terminal of this VT. */
    tty_fd = open("/dev/tty3", O_RDWR | O_NOCTTY | O_CLOEXEC);

    if (tty_fd < 0) {
        perror("Cannot open TTY");
        goto error;
    }

    if (ioctl(tty_fd, KDGETMODE, &original_kd_mode) < 0) {
        perror("KDGETMODE");
        goto error;
    }

    if (display_open(&display) < 0) {
        fprintf(stderr, "Cannot open framebuffer\n");
        goto error;
    }

    if (!opt_nokd) {
        if (ioctl(tty_fd, KDSETMODE, KD_GRAPHICS) < 0) {
            perror("KDSETMODE");
            goto error;
        }

        kd_mode_changed = 1;
    }

    /* Show the (graphics mode) splash VT, remembering where we came from. */
    previous_vt = opt_novt ? -1 : vt_active(tty_fd);

    if (!opt_novt && previous_vt != SPLASH_VT &&
        ioctl(tty_fd, VT_ACTIVATE, SPLASH_VT) < 0)
        perror("VT_ACTIVATE");

    const char *extension = strrchr(argv[1], '.');

    if (extension && strcasecmp(extension, ".webp") == 0) {

        if (show_webp(argv[1], &display) < 0)
            goto error;

    } else {

        int width;
        int height;
        int channels;

        image = stbi_load(argv[1], &width, &height, &channels, 4);

        if (!image) {
            fprintf(stderr, "Cannot load image: %s\n", argv[1]);
            goto error;
        }

        if (draw_image(&display, image, width, height) < 0)
            goto error;

        /*
         * Keep the image on screen until stopped. It is re-presented every
         * second and the framebuffer is probed continuously, so it survives
         * a framebuffer handover during boot.
         */
        int64_t last_refresh = now_ms();

        if (wait_until(
            &display, INT64_MAX, image, width, height,
            &last_refresh) < 0)
            goto error;
    }

    if (dev_dir_fd >= 0)
        close(dev_dir_fd);

    fprintf(stderr, "plashen: exiting, last signal: %d\n", (int)last_signal);

    console_restore(tty_fd, kd_mode_changed, original_kd_mode, previous_vt);
    kd_mode_changed = 0;

    display_close(&display);

    close(tty_fd);
    tty_fd = -1;

    if (image)
        stbi_image_free(image);

    return EXIT_SUCCESS;

    error:

    console_restore(tty_fd, kd_mode_changed, original_kd_mode, previous_vt);

    display_close(&display);

    if (tty_fd >= 0)
        close(tty_fd);

    if (image)
        stbi_image_free(image);

    return EXIT_FAILURE;
}
