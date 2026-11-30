#!/bin/sh
# Boot eth/rtl8139/ip/udp with QEMU user networking, run dhcpcd once against
# the slirp DHCP server, and check the lease, default route and resolver file.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
build=${DHCPCD_BUILD:-${TMPDIR:-/tmp}/astia-dhcpcd-test}
sysroot=${ASTIA_SYSROOT:-/tmp/astia-zsh-build/sysroot}
crt0=${ASTIA_CRT0:-/tmp/astia-zsh-build/astia/image/crt0.o}
kernel=${ASTIA_KERNEL:-$build/kernel/src/astiakrn_runtime}
base=${ASTIA_INITRD:-$build/kernel/tests/fixtures/boot_initrd.cpio}
qemu=${QEMU:-qemu-system-x86_64}
clang=${CLANG:-clang}
target=x86_64-unknown-elf
resource=$($clang --target=$target -print-resource-dir)
builtins=$resource/lib/linux/libclang_rt.builtins-x86_64.a

if [ -n "${ASTIA_TEST_BUILD:-}" ]; then
    artifact_build=$ASTIA_TEST_BUILD
else
    artifact_build=$build
    if [ ! -f "$artifact_build/CMakeCache.txt" ]; then
        cmake -S "$root" -B "$artifact_build" -DARCH=x86_64 -DPLATFORM=virt \
            -DBOOT=virt -DASTIA_RUNTIME_SKIP_LIFECYCLE=ON -DASTIA_BUILD_TESTS=ON
    fi
    cmake --build "$artifact_build" --target astiakrn_runtime astia_boot_initrd
    kernel=$artifact_build/kernel/src/astiakrn_runtime
    base=$artifact_build/kernel/tests/fixtures/boot_initrd.cpio
fi

for required in "$kernel" "$base" "$sysroot/lib/libastia_libc.a"; do
    test -f "$required" || {
        echo "dhcpcd smoke input missing: $required" >&2
        exit 1
    }
done
test -f "$crt0" || {
    echo "dhcpcd smoke crt0 missing: $crt0" >&2
    exit 1
}

cmake --build "$artifact_build" --target eth_module rtl8139_module ip_module udp_module

eth_module=$artifact_build/modules/eth/eth.km
rtl_module=$artifact_build/modules/rtl8139/rtl8139.km
ip_module=$artifact_build/modules/ip/ip.km
udp_module=$artifact_build/modules/udp/udp.km

for module in "$eth_module" "$rtl_module" "$ip_module" "$udp_module"; do
    test -f "$module" || {
        echo "dhcpcd smoke module missing: $module" >&2
        exit 1
    }
done

rm -rf "$build/root"
mkdir -p "$build/root/mod" "$build/root/bin" "$build/root/sbin" "$build/root/etc" \
    "$build/output"

ASTIA_SYSROOT="$sysroot" ASTIA_CRT0="$crt0" SYSUTILS_BUILD="$build/output" \
    "$root/utils/sysutils/build.sh"

common="--target=$target -ffreestanding -fno-builtin -fno-pic -fno-pie \
    -fno-stack-protector -fno-asynchronous-unwind-tables -mno-red-zone"
# shellcheck disable=SC2086
$clang $common -nostdinc -isystem "$resource/include" -isystem "$sysroot/include" \
    -c "$root/utils/sysutils/tests/dhcp_init.c" -o "$build/dhcp_init.o"
# shellcheck disable=SC2086
$clang $common -nostdlib -nostartfiles -nodefaultlibs -static -Wl,-no-pie \
    -Wl,-e,_start -Wl,-Ttext-segment=0x40000000 -o "$build/dhcp_init" \
    "$crt0" "$build/dhcp_init.o" "$sysroot/lib/libastia_libc.a" "$builtins"
# shellcheck disable=SC2086
$clang $common -nostdinc -isystem "$resource/include" -isystem "$sysroot/include" \
    -c "$root/utils/sysutils/tests/ok_init.c" -o "$build/ok_init.o"
# shellcheck disable=SC2086
$clang $common -nostdlib -nostartfiles -nodefaultlibs -static -Wl,-no-pie \
    -Wl,-e,_start -Wl,-Ttext-segment=0x40000000 -o "$build/ok_init" \
    "$crt0" "$build/ok_init.o" "$sysroot/lib/libastia_libc.a" "$builtins"

(cd "$build/root" && cpio -idmu --quiet --no-absolute-filenames) <"$base"
cp "$eth_module" "$build/root/mod/eth.km"
cp "$rtl_module" "$build/root/mod/rtl8139.km"
cp "$ip_module" "$build/root/mod/ip.km"
cp "$udp_module" "$build/root/mod/udp.km"
cp "$build/output/bin/"* "$build/root/bin/"
cp "$build/dhcp_init" "$build/root/sbin/init"
cp "$build/ok_init" "$build/root/bin/init_libc"
mkdir -p "$build/root/etc"
printf 'interfaces:\n  eth0:\n    auto: yes\n' >"$build/root/etc/dhcpcd.yaml"
(cd "$build/root" && find . -print | cpio -o --format=newc --quiet) >"$build/initrd.cpio"

initrd=$("$root/toolchain/compress-initrd.sh" "$build/initrd.cpio")

log=$build/qemu.log
set +e
timeout 260 "$qemu" -m 128M -kernel "$kernel" -initrd "$initrd" \
    -device rtl8139,netdev=net0 -netdev user,id=net0 \
    -serial "file:$log" \
    -display none \
    -monitor none \
    -device isa-debug-exit \
    -no-reboot
status=$?
set -e

cat "$log"

if [ "$status" -ne 1 ]; then
    echo "dhcpcd smoke: qemu status $status" >&2
    exit 1
fi

for pattern in "DHCP_SMOKE_OK" "dhcpcd: /etc/dhcpcd.yaml: 1 interface" \
    "leased 10[.]0[.]2[.]15/24" "inet:[[:space:]]+10[.]0[.]2[.]15/24" \
    "default via 10[.]0[.]2[.]2 dev eth0" "dhcpcd: dns 10[.]0[.]2[.]3"; do
    if ! grep -qE "$pattern" "$log"; then
        echo "dhcpcd smoke: missing output: $pattern" >&2
        exit 1
    fi
done

echo "dhcpcd smoke: PASS"
