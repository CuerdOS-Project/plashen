#!/bin/sh

i=0
fb_name=""

while [ "$i" -lt 50 ]; do
    fb_name=$(cat /sys/class/graphics/fb0/name 2>/dev/null)

    case "$fb_name" in
        *drmfb*) break ;;
    esac

    sleep 0.1
    i=$((i + 1))
done

case "$fb_name" in
    *drmfb*) ;;
    *) return 0 ;;
esac

/usr/sbin/chvt 3 || return 0

/usr/bin/plashen /usr/share/plashen/splash.webp \
    >/dev/null 2>&1 &

return 0
