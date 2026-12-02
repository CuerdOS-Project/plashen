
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

static volatile sig_atomic_t stop_requested = 0;

static void handle_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void put_pixel(
    uint8_t *fb,
    const struct fb_fix_screeninfo *fix,
    const struct fb_var_screeninfo *var,
    unsigned int x,
    unsigned int y,
    unsigned char r,
    unsigned char g,
    unsigned char b)
{
    size_t offset =
    (size_t)(y + var->yoffset) * fix->line_length +
    (size_t)(x + var->xoffset) * 4;

    uint32_t pixel =
    ((uint32_t)r << var->red.offset) |
    ((uint32_t)g << var->green.offset) |
    ((uint32_t)b << var->blue.offset);

    memcpy(fb + offset, &pixel, sizeof(pixel));
}

static void clear_screen(
    uint8_t *fb,
    const struct fb_fix_screeninfo *fix,
    const struct fb_var_screeninfo *var)
{
    for (unsigned int y = 0; y < var->yres; y++) {
        memset(
            fb + (size_t)(y + var->yoffset) * fix->line_length
            + (size_t)var->xoffset * 4,
               0,
               (size_t)var->xres * 4
        );
    }
}

static void draw_image(
    uint8_t *fb,
    const struct fb_fix_screeninfo *fix,
    const struct fb_var_screeninfo *var,
    const unsigned char *image,
    int width,
    int height)
{
    double scale_x = (double)var->xres / width;
    double scale_y = (double)var->yres / height;
    double scale = scale_x < scale_y ? scale_x : scale_y;

    unsigned int draw_width = (unsigned int)(width * scale);
    unsigned int draw_height = (unsigned int)(height * scale);

    unsigned int start_x = (var->xres - draw_width) / 2;
    unsigned int start_y = (var->yres - draw_height) / 2;

    clear_screen(fb, fix, var);

    for (unsigned int y = 0; y < draw_height; y++) {
        unsigned int sy = (unsigned int)((double)y / scale);

        for (unsigned int x = 0; x < draw_width; x++) {
            unsigned int sx = (unsigned int)((double)x / scale);

            const unsigned char *p =
            image + ((size_t)sy * width + sx) * 4;

            unsigned char r = p[0] * p[3] / 255;
            unsigned char g = p[1] * p[3] / 255;
            unsigned char b = p[2] * p[3] / 255;

            put_pixel(
                fb, fix, var,
                start_x + x, start_y + y,
                r, g, b
            );
        }
    }
}

static int sleep_ms(int milliseconds)
{
    struct timespec req = {
        .tv_sec = milliseconds / 1000,
        .tv_nsec = (long)(milliseconds % 1000) * 1000000L
    };

    while (!stop_requested &&
        nanosleep(&req, &req) < 0) {
        continue;
        }

        return stop_requested ? -1 : 0;
}

static int show_webp(
    const char *path,
    uint8_t *fb,
    const struct fb_fix_screeninfo *fix,
    const struct fb_var_screeninfo *var)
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
                uint8_t *frame = NULL;
            int timestamp = 0;

            if (!WebPAnimDecoderGetNext(
                decoder, &frame, &timestamp)) {
                break;
                }

                draw_image(
                    fb, fix, var,
                    frame,
                    (int)info.canvas_width,
                           (int)info.canvas_height
                );

            int delay = timestamp - previous_timestamp;
            previous_timestamp = timestamp;

            frames_played++;

            if (delay < 1) {
                delay = 1;
            }

            if (sleep_ms(delay) < 0) {
                break;
            }
                }

                if (frames_played == 0) {
                    break;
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
    unsigned char *image = NULL;

    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;

    if (argc != 2) {
        fprintf(stderr, "Usage: %s image.png|image.webp\n", argv[0]);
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

                if (ioctl(tty_fd, KDSETMODE, KD_GRAPHICS) < 0) {
                    perror("KDSETMODE");
                    goto error;
                }

                kd_mode_changed = 1;

                const char *extension = strrchr(argv[1], '.');

                if (extension && strcasecmp(extension, ".webp") == 0) {
                    if (show_webp(argv[1], fb, &fix, &var) < 0)
                        goto error;
                } else {
                    int width, height, channels;

                    image = stbi_load(argv[1], &width, &height, &channels, 4);

                    if (!image) {
                        fprintf(stderr, "Cannot load image: %s\n", argv[1]);
                        goto error;
                    }

                    draw_image(
                        fb, &fix, &var,
                        image, width, height
                    );

                    while (!stop_requested)
                        sleep(1);
                }

                ioctl(tty_fd, KDSETMODE, original_kd_mode);
                kd_mode_changed = 0;

                munmap(fb, fix.smem_len);
                close(fb_fd);
                close(tty_fd);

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

    if (image)
        stbi_image_free(image);

    return EXIT_FAILURE;
}
