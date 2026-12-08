# UEFI examples

Programs for the `x86_64-uefi` and `aarch64-uefi` targets. [UEFI](../../docs/uefi.md)
is the reference.

```mermaid
flowchart LR
  H[hello.mettle] --> M[main, the console, the clock, a key with a timeout]
  S[sysinfo.mettle] --> T[firmware, memory, ACPI, disks and GPT, PCI, display]
  C[shell.mettle] --> F[a prompt with ls, cd, cat, mkdir, rm, run, mem]
  L[loader.mettle] --> K[kernel.mettle]
  L --> B[boot screen, then the handoff]
  K --> P[serial log and a painted memory map]
```

## Build and run one

```bash
mkdir -p esp/EFI/BOOT
mettle examples/uefi/sysinfo.mettle --target x86_64-uefi --emit-efi esp/EFI/BOOT/BOOTX64.EFI
qemu-system-x86_64 -cpu max -m 256 -serial stdio \
    -drive if=pflash,format=raw,readonly=on,file=edk2-x86_64-code.fd \
    -drive format=raw,file=fat:rw:esp
```

On AArch64:

```bash
mettle examples/uefi/sysinfo.mettle --target aarch64-uefi --emit-efi esp/EFI/BOOT/BOOTAA64.EFI
qemu-system-aarch64 -M virt -cpu cortex-a72 -m 512 -serial stdio -device ramfb \
    -bios edk2-aarch64-code.fd \
    -drive if=none,format=raw,file=fat:rw:esp,id=d -device virtio-blk-device,drive=d
```

## The loader and its kernel

```bash
mettle examples/uefi/kernel.mettle --target x86_64-none --image-base 0x2000000 --emit-elf esp/kernel.elf
mettle examples/uefi/loader.mettle --target x86_64-uefi --emit-efi esp/EFI/BOOT/BOOTX64.EFI
echo "console=serial" > esp/boot.cfg
```

For AArch64 the kernel's base is `0x48000000` and its target `aarch64-none`.
The loader reads `kernel.elf`, the first line of `boot.cfg` as the command
line, and `initrd.img` as a module when the file exists.

QEMU's `fat:rw:` drive fails on some directory changes made from inside the
machine. The shell example creates and removes directories, so give it a real
FAT disk image.
