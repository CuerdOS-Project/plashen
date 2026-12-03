#!/bin/bash

check() {
    return 0
}

depends() {
    echo drm
    return 0
}

install() {
    inst_binary /usr/bin/plashen
    inst_binary /usr/sbin/chvt
    inst_simple /usr/share/plashen/splash.webp

    inst_hook pre-pivot 90 "$moddir/start-plashen.sh"
}
