# VirtIO devices

86Box emulates a family of VirtIO PCI devices, following the OASIS
"Virtual I/O Device (VIRTIO) Version 1.2" specification. They are meant both
for guests that already have VirtIO drivers (Linux, the BSDs, Windows with
virtio-win) and as simple, well-documented targets for writing new drivers.
This page describes exactly what each device implements, so a driver can be
written against it.

| Device | Where to select it | PCI ID | Revision | Class | Interfaces |
|---|---|---|---|---|---|
| Network | Network card "VirtIO Network" | 1AF4:1000 | 0 | 02 00 00 | legacy + modern |
| Block | Hard disk controller "VirtIO Block", one function per disk on bus VirtIO | 1AF4:1001 | 0 | 01 00 00 | legacy + modern |
| Balloon | Other peripherals, "VirtIO Balloon" | 1AF4:1002 | 0 | 05 FF 00 | legacy + modern |
| Console | Other peripherals, "VirtIO Console" | 1AF4:1003 | 0 | 07 80 00 | legacy + modern |
| SCSI | SCSI card "VirtIO SCSI" | 1AF4:1004 | 0 | 01 00 00 | legacy + modern |
| Entropy | Other peripherals, "VirtIO RNG" | 1AF4:1005 | 0 | 00 FF 00 | legacy + modern |
| 9P | Other peripherals, "VirtIO 9P Shared Folder" (*) | 1AF4:1009 | 0 | 00 02 00 | legacy + modern |
| GPU (VGA) | Video card "VirtIO VGA" | 1AF4:1050 | 1 | 03 00 00 | modern |
| Input (mouse) | Mouse "VirtIO Mouse" | 1AF4:1052 | 1 | 09 02 00 | modern |
| Input (tablet) | Tablet "VirtIO Tablet" | 1AF4:1052 | 1 | 09 02 00 | modern |
| Input (keyboard) | Option of the mouse and the tablet | 1AF4:1052 | 1 | 09 00 00 | modern |
| Sound | Sound card "VirtIO Sound" | 1AF4:1059 | 1 | 04 01 00 | modern |
| Socket | Other peripherals, "VirtIO Socket" (*) | 1AF4:1053 | 1 | 07 80 00 | modern |
| File system | Other peripherals, "VirtIO-FS Shared Folder" (*) | 1AF4:105A | 1 | 01 80 00 | modern |

(*) Built on Linux, macOS and the BSDs only: they use POSIX file and UNIX
socket interfaces.

The subsystem vendor is 1AF4. The subsystem device is the VirtIO device type
for the transitional (revision 0) devices, as the legacy interface requires,
and 1100h for the modern-only ones.

All of them need a machine with a PCI (or AGP) bus.

## PCI transport

Common to every device (`src/device/virtio_pci.c`).

### Resources

| BAR | Type | Size | Contents |
|---|---|---|---|
| 0 | I/O | 32 to 256 bytes, a power of two | Legacy register block (transitional devices only) |
| 4 | 32-bit memory, not prefetchable | 16 KB | Modern registers |
| ROM (30h) | Expansion ROM | 4 KB | Boot ROM (block and SCSI, when enabled) |

- One interrupt, INTA#, by default. `config_msix_vector` and
  `queue_msix_vector` then read FFFFh (`VIRTIO_MSI_NO_VECTOR`), and the
  legacy device configuration starts at offset 14h of BAR0.
- **MSI-X** is an option (Other peripherals, "VirtIO MSI-X"; off by
  default) and is only offered on boards with an APIC (an IOAPIC the
  machine sets up, such as the ASUS P/I-P65UP5 with the C-P6ND card). The
  boards of the era couldn't deliver message signalled interrupts: an MSI
  is a memory write to the local APIC's window, which a P6 APIC "handles
  ... and no external bus cycles are produced" for, so a bus master's
  write reaches nothing, and none of their chipsets forward it. 86Box
  turns the write into an APIC bus message instead, as a later chipset
  would. With the option on:
  - capability 11h at 98h (after `VIRTIO_PCI_CAP_PCI_CFG`): one vector per
    queue plus one, the table at BAR4 + 3800h and the PBA at BAR4 + 3C00h;
  - `config_msix_vector` and `queue_msix_vector` take any vector below the
    table size and read back FFFFh for anything else;
  - while MSI-X is enabled, INTA# is never asserted, the queue interrupts
    go to their vectors (none for FFFFh), configuration changes to theirs
    (still setting the ISR's configuration bit), masked vectors set their
    PBA bit and fire when unmasked, and the legacy block has the two
    vector registers at 14h and 16h and the device configuration at 18h.
- The interrupt is a level: it is asserted while the ISR is non-zero and
  `Interrupt Disable` (command register bit 10) is clear, and it drops when
  the ISR is read.
- Bus mastering needs no enabling; DMA addresses are 32 bits. The high halves
  of the 64-bit queue address registers are stored and read back, but guest
  memory above 4 GB doesn't exist on any emulated machine.

### Capability list (configuration space)

| Offset | Capability | BAR | Offset in BAR | Length |
|---|---|---|---|---|
| 40h | `VIRTIO_PCI_CAP_COMMON_CFG` (1) | 4 | 0000h | 38h |
| 50h | `VIRTIO_PCI_CAP_ISR_CFG` (3) | 4 | 1000h | 1 |
| 60h | `VIRTIO_PCI_CAP_DEVICE_CFG` (4) | 4 | 2000h | size of the device configuration |
| 70h | `VIRTIO_PCI_CAP_NOTIFY_CFG` (2), `notify_off_multiplier` = 4 | 4 | 3000h | 4 × number of queues |
| 84h | `VIRTIO_PCI_CAP_PCI_CFG` (5) | (written by the driver) | | |

The status register has the capability-list bit set; the capability pointer
(34h) is 40h. `queue_notify_off` of queue *n* is *n*, so queue *n* is notified
by writing (anything, any width) at BAR4 + 3000h + 4 × *n*. The
`VIRTIO_PCI_CAP_PCI_CFG` window accepts 1, 2 and 4 byte accesses to BAR4: a
write is carried out when the last byte of the window is written, a read
when the first byte of `pci_cfg_data` is read.

### Legacy register block (BAR0)

The VirtIO 0.9.5 layout (VirtIO 1.2 section 4.1.4.10), without MSI-X:

| Offset | Size | Register |
|---|---|---|
| 00h | 4 | Device features, bits 0-31 (read only) |
| 04h | 4 | Driver features, bits 0-31 |
| 08h | 4 | Queue address, as a 4 KB page frame number; 0 disables the queue |
| 0Ch | 2 | Queue size (read only: the size is fixed with this interface) |
| 0Eh | 2 | Queue select |
| 10h | 2 | Queue notify: write the queue number |
| 12h | 1 | Device status |
| 13h | 1 | ISR status, cleared by reading |
| 14h | | Device configuration |

The legacy ring layout applies: descriptors at the page frame, the available
ring right after them, the used ring at the next 4 KB boundary. Writing a
queue address resets that queue's indices.

### Modern registers (BAR4)

The common configuration is the VirtIO 1.2 one (section 4.1.4.3), up to
`queue_device` (38h bytes). `queue_size` can be written while the queue is
disabled, to any value from 1 to the maximum. Writing 1 to `queue_enable`
enables the queue and resets its indices.

Any access width works on every register; accesses are split and merged per
register as needed.

### Features and behaviour common to all devices

Offered by every device, in addition to its own:

| Bit | Feature |
|---|---|
| 28 | `VIRTIO_F_RING_INDIRECT_DESC` |
| 29 | `VIRTIO_F_RING_EVENT_IDX` |
| 32 | `VIRTIO_F_VERSION_1` (modern interface only) |
| 24 | `VIRTIO_F_NOTIFY_ON_EMPTY` (transitional devices) |

Not offered: packed rings, `ACCESS_PLATFORM`, notification data, queue
reset.

- With `VERSION_1` negotiated the device follows the 1.0+ rules (for
  example the 12-byte network header); without it, the legacy ones.
- `FEATURES_OK` is refused (cleared on write) if the driver accepted a
  feature that wasn't offered.
- Writing 0 to the device status resets the device. PCI reset does too,
  and also clears the BARs and the command register.
- Without `EVENT_IDX`, `VRING_AVAIL_F_NO_INTERRUPT` is honoured and
  `VRING_USED_F_NO_NOTIFY` is never set, so every notification is processed.
- With `EVENT_IDX`, the flags are ignored as the specification says: an
  interrupt is raised only when the used index passes the driver's
  `used_event`, counting from the last interrupt; and the device's
  `avail_event` always equals the next request it will take, so the driver
  notifies as soon as it makes anything new available.
- Unless noted, a request is completed **before the notify write returns**,
  and the used ring is updated and the interrupt raised in that same write.
  The device doesn't care about descriptor order: device-readable and
  device-writable buffers are told apart only by `VRING_DESC_F_WRITE`.
- A descriptor chain that loops or runs past the queue size sets
  `DEVICE_NEEDS_RESET` and is returned unused.

## Network (type 1)

`src/network/net_virtio.c`. Queue 0 receives, queue 1 transmits, 256 entries
each.

| Bit | Feature |
|---|---|
| 3 | `VIRTIO_NET_F_MTU` (1500) |
| 5 | `VIRTIO_NET_F_MAC` |
| 16 | `VIRTIO_NET_F_STATUS` |
| 27 | `VIRTIO_F_ANY_LAYOUT` |

No checksum or segmentation offloads, no mergeable receive buffers, no
control queue, one queue pair.

| Offset | Size | Configuration |
|---|---|---|
| 0 | 6 | MAC address; writable through the legacy interface |
| 6 | 2 | Status: bit 0 = link up |
| 8 | 2 | Maximum queue pairs (1) |
| 10 | 2 | MTU (1500) |

- Every packet has the `virtio_net_hdr` in front: 10 bytes with the legacy
  interface, 12 bytes (with `num_buffers` = 1) with `VERSION_1`. The device
  ignores the header on transmit and sends all zeroes (`GSO_NONE`) on
  receive.
- Each receive buffer must hold the header and a whole frame (1514 bytes):
  a shorter frame is cut. Received frames are unicasts to the MAC address,
  broadcasts and multicasts; everything with promiscuous mode on in the
  network settings.
- When no receive buffer is available, frames wait in the 86Box network
  queue; they are dropped while the driver isn't `DRIVER_OK`.
- A change of the link state (the network settings' "connected") updates
  the status and raises a configuration interrupt.
- The MAC address is 52:54:00 followed by three random bytes generated once
  and kept in the device configuration.

## Block (type 2)

`src/disk/hdc_virtio_blk.c`. Select the hard disk controller "VirtIO Block",
then give hard disks the bus **VirtIO** in the hard disk settings: channels
0 to 3, and each disk becomes its own VirtIO block PCI function, in channel
order (as QEMU's `virtio-blk-pci`). The disks go through the usual hard disk
image layer, so raw, HDI, HDX and VHD (fixed, dynamic, differencing) images
all work, and a write-protected disk is offered read-only. One request
queue of 256 entries per disk. Each has a [boot ROM](#boot-rom).

| Bit | Feature |
|---|---|
| 1 | `VIRTIO_BLK_F_SIZE_MAX` |
| 2 | `VIRTIO_BLK_F_SEG_MAX` |
| 4 | `VIRTIO_BLK_F_GEOMETRY` |
| 5 | `VIRTIO_BLK_F_RO` (only when read-only) |
| 6 | `VIRTIO_BLK_F_BLK_SIZE` |
| 9 | `VIRTIO_BLK_F_FLUSH` |
| 13 | `VIRTIO_BLK_F_DISCARD` (not when read-only) |
| 14 | `VIRTIO_BLK_F_WRITE_ZEROES` (not when read-only) |
| 27 | `VIRTIO_F_ANY_LAYOUT` |

| Offset | Size | Configuration |
|---|---|---|
| 0 | 8 | Capacity in 512-byte sectors |
| 8 | 4 | `size_max`: 65536 |
| 12 | 4 | `seg_max`: 254 |
| 16 | 2+1+1 | Geometry: the hard disk settings' cylinders (at most 65535), heads and sectors |
| 20 | 4 | Block size: 512 |
| 24 | 12 | Zero (topology, writeback, num_queues: not offered) |
| 36 | 4 | `max_discard_sectors`: 65536 |
| 40 | 4 | `max_discard_seg`: 1 |
| 44 | 4 | `discard_sector_alignment`: 1 |
| 48 | 4 | `max_write_zeroes_sectors`: 65536 |
| 52 | 4 | `max_write_zeroes_seg`: 1 |
| 56 | 1 | `write_zeroes_may_unmap`: 0 |

Requests: `IN` (0), `OUT` (1), `FLUSH` (4), `GET_ID` (8, a 20-byte serial
"86BOX-VIRTIO-BLK-*channel*"), `DISCARD` (11: accepted and ignored, which
the specification allows, as discard is a hint) and `WRITE_ZEROES` (13:
the sectors are zeroed in the image; the "unmap" flag is accepted).
Anything else gets `UNSUPP`; a transfer that isn't a whole number of
sectors or goes past the end gets `IOERR`. The status bar shows the disks'
activity as "Hard disk (VirtIO)".

## Console (type 3)

`src/device/virtio_misc.c`. One port: queue 0 receives, queue 1 transmits.

| Bit | Feature |
|---|---|
| 0 | `VIRTIO_CONSOLE_F_SIZE` (80 × 25) |
| 1 | `VIRTIO_CONSOLE_F_MULTIPORT` (one port) |
| 2 | `VIRTIO_CONSOLE_F_EMERG_WRITE` |

With `MULTIPORT` (the Windows vioserial driver needs it to create its
port; Linux takes it too), queues 2 and 3 carry control messages: when the
driver sends `DEVICE_READY`, the device announces port 0 (`PORT_ADD`); on
its `PORT_READY`, the device marks it the console port (Linux: `hvc0`),
names it `org.86box.console` and opens it from the host's side. Without
`MULTIPORT`, port 0 is used directly, as before.

| Offset | Size | Configuration |
|---|---|---|
| 0 | 2 | Columns (80) |
| 2 | 2 | Rows (25) |
| 4 | 4 | `max_nr_ports` (1; multiport isn't offered) |
| 8 | 4 | `emerg_wr`: write a character to output it at once |

The host side is chosen with the device's "Host connection" option: one of
the character devices of the COM ports.

| Host connection | What it is |
|---|---|
| None | What the guest sends goes to the output file of the device configuration, or to the 86Box log when there is none; nothing is received. |
| Virtual console | A terminal on the host (`stdio` backend: standard input/output, a pseudoterminal, a terminal emulator or a command). |
| Named pipe | A named pipe (Windows) or a pair of FIFOs `<path>.in` / `<path>.out` (elsewhere), at the "path" option. |
| Host serial port | A host serial device at the "path" option. |
| Automation socket | The [automation socket](automation.md)'s serial port 9 (`serial read 9`, `serial write 9 <hex>`, `wait serial ... 9 ...`). |

With a host connection, the guest's output goes to it and its input fills
the receive buffers: the backend is polled every millisecond of emulated
time, and when the driver gives new receive buffers. Only what a buffer can
hold is taken from the backend, so nothing is lost when the guest reads
slowly. The backend's other settings are in its own section of the
configuration, `[<backend name> #9]` (for example `[Virtual Console (COM)
#9]`); "path" is copied there. Remember that a Linux `hvc` console line is
reset to cooked mode with echo each time it's opened.

`emerg_wr` works as soon as the configuration space can be written, before
any queue is set up, which makes it a handy debug output while bringing up
a new driver (any VirtIO device: put the console in the machine just for
this).

## Entropy (type 4)

`src/device/virtio_misc.c`. One request queue: each device-writable buffer
is filled with random bytes (up to 4 KB per request).

## SCSI (type 8)

`src/scsi/scsi_virtio.c`. The adapter takes one 86Box SCSI bus: the hard
disks, CD-ROM drives, removable disks and tapes configured on it are targets
0 to 15 on channel 0. It has a [boot ROM](#boot-rom) for its hard disks. Queue 0 is the control queue, queue 1 the event queue,
queue 2 the single request queue, 128 entries each.

Features: `VIRTIO_F_ANY_LAYOUT` only (no hotplug, change or T10 PI).

| Offset | Size | Configuration |
|---|---|---|
| 0 | 4 | `num_queues`: 1 |
| 4 | 4 | `seg_max`: 126 |
| 8 | 4 | `max_sectors`: 65535 |
| 12 | 4 | `cmd_per_lun`: 1 |
| 16 | 4 | `event_info_size`: 16 |
| 20 | 4 | `sense_size`: 96, writable (18 to 252) |
| 24 | 4 | `cdb_size`: 32, writable (6 to 255) |
| 28 | 2 | `max_channel`: 0 |
| 30 | 2 | `max_target`: 15 |
| 32 | 4 | `max_lun`: 7 |

- LUNs use the single-level format `01 tt 40 ll`; the LUN is handed to the
  target, which answers for the LUNs it has.
- A target with no device answers `VIRTIO_SCSI_S_BAD_TARGET`. Commands with
  both data-out and data-in buffers get `VIRTIO_SCSI_S_FAILURE`.
- Autosense: on CHECK CONDITION the 18 bytes of fixed-format sense data are
  in the response (`sense_len` = 18).
- `residual` is the part of the data buffers that wasn't transferred.
  Data the target had beyond the buffer gives `VIRTIO_SCSI_S_OVERRUN`.
- Control queue: task management requests complete with
  `FUNCTION_COMPLETE` (commands are already finished when they could be
  aborted); `LOGICAL_UNIT_RESET` and `I_T_NEXUS_RESET` reset the target.
  Asynchronous notification queries and subscriptions get an empty event
  mask. The event queue's buffers are held: no events are sent.

## GPU / VGA (type 16)

`src/video/vid_virtio_gpu.c` with `src/video/vid_bochs_vbe.c`. The card is
one PCI function with two personalities, like the usual "virtio-vga":

- a VGA with the Bochs VBE extensions (the 0x1CE/0x1CF "DISPI" ports, the
  LGPL VGA BIOS, the linear frame buffer at BAR0), which needs no special
  driver, and
- a VirtIO GPU (BAR4) with one scanout.

While the driver has a resource on the scanout, the display shows that
resource (32 bits per pixel, the scanout's size, at most 2048 × 2048 and
within video memory); otherwise the VGA. Queue 0 is the control queue (256
entries), queue 1 the cursor queue (16 entries).

| Offset | Size | Configuration |
|---|---|---|
| 0 | 4 | `events_read` |
| 4 | 4 | `events_clear` (write 1s to clear) |
| 8 | 4 | `num_scanouts`: 1 |
| 12 | 4 | `num_capsets`: 0, or 2 with 3D |

The preferred display size reported by `GET_DISPLAY_INFO` comes from the
device configuration (1024 × 768 by default). EDID, blob resources, UUIDs
and context-init are not offered.

**2D**: `GET_DISPLAY_INFO`, `RESOURCE_CREATE_2D` (formats 1, 2, 3, 4, 67,
68, 121, 134), `RESOURCE_UNREF`, `SET_SCANOUT` (scanout width rounded down
to a multiple of 8), `RESOURCE_FLUSH`, `TRANSFER_TO_HOST_2D` (row *n* of the
rectangle is read at `offset` + *n* × width × 4 of the backing),
`RESOURCE_ATTACH_BACKING`, `RESOURCE_DETACH_BACKING`, and on the cursor queue
`UPDATE_CURSOR` / `MOVE_CURSOR` (a 64 × 64 cursor with alpha, drawn as a
hardware cursor). Resources are at most 8192 pixels wide or high and 16M
pixels in all. Fenced commands complete at once, with the fence echoed.

**3D** (`VIRTIO_GPU_F_VIRGL`, bit 0), when 86Box is built with
virglrenderer (`-D VIRGL=ON`, the default where it is found) and the device
option "3D acceleration" is on: capsets 1 (`VIRGL`) and 2 (`VIRGL2`), and
`CTX_CREATE`, `CTX_DESTROY`, `CTX_ATTACH_RESOURCE`, `CTX_DETACH_RESOURCE`,
`RESOURCE_CREATE_3D`, `TRANSFER_TO_HOST_3D`, `TRANSFER_FROM_HOST_3D`,
`SUBMIT_3D`, `GET_CAPSET_INFO` and `GET_CAPSET`. The Gallium command streams
run on the host GPU (virglrenderer with its own EGL context, also without a
display). Every resource then lives on the host GPU, and scanout and cursor
resources are read back for display. Fenced commands complete when the host
GPU passes the fence. If virglrenderer can't start, the device carries on in
2D and refuses the 3D commands.

Builds: the Linux CI builds and the Debian package build with virglrenderer
(`libvirglrenderer-dev`; the AppImage bundles the library). The Windows and
macOS builds have no virglrenderer with a working EGL stack, so they build
with `VIRGL` found missing and the card offers 2D only; nothing else is
needed for them, as the option turns itself off when pkg-config doesn't
find the library.

## Input (type 18)

`src/device/virtio_input.c`. Three devices, each its own PCI function:

| Device | Events |
|---|---|
| Mouse | `EV_REL`: `REL_X`, `REL_Y`, `REL_WHEEL`; `EV_KEY`: `BTN_LEFT` to `BTN_EXTRA` |
| Tablet | `EV_ABS`: `ABS_X`, `ABS_Y`, 0 to 32767 across the display; `EV_REL`: `REL_WHEEL`; `EV_KEY`: buttons |
| Keyboard | `EV_KEY`: Linux key codes 1-88 and the extended keys; `EV_LED`: Num, Caps, Scroll Lock |

Queue 0 carries the events (8-byte `virtio_input_event`, each report ended by
`EV_SYN`/`SYN_REPORT`), queue 1 takes status events from the driver, which
are consumed and ignored. The configuration is the standard selector
interface (`ID_NAME`, `ID_SERIAL`, `ID_DEVIDS` with bus type 6, vendor 1AF4,
product 1 / 2 / 3, `EV_BITS`, `ABS_INFO`).

- The pointer is sampled every 10 ms of emulated time; events wait (up to
  512) until the driver gives buffers.
- The mouse and the tablet have an option to add the keyboard. The keyboard
  takes the host's keys only while its driver is `DRIVER_OK`: before that,
  and after a reset, they go to the machine's own keyboard as usual, so the
  BIOS and boot loaders keep working.

## Sound (type 25)

`src/sound/snd_virtio.c`. No jacks, two PCM streams (0 output, 1 input), one
channel map per stream (front left, front right), no controls.

| Offset | Size | Configuration |
|---|---|---|
| 0 | 4 | `jacks`: 0 |
| 4 | 4 | `streams`: 2 |
| 8 | 4 | `chmaps`: 2 |

Each stream: 1 or 2 channels; formats U8, S16, S32 and FLOAT; rates 8000,
11025, 16000, 22050, 32000, 44100 and 48000 Hz; no stream features. Queue 0
is the control queue, queue 1 the event queue (no events are sent), queue 2
transmits, queue 3 receives.

- Control requests: `JACK_INFO`, `PCM_INFO`, `CHMAP_INFO`, `PCM_SET_PARAMS`,
  `PCM_PREPARE`, `PCM_RELEASE`, `PCM_START`, `PCM_STOP`, following the
  stream state machine of the specification. The info requests fill
  structures of the size the driver asks for, zero-padded.
- Output: a transmit request is accepted in the prepared and running states
  and completed (with `latency_bytes` = bytes still queued in the device)
  only once its frames have been played, at the stream's rate on a 1 ms
  clock. So the completions pace the driver, and buffers of a few
  milliseconds work.
- Input: receive requests are filled at the stream's rate from the host's
  audio input (resampled), or with silence, and completed when full.
- `PCM_RELEASE` completes all pending requests. A device reset drops them
  without completing them, as the queues are gone.

## Balloon (type 5)

`src/device/virtio_balloon.c`. The traditional memory balloon: queue 0
inflates, queue 1 deflates, queue 2 carries statistics.

| Bit | Feature |
|---|---|
| 1 | `VIRTIO_BALLOON_F_STATS_VQ` |
| 2 | `VIRTIO_BALLOON_F_DEFLATE_ON_OOM` |

| Offset | Size | Configuration |
|---|---|---|
| 0 | 4 | `num_pages`: the target, in 4 KB pages |
| 4 | 4 | `actual`: written by the driver |

- The target starts at the device option "Balloon size at start (MB)" and
  is changed while the machine runs with the automation socket's `balloon
  <MB>` request (a configuration interrupt tells the driver); `balloon`
  alone reports the target, `actual`, the pages handed over, and the
  guest's statistics.
- 86Box allocates guest RAM as one block, so the pages the guest gives up
  are only counted, not returned to the host: the balloon is for running
  guests and drivers under memory pressure and for reading the guest's
  memory statistics.
- The statistics buffer is held and given back every "Memory statistics
  interval" seconds of emulated time (0: never), which makes the driver
  send fresh figures.

## 9P shared folder (type 9)

`src/device/virtio_9p.c`, with `src/device/virtio_hostfs.c`. A host folder
(device option "Shared folder") served with **9P2000.L**; Linux mounts it
with `mount -t 9p -o trans=virtio,version=9p2000.L <tag> <dir>` (modules
`9pnet_virtio` and `9p`). One request queue of 128 entries.

| Bit | Feature |
|---|---|
| 0 | `VIRTIO_9P_MOUNT_TAG` |

| Offset | Size | Configuration |
|---|---|---|
| 0 | 2 | Tag length |
| 2 | *n* | Tag (device option "Mount tag", default `host`, at most 64 bytes) |

- `msize` up to 512 KB. Messages: version, attach, walk, clunk, remove,
  flush, lopen, lcreate, read, write, readdir, getattr, setattr, statfs,
  symlink, mknod (regular files and FIFOs only), mkdir, readlink, link,
  rename, renameat, unlinkat, fsync, lock and getlock (always granted:
  locks are the guest's own business). Auth, xattrwalk and xattrcreate get
  `EOPNOTSUPP`.
- Files are reached as the user running 86Box (QEMU's
  `security_model=none`): owners and permissions are the host's, and
  ownership changes are accepted and ignored. With "Read-only", writes get
  `EROFS`.
- The guest can't leave the folder: every path is resolved one component at
  a time from the folder with `openat(O_NOFOLLOW)`, `..` and names with `/`
  are refused, and symbolic links are only read, never followed; the guest
  resolves them itself, inside its own name space.

## File system (type 26)

`src/device/virtio_fs.c`, with the same host folder code. **VirtIO-FS**:
FUSE requests over virtqueues; Linux 5.4 and later mounts it with `mount -t
virtiofs <tag> <dir>`. Queue 0 is the high priority queue (FORGET,
INTERRUPT), queue 1 the one request queue.

| Offset | Size | Configuration |
|---|---|---|
| 0 | 36 | Tag (device option "Mount tag", default `host`), NUL-padded |
| 36 | 4 | `num_request_queues`: 1 |
| 40 | 4 | `notify_buf_size`: 0 (notifications aren't offered) |

- FUSE 7.31: INIT (with `ASYNC_READ`, `BIG_WRITES` and `MAX_PAGES`: 256 KB
  per request), DESTROY, LOOKUP, FORGET, BATCH_FORGET, GETATTR, SETATTR,
  READLINK, SYMLINK, MKNOD, MKDIR, UNLINK, RMDIR, RENAME, RENAME2 (no
  flags), LINK, OPEN, CREATE, READ, WRITE, STATFS, RELEASE, FLUSH, FSYNC,
  OPENDIR, READDIR, RELEASEDIR, FSYNCDIR, SYNCFS. The others (extended
  attributes, locks, ACCESS, IOCTL, POLL, FALLOCATE, LSEEK...) get
  `ENOSYS`, after which the guest's kernel does without them.
- No DAX window. Nodes are kept by path, as libfuse's high-level API does:
  two hard links to one file are two nodes for the guest. Attributes and
  entries are valid for one second, since the host can change the folder.
- Ownership, read-only and confinement as for 9P.

## Socket (type 19)

`src/device/virtio_vsock.c`. Stream sockets (`AF_VSOCK`) between the guest
(CID from the device option, default 3) and programs on the host (CID 2),
over UNIX domain sockets, as Firecracker does:

- A guest program connecting to CID 2, port *P* is connected to the host
  socket `<path>_<P>`, which a host program listens on; without one, the
  guest gets `ECONNRESET`.
- A host program connecting to `<path>` (86Box listens there) writes
  `CONNECT <P>\n` to reach the guest's port *P*; 86Box answers `OK <local
  port>\n` once the guest accepted, and closes the connection if it
  refused.

Queue 0 receives, queue 1 transmits, queue 2 is the event queue (no events
are sent). The configuration is the 64-bit `guest_cid`. The host sockets are
polled every millisecond of emulated time. Flow control is the
specification's credit scheme, 64 KB per connection; half-closes go both
ways (`SHUTDOWN` with the send flag when the host program shuts down its
writing side, `shutdown(SHUT_WR)` on the host socket when the guest does).
UNIX socket paths are limited to about 100 bytes; a relative path is
relative to the directory 86Box was started in.

## Boot ROM

The block and SCSI devices have a PCI expansion ROM (device option "Boot ROM
(INT 13h)", on by default) that gives the BIOS INT 13h hard disks on them, so
an operating system can boot from them and use them through the BIOS before
(or without) a driver of its own. Like every ROM 86Box uses, the images
are in the roms repository, as `roms/hdd/virtio/virtio_blk.bin` and
`virtio_scsi.bin`; without them the devices work, without a boot ROM (the
log says so). Source: `src/device/virtio_rom/` (NASM); `mkrom.py <roms
directory>` (or `make virtio_roms`, into the build directory) builds them.

- **Standard option ROM**: PCI data structure, and a PnP expansion header
  whose Boot Connection Vector installs the drives (BIOS Boot
  Specification 1.01), so a BBS BIOS lists them in its hard disk boot order.
  A BIOS that passes no `$PnP` structure to the initialisation entry gets
  the drives installed right there.
- **Drives**: one per VirtIO block disk (each function has its ROM); one per SCSI hard disk with 512-byte
  sectors (LUN 0, at most four) for the SCSI adapter. Each takes the next
  number from the BIOS data area's hard disk count (40:75h). The ROMs print
  their drives during POST.
- **INT 13h**: 00h-05h, 08h-0Dh, 10h, 11h, 14h, 15h; the EDD 3.0 fixed disk
  subset 41h-44h, 47h and 48h (the 64-bit flat buffer address is refused;
  LBAs up to 2^32 - 1). CHS uses the usual LBA-assisted translation: 63
  sectors, 16, 32, 64, 128 or 255 heads, at most 1024 cylinders.
- **How it reaches the device**: as a VirtIO 1.x driver through the
  `VIRTIO_PCI_CAP_PCI_CFG` window, with the PCI BIOS (INT 1Ah) configuration
  calls, entirely in real mode. One virtqueue of 8 entries, polled, with
  `VRING_AVAIL_F_NO_INTERRUPT` so the device raises no interrupt nobody
  would acknowledge before the OS driver loads. It is also a small worked
  example of a real-mode VirtIO driver.
- **Memory**: 1 KB (block) or 2 KB (SCSI) from the top of base memory
  (40:13h), holding the INT 13h entry, the variables, the virtqueue and a
  one-sector bounce buffer. Every transfer goes through the bounce buffer,
  so the caller's buffer may be anywhere: under EMM386 or QEMM, in UMBs or
  an EMS page frame, across a 64 KB boundary.
- **Coexistence with OS drivers**: an OS driver resets the device; if INT
  13h is called after that, the ROM sets the device up again.
- **Needs**: a 386 or later and a PCI BIOS (any machine with PCI does).

## Guests tested

- **Linux** (Alpine 3.24, kernel 6.18): every device, both interfaces,
  `EVENT_IDX`, MSI-X on an APIC board.
- **NetBSD** 11.1: network, block, SCSI, entropy, balloon, console, 9P
  (9P2000.u).
- **Windows drivers**: the virtio-win 0.1.141 drivers for Windows XP
  (the last release with them), run under ReactOS 0.4.16, the
  NT-compatible system that loads them: NetKVM (network: DHCP and ping),
  viostor (block: the disk, a FAT volume read and written, a 1.8 MB copy
  identical on the host), Balloon (inflates and deflates on request) and
  vioserial (a test program opening the port through its device
  interface wrote to the host and read the host's reply). ReactOS's scsiport asserts on a
  PnP-installed miniport such as viostor (`IsLegacyDriver`, scsiport.c);
  past that, with its debug boot, the driver works. A real Windows XP
  install with the same drivers is still to be tried.
- **DOS** through the boot ROM: MS-DOS 6.22 with HIMEM, EMM386 and SMARTDRV
  on Award 6.0 / 4.51, Intel (AMI core) and AMI WinBIOS boards.

## Notes for driver writers

- The quickest start is a legacy driver on BAR0 (transitional devices): no
  capability parsing, no 64-bit registers, everything with `IN`/`OUT`.
  Modern-only devices need the BAR4 path.
- Remember the interrupt is shared and level-triggered: read the ISR in the
  interrupt handler (that acknowledges it), then go through the used ring
  until it is empty.
- The console's `emerg_wr` is the easiest debug channel; the 86Box log also
  shows it when the console has no output file.
- To test without an existing driver, the automation socket
  ([automation.md](automation.md)) can read PCI configuration space (`pcir`),
  memory (`memr`) and registers (`ior`) of a running machine.
- No CPU emulated by 86Box has SSE2, so modern 32-bit Linux userlands (for
  example Alpine's) stop with an illegal instruction; their kernels and
  drivers work, and are a good reference.
