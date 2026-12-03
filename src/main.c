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

#include <webp/decode.h>
#include <webp/demux.h>

/* Maximum time the splash may stay on screen before exiting by itself. */
#define SPLASH_TIMEOUT_SECONDS 60

static volatile sig_atomic_t stop_requested = 0;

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

        while (!stop_requested) {
            int previous_timestamp = 0;
            int frames_played = 0;

            while (!stop_requested &&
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
    sigaction(SIGALRM, &sa, NULL);

    /* Shut down cleanly (restoring the console) after the timeout. */
    alarm(SPLASH_TIMEOUT_SECONDS);

    tty_fd = open("/dev/tty3", O_RDWR | O_CLOEXEC);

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

                        while (!stop_requested)
                            sleep(1);
                    }

                    ioctl(tty_fd, KDSETMODE, original_kd_mode);
                    kd_mode_changed = 0;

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
