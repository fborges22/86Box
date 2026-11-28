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
| Block | Hard disk controller "VirtIO Block" | 1AF4:1001 | 0 | 01 00 00 | legacy + modern |
| Console | Other peripherals, "VirtIO Console" | 1AF4:1003 | 0 | 07 80 00 | legacy + modern |
| SCSI | SCSI card "VirtIO SCSI" | 1AF4:1004 | 0 | 01 00 00 | legacy + modern |
| Entropy | Other peripherals, "VirtIO RNG" | 1AF4:1005 | 0 | 00 FF 00 | legacy + modern |
| GPU (VGA) | Video card "VirtIO VGA" | 1AF4:1050 | 1 | 03 00 00 | modern |
| Input (mouse) | Mouse "VirtIO Mouse" | 1AF4:1052 | 1 | 09 02 00 | modern |
| Input (tablet) | Tablet "VirtIO Tablet" | 1AF4:1052 | 1 | 09 02 00 | modern |
| Input (keyboard) | Option of the mouse and the tablet | 1AF4:1052 | 1 | 09 00 00 | modern |
| Sound | Sound card "VirtIO Sound" | 1AF4:1059 | 1 | 04 01 00 | modern |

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

- One interrupt, INTA#. There is **no MSI or MSI-X**: `config_msix_vector`
  and `queue_msix_vector` always read FFFFh (`VIRTIO_MSI_NO_VECTOR`), so the
  legacy device configuration always starts at offset 14h of BAR0.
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
| 32 | `VIRTIO_F_VERSION_1` (modern interface only) |
| 24 | `VIRTIO_F_NOTIFY_ON_EMPTY` (transitional devices) |

Not offered: `VIRTIO_F_RING_EVENT_IDX`, packed rings, `ACCESS_PLATFORM`,
notification data, queue reset.

- With `VERSION_1` negotiated the device follows the 1.0+ rules (for
  example the 12-byte network header); without it, the legacy ones.
- `FEATURES_OK` is refused (cleared on write) if the driver accepted a
  feature that wasn't offered.
- Writing 0 to the device status resets the device. PCI reset does too,
  and also clears the BARs and the command register.
- `VRING_AVAIL_F_NO_INTERRUPT` is honoured; `VRING_USED_F_NO_NOTIFY` is
  never set, so every notification is processed.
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

`src/disk/hdc_virtio_blk.c`. One request queue of 256 entries. The disk is a
**raw image file** chosen in the device configuration (512-byte sectors);
use VirtIO SCSI for the disks configured in the hard disk settings. It has
a [boot ROM](#boot-rom).

| Bit | Feature |
|---|---|
| 1 | `VIRTIO_BLK_F_SIZE_MAX` |
| 2 | `VIRTIO_BLK_F_SEG_MAX` |
| 4 | `VIRTIO_BLK_F_GEOMETRY` |
| 5 | `VIRTIO_BLK_F_RO` (only when read-only) |
| 6 | `VIRTIO_BLK_F_BLK_SIZE` |
| 9 | `VIRTIO_BLK_F_FLUSH` |
| 27 | `VIRTIO_F_ANY_LAYOUT` |

| Offset | Size | Configuration |
|---|---|---|
| 0 | 8 | Capacity in 512-byte sectors |
| 8 | 4 | `size_max`: 65536 |
| 12 | 4 | `seg_max`: 254 |
| 16 | 2+1+1 | Geometry: cylinders (capacity / 1008, at most 65535), 16 heads, 63 sectors |
| 20 | 4 | Block size: 512 |
| 24 | 12 | Zero (topology, writeback, num_queues: not offered) |

Requests: `IN` (0), `OUT` (1), `FLUSH` (4), `GET_ID` (8, a 20-byte serial
"86BOX-VIRTIO-BLK-*n*"). Anything else gets `UNSUPP`; a transfer that isn't a
whole number of sectors or goes past the end gets `IOERR`.

## Console (type 3)

`src/device/virtio_misc.c`. One port: queue 0 receives, queue 1 transmits.

| Bit | Feature |
|---|---|
| 0 | `VIRTIO_CONSOLE_F_SIZE` (80 × 25) |
| 2 | `VIRTIO_CONSOLE_F_EMERG_WRITE` |

| Offset | Size | Configuration |
|---|---|---|
| 0 | 2 | Columns (80) |
| 2 | 2 | Rows (25) |
| 4 | 4 | `max_nr_ports` (1; multiport isn't offered) |
| 8 | 4 | `emerg_wr`: write a character to output it at once |

What the guest sends goes to the output file of the device configuration, or
to the 86Box log when there is none. Nothing is ever received: receive
buffers are held. `emerg_wr` works as soon as the configuration space can be
written, before any queue is set up, which makes it a handy debug output
while bringing up a new driver (any VirtIO device: put the console in the
machine just for this).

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

## Boot ROM

The block and SCSI devices have a PCI expansion ROM (device option "Boot ROM
(INT 13h)", on by default) that gives the BIOS INT 13h hard disks on them, so
an operating system can boot from them and use them through the BIOS before
(or without) a driver of its own. Source: `src/device/virtio_rom/` (NASM);
`mkrom.py` (or `make virtio_roms`) rebuilds `src/device/virtio_roms.c`, which
is kept in the tree so that building 86Box doesn't need NASM.

- **Standard option ROM**: PCI data structure, and a PnP expansion header
  whose Boot Connection Vector installs the drives (BIOS Boot
  Specification 1.01), so a BBS BIOS lists them in its hard disk boot order.
  A BIOS that passes no `$PnP` structure to the initialisation entry gets
  the drives installed right there.
- **Drives**: one for the block device; one per SCSI hard disk with 512-byte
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
