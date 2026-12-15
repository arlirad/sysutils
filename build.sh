#!/bin/sh
# Build the Astia-specific system utilities against the Astia sysroot.
#
# The layout and incremental keys mirror utils/coreutils/build.sh: one program
# per src/*.c, statically linked through libc.so and the Astia crt0.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
sysroot=${ASTIA_SYSROOT:-/tmp/astia-zsh-build/sysroot}
crt0=${1:-${ASTIA_CRT0:-/tmp/astia-zsh-build/astia/image/crt0.o}}
clang=${CLANG:-clang}
arch=${ASTIA_ARCH:-x86_64}
case "$arch" in
    x86_64)
        target=${ASTIA_TARGET:-x86_64-unknown-elf}
        arch_flags=-mno-red-zone
        builtins_name=libclang_rt.builtins-x86_64.a
        link_flags=
        ;;
    aarch64)
        target=${ASTIA_TARGET:-aarch64-unknown-elf}
        arch_flags="-mno-outline-atomics -mstrict-align"
        builtins_name=libclang_rt.builtins-aarch64.a
        link_flags=-fuse-ld=lld
        ;;
    *)
        echo "sysutils: unknown ASTIA_ARCH '$arch'" >&2
        exit 1
        ;;
esac
clang_path=$(command -v "$clang")
resource_dir=$($clang --target=$target -print-resource-dir)
builtins=$(find "$resource_dir" -name "$builtins_name" -print -quit 2>/dev/null || true)
if [ -z "$builtins" ] && [ "$arch" = aarch64 ]; then
    builtins=$(aarch64-linux-gnu-gcc -print-libgcc-file-name)
fi
out=${SYSUTILS_BUILD:-$root/build}

# The account tools talk to authd over D-Bus; a sysroot without libdbus
# builds the rest of the toolset.
dbus_library=
if [ -f "$sysroot/lib/libdbus-1.so.3" ]; then
    dbus_library=$sysroot/lib/libdbus-1.so.3
fi
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)}

if [ ! -f "$sysroot/lib/libastia_libc.a" ]; then
    echo "Astia sysroot missing: $sysroot/lib/libastia_libc.a" >&2
    exit 1
fi
if [ ! -f "$crt0" ]; then
    echo "Astia crt0 missing: $crt0" >&2
    exit 1
fi

mkdir -p "$out/obj" "$out/bin" "$out/.keys"
source_manifest=$out/.keys/sources
next_source_manifest=$source_manifest.$$
for source in "$root"/src/*.c; do
    basename "$source" .c
done | sort -u >"$next_source_manifest"
if [ -f "$source_manifest" ]; then
    while IFS= read -r managed_name; do
        if ! grep -Fqx "$managed_name" "$next_source_manifest"; then
            rm -f "$out/bin/$managed_name" "$out/obj/$managed_name.o" \
                "$out/obj/$managed_name.o.key" "$out/.keys/$managed_name" \
                "$out/bin/$managed_name.key"
        fi
        rm -f "$out/bin/$managed_name.key"
    done <"$source_manifest"
fi
while IFS= read -r managed_name; do
    rm -f "$out/bin/$managed_name.key"
done <"$next_source_manifest"
mv "$next_source_manifest" "$source_manifest"

compile_flags() {
    "$clang" --target="$target" -ffreestanding -fno-builtin -fPIE \
        -fno-stack-protector -fno-asynchronous-unwind-tables $arch_flags \
        -nostdinc -isystem "$resource_dir/include" -isystem "$sysroot/lib/include" -isystem "$sysroot/include" \
        -I"$sysroot/lib/include/dbus-1.0" "$@"
}

toolchain_revision=$(
    {
        sha256sum "$root/build.sh" \ "$clang_path"
        "$clang" --version
        printf '%s\n' "$target" "$resource_dir" "$sysroot"
    } | sha256sum | awk '{print $1}'
)

for source in "$root"/src/*.c; do
    name=$(basename "$source" .c)
    case "$name" in
    useradd|usermod|userdel)
        [ -n "$dbus_library" ] || continue
        ;;
    esac
    object_key=$(
        {
            sha256sum "$source" "$root/src/common.h" \
                "$sysroot/lib/libastia_libc.a" "$sysroot/lib/libc.so"
            printf '%s\n' "$toolchain_revision"
        } | sha256sum | awk '{print $1}'
    )
    if [ ! -f "$out/obj/$name.o" ] ||
        [ ! -f "$out/obj/$name.o.key" ] ||
        [ "$(cat "$out/obj/$name.o.key")" != "$object_key" ]; then
        compile_flags -I"$root/src" -c "$source" -o "$out/obj/$name.o"
        printf '%s\n' "$object_key" >"$out/obj/$name.o.key"
    fi
    link_key=$(
        {
            sha256sum "$out/obj/$name.o" "$crt0" \
                "$sysroot/lib/libastia_libc.a" "$sysroot/lib/libc.so" \
                "$sysroot/lib/libastiautils.so" $dbus_library \
                "$builtins"
            printf '%s\n' "$toolchain_revision"
        } | sha256sum | awk '{print $1}'
    )
    if [ ! -f "$out/bin/$name" ] ||
        [ ! -f "$out/.keys/$name" ] ||
        [ "$(cat "$out/.keys/$name")" != "$link_key" ]; then
        compile_flags $link_flags -nostdlib -Wl,-Bdynamic -Wl,-pie -Wl,-e,_start \
            -Wl,--allow-shlib-undefined \
            -Wl,--dynamic-linker=/lib/ld.astia.so -Wl,-rpath-link,"$sysroot/lib" \
            -o "$out/bin/$name" "$crt0" "$out/obj/$name.o" \
            $dbus_library \
            "$sysroot/lib/libastiautils.so" "$sysroot/lib/libc.so" "$builtins"
        printf '%s\n' "$link_key" >"$out/.keys/$name"
    fi
done

printf 'built Astia sysutils:'
for binary in "$out"/bin/*; do printf ' %s' "$(basename "$binary")"; done
printf '\n'

# The UKI stub is data, not a program.  A packaging build that carries one
# stages it where ukify expects to find it on the installed system.
if [ -n "${ASTIA_UKI_STUB:-}" ]; then
    if [ ! -f "$ASTIA_UKI_STUB" ]; then
        echo "sysutils: UKI stub missing: $ASTIA_UKI_STUB" >&2
        exit 1
    fi

    mkdir -p "$out/lib/astia"
    cp "$ASTIA_UKI_STUB" "$out/lib/astia/uki-stub.efi"
fi

# The default tool configurations are data too; packaging installs them
# under /etc so the tools have inputs on an installed system.
mkdir -p "$out/etc"
for config in "$root"/etc/*.yaml; do
    cp "$config" "$out/etc/$(basename "$config")"
done
