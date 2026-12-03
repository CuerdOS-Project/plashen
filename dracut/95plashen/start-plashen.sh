#!/bin/sh

log() {
    echo "<6>plashen: $*" > /dev/kmsg
}

# Permitir desactivar Plashen desde la línea de comandos de Limine.
read -r cmdline < /proc/cmdline

case " $cmdline " in
    *" nosplash "*)
        log "Plashen disabled using nosplash"
        return 0
        ;;
esac

(
    i=0
    fb_name=""
    fb_bpp=""

    # Esperar hasta 30 segundos a que aparezca un framebuffer compatible.
    while [ "$i" -lt 300 ]; do
        if [ -c /dev/fb0 ] && [ -r /sys/class/graphics/fb0/name ]; then
            fb_name=$(cat /sys/class/graphics/fb0/name 2>/dev/null)
            fb_bpp=$(cat /sys/class/graphics/fb0/bits_per_pixel 2>/dev/null)

            if [ -n "$fb_name" ] && [ "$fb_bpp" = "32" ]; then
                break
            fi
        fi

        sleep 0.1
        i=$((i + 1))
    done

    # No se encontró un framebuffer adecuado.
    [ -n "$fb_name" ] && [ "$fb_bpp" = "32" ] || exit 0

    # Activar la VT utilizada por Plashen.
    /usr/sbin/chvt 3 >/dev/null 2>&1 || true

    # Iniciar el splash.
    (
        /usr/bin/plashen /usr/share/plashen/splash.webp \
            >/run/plashen.log 2>&1
        echo "plashen: process exit status $?" >>/run/plashen.log
    ) &

    echo $! >/run/plashen.pid

) </dev/null >/dev/null 2>&1 &

return 0
