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
#include <sys/mman.h>
#include <linux/fb.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <dirent.h>
#include <sys/stat.h>

#include <webp/decode.h>
#include <webp/demux.h>

static volatile sig_atomic_t stop_requested = 0;

/*
 * File descriptor of the VT used by the splash, or -1.
 * Used to detect that the user switched away from it.
 */
static int splash_tty_fd = -1;

static void handle_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}


/*
 * Bilinear interpolation of one RGBA channel.
 *
 * RGB values are premultiplied by alpha before interpolation
 * to avoid unwanted dark fringes around transparent pixels.
 */
static inline uint32_t bilinear_channel(
    const unsigned char *p00,
    const unsigned char *p10,
    const unsigned char *p01,
    const unsigned char *p11,
    unsigned int channel,
    unsigned int fx,
    unsigned int fy)
{
    uint32_t c00 = (uint32_t)p00[channel] * p00[3];
    uint32_t c10 = (uint32_t)p10[channel] * p10[3];
    uint32_t c01 = (uint32_t)p01[channel] * p01[3];
    uint32_t c11 = (uint32_t)p11[channel] * p11[3];

    uint64_t top =
    (uint64_t)c00 * (256 - fx) +
    (uint64_t)c10 * fx;

    uint64_t bottom =
    (uint64_t)c01 * (256 - fx) +
    (uint64_t)c11 * fx;

    uint64_t value =
    top * (256 - fy) +
    bottom * fy;

    const uint64_t denominator = 255ULL * 65536ULL;

    return (uint32_t)(
        (value + denominator / 2) / denominator
    );
}

/*
 * Render an image into an intermediate RAM buffer
 * using bilinear interpolation.
 */
static void render_image(
    uint32_t *buffer,
    const struct fb_var_screeninfo *var,
    const unsigned char *image,
    int width,
    int height)
{
    memset(
        buffer,
        0,
        (size_t)var->xres * var->yres * sizeof(uint32_t)
    );

    if (width <= 0 || height <= 0)
        return;

    unsigned int draw_width;
    unsigned int draw_height;

    /* Preserve the original aspect ratio. */
    if ((uint64_t)var->xres * height <=
        (uint64_t)var->yres * width) {

        draw_width = var->xres;
    draw_height =
    (uint64_t)height * var->xres / width;

        } else {

            draw_height = var->yres;
            draw_width =
            (uint64_t)width * var->yres / height;
        }

        if (draw_width == 0)
            draw_width = 1;

    if (draw_height == 0)
        draw_height = 1;

    unsigned int start_x = (var->xres - draw_width) / 2;
    unsigned int start_y = (var->yres - draw_height) / 2;

    int64_t max_src_x = ((int64_t)width - 1) * 65536;
    int64_t max_src_y = ((int64_t)height - 1) * 65536;

    for (unsigned int y = 0; y < draw_height; y++) {

        /* Map destination pixel center to source coordinates. */
        uint64_t y_num = ((uint64_t)y * 2 + 1) * height;

        int64_t src_y =
        (int64_t)((y_num * 32768ULL) / draw_height) -
        32768;

        if (src_y < 0)
            src_y = 0;

        if (src_y > max_src_y)
            src_y = max_src_y;

        unsigned int y0 = (unsigned int)(src_y >> 16);
        unsigned int y1 = y0 + 1 < (unsigned int)height
        ? y0 + 1
        : y0;

        unsigned int fy = (unsigned int)((src_y >> 8) & 0xff);

        for (unsigned int x = 0; x < draw_width; x++) {

            uint64_t x_num = ((uint64_t)x * 2 + 1) * width;

            int64_t src_x =
            (int64_t)((x_num * 32768ULL) / draw_width) -
            32768;

            if (src_x < 0)
                src_x = 0;

            if (src_x > max_src_x)
                src_x = max_src_x;

            unsigned int x0 = (unsigned int)(src_x >> 16);
            unsigned int x1 = x0 + 1 < (unsigned int)width
            ? x0 + 1
            : x0;

            unsigned int fx = (unsigned int)((src_x >> 8) & 0xff);

            const unsigned char *p00 =
            image + ((size_t)y0 * width + x0) * 4;

            const unsigned char *p10 =
            image + ((size_t)y0 * width + x1) * 4;

            const unsigned char *p01 =
            image + ((size_t)y1 * width + x0) * 4;

            const unsigned char *p11 =
            image + ((size_t)y1 * width + x1) * 4;

            uint32_t red = bilinear_channel(
                p00, p10, p01, p11, 0, fx, fy
            );

            uint32_t green = bilinear_channel(
                p00, p10, p01, p11, 1, fx, fy
            );

            uint32_t blue = bilinear_channel(
                p00, p10, p01, p11, 2, fx, fy
            );

            uint32_t pixel =
            (red << var->red.offset) |
            (green << var->green.offset) |
            (blue << var->blue.offset);

            buffer[
                (size_t)(start_y + y) * var->xres +
                start_x + x
            ] = pixel;
        }
    }
}


/*
 * Copy the completed RAM buffer to the framebuffer.
 */
static void present_frame(
    uint8_t *fb,
    const struct fb_fix_screeninfo *fix,
    const struct fb_var_screeninfo *var,
    const uint32_t *buffer)
{
    size_t row_size = (size_t)var->xres * sizeof(uint32_t);

    for (unsigned int y = 0; y < var->yres; y++) {
        uint8_t *destination =
        fb +
        (size_t)(y + var->yoffset) * fix->line_length +
        (size_t)var->xoffset * sizeof(uint32_t);

        const uint32_t *source =
        buffer + (size_t)y * var->xres;

        memcpy(destination, source, row_size);
    }
}

static void draw_image(
    uint32_t *buffer,
    uint8_t *fb,
    const struct fb_fix_screeninfo *fix,
    const struct fb_var_screeninfo *var,
    const unsigned char *image,
    int width,
    int height)
{
    render_image(buffer, var, image, width, height);
    present_frame(fb, fix, var, buffer);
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

/*
 * Calculate elapsed milliseconds between two timestamps.
 */
static long elapsed_ms(
    const struct timespec *start,
    const struct timespec *end)
{
    return
    (end->tv_sec - start->tv_sec) * 1000L +
    (end->tv_nsec - start->tv_nsec) / 1000000L;
}

/*
 * Boot-finished detection.
 *
 * The splash ends by itself when a login session becomes available:
 * any display manager, or a getty running on the login VT.
 * A hard timeout guarantees the console is never hidden forever.
 */
#define BOOT_TIMEOUT_SECS      120
#define BOOT_CHECK_INTERVAL_MS 250
#define BOOT_VT_GRACE_MS       2000

/* VT shown by the splash and VT handed back to the user. */
#define SPLASH_VT 3
#define LOGIN_VT  1

/* Getty name must have this tty among its arguments. */
#define LOGIN_TTY "tty1"

/*
 * Display managers, matched as a prefix of the process name
 * (argv[0] basename). Prefix matching covers variants such as
 * "lxdm-binary" or greeter helper processes.
 */
static const char *const login_dm_names[] = {
    "sddm", "lightdm", "greetd", "gdm", "lxdm",
    "slim", "xdm", "nodm", "lemurs", "ly", NULL
};

/*
 * Getty implementations, also prefix matched, but only counted
 * when they actually run on the login VT.
 */
static const char *const login_getty_names[] = {
    "agetty", "getty", "mingetty", NULL
};

static const char *basename_of(const char *path)
{
    const char *slash = strrchr(path, '/');

    return slash ? slash + 1 : path;
}

/*
 * Check one /proc/<pid>/cmdline buffer
 * (arguments are NUL separated).
 */
static int cmdline_is_login(
    const char *buf,
    ssize_t length,
    const char **matched)
{
    const char *argv0 = NULL;
    const char *p = buf;
    const char *end = buf + length;

    int has_login_tty = 0;

    while (p < end) {

        size_t len = strnlen(p, (size_t)(end - p));

        if (len == 0) {
            p++;
            continue;
        }

        if (!argv0)
            argv0 = p;

        if (len == strlen(LOGIN_TTY) &&
            strncmp(p, LOGIN_TTY, len) == 0) {

            has_login_tty = 1;
        }

        p += len;

        if (p < end)
            p++; /* skip the NUL separator */
    }

    if (!argv0)
        return 0;

    const char *name = basename_of(argv0);
    size_t i;

    for (i = 0; login_dm_names[i]; i++) {
        if (strncmp(name, login_dm_names[i],
            strlen(login_dm_names[i])) == 0) {

            *matched = login_dm_names[i];
            return 1;
        }
    }

    if (has_login_tty) {
        for (i = 0; login_getty_names[i]; i++) {
            if (strncmp(name, login_getty_names[i],
                strlen(login_getty_names[i])) == 0) {

                *matched = login_getty_names[i];
                return 1;
            }
        }
    }

    return 0;
}

/*
 * Scan /proc for a display manager or for a getty on the login VT.
 */
static int login_process_running(const char **matched)
{
    DIR *dir = opendir("/proc");

    if (!dir)
        return 0;

    struct dirent *entry;
    int found = 0;

    while (!found && (entry = readdir(dir)) != NULL) {

        if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
            continue;

        char path[272];
        char cmdline[4096];

        snprintf(path, sizeof(path),
            "/proc/%s/cmdline", entry->d_name);

        int fd = open(path, O_RDONLY);

        if (fd < 0)
            continue;

        ssize_t length = read(fd, cmdline, sizeof(cmdline));

        close(fd);

        if (length <= 0)
            continue;

        found = cmdline_is_login(cmdline, length, matched);
    }

    closedir(dir);

    return found;
}

/*
 * Tell the restarted run script not to paint the splash again.
 * /run is tmpfs, so the marker never survives a reboot.
 */
static void write_boot_done_marker(void)
{
    mkdir("/run/plashen", 0755);

    int fd = open(
        "/run/plashen/boot-done",
        O_WRONLY | O_CREAT | O_CLOEXEC,
        0644
    );

    if (fd >= 0)
        close(fd);
}

/*
 * Hand the console back to the login VT, but only if the user
 * is still looking at the splash VT.
 */
static void release_console(int tty_fd)
{
    struct vt_stat state;

    if (ioctl(tty_fd, VT_GETSTATE, &state) < 0)
        return;

    if ((int)state.v_active != SPLASH_VT)
        return;

    ioctl(tty_fd, VT_ACTIVATE, LOGIN_VT);
}

/*
 * Throttled boot-finished check, safe to call from the frame loops.
 */
static int boot_done(void)
{
    static long next_check_ms = 0;
    static long deadline_ms = 0;
    static long started_ms = 0;
    static int decided = 0;

    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);

    long now_ms =
    now.tv_sec * 1000L + now.tv_nsec / 1000000L;

    if (started_ms == 0)
        started_ms = now_ms;

    if (deadline_ms == 0)
        deadline_ms = now_ms + BOOT_TIMEOUT_SECS * 1000L;

    if (now_ms < next_check_ms)
        return decided;

    next_check_ms = now_ms + BOOT_CHECK_INTERVAL_MS;

    if (now_ms >= deadline_ms) {
        fprintf(stderr, "plashen: boot timeout reached\n");

        write_boot_done_marker();

        decided = 1;
        return 1;
    }

    /*
     * The user switched to another VT: keep the console there
     * and stop animating an invisible splash.
     */
    if (splash_tty_fd >= 0 &&
        now_ms - started_ms > BOOT_VT_GRACE_MS) {

        struct vt_stat state;

        if (ioctl(splash_tty_fd, VT_GETSTATE, &state) == 0 &&
            (int)state.v_active != SPLASH_VT) {

            fprintf(stderr,
                "plashen: console switched away from the splash VT\n");

            write_boot_done_marker();

            decided = 1;
            return 1;
        }
    }

    const char *matched = NULL;

    if (login_process_running(&matched)) {
        fprintf(
            stderr,
            "plashen: login session detected via '%s'\n",
            matched
        );

        write_boot_done_marker();

        decided = 1;
        return 1;
    }

    return decided;
}

/*
 * Decode and display an animated WebP.
 */
static int show_webp(
    const char *path,
    uint8_t *fb,
    const struct fb_fix_screeninfo *fix,
    const struct fb_var_screeninfo *var,
    uint32_t *buffer)
{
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

    uint8_t *data = malloc((size_t)file_size);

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
            free(data);
            fprintf(stderr, "WebP decoder initialization failed\n");
            return -1;
        }

        options.color_mode = MODE_RGBA;

        WebPAnimDecoder *decoder =
        WebPAnimDecoderNew(&webp_data, &options);

        if (!decoder) {
            free(data);
            fprintf(stderr, "Cannot decode animated WebP\n");
            return -1;
        }

        WebPAnimInfo info;

        if (!WebPAnimDecoderGetInfo(decoder, &info)) {
            WebPAnimDecoderDelete(decoder);
            free(data);

            fprintf(stderr, "Cannot read WebP information\n");
            return -1;
        }

        printf(
            "WebP animation: %u x %u, %u frames\n",
            info.canvas_width,
            info.canvas_height,
            info.frame_count
        );

        while (!stop_requested && !boot_done()) {
            int previous_timestamp = 0;
            int frames_played = 0;

            while (!stop_requested && !boot_done() &&
                WebPAnimDecoderHasMoreFrames(decoder)) {

                struct timespec frame_start;
            struct timespec frame_end;

            clock_gettime(CLOCK_MONOTONIC, &frame_start);

            uint8_t *frame = NULL;
            int timestamp = 0;

            if (!WebPAnimDecoderGetNext(
                decoder, &frame, &timestamp)) {

                fprintf(stderr, "WebP frame decoding failed\n");
            WebPAnimDecoderDelete(decoder);
            free(data);
            return -1;
                }

                draw_image(
                    buffer,
                    fb,
                    fix,
                    var,
                    frame,
                    (int)info.canvas_width,
                           (int)info.canvas_height
                );

                int delay = timestamp - previous_timestamp;
                previous_timestamp = timestamp;

                frames_played++;

                if (delay < 1)
                    delay = 1;

                clock_gettime(CLOCK_MONOTONIC, &frame_end);

                long elapsed =
                elapsed_ms(&frame_start, &frame_end);

                int remaining = delay - (int)elapsed;

                if (remaining > 0 && sleep_ms(remaining) < 0)
                    break;
                }

                if (stop_requested)
                    break;

            if (frames_played == 0) {
                fprintf(stderr, "WebP animation contains no frames\n");
                WebPAnimDecoderDelete(decoder);
                free(data);
                return -1;
            }

            WebPAnimDecoderReset(decoder);
        }

        WebPAnimDecoderDelete(decoder);
        free(data);

        return 0;
}

int main(int argc, char **argv)
{
    int tty_fd = -1;
    int fb_fd = -1;

    int original_kd_mode = KD_TEXT;
    int kd_mode_changed = 0;

    uint8_t *fb = MAP_FAILED;
    uint32_t *backbuffer = NULL;

    unsigned char *image = NULL;

    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;

    if (argc != 2) {
        fprintf(
            stderr,
            "Usage: %s image.png|image.webp\n",
            argv[0]
        );

        return EXIT_FAILURE;
    }

    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));

    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);

    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    tty_fd = open("/dev/tty3", O_RDWR | O_CLOEXEC);

    splash_tty_fd = tty_fd;

    if (tty_fd < 0) {
        perror("Cannot open TTY");
        goto error;
    }

    if (ioctl(tty_fd, KDGETMODE, &original_kd_mode) < 0) {
        perror("KDGETMODE");
        goto error;
    }

    fb_fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);

    if (fb_fd < 0) {
        perror("Cannot open framebuffer");
        goto error;
    }

    if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &fix) < 0 ||
        ioctl(fb_fd, FBIOGET_VSCREENINFO, &var) < 0) {

        perror("Framebuffer ioctl");
    goto error;
        }

        if (var.bits_per_pixel != 32 ||
            fix.visual != FB_VISUAL_TRUECOLOR ||
            var.red.length != 8 ||
            var.green.length != 8 ||
            var.blue.length != 8) {

            fprintf(stderr, "Unsupported framebuffer format\n");
        goto error;
            }

            size_t required =
            (size_t)(var.yoffset + var.yres) * fix.line_length;

            if (required > fix.smem_len ||
                fix.line_length < (var.xoffset + var.xres) * 4ULL) {

                fprintf(stderr, "Invalid framebuffer dimensions\n");
            goto error;
                }

                size_t pixel_count =
                (size_t)var.xres * var.yres;

                if (var.xres != 0 &&
                    pixel_count / var.xres != var.yres) {

                    fprintf(stderr, "Invalid backbuffer dimensions\n");
                goto error;
                    }

                    if (pixel_count > SIZE_MAX / sizeof(uint32_t)) {
                        fprintf(stderr, "Backbuffer size overflow\n");
                        goto error;
                    }

                    fb = mmap(
                        NULL,
                        fix.smem_len,
                        PROT_READ | PROT_WRITE,
                        MAP_SHARED,
                        fb_fd,
                        0
                    );

                    if (fb == MAP_FAILED) {
                        perror("Framebuffer mmap");
                        goto error;
                    }

                    backbuffer = calloc(pixel_count, sizeof(uint32_t));

                    if (!backbuffer) {
                        perror("Framebuffer backbuffer allocation");
                        goto error;
                    }

                    if (ioctl(tty_fd, KDSETMODE, KD_GRAPHICS) < 0) {
                        perror("KDSETMODE");
                        goto error;
                    }

                    kd_mode_changed = 1;

                    const char *extension = strrchr(argv[1], '.');

                    if (extension && strcasecmp(extension, ".webp") == 0) {

                        if (show_webp(
                            argv[1],
                            fb,
                            &fix,
                            &var,
                            backbuffer) < 0) {

                            goto error;
                            }

                    } else {

                        int width;
                        int height;
                        int channels;

                        image = stbi_load(
                            argv[1],
                            &width,
                            &height,
                            &channels,
                            4
                        );

                        if (!image) {
                            fprintf(
                                stderr,
                                "Cannot load image: %s\n",
                                argv[1]
                            );

                            goto error;
                        }

                        draw_image(
                            backbuffer,
                            fb,
                            &fix,
                            &var,
                            image,
                            width,
                            height
                        );

                        while (!stop_requested && !boot_done())
                            sleep(1);
                    }

                    ioctl(tty_fd, KDSETMODE, original_kd_mode);
                    kd_mode_changed = 0;

                    release_console(tty_fd);

                    munmap(fb, fix.smem_len);
                    fb = MAP_FAILED;

                    close(fb_fd);
                    fb_fd = -1;

                    close(tty_fd);
                    tty_fd = -1;

                    free(backbuffer);
                    backbuffer = NULL;

                    if (image)
                        stbi_image_free(image);

    return EXIT_SUCCESS;

    error:

    if (kd_mode_changed)
        ioctl(tty_fd, KDSETMODE, original_kd_mode);

    if (fb != MAP_FAILED)
        munmap(fb, fix.smem_len);

    if (fb_fd >= 0)
        close(fb_fd);

    if (tty_fd >= 0)
        close(tty_fd);

    free(backbuffer);

    if (image)
        stbi_image_free(image);

    return EXIT_FAILURE;
}
