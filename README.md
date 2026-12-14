# sysutils

Astia-specific userspace tools that wrap kernel control surfaces. They are
intentionally separate from `coreutils`, which stays a portable POSIX-style
command set.

| Tool | Interface | Purpose |
| --- | --- | --- |
| `modls` | `modls` syscall | List published modules with their `slot:generation` token. |
| `modstat` | `modstat` syscall | Show one module snapshot, including dependencies. |
| `modopen` | `modopen` syscall | Load a kernel module image and print its token. |
| `modclose` | `modclose` syscall | Quiesce and unload a module. |
| `netctl` | `AF_NETLINK` | Show and configure network interfaces. |
| `mount` | `mount` syscall | Mount a filesystem on a directory. |
| `umount` | `umount` syscall | Unmount the filesystem on a directory. |
| `mkinitrd` | `/etc/mkinitrd.yaml` | Assemble an initial ramdisk from the files in the configuration. |
| `ukify` | `/etc/uki.yaml` | Assemble a UEFI kernel image from the kernel, initrd and command line. |

`modstat` and `modclose` accept either a module name or the stable
`slot:generation` token printed by `modls`/`modopen`. All module-management
tools require effective UID 0, matching the syscall contract; a non-root call
reports `Operation not permitted (error=EPERM)`. `netctl` permits read-only
dumps for any user and requires effective UID 0 for mutations.

Detailed command documentation:

- [`modopen`](../../docs/1/modopen.md)
- [`modls`](../../docs/1/modls.md)
- [`modclose`](../../docs/1/modclose.md)
- [`modstat`](../../docs/1/modstat.md)
- [`netctl`](../../docs/1/netctl.md)
- [`mount`](../../docs/1/mount.md)
- [`umount`](../../docs/1/umount.md)

Build and stage:

```sh
ASTIA_SYSROOT=<sysroot> ASTIA_CRT0=<crt0.o> utils/sysutils/build.sh
```

`mkinitrd` reads `/etc/mkinitrd.yaml`: `output` (the archive to write) and
`files` (a block list).  It writes the newc cpio format the kernel expects,
adds parent directories, walks directory entries recursively, and runs
`zstd`, `gzip` or `xz` for the matching output suffix.

`ukify` reads `/etc/uki.yaml`: `kernel` (required), `initrd`, `args` (a
block list of kernel arguments) and `output`.  It appends `.astia`,
`.initrd` and `.cmdline` to the EFI stub shipped at
`/usr/lib/astia/uki-stub.efi` (`UKIFY_STUB` overrides the stub path for tests
and packaging).  A packaging build that provides a stub can
pass `ASTIA_UKI_STUB=<stub.efi>` to `build.sh`; it is staged under
`lib/astia/uki-stub.efi` in the build output.  The default configuration is
staged under `etc/uki.yaml` and installed at `/etc/uki.yaml`.

The developer initrd build (`toolchain/run-zsh-qemu.sh`) runs this script and
installs the binaries in `/bin`, next to the coreutils and zsh.
