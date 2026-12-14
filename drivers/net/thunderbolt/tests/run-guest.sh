#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Build in temporary directories. Only the serial-only KVM guest loads modules.
set -euo pipefail
umask 022
cd "$(dirname "$0")/.."

run_guest() (
    local kernel=$1 image output version dir
    [[ $kernel =~ ^7\.0\.0-[0-9]+-generic$ ]]
    image=$(mktemp -d /var/tmp/tb-guest.XXXXXX)
    trap 'rm -rf -- "$image"' EXIT
    chgrp kvm "$image"
    chmod 0750 "$image"
    install -m 0640 -g kvm "/boot/vmlinuz-$kernel" "$image/vmlinuz"
    mkdir -p "$image"/root/{bin,proc,sys,dev} "$image"/{module,check}
    cp Makefile "$image/module/"
    cp tests/{Makefile,exercise.c,gro_check.c} "$image/check/"
    for dir in "$image/module" "$image/check"; do
        cp main.c trace.c trace.h "$dir/"
        make -C "/lib/modules/$kernel/build" M="$dir" CC=x86_64-linux-gnu-gcc W=1 modules
    done
    install -m 0755 /bin/busybox "$image/root/bin/busybox"
    install -m 0755 tests/guest-init "$image/root/init"
    zstd -q -d "$(modinfo -k "$kernel" -n thunderbolt)" -o "$image/root/thunderbolt.ko"
    install -m 0644 "$image/module/thunderbolt_net.ko" "$image/root/candidate.ko"
    install -m 0644 "$image/check/"{gro_check,pool_check}.ko "$image/root/"
    version=$(modinfo -F srcversion "$image/root/candidate.ko")
    (
        cd "$image/root"
        find . -print0 | cpio -0 --quiet -o -H newc -F "$image/initrd"
    )
    output=$(timeout 40 setpriv --reuid=nobody --regid=kvm --clear-groups --no-new-privs \
        qemu-system-x86_64 -accel kvm -cpu host -smp 1 -m 512M \
        -nodefaults -nic none -display none -serial stdio -no-reboot \
        -kernel "$image/vmlinuz" -initrd "$image/initrd" \
        -append 'console=ttyS0 quiet panic=1 panic_on_warn=1 tb_gro_smoke' | tr -d '\r') || {
            echo "$output" | tail -30
            exit 1
        }
    echo "$output" | tail -80
    grep -Fxq "GUEST_PASS $kernel" <<< "$output"
    test "$(grep -Fxc "LOADED candidate $version" <<< "$output")" = 2
)

if (( $# == 0 )); then
    set -- "$(uname -r)"
fi
for kernel in "$@"; do
    run_guest "$kernel"
done
