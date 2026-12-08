# UEFI

`--target x86_64-uefi` and `--target aarch64-uefi` build a program that UEFI
firmware starts: a tool for the firmware shell, a boot loader, or the first
stage of a kernel. `--emit-efi <file>` writes it.

## A program

```mettle
import "std/io";

fn main(argc: int32, argv: cstring*) -> int32 {
  println("Hello from UEFI, {argc} arguments.");
  return 0;
}
```

```bash
mettle hello.mettle --target x86_64-uefi --emit-efi esp/EFI/BOOT/BOOTX64.EFI
qemu-system-x86_64 -cpu max -nographic \
    -drive if=pflash,format=raw,readonly=on,file=edk2-x86_64-code.fd \
    -drive format=raw,file=fat:rw:esp
```

An AArch64 program is named `BOOTAA64.EFI`. On a real machine, copy the file
to `EFI/BOOT/` on a FAT32 USB stick and pick the stick in the boot menu.

This is the same source that builds for Windows and Linux. String
interpolation, `new`, `malloc`, `Result`, files, the clock and random numbers
all work, because a UEFI build links a runtime written in Mettle.

## The runtime

A UEFI build imports `std/rt/uefi` by itself. It holds the entry, the heap and
the C names the compiler and the standard library call.

```mermaid
flowchart TD
  F[Firmware] --> S["mettle_efi_start: turns AVX on (x86-64)"]
  S --> E["mettle_efi_enter: efi_init, checks the CPU"]
  E --> U["efi_main(image, system), if the program defines it"]
  E --> M["main(argc, argv), through std/rt/uefi_main"]
  M --> R[Return value becomes the EFI status]
```

- The entry stores the image handle and the system table in `efi_image` and
  `efi_system`, and turns the firmware's five minute watchdog off.
- x86-64 code uses AVX2. Firmware leaves AVX off, so the entry sets `CR4` and
  `XCR0` before any Mettle code runs. On a CPU with no AVX2 the program prints
  one line saying so and returns `EFI_UNSUPPORTED`.
- `main` returning 0 is `EFI_SUCCESS`. Any other value comes back with the
  error bit set and the value in the low bits.
- Arguments come from the firmware shell when it started the program, and
  from the image's load options otherwise, split on spaces with double quotes
  kept together.

### The heap

`malloc`, `calloc`, `realloc`, `free` and `new` use a heap the runtime owns.
It takes pages from the firmware one mebibyte at a time. Blocks up to 1024
bytes come from size classes, and larger ones from a list kept in address
order that joins neighbours when they are freed.

```text
efi_heap_reserve(bytes) -> bool     take pages now, before leaving boot services
efi_heap_add(base, bytes)           give the heap a region you own
efi_heap_reserved() -> uint64       bytes the heap holds
efi_heap_in_use() -> uint64         bytes handed out
```

These four need no import. After `efi_exit_boot_services` the heap keeps every
block it had and goes on allocating from the pages it already holds. It cannot
ask the firmware for more, so a request that does not fit returns null.
Reserve what the kernel's early code needs first, or hand the heap a region
from the memory map with `efi_heap_add`.

## The standard library

```mermaid
flowchart LR
  io[std/io] --> con[Console, or the sink you set]
  io --> fsp[Simple File System]
  file[std/file] --> fsp
  fs[std/fs] --> fsp
  time[std/time] --> rtc[Runtime clock]
  time --> ctr[CPU counter]
  random[std/random] --> rng[RNG protocol, then RDRAND or RNDR]
  env[std/env] --> args[Load options, and variables kept in memory]
  mem[std/mem] --> heap[Runtime heap]
```

`std/io`, `std/mem`, `std/file`, `std/fs`, `std/time`, `std/random`,
`std/env`, `std/conv`, `std/string`, `std/strbuf`, `std/collections`,
`std/arena`, `std/sort`, `std/math`, `std/path`, `std/hash` and `std/core`
build and run on both UEFI targets.

- `print` writes UTF-8 and the console receives UCS-2, with `\n` sent as a
  carriage return and a line feed.
- `fopen` takes `r`, `w`, `a` and their `+` forms. Paths use `/` or `\`, and
  are relative to the directory `fs_chdir` set, which starts as the root of
  the volume the program was loaded from.
- `read_line_stdin` reads a line from the keyboard with echo and backspace.
- `file_map` reads the range into memory, and `file_unmap` writes a shared
  writable mapping back. `file_lock` succeeds at once: one program runs at a
  time.
- `fs_symlink` and `fs_readlink` fail with `-FS_EINVAL`. FAT has no links.
- `time_mono_ns` reads the timestamp counter on x86-64 and the generic timer
  on AArch64. On x86-64 the first call takes ten milliseconds to measure the
  counter's rate.
- `random_u64` aborts on a machine with no RNG protocol and no CPU
  instruction. QEMU's `cortex-a72` is one: add `-device virtio-rng-pci`.

`std/thread`, `std/process`, `std/net` and `std/socket` call Windows and do
not link.

## Writing the entry yourself

A program that defines `efi_main` gets the firmware's two arguments. The
runtime has already called `efi_init`.

```mettle
import "std/uefi";

fn efi_main(image: uint64, system: EfiSystemTable*) -> uint64 {
  efi_println("firmware revision {system.firmware_revision:x}");
  return EFI_SUCCESS;
}
```

Every firmware table is a struct whose fields are function pointers, so any
call the wrappers do not cover is one line:
`efi_boot.stall(1000)`, `efi_runtime.get_time(&now, (EfiTimeCapabilities*)0)`.
Handles and events are `uint64`. A status is `uint64`, and the wrappers that
return a value leave the status of their last firmware call in `efi_status`.

## std/uefi

```text
efi_image, efi_system, efi_boot, efi_runtime, efi_status
efi_failed(status) -> bool            efi_status_name(status) -> string
efi_in_boot_services() -> bool        efi_panic(message)
efi_exit(status)                      efi_reset(kind)
efi_shutdown()                        efi_reboot()
```

### Console

```text
efi_print(text)                       efi_println(text)
efi_print_int(value)                  efi_print_hex(value)
efi_print_guid(guid)                  efi_print_wide(text)
efi_write(bytes, length)              efi_write_error(bytes, length)
efi_clear_screen()                    efi_set_colors(foreground, background)
efi_set_cursor(column, row)           efi_show_cursor(visible)
efi_console_columns() -> uint64       efi_console_rows() -> uint64
efi_console_mode_count() -> int64     efi_console_set_mode(mode)
efi_console_largest_mode()
efi_read_key() -> EfiInputKey         efi_poll_key(key) -> bool
efi_key_ready() -> bool               efi_wait_key(microseconds, key) -> bool
efi_read_line(buffer, capacity) -> string
efi_flush_keys()
```

`efi_console_sink` is a function pointer. When it is set, every `print` goes
to it and the firmware console is left alone. That is how output reaches a
serial port or the display after boot services are gone:
`efi_console_use_uart` and `efi_console_use_screen` set it.

### Text

```text
efi_wide(text, out, capacity) -> int64         UTF-8 to UCS-2
efi_wide_path(text, out, capacity) -> int64    the same, with / turned to \
efi_narrow(text, out, capacity) -> string      UCS-2 to UTF-8
efi_wide_length(text) -> int64
efi_utf8_next(bytes, length, at) -> uint32
```

### Events and timers

```text
efi_create_event(kind, tpl, notify, context) -> uint64
efi_create_timer(microseconds, periodic) -> uint64
efi_cancel_timer(event)               efi_close_event(event)
efi_signal_event(event)               efi_event_signaled(event) -> bool
efi_wait_event(event)                 efi_wait_any(events, count) -> int64
efi_stall(microseconds)
efi_raise_tpl(tpl) -> uint64          efi_restore_tpl(tpl)
efi_set_watchdog(seconds)             efi_monotonic_count() -> uint64
```

### Memory

```text
efi_allocate_pages(pages) -> uint64
efi_allocate_pages_as(kind, pages) -> uint64
efi_allocate_pages_at(address, pages, kind) -> bool
efi_allocate_pages_below(limit, pages, kind) -> uint64
efi_free_pages(address, pages)        efi_pages_for(bytes) -> uint64
efi_allocate(bytes) -> uint8*         efi_free(buffer)
efi_copy(to, from, bytes)             efi_fill(to, bytes, value)
efi_crc32(data, bytes) -> uint32
efi_memory_map(map) -> uint64         efi_memory_map_free(map)
efi_memory_descriptor(map, index) -> EfiMemoryDescriptor*
efi_memory_totals(map) -> EfiMemoryTotals
efi_memory_type_name(kind) -> string
efi_memory_usable_after_exit(kind) -> bool
efi_exit_boot_services(map) -> uint64
efi_set_virtual_address_map(map)
```

`efi_allocate` is the firmware's pool, for buffers the firmware frees or
keeps. Program data belongs in `malloc`.

`efi_exit_boot_services` reads the memory map, leaves boot services, and
tries again with a fresh map when the firmware changed it in between. After
it `efi_boot` is null, `efi_in_boot_services()` is false, and every wrapper
that needs boot services returns failure without calling the firmware.

### Protocols and tables

```text
efi_locate_protocol(guid) -> rawptr
efi_handle_protocol(handle, guid) -> rawptr
efi_handle_supports(handle, guid) -> bool
efi_locate_handles(guid, count) -> uint64*      free with efi_free
efi_handle_protocols(handle, count) -> EfiGuid**
efi_install_protocol(handle, guid, interface)
efi_uninstall_protocol(handle, guid, interface)
efi_connect_all()
efi_loaded_image() -> EfiLoadedImage*           efi_boot_device() -> uint64
efi_configuration_table(guid) -> rawptr
efi_install_configuration_table(guid, table)
efi_guid_equal(a, b) -> bool
efi_firmware_vendor(out, capacity) -> string    efi_firmware_revision()
efi_specification_major()                       efi_specification_minor()
efi_framebuffer() -> EfiFramebuffer
```

### Clock

```text
efi_get_time(time)                    efi_set_time(time)
efi_time_to_unix(time) -> int64       efi_unix_time() -> int64
```

## Files: std/uefi/file

```text
efi_boot_volume() -> EfiFile*         efi_volume(device) -> EfiFile*
efi_volumes(count) -> uint64*
efi_file_open(path, mode) -> EfiFile*
efi_file_open_at(directory, path, mode, attributes) -> EfiFile*
efi_file_create(path) -> EfiFile*     efi_file_close(file)
efi_file_read(file, buffer, bytes) -> int64
efi_file_write(file, buffer, bytes) -> int64
efi_file_seek(file, position)         efi_file_seek_end(file)
efi_file_tell(file) -> uint64         efi_file_size(file) -> int64
efi_file_truncate(file, bytes)        efi_file_flush(file)
efi_file_info(file, info)             efi_file_set_info(file, info)
efi_file_is_directory(file)           efi_file_delete(file)
efi_file_name(info, out, capacity) -> string
efi_directory_open(path)              efi_directory_next(directory, info)
efi_directory_rewind(directory)       efi_make_directory(path)
efi_file_exists(path)                 efi_remove(path)
efi_rename(path, name)
efi_read_file(path, length) -> uint8*           free with free
efi_read_all(file, length) -> uint8*
efi_read_text(path) -> string
efi_write_file(path, data, bytes)     efi_write_text(path, text)
efi_append_file(path, data, bytes)
efi_change_directory(path)            efi_working_path() -> string
efi_path_resolve(path, out, capacity) -> int64
efi_volume_info(root, info)           efi_volume_label(info, out, capacity)
```

The modes are `EFI_FILE_MODE_READ`, `EFI_FILE_MODE_WRITE` and
`EFI_FILE_MODE_CREATE`. `efi_read_file` ends the data with a zero byte, so a
text file can be used as a string as it is.

## The display: std/uefi/graphics

```mettle
import "std/uefi";
import "std/uefi/graphics";

fn efi_main(image: uint64, system: EfiSystemTable*) -> uint64 {
  efi_graphics_set_resolution(1280, 720);
  var fb: EfiFramebuffer = efi_framebuffer();
  var screen: EfiCanvas = efi_canvas(&fb);
  var font: EfiFont = efi_font_from_firmware();
  efi_clear(&screen, efi_color(&screen, 14, 15, 17));
  efi_draw_text(&screen, &font, 48, 48, "drawn by the program",
                efi_color(&screen, 214, 208, 196));
  efi_read_key();
  return EFI_SUCCESS;
}
```

```text
efi_graphics_mode_count()             efi_graphics_mode(index, out)
efi_graphics_current_mode()           efi_graphics_set_mode(index)
efi_graphics_find_mode(width, height) efi_graphics_largest_mode()
efi_graphics_set_resolution(width, height)
efi_blt_fill(red, green, blue, x, y, width, height)
efi_blt_draw(pixels, x, y, width, height)
efi_blt_read(pixels, x, y, width, height)

efi_canvas(framebuffer) -> EfiCanvas  efi_canvas_like(model, width, height)
efi_canvas_free(canvas)               efi_color(canvas, red, green, blue)
efi_pixel(canvas, x, y, color)        efi_pixel_at(canvas, x, y)
efi_clear(canvas, color)              efi_fill_rect(canvas, x, y, w, h, color)
efi_rect(canvas, x, y, w, h, color)   efi_line(canvas, x0, y0, x1, y1, color)
efi_blit(target, source, x, y)        efi_scroll(canvas, x, y, w, h, lines, fill)
efi_draw_bmp(canvas, data, length, x, y)
efi_encode_bmp(canvas, length) -> uint8*

efi_font_from_firmware() -> EfiFont   efi_font_from_psf(data, length)
efi_font_ready(font)                  efi_font_free(font)
efi_draw_glyph(canvas, font, x, y, point, foreground, background, opaque)
efi_draw_text(canvas, font, x, y, text, color) -> int64
efi_text_width(font, text)

efi_text_screen(canvas, font)         efi_text_screen_in(canvas, font, x, y, w, h)
efi_screen_clear(screen)              efi_screen_colors(screen, fg, bg)
efi_screen_move(screen, column, row)  efi_screen_put(screen, point)
efi_screen_write(screen, bytes, length)
efi_screen_print(screen, text)
efi_console_use_screen(screen)        efi_console_use_firmware()
```

A canvas is a pixel pointer, a size and the channel layout, so it draws on
the framebuffer or on memory from `efi_canvas_like`, and drawing clips at its
edges. The functions that take a canvas need no firmware call, which means
they work after boot services are gone.

A font is a table of one bit per pixel glyphs. `efi_font_from_firmware` asks
the firmware's HII font protocol for the printable ASCII glyphs and copies
them, so the copy outlives boot services. `efi_font_from_psf` reads a PSF1 or
PSF2 console font from memory, such as a file loaded from the disk. Firmware
with no HII font gives a font that is not ready, and text needs a PSF file.

A text screen is a terminal on a canvas: it wraps, scrolls, and handles
newline, carriage return, tab and backspace. `efi_console_use_screen` sends
`print` to it.

## Firmware tables: std/uefi/acpi and std/uefi/smbios

```text
efi_acpi_rsdp() -> EfiAcpiRsdp*       efi_acpi_valid(table) -> bool
efi_acpi_table_count()                efi_acpi_table(index) -> EfiAcpiHeader*
efi_acpi_find(signature)              efi_acpi_find_nth(signature, skip)
efi_acpi_is(table, signature)         efi_acpi_signature(table, out)
efi_acpi_dsdt()                       efi_acpi_checksum(data, length)
efi_madt()                            efi_madt_next(madt, entry)
efi_madt_local_apic_address(madt)     efi_madt_gic_cpu(entry, out)
efi_acpi_processor_count()
efi_acpi_ecam_count()                 efi_acpi_ecam(index, out)
efi_acpi_hpet_address()               efi_device_tree() -> rawptr

efi_smbios(out) -> bool               efi_smbios_next(smbios, current)
efi_smbios_find(smbios, kind)         efi_smbios_string(entry, number)
efi_smbios_field(entry, offset)
efi_smbios_manufacturer(smbios)       efi_smbios_product(smbios)
efi_smbios_serial(smbios)             efi_smbios_processor(smbios)
efi_smbios_firmware_vendor(smbios)    efi_smbios_firmware_version(smbios)
efi_smbios_firmware_date(smbios)      efi_smbios_memory_bytes(smbios)
```

`efi_madt_next(madt, 0)` gives the first interrupt controller entry, and each
call after gives the next. The ACPI and SMBIOS functions read memory the
firmware leaves in place, so a kernel can call them after the handoff.

## Variables: std/uefi/variable

```text
efi_variable_get(name, vendor, buffer, capacity, attributes) -> int64
efi_variable_read(name, vendor, length) -> uint8*
efi_variable_size(name, vendor)       efi_variable_exists(name, vendor)
efi_variable_set(name, vendor, attributes, data, bytes)
efi_variable_delete(name, vendor)
efi_variable_next(cursor)             efi_variable_name(cursor, out, capacity)
efi_variable_space(attributes, out)
efi_secure_boot() -> bool
efi_boot_order(out, capacity)         efi_set_boot_order(order, count)
efi_boot_current(value)               efi_boot_next(value)
efi_set_boot_next(value)              efi_boot_timeout(seconds)
efi_boot_option(number, out, length)  efi_load_option_parse(data, length, out)
efi_reboot_to_firmware()
```

`EFI_VARIABLE_BOOT` is a variable that survives a reboot.
`EFI_VARIABLE_VOLATILE_BOOT` is gone at the next reset.

## Devices

`std/uefi/device_path` walks, joins, builds and prints device paths.

```text
efi_path_of(handle)                   efi_path_of_image()
efi_path_next(node)                   efi_path_is_end(node)
efi_path_node_size(node)              efi_path_size(path)
efi_path_copy(path)                   efi_path_append(first, second)
efi_path_file_node(file)              efi_path_to_file(device, file)
efi_path_file_name(path, out, capacity)
efi_path_text(path, out, capacity)    efi_path_from_text(text)
efi_path_kind_name(node)              efi_path_device(path, protocol)
```

`std/uefi/block` reads and writes disks, and parses their partition tables.

```text
efi_block_devices(count)              efi_block_io(device)
efi_block_size(block)                 efi_block_count(block)
efi_block_bytes(block)                efi_block_is_partition(block)
efi_block_read(block, lba, count, buffer)
efi_block_write(block, lba, count, buffer)
efi_block_flush(block)
efi_disk_read(device, offset, bytes, buffer)
efi_disk_write(device, offset, bytes, buffer)
efi_gpt_read(block, header)           efi_gpt_entries(block, header)
efi_gpt_entry(header, table, index)   efi_gpt_entry_used(entry)
efi_gpt_entry_name(entry, out, capacity)
efi_mbr_read(block, out)
```

`efi_gpt_read` and `efi_gpt_entries` check both checksums. A buffer the
device's alignment rule refuses is copied through pages by `efi_block_read`
and `efi_block_write`.

`std/uefi/pci` lists PCI devices and reads their configuration space.

```text
efi_pci_handles(count)                efi_pci_device(handle, out)
efi_pci_find(vendor, device, out)     efi_pci_find_class(class, subclass, out)
efi_pci_read8 / read16 / read32(io, offset)
efi_pci_write8 / write16 / write32(io, offset, value)
efi_pci_bar(io, index)                efi_pci_bar_is_io(io, index)
efi_pci_mem_read32(io, bar, offset)   efi_pci_mem_write32(io, bar, offset, value)
efi_pci_class_name(class)
```

`std/uefi/input` adds the keyboard with its modifier keys, and pointers.

```text
efi_keyboard()                        efi_keyboard_read(keyboard, key)
efi_keyboard_poll(keyboard, key)      efi_keyboard_set_locks(keyboard, locks)
efi_key_shift(key)                    efi_key_control(key)
efi_key_alt(key)
efi_pointer()                         efi_pointer_poll(pointer, state)
efi_absolute_pointer()                efi_absolute_pointer_poll(pointer, state)
```

`std/uefi/serial` is the firmware's serial driver. `std/uefi/uart` writes to
the UART itself, so it works after boot services.

```text
efi_serial()                          efi_serial_ports(count)
efi_serial_configure(port, baud, data_bits, parity, stop_bits)
efi_serial_send(port, data, bytes)    efi_serial_receive(port, data, bytes)
efi_serial_print(port, text)          efi_serial_has_input(port)

efi_uart_find(out) -> bool            efi_uart_from_acpi(out)
efi_uart_probe_port(port, out)        efi_uart_setup(uart, baud_rate)
efi_uart_put(uart, byte)              efi_uart_write(uart, bytes, length)
efi_uart_print(uart, text)            efi_uart_ready(uart)
efi_uart_get(uart)                    efi_console_use_uart(uart)
```

`efi_uart_find` reads the ACPI SPCR table, which names a 16550 or a PL011 and
its address. A PC with no SPCR is probed at port `0x3F8`.

`std/uefi/rng` is the firmware's random number protocol, with the CPU's own
instruction behind it. `std/uefi/net` sends and receives Ethernet frames.

```text
efi_rng()                             efi_rng_algorithms(out, capacity)
efi_random_bytes(buffer, bytes)       efi_random_u64(out)

efi_network()                         efi_network_handles(count)
efi_network_open(network)             efi_network_close(network)
efi_network_address(network, out)     efi_network_link(network)
efi_network_send(network, destination, protocol, payload, bytes)
efi_network_send_raw(network, frame, bytes)
efi_network_receive(network, frame, capacity)
efi_network_wait(network, frame, capacity, microseconds)
```

## Processors: std/uefi/mp and std/uefi/cpu

```mettle
import "std/uefi";
import "std/uefi/mp";
import "std/uefi/cpu";

var lock: uint32 = 0;
var total: float64 = 0.0;

fn work(argument: rawptr) {
  efi_lock(&lock);
  total = total + 1.5;
  efi_unlock(&lock);
}

fn efi_main(image: uint64, system: EfiSystemTable*) -> uint64 {
  efi_run_on_all(work, (rawptr)0, false, 5000000);
  efi_println("{efi_processor_count()} processors, total {total}");
  return EFI_SUCCESS;
}
```

```text
efi_processor_count()                 efi_processor_enabled_count()
efi_processor_info(index, out)        efi_processor_current()
efi_run_on_all(procedure, argument, one_at_a_time, timeout_microseconds)
efi_run_on(index, procedure, argument, timeout_microseconds)
efi_processor_enable(index, enabled)

efi_ticks()                           efi_tick_rate()
efi_uptime_ns()                       efi_delay(microseconds)
efi_pause()                           efi_halt()
efi_halt_forever()                    efi_interrupts_off()
efi_interrupts_on()                   efi_hardware_random(out)
efi_lock(lock)                        efi_try_lock(lock)
efi_unlock(lock)                      efi_cpu_name()
```

`efi_run_on_all` runs the procedure on every processor but the one that
called it and returns when they are done. On x86-64 each processor turns AVX
on before it enters the procedure. The procedure may allocate: the heap takes
a lock. It must not call boot services, which the UEFI specification keeps to
the first processor.

`efi_delay` waits on the CPU counter and works after boot services.

`std/uefi/x86` has `efi_cpuid`, `efi_cpu_vendor`, `efi_cpu_brand`, port
input and output, the model specific registers and the control registers. It
builds for `x86_64-uefi` only.

## Other programs: std/uefi/image

```text
efi_run(path, options) -> uint64      load, pass options, start
efi_image_load(path) -> uint64        efi_image_load_from(device, path)
efi_image_load_memory(data, bytes)    efi_image_set_options(image, options)
efi_image_start(image) -> uint64      efi_image_unload(image)
efi_image_info(image)                 efi_load_options(out, capacity)
efi_image_base()                      efi_image_size()
efi_image_path(out, capacity)
```

`efi_run("tools/probe.efi", "probe.efi --fast")` starts another UEFI program
and returns the status it exited with.

## Loading a kernel: std/uefi/elf and std/boot/handoff

A loader reads an ELF kernel, fills a `BootInfo`, leaves boot services and
jumps.

```mettle
import "std/io";
import "std/uefi";
import "std/uefi/elf";
import "std/boot/handoff";

fn main() -> int32 {
  var kernel: EfiElfImage;
  if (!efi_elf_load_file("kernel.elf", &kernel)) {
    println("no kernel: {efi_status_name(efi_status)}");
    return 1;
  }
  var info: BootInfo* = (BootInfo*)efi_allocate_pages(1);
  efi_boot_info(info, &kernel);
  efi_boot_info_command_line(info, "console=serial");
  efi_boot_info_module(info, "initrd.img");
  efi_boot_info_heap(info, 4194304);
  efi_handoff(info, 65536);
  return 2;
}
```

The kernel is an ordinary freestanding image:

```mettle
import "std/boot/handoff";

fn _start(info: BootInfo*) {
  if (!boot_info_valid(info)) { return; }
  var usable: uint64 = boot_memory_usable_bytes(info);
  var pixels: uint32* = (uint32*)info.framebuffer_base;
  if (usable >= 16777216 && pixels != 0) {
    pixels[0] = 0x00FFFFFF;
  }
}
```

```bash
mettle kernel.mettle --target x86_64-none --image-base 0x2000000 --emit-elf esp/kernel.elf
mettle loader.mettle --target x86_64-uefi --emit-efi esp/EFI/BOOT/BOOTX64.EFI
```

```mermaid
sequenceDiagram
  participant F as Firmware
  participant L as Loader
  participant K as Kernel
  F->>L: starts BOOTX64.EFI
  L->>F: reads kernel.elf, allocates its pages at the link address
  L->>F: reads the display mode, ACPI and SMBIOS addresses
  L->>F: ExitBootServices with the final memory map
  L->>K: jumps to the entry with BootInfo* and a fresh stack
  K->>K: owns the machine
```

```text
efi_elf_load_file(path, out)          efi_elf_load(data, bytes, out)
efi_elf_valid(data, bytes)            efi_elf_unload(image)
efi_boot_info(info, kernel)           efi_boot_info_command_line(info, text)
efi_boot_info_module(info, path)      efi_boot_info_heap(info, bytes)
efi_handoff(info, stack_bytes) -> uint64

boot_info_valid(info)                 boot_command_line(info)
boot_memory_region_count(info)        boot_memory_region(info, index)
boot_memory_usable(region)            boot_memory_usable_bytes(info)
```

- `efi_elf_load` places each loadable segment at its physical address and
  zeroes the rest. A fixed position kernel fails to load when the firmware
  already uses those pages, and `efi_status` is `EFI_NOT_FOUND`. EDK2 on
  QEMU's PC leaves 1 to 8 MiB and everything from 24 MiB free, and on the
  `virt` board the memory above `0x48000000`.
- `BootInfo` carries the memory map, the framebuffer and its channel masks,
  the ACPI, SMBIOS and device tree addresses, the runtime services table, the
  kernel's range, one module, the command line and a heap region.
- The entry gets the `BootInfo*` as its first argument on both architectures,
  with interrupts off and the firmware's identity mapping still in place. On
  x86-64 AVX is already on.
- `efi_handoff` returns only when it failed.

`examples/uefi` has the loader with a boot screen, a kernel that draws the
memory map, a shell and a system report.

## What has run

Every module above runs in the test suite on QEMU 9 with EDK2 firmware, on
`x86_64-uefi` and `aarch64-uefi`: the hosted standard library, files on a GPT
disk with a FAT16 system partition, the display with the firmware font and a
PSF font, ACPI, SMBIOS, variables, device paths, disks, PCI, serial, the RNG,
an ARP exchange over virtio-net, a second program started with arguments,
everything that survives `efi_exit_boot_services`, and a kernel handoff.
`std/uefi/mp` runs with four processors on x86-64. The AArch64 firmware
build has no MP services protocol, so there the suite checks that the module
reports that.

None of it has run on hardware.
