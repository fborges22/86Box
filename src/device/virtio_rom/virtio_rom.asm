;
; 86Box    A hypervisor and IBM PC system emulator that specializes in
;          running old operating systems and software designed for IBM
;          PC systems and compatibles from 1981 through fairly recent
;          system designs based on the PCI bus.
;
;          This file is part of the 86Box distribution.
;
;          Boot ROM for the VirtIO block and SCSI devices: a PCI option
;          ROM giving the BIOS INT 13h hard disks on them.
;
;          Assemble with NASM; mkrom.py builds both images (-DSCSI for
;          the SCSI one), fixes the sizes and checksums and writes
;          ../virtio_roms.c.
;
;          How it works:
;
;          - PCI expansion ROM with a PCI data structure and a PnP header
;            whose Boot Connection Vector (BCV) installs the drives
;            (BIOS Boot Specification 1.01). A BIOS that passes no $PnP
;            installation structure to the initialisation entry gets the
;            drives installed right there instead.
;
;          - The device is driven as a VirtIO 1.x device through the
;            VIRTIO_PCI_CAP_PCI_CFG window, with the PCI BIOS (INT 1Ah)
;            configuration calls, so it all runs in real mode and the
;            memory BARs are never touched. One virtqueue of 8 entries.
;
;          - Its memory (1 KB for block, 2 KB for SCSI) is taken from the
;            top of base memory (40:13h). It holds the INT 13h entry stub,
;            the variables, the virtqueue and a one-sector bounce buffer:
;            every transfer is copied through it, so the caller's buffer
;            may be anywhere (EMM386, UMBs, EMS page frames, 64 KB
;            wraps) and the device only ever sees this identity-mapped
;            conventional memory.
;
;          - Requests are polled; VRING_AVAIL_F_NO_INTERRUPT keeps the
;            device from raising its interrupt, which nobody would
;            acknowledge before the OS driver loads.
;
;          - If the device status isn't DRIVER_OK on an INT 13h call (an
;            OS driver reset the device) it is set up again.
;
;          - INT 13h: 00h-05h, 08h-0Dh, 10h, 11h, 14h, 15h, and the EDD
;            extensions 41h-44h, 47h, 48h. CHS uses the usual LBA-assisted
;            translation (16/32/64/128/255 heads, 63 sectors).
;
; Authors: Felipe Andrade Allemand Borges
;
;          Copyright 2026 Felipe Andrade Allemand Borges.
;

            bits    16
            cpu     386
            org     0

%ifdef SCSI
%define     DEVICE_ID   0x1004
%define     DEV_CLASS   0x00, 0x00, 0x01        ; prog-if, subclass, class
%define     BLOCK_KB    2
%define     QUEUE_IDX   2
%define     MAX_DRIVES  4
%else
%define     DEVICE_ID   0x1001
%define     DEV_CLASS   0x00, 0x00, 0x01
%define     BLOCK_KB    1
%define     QUEUE_IDX   0
%define     MAX_DRIVES  1
%endif

QSIZE       equ 8

; ---------------------------------------------------------------------------
; The RAM block (offsets from its segment).
; ---------------------------------------------------------------------------
STUB        equ 0x000               ; INT 13h entry, copied from stub_tmpl
V_OLD13     equ 0x040               ; dd  previous INT 13h
V_ROMMAIN   equ 0x044               ; dd  far pointer to int13_main
V_FIRST     equ 0x048               ; db  first drive number
V_COUNT     equ 0x049               ; db  number of drives
V_LAST      equ 0x04a               ; db  status of the last operation
V_XST       equ 0x04b               ; db  status of the last transfer
V_BDF       equ 0x04c               ; dw  PCI bus/device/function
V_SEG       equ 0x04e               ; dw  this block's segment
V_COM_BAR   equ 0x050               ; db
V_NTF_BAR   equ 0x051               ; db
V_DEV_BAR   equ 0x052               ; db
V_PCICFG    equ 0x053               ; db  offset of the PCI_CFG capability
V_COM_OFF   equ 0x054               ; dd
V_NTF_OFF   equ 0x058               ; dd
V_NTF_MULT  equ 0x05c               ; dd
V_DEV_OFF   equ 0x060               ; dd
V_NTF_ADDR  equ 0x064               ; dd  notify offset of our queue
V_AVAIL_IDX equ 0x068               ; dw
V_QMASK     equ 0x06a               ; dw
V_REQLEN    equ 0x06c               ; dw  SCSI request length
V_RESPLEN   equ 0x06e               ; dw  SCSI response length
V_CUR       equ 0x070               ; dw  current drive entry
V_TGT       equ 0x072               ; db  SCSI target being scanned
V_FOUND     equ 0x073               ; db  capabilities found
V_CDB       equ 0x074               ; 16 bytes
V_DRIVES    equ 0x084               ; MAX_DRIVES entries of D_SIZE

D_TGT       equ 0                   ; db  SCSI target
D_TOTAL     equ 4                   ; dd  sectors
D_HEADS     equ 8                   ; dw
D_SPT       equ 10                  ; dw
D_CYLS      equ 12                  ; dw
D_SIZE      equ 16

HDR         equ 0x0d0               ; virtio-blk request header (16)
STATUS      equ 0x0e0               ; virtio-blk status byte
DESC        equ 0x100               ; 8 descriptors
AVAIL       equ 0x180               ; available ring
USED        equ 0x1a0               ; used ring
BOUNCE      equ 0x200               ; one sector
REQ         equ 0x400               ; SCSI request (128)
RESP        equ 0x480               ; SCSI response (384)

; VirtIO PCI common configuration registers.
C_DFSEL     equ 0x00
C_DF        equ 0x04
C_GFSEL     equ 0x08
C_GF        equ 0x0c
C_STATUS    equ 0x14
C_QSEL      equ 0x16
C_QSIZE     equ 0x18
C_QENABLE   equ 0x1c
C_QNOFF     equ 0x1e
C_QDESC     equ 0x20
C_QAVAIL    equ 0x28
C_QUSED     equ 0x30

ST_ACK      equ 0x01
ST_DRIVER   equ 0x02
ST_DRV_OK   equ 0x04
ST_FEAT_OK  equ 0x08
ST_FAILED   equ 0x80
ST_ALL      equ ST_ACK | ST_DRIVER | ST_FEAT_OK | ST_DRV_OK

F_NEXT      equ 1
F_WRITE     equ 2

; INT 13h frame (pushad + es, then the far return and the caller's DS).
F_EDI       equ 0
F_ESI       equ 4
F_EBX       equ 16
F_EDX       equ 20
F_ECX       equ 24
F_EAX       equ 28
F_ES        equ 32
F_CDS       equ 38

%macro BSWAP_EAX 0                  ; 386: no BSWAP
            xchg    ah, al
            ror     eax, 16
            xchg    ah, al
%endmacro

; ---------------------------------------------------------------------------
; ROM header.
; ---------------------------------------------------------------------------
rom_start:
            db      0x55, 0xaa
            db      0                       ; size in 512 bytes, set by mkrom.py
            jmp     init_entry
            times   0x18 - ($ - $$) db 0
            dw      pcir
            dw      pnp

            align   4
pcir:       db      'PCIR'
            dw      0x1af4, DEVICE_ID
            dw      0                       ; no VPD
            dw      0x18                    ; structure length
            db      0                       ; structure revision
            db      DEV_CLASS
            dw      0                       ; image length, set by mkrom.py
            dw      0x0100                  ; code revision
            db      0                       ; x86
            db      0x80                    ; last image
            dw      0

            align   16
pnp:        db      '$PnP'
            db      1                       ; revision
            db      2                       ; length in 16 bytes
            dw      0                       ; no next header
            db      0
            db      0                       ; checksum, set by mkrom.py
            dd      0                       ; device identifier
            dw      str_mfg
            dw      str_product
            db      0x01, 0x80, 0x00        ; type: mass storage, other
            db      0x44                    ; may be shadowed; IPL device
            dw      bcv_entry               ; Boot Connection Vector
            dw      0                       ; disconnect vector
            dw      0                       ; bootstrap entry vector
            dw      0
            dw      0                       ; static resource info

rom_bdf:    dw      0xffff                  ; written by init_entry
rom_fix:    db      0x02                    ; keeps rom_bdf + rom_fix at 0 mod
                                            ; 256, so the image's checksum
                                            ; holds after init_entry (BIOSes
                                            ; check it again and drop an
                                            ; image that fails)

str_mfg:    db      '86Box', 0
%ifdef SCSI
str_product: db     'VirtIO SCSI boot ROM', 0
str_banner: db      '86Box VirtIO SCSI BIOS', 13, 10, 0
%else
str_product: db     'VirtIO block boot ROM', 0
str_banner: db      '86Box VirtIO block BIOS', 13, 10, 0
%endif
str_drive:  db      '  Drive ', 0
str_colon:  db      'h: ', 0
str_mb:     db      ' MB', 13, 10, 0
str_none:   db      '  No disk', 13, 10, 0
str_fail:   db      '  Device not responding', 13, 10, 0
%ifdef SCSI
str_tgt:    db      'h, target ', 0
str_comma:  db      ': ', 0
%endif

; ---------------------------------------------------------------------------
; INT 13h entry, copied to the start of the RAM block. CS is the block.
; ---------------------------------------------------------------------------
stub_tmpl:
            push    ax
            mov     al, dl
            sub     al, [cs:V_FIRST]
            cmp     al, [cs:V_COUNT]
            pop     ax
            jb      .ours
            jmp     far [cs:V_OLD13]
.ours:      push    ds
            push    cs
            pop     ds
            call    far [cs:V_ROMMAIN]
            pop     ds
            retf    2                       ; keep the flags int13_main set
stub_end:

; ---------------------------------------------------------------------------
; Initialisation entry: AX = PCI bus/devfn, ES:DI = $PnP installation
; structure on a PnP BIOS.
; ---------------------------------------------------------------------------
init_entry:
            mov     [cs:rom_bdf], ax        ; the image is writable now
            push    ax
            add     al, ah
            neg     al
            mov     [cs:rom_fix], al        ; the checksum stays right
            pop     ax
            push    si
            mov     si, str_banner
            call    print
            cmp     dword [es:di], '$PnP'
            je      .bbs
            call    bcv_body                ; no BBS: install the drives now
.bbs:       pop     si
            mov     ax, 0x0020              ; IPL device with INT 13h
            retf

; Boot Connection Vector: called by a BBS BIOS to install the drives.
bcv_entry:
            call    bcv_body
            retf

bcv_body:
            pushad
            push    ds
            push    es
            cld

            ; Take BLOCK_KB of base memory.
            mov     ax, 0x40
            mov     es, ax
            mov     ax, [es:0x13]
            sub     ax, BLOCK_KB
            mov     [es:0x13], ax
            shl     ax, 6
            mov     ds, ax
            mov     es, ax
            xor     di, di
            mov     cx, BLOCK_KB * 1024
            xor     al, al
            rep     stosb
            mov     [V_SEG], ds

            call    locate_device
            jc      .fail
            call    find_caps
            jc      .fail
            call    dev_init
            jc      .fail
%ifdef SCSI
            call    scsi_scan
%else
            call    blk_probe
%endif
            cmp     byte [V_COUNT], 0
            je      .none

            ; Copy the entry stub, assign the drive numbers, hook INT 13h.
            push    cs
            pop     ax
            mov     word [V_ROMMAIN], int13_main
            mov     [V_ROMMAIN + 2], ax
            push    ds
            pop     es
            push    ds
            push    cs
            pop     ds
            mov     si, stub_tmpl
            xor     di, di
            mov     cx, stub_end - stub_tmpl
            rep     movsb
            pop     ds

            mov     ax, 0x40
            mov     es, ax
            mov     al, [es:0x75]
            add     al, 0x80
            mov     [V_FIRST], al
            mov     al, [V_COUNT]
            add     [es:0x75], al

            xor     ax, ax
            mov     es, ax
            cli
            mov     eax, [es:0x13 * 4]
            mov     [V_OLD13], eax
            mov     word [es:0x13 * 4], STUB
            mov     ax, ds
            mov     [es:0x13 * 4 + 2], ax
            sti

            call    show_drives
            jmp     .done

.fail:      mov     si, str_fail
            call    print
            jmp     .release
.none:      mov     si, str_none
            call    print
            ; Leave the device reset, so the OS driver starts clean.
            mov     si, C_STATUS
            mov     ah, 1
            xor     ebx, ebx
            call    com_wr
.release:   ; Give the memory back if nothing took memory after us.
            mov     ax, 0x40
            mov     es, ax
            mov     ax, ds
            shr     ax, 6
            cmp     [es:0x13], ax
            jne     .done
            add     word [es:0x13], BLOCK_KB
.done:      pop     es
            pop     ds
            popad
            ret

; Find our function: the bus/devfn the BIOS gave, or the first such device.
locate_device:
            mov     ax, [cs:rom_bdf]
            mov     [V_BDF], ax
            cmp     ax, 0xffff
            je      .search
            xor     di, di
            call    pci_rd32
            cmp     ecx, (DEVICE_ID << 16) | 0x1af4
            je      .ok
.search:    mov     ax, 0xb102
            mov     cx, DEVICE_ID
            mov     dx, 0x1af4
            xor     si, si
            int     0x1a
            jc      .fail
            test    ah, ah
            jnz     .fail
            mov     [V_BDF], bx
.ok:        clc
            ret
.fail:      stc
            ret

; ---------------------------------------------------------------------------
; PCI BIOS configuration access. DI = register, BX is taken from V_BDF.
; Everything but the result register is preserved.
; ---------------------------------------------------------------------------
pci_rd8:                                    ; -> CL
            push    eax
            push    ebx
            push    edx
            mov     ax, 0xb108
            mov     bx, [V_BDF]
            int     0x1a
            pop     edx
            pop     ebx
            pop     eax
            ret

pci_rd32:                                   ; -> ECX
            push    eax
            push    ebx
            push    edx
            mov     ax, 0xb10a
            mov     bx, [V_BDF]
            int     0x1a
            pop     edx
            pop     ebx
            pop     eax
            ret

pci_wr8:                                    ; CL
            push    eax
            push    ebx
            push    edx
            mov     ax, 0xb10b
            mov     bx, [V_BDF]
            int     0x1a
            pop     edx
            pop     ebx
            pop     eax
            ret

pci_wr32:                                   ; ECX
            push    eax
            push    ebx
            push    edx
            mov     ax, 0xb10d
            mov     bx, [V_BDF]
            int     0x1a
            pop     edx
            pop     ebx
            pop     eax
            ret

; ---------------------------------------------------------------------------
; The VIRTIO_PCI_CAP_PCI_CFG window: AL = BAR, EDX = offset, AH = length.
; ---------------------------------------------------------------------------
win_select:
            push    ecx
            push    di
            movzx   di, byte [V_PCICFG]
            add     di, 4
            mov     cl, al
            call    pci_wr8                 ; cap.bar
            add     di, 4
            mov     ecx, edx
            call    pci_wr32                ; cap.offset
            add     di, 4
            movzx   ecx, ah
            call    pci_wr32                ; cap.length
            pop     di
            pop     ecx
            ret

win_rd:                                     ; -> EAX
            push    ebx
            push    ecx
            push    di
            mov     bl, ah
            call    win_select
            movzx   di, byte [V_PCICFG]
            add     di, 16
            call    pci_rd32                ; pci_cfg_data
            mov     eax, ecx
            cmp     bl, 4
            je      .done
            cmp     bl, 2
            je      .word
            movzx   eax, al
            jmp     .done
.word:      movzx   eax, ax
.done:      pop     di
            pop     ecx
            pop     ebx
            ret

win_wr:                                     ; EBX = value
            push    ecx
            push    di
            call    win_select
            movzx   di, byte [V_PCICFG]
            add     di, 16
            mov     ecx, ebx
            call    pci_wr32
            pop     di
            pop     ecx
            ret

; Common configuration: SI = register, AH = length.
com_rd:                                     ; -> EAX
            push    edx
            push    esi
            movzx   esi, si
            mov     edx, [V_COM_OFF]
            add     edx, esi
            mov     al, [V_COM_BAR]
            call    win_rd
            pop     esi
            pop     edx
            ret

com_wr:                                     ; EBX = value
            push    eax
            push    edx
            push    esi
            movzx   esi, si
            mov     edx, [V_COM_OFF]
            add     edx, esi
            mov     al, [V_COM_BAR]
            call    win_wr
            pop     esi
            pop     edx
            pop     eax
            ret

; Device configuration: SI = offset, 4 bytes -> EAX.
dev_rd32:
            push    edx
            push    esi
            movzx   esi, si
            mov     edx, [V_DEV_OFF]
            add     edx, esi
            mov     al, [V_DEV_BAR]
            mov     ah, 4
            call    win_rd
            pop     esi
            pop     edx
            ret

; Physical address of block offset SI -> EAX.
phys:
            movzx   eax, word [V_SEG]
            shl     eax, 4
            push    esi
            movzx   esi, si
            add     eax, esi
            pop     esi
            ret

; ---------------------------------------------------------------------------
; Walk the capability list for the VirtIO structures.
; ---------------------------------------------------------------------------
find_caps:
            mov     di, 0x34
            call    pci_rd8
            movzx   di, cl
            mov     dx, 48                  ; bound the walk
.next:      and     di, 0xfc
            jz      .end
            dec     dx
            jz      .end
            call    pci_rd8                 ; cap id
            cmp     cl, 0x09                ; vendor specific
            jne     .skip
            push    di
            add     di, 3
            call    pci_rd8                 ; cfg_type
            mov     bl, cl
            inc     di
            call    pci_rd8                 ; bar
            mov     bh, cl
            add     di, 4
            call    pci_rd32                ; offset
            mov     eax, ecx
            add     di, 8
            call    pci_rd32                ; notify_off_multiplier (notify only)
            pop     di
            cmp     bl, 1
            jne     .notcom
            mov     [V_COM_BAR], bh
            mov     [V_COM_OFF], eax
            or      byte [V_FOUND], 1
            jmp     .skip
.notcom:    cmp     bl, 2
            jne     .notntf
            mov     [V_NTF_BAR], bh
            mov     [V_NTF_OFF], eax
            mov     [V_NTF_MULT], ecx
            or      byte [V_FOUND], 2
            jmp     .skip
.notntf:    cmp     bl, 4
            jne     .notdev
            mov     [V_DEV_BAR], bh
            mov     [V_DEV_OFF], eax
            or      byte [V_FOUND], 4
            jmp     .skip
.notdev:    cmp     bl, 5
            jne     .skip
            mov     ax, di
            mov     [V_PCICFG], al
            or      byte [V_FOUND], 8
.skip:      inc     di
            call    pci_rd8                 ; next
            movzx   di, cl
            jmp     .next
.end:       cmp     byte [V_FOUND], 15
            jne     .fail
            clc
            ret
.fail:      stc
            ret

; ---------------------------------------------------------------------------
; Reset and set up the device with one virtqueue (VirtIO 1.2, 3.1.1).
; ---------------------------------------------------------------------------
dev_init:
            mov     si, C_STATUS
            mov     ah, 1
            xor     ebx, ebx
            call    com_wr                  ; reset
            mov     bl, ST_ACK
            call    com_wr
            mov     bl, ST_ACK | ST_DRIVER
            call    com_wr

            mov     si, C_DFSEL             ; device features 32-63
            mov     ah, 4
            mov     ebx, 1
            call    com_wr
            mov     si, C_DF
            mov     ah, 4
            call    com_rd
            test    al, 1                   ; VIRTIO_F_VERSION_1
            jz      .fail
            mov     si, C_GFSEL             ; accept only VERSION_1
            mov     ah, 4
            mov     ebx, 1
            call    com_wr
            mov     si, C_GF
            call    com_wr
            mov     si, C_GFSEL
            xor     ebx, ebx
            call    com_wr
            mov     si, C_GF
            call    com_wr

            mov     si, C_STATUS
            mov     ah, 1
            mov     ebx, ST_ACK | ST_DRIVER | ST_FEAT_OK
            call    com_wr
            mov     ah, 1
            call    com_rd
            test    al, ST_FEAT_OK
            jz      .fail

            mov     si, C_QSEL
            mov     ah, 2
            mov     ebx, QUEUE_IDX
            call    com_wr
            mov     si, C_QSIZE
            mov     ah, 2
            call    com_rd
            test    ax, ax
            jz      .fail
            mov     bx, QSIZE
            cmp     ax, bx
            jae     .size
            mov     bx, ax
.size:      mov     ax, bx
            dec     ax
            mov     [V_QMASK], ax
            movzx   ebx, bx
            mov     si, C_QSIZE
            mov     ah, 2
            call    com_wr

            push    es                      ; clear the ring
            push    ds
            pop     es
            mov     di, DESC
            mov     cx, BOUNCE - DESC
            xor     al, al
            rep     stosb
            pop     es
            mov     word [AVAIL], 1         ; VRING_AVAIL_F_NO_INTERRUPT
            mov     word [V_AVAIL_IDX], 0

            mov     si, DESC
            call    phys
            mov     ebx, eax
            mov     si, C_QDESC
            mov     ah, 4
            call    com_wr
            mov     si, C_QDESC + 4
            xor     ebx, ebx
            call    com_wr
            mov     si, AVAIL
            call    phys
            mov     ebx, eax
            mov     si, C_QAVAIL
            mov     ah, 4
            call    com_wr
            mov     si, C_QAVAIL + 4
            xor     ebx, ebx
            call    com_wr
            mov     si, USED
            call    phys
            mov     ebx, eax
            mov     si, C_QUSED
            mov     ah, 4
            call    com_wr
            mov     si, C_QUSED + 4
            xor     ebx, ebx
            call    com_wr

            mov     si, C_QNOFF
            mov     ah, 2
            call    com_rd
            movzx   eax, ax
            mul     dword [V_NTF_MULT]
            add     eax, [V_NTF_OFF]
            mov     [V_NTF_ADDR], eax

            mov     si, C_QENABLE
            mov     ah, 2
            mov     ebx, 1
            call    com_wr

            mov     si, C_STATUS
            mov     ah, 1
            mov     ebx, ST_ALL
            call    com_wr
            clc
            ret
.fail:      mov     si, C_STATUS
            mov     ah, 1
            mov     ebx, ST_FAILED
            call    com_wr
            stc
            ret

; Set the device up again if an OS driver reset it.
ensure_device:
            push    eax
            push    esi
            mov     si, C_STATUS
            mov     ah, 1
            call    com_rd
            cmp     al, ST_ALL
            je      .ok
            call    dev_init
            jc      .out
.ok:        clc
.out:       pop     esi
            pop     eax
            ret

; ---------------------------------------------------------------------------
; Virtqueue: descriptor 0 heads the chain set up by the caller.
; ---------------------------------------------------------------------------

; DI = descriptor offset, EAX = address, ECX = length, DX = flags, BX = next
set_desc:
            mov     [di], eax
            mov     dword [di + 4], 0
            mov     [di + 8], ecx
            mov     [di + 12], dx
            mov     [di + 14], bx
            ret

; Offer descriptor 0, notify, poll for completion. CF on timeout.
vq_submit:
            push    eax
            push    ebx
            push    ecx
            push    edx
            mov     ax, [V_AVAIL_IDX]
            mov     bx, ax
            and     bx, [V_QMASK]
            shl     bx, 1
            mov     word [AVAIL + 4 + bx], 0
            inc     ax
            mov     [V_AVAIL_IDX], ax
            mov     [AVAIL + 2], ax
            mov     al, [V_NTF_BAR]
            mov     edx, [V_NTF_ADDR]
            mov     ah, 2
            mov     ebx, QUEUE_IDX
            call    win_wr                  ; notify
            mov     ecx, 0x01000000
.poll:      mov     ax, [USED + 2]
            cmp     ax, [V_AVAIL_IDX]
            je      .done
            dec     ecx
            jnz     .poll
            stc
            jmp     .out
.done:      clc
.out:       pop     edx
            pop     ecx
            pop     ebx
            pop     eax
            ret

%ifndef SCSI
; ---------------------------------------------------------------------------
; virtio-blk.
; ---------------------------------------------------------------------------
blk_probe:
            mov     si, 4
            call    dev_rd32                ; capacity, high half
            mov     edx, eax
            xor     si, si
            call    dev_rd32                ; low half
            test    edx, edx
            jz      .small
            mov     eax, 0xffffffff         ; INT 13h stops at 2 TB
.small:     test    eax, eax
            jz      .none
            mov     si, V_DRIVES
            mov     [si + D_TOTAL], eax
            call    geometry
            mov     byte [V_COUNT], 1
.none:      ret

; EAX = LBA, BL = 1 to write. Transfers BOUNCE. Status in [V_XST].
xfer_one:
            mov     dword [HDR], 0          ; VIRTIO_BLK_T_IN
            test    bl, bl
            jz      .rd
            mov     byte [HDR], 1           ; VIRTIO_BLK_T_OUT
.rd:        mov     dword [HDR + 4], 0
            mov     [HDR + 8], eax
            mov     dword [HDR + 12], 0
            mov     byte [STATUS], 0xff
            mov     dh, bl                  ; keep the direction

            mov     di, DESC
            mov     si, HDR
            call    phys
            mov     ecx, 16
            push    dx
            mov     dx, F_NEXT
            mov     bx, 1
            call    set_desc
            pop     dx

            mov     di, DESC + 16
            mov     si, BOUNCE
            call    phys
            mov     ecx, 512
            mov     bx, 2
            test    dh, dh
            mov     dx, F_NEXT
            jnz     .out
            or      dx, F_WRITE
.out:       call    set_desc

            mov     di, DESC + 32
            mov     si, STATUS
            call    phys
            mov     ecx, 1
            mov     dx, F_WRITE
            xor     bx, bx
            call    set_desc

            call    vq_submit
            mov     al, 0x80                ; timeout
            jc      .st
            mov     al, 0x04                ; sector not found / read error
            cmp     byte [STATUS], 0
            jne     .st
            xor     al, al
.st:        mov     [V_XST], al
            ret
%else
; ---------------------------------------------------------------------------
; virtio-scsi.
; ---------------------------------------------------------------------------

; Run the CDB in V_CDB on target AL. BL = 0 no data, 1 data in, 2 data out
; (BOUNCE), ECX = data length. CF on failure.
scsi_cmd:
            pushad
            push    es
            mov     dl, al                  ; target
            mov     dh, bl                  ; direction
            mov     ebp, ecx                ; data length

            push    ds
            pop     es
            mov     di, REQ                 ; clear request and response
            mov     cx, 0x200
            xor     al, al
            rep     stosb
            mov     byte [REQ], 1           ; single-level LUN: 1, target, 40h, 0
            mov     [REQ + 1], dl
            mov     byte [REQ + 2], 0x40
            mov     si, V_CDB
            mov     di, REQ + 19
            mov     cx, 16
            rep     movsb
            mov     byte [RESP + 11], 0xff  ; until the device writes it

            mov     di, DESC                ; request
            mov     si, REQ
            call    phys
            movzx   ecx, word [V_REQLEN]
            mov     bx, 1
            push    dx
            mov     dx, F_NEXT
            call    set_desc
            pop     dx

            cmp     dh, 2
            jne     .in_none
            mov     di, DESC + 16           ; data out, then response
            mov     si, BOUNCE
            call    phys
            mov     ecx, ebp
            mov     bx, 2
            push    dx
            mov     dx, F_NEXT
            call    set_desc
            mov     di, DESC + 32
            mov     si, RESP
            call    phys
            movzx   ecx, word [V_RESPLEN]
            xor     bx, bx
            mov     dx, F_WRITE
            call    set_desc
            pop     dx
            jmp     .go

.in_none:   mov     di, DESC + 16           ; response, then data in
            mov     si, RESP
            call    phys
            movzx   ecx, word [V_RESPLEN]
            xor     bx, bx
            push    dx
            cmp     dh, 1
            mov     dx, F_WRITE
            jne     .nodata
            mov     dx, F_WRITE | F_NEXT
            mov     bx, 2
.nodata:    call    set_desc
            pop     dx
            cmp     dh, 1
            jne     .go
            mov     di, DESC + 32
            mov     si, BOUNCE
            call    phys
            mov     ecx, ebp
            xor     bx, bx
            push    dx
            mov     dx, F_WRITE
            call    set_desc
            pop     dx

.go:        call    vq_submit
            jc      .err
            cmp     byte [RESP + 11], 0     ; VIRTIO_SCSI_S_OK
            jne     .err
            cmp     byte [RESP + 10], 0     ; SCSI GOOD
            jne     .err
            pop     es
            popad
            clc
            ret
.err:       pop     es
            popad
            stc
            ret

; CDB helpers: clear V_CDB and set its first byte to AL.
cdb_start:
            push    di
            push    cx
            push    es
            push    ds
            pop     es
            mov     di, V_CDB
            mov     cx, 16
            push    ax
            xor     al, al
            rep     stosb
            pop     ax
            mov     [V_CDB], al
            pop     es
            pop     cx
            pop     di
            ret

scsi_scan:
            mov     si, 24
            call    dev_rd32                ; cdb_size
            cmp     eax, 16
            jb      .bad
            cmp     eax, 128 - 19
            ja      .bad
            add     ax, 19
            mov     [V_REQLEN], ax
            mov     si, 20
            call    dev_rd32                ; sense_size
            cmp     eax, 384 - 12
            ja      .bad
            add     ax, 12
            mov     [V_RESPLEN], ax

            mov     byte [V_TGT], 0
.target:    cmp     byte [V_COUNT], MAX_DRIVES
            jae     .done
            ; TEST UNIT READY, a few times to clear a unit attention.
            mov     cx, 3
.tur:       mov     al, 0x00
            call    cdb_start
            mov     al, [V_TGT]
            xor     bl, bl
            push    ecx
            xor     ecx, ecx
            call    scsi_cmd
            pop     ecx
            jnc     .inquiry
            loop    .tur
.inquiry:   mov     al, 0x12                ; INQUIRY, 36 bytes
            call    cdb_start
            mov     byte [V_CDB + 4], 36
            mov     al, [V_TGT]
            mov     bl, 1
            mov     ecx, 36
            call    scsi_cmd
            jc      .next
            test    byte [BOUNCE], 0xff     ; qualifier 0, direct access
            jnz     .next
            mov     cx, 2
.cap:       mov     al, 0x25                ; READ CAPACITY (10)
            call    cdb_start
            mov     al, [V_TGT]
            mov     bl, 1
            push    ecx
            mov     ecx, 8
            call    scsi_cmd
            pop     ecx
            jnc     .got_cap
            loop    .cap
            jmp     .next
.got_cap:   mov     eax, [BOUNCE + 4]       ; block length
            BSWAP_EAX
            cmp     eax, 512
            jne     .next
            mov     eax, [BOUNCE]           ; last LBA
            BSWAP_EAX
            cmp     eax, 0xffffffff
            je      .next
            inc     eax
            movzx   si, byte [V_COUNT]
            shl     si, 4
            add     si, V_DRIVES
            mov     [si + D_TOTAL], eax
            mov     dl, [V_TGT]
            mov     [si + D_TGT], dl
            call    geometry
            inc     byte [V_COUNT]
.next:      inc     byte [V_TGT]
            cmp     byte [V_TGT], 16
            jb      .target
.done:      ret
.bad:       mov     byte [V_COUNT], 0
            ret

; EAX = LBA, BL = 1 to write. Transfers BOUNCE. Status in [V_XST].
xfer_one:
            mov     cx, 2                   ; once more after a unit attention
.try:       push    eax
            mov     dh, bl
            mov     al, 0x28                ; READ (10)
            test    dh, dh
            jz      .rd
            mov     al, 0x2a                ; WRITE (10)
.rd:        call    cdb_start
            pop     eax
            push    eax
            BSWAP_EAX
            mov     [V_CDB + 2], eax
            mov     byte [V_CDB + 8], 1     ; one block
            mov     si, [V_CUR]
            mov     al, [si + D_TGT]
            mov     bl, 1
            test    dh, dh
            jz      .dir
            mov     bl, 2
.dir:       push    ecx
            mov     ecx, 512
            call    scsi_cmd
            pop     ecx
            pop     eax
            mov     bl, dh
            jnc     .ok
            loop    .try
            mov     byte [V_XST], 0x04
            ret
.ok:        mov     byte [V_XST], 0
            ret
%endif

; ---------------------------------------------------------------------------
; Disk helpers.
; ---------------------------------------------------------------------------

; LBA-assisted translation of [SI + D_TOTAL] (EAX).
geometry:
            push    eax
            push    ebx
            push    ecx
            push    edx
            mov     word [si + D_SPT], 63
            mov     ebx, 1024 * 16 * 63
            mov     cx, 16
.try:       cmp     eax, ebx
            jbe     .set
            shl     ebx, 1
            shl     cx, 1
            cmp     cx, 256
            jb      .try
            mov     cx, 255
.set:       mov     [si + D_HEADS], cx
            movzx   ebx, cx
            imul    ebx, ebx, 63
            xor     edx, edx
            div     ebx
            cmp     eax, 1024
            jbe     .cmax
            mov     eax, 1024
.cmax:      test    eax, eax
            jnz     .cmin
            inc     eax
.cmin:      mov     [si + D_CYLS], ax
            pop     edx
            pop     ecx
            pop     ebx
            pop     eax
            ret

; One sector at EAX through BOUNCE, BL = 1 to write. Preserves all the
; registers; the status is in [V_XST], CF set if it isn't 0.
xfer_sector:
            push    es
            pushad
            call    xfer_one
            popad
            pop     es
            cmp     byte [V_XST], 1
            cmc
            ret

; ES:DI to the smallest offset.
normalise:
            push    ax
            push    cx
            mov     ax, di
            shr     ax, 4
            mov     cx, es
            add     cx, ax
            mov     es, cx
            and     di, 0x0f
            pop     cx
            pop     ax
            ret

; Caller's ES:DI to BOUNCE.
copy_in:
            push    ds
            push    es
            push    si
            push    di
            push    cx
            mov     si, di
            mov     cx, ds
            push    es
            pop     ds
            mov     es, cx
            mov     di, BOUNCE
            mov     cx, 512
            rep     movsb
            pop     cx
            pop     di
            pop     si
            pop     es
            pop     ds
            ret

; BOUNCE to the caller's ES:DI.
copy_out:
            push    si
            push    di
            push    cx
            mov     si, BOUNCE
            mov     cx, 512
            rep     movsb
            pop     cx
            pop     di
            pop     si
            ret

; EAX = LBA, CX = sectors, ES:DI = buffer, BL = 1 to write.
; Returns CX = sectors done, AH = status, CF on error.
disk_rw:
            push    dx
            push    si
            push    eax
            push    es
            push    di
            xor     dx, dx
            call    normalise
.next:      test    cx, cx
            jz      .ok
            mov     si, [V_CUR]
            cmp     eax, [si + D_TOTAL]
            jae     .range
            test    bl, bl
            jz      .rd
            call    copy_in
            call    xfer_sector
            jc      .fail
            jmp     .adv
.rd:        call    xfer_sector
            jc      .fail
            call    copy_out
.adv:       add     di, 512
            call    normalise
            inc     eax
            inc     dx
            dec     cx
            jmp     .next
.ok:        mov     byte [V_XST], 0
            jmp     .done
.range:     mov     byte [V_XST], 0x04
.fail:
.done:      mov     cx, dx
            pop     di
            pop     es
            pop     eax
            pop     si
            pop     dx
            mov     ah, [V_XST]             ; status, CF if not 0
            cmp     ah, 1
            cmc
            ret

; ---------------------------------------------------------------------------
; INT 13h for our drives. Far call from the stub with DS = the block; the
; caller's DS is above the return address.
; ---------------------------------------------------------------------------
int13_main:
            sti                             ; as the BIOS's own disk services
            push    es
            pushad
            mov     bp, sp
            cld

            movzx   bx, byte [bp + F_EDX]   ; DL
            sub     bl, [V_FIRST]
            shl     bx, 4
            add     bx, V_DRIVES
            mov     [V_CUR], bx

            mov     al, [bp + F_EAX + 1]    ; AH
            cmp     al, 0x01
            je      fn_status
            call    ensure_device
            mov     ah, 0xaa                ; drive not ready
            jc      fn_error
            mov     al, [bp + F_EAX + 1]
            cmp     al, 0x02
            je      fn_read
            cmp     al, 0x03
            je      fn_write
            cmp     al, 0x08
            je      fn_params
            cmp     al, 0x15
            je      fn_type
            cmp     al, 0x41
            je      fn_ext_check
            cmp     al, 0x42
            je      fn_ext_read
            cmp     al, 0x43
            je      fn_ext_write
            cmp     al, 0x48
            je      fn_ext_params
            ; Nothing to do for these: reset, verify, format, initialise,
            ; seek, alternate reset, test ready, recalibrate, diagnostics,
            ; extended verify and seek.
            cmp     al, 0x00
            je      fn_ok
            cmp     al, 0x04
            je      fn_ok
            cmp     al, 0x05
            je      fn_ok
            cmp     al, 0x09
            je      fn_ok
            cmp     al, 0x0c
            je      fn_ok
            cmp     al, 0x0d
            je      fn_ok
            cmp     al, 0x10
            je      fn_ok
            cmp     al, 0x11
            je      fn_ok
            cmp     al, 0x14
            je      fn_ok
            cmp     al, 0x44
            je      fn_ok
            cmp     al, 0x47
            je      fn_ok
            mov     ah, 0x01                ; invalid function
            jmp     fn_error

fn_ok:      xor     ah, ah
fn_done:    mov     [bp + F_EAX + 1], ah
            mov     [V_LAST], ah
            test    ah, ah
            jnz     .err
            popad
            pop     es
            clc
            retf
.err:       popad
            pop     es
            stc
            retf

fn_error:   jmp     fn_done

fn_status:  mov     ah, [V_LAST]
            mov     [bp + F_EAX + 1], ah
            test    ah, ah
            jnz     .err
            popad
            pop     es
            clc
            retf
.err:       popad
            pop     es
            stc
            retf

; AH=02h/03h: AL sectors, CH/CL cylinder and sector, DH head, ES:BX.
fn_read:    xor     bl, bl
            jmp     chs_rw
fn_write:   mov     bl, 1
chs_rw:     mov     si, [V_CUR]
            movzx   eax, byte [bp + F_ECX]  ; CL
            and     al, 0x3f
            jz      .bad
            cmp     ax, [si + D_SPT]
            ja      .bad
            dec     ax
            push    eax                     ; sector - 1
            movzx   ecx, byte [bp + F_ECX + 1]
            movzx   edx, byte [bp + F_ECX]
            and     dl, 0xc0
            shl     edx, 2
            or      ecx, edx                ; cylinder
            movzx   edx, byte [bp + F_EDX + 1]  ; head
            cmp     dx, [si + D_HEADS]
            jae     .bad_pop
            movzx   eax, word [si + D_HEADS]
            imul    eax, ecx
            add     eax, edx
            movzx   ecx, word [si + D_SPT]
            imul    eax, ecx
            pop     ecx
            add     eax, ecx
            movzx   cx, byte [bp + F_EAX]   ; AL
            test    cx, cx
            jz      .bad
            mov     es, [bp + F_ES]
            mov     di, [bp + F_EBX]
            call    disk_rw
            mov     [bp + F_EAX], cl        ; AL = sectors done
            jmp     fn_done
.bad_pop:   pop     eax
.bad:       mov     byte [bp + F_EAX], 0
            mov     ah, 0x04
            jmp     fn_done

; AH=08h.
fn_params:  mov     si, [V_CUR]
            mov     ax, [si + D_CYLS]
            dec     ax                      ; last cylinder
            mov     [bp + F_ECX + 1], al    ; CH
            shr     ax, 2
            and     al, 0xc0
            or      al, [si + D_SPT]
            mov     [bp + F_ECX], al        ; CL
            mov     ax, [si + D_HEADS]
            dec     ax
            mov     [bp + F_EDX + 1], al    ; DH
            push    es
            mov     ax, 0x40
            mov     es, ax
            mov     al, [es:0x75]
            pop     es
            mov     [bp + F_EDX], al        ; DL = hard disks
            mov     byte [bp + F_EAX], 0
            jmp     fn_ok

; AH=15h: AH = 3 (fixed disk), CX:DX = sectors.
fn_type:    mov     si, [V_CUR]
            movzx   eax, word [si + D_CYLS]
            movzx   ecx, word [si + D_HEADS]
            imul    eax, ecx
            movzx   ecx, word [si + D_SPT]
            imul    eax, ecx
            mov     [bp + F_EDX], ax
            shr     eax, 16
            mov     [bp + F_ECX], ax
            xor     ah, ah
            mov     [V_LAST], ah
            mov     byte [bp + F_EAX + 1], 0x03
            popad
            pop     es
            clc
            retf

; AH=41h: EDD installation check.
fn_ext_check:
            cmp     word [bp + F_EBX], 0x55aa
            mov     ah, 0x01
            jne     fn_error
            mov     word [bp + F_EBX], 0xaa55
            mov     word [bp + F_ECX], 0x0001   ; fixed disk access (42h-44h, 47h, 48h)
            mov     ah, 0x30                    ; EDD 3.0
            mov     [bp + F_EAX + 1], ah
            mov     byte [V_LAST], 0
            popad
            pop     es
            clc
            retf

; AH=42h/43h: DS:SI = disk address packet.
fn_ext_read:
            xor     bl, bl
            jmp     ext_rw
fn_ext_write:
            mov     bl, 1
ext_rw:     push    ds
            mov     ds, [bp + F_CDS]
            mov     si, [bp + F_ESI]
            mov     al, [si]                ; packet size
            cmp     al, 0x10
            jb      .bad
            mov     cx, [si + 2]            ; blocks
            les     di, [si + 4]            ; buffer
            cmp     al, 0x18                ; a 64-bit flat buffer: not in real mode
            jb      .seg
            cmp     dword [si + 4], 0xffffffff
            je      .bad
.seg:       mov     edx, [si + 12]          ; LBA high
            mov     eax, [si + 8]           ; LBA low
            pop     ds
            test    edx, edx
            jz      .go
            xor     cx, cx
            mov     ah, 0x04
            jmp     .store
.go:        call    disk_rw                 ; CX = done, AH = status
.store:     push    ds
            mov     ds, [bp + F_CDS]
            mov     si, [bp + F_ESI]
            mov     [si + 2], cx            ; blocks transferred
            pop     ds
            jmp     fn_done
.bad:       pop     ds
            mov     ah, 0x01
            jmp     fn_done

; AH=48h: DS:SI = result buffer.
fn_ext_params:
            mov     bx, [V_CUR]
            push    ds
            push    es
            mov     es, [bp + F_CDS]
            mov     di, [bp + F_ESI]
            cmp     word [es:di], 0x1a
            jb      .bad
            mov     word [es:di + 2], 0x0002    ; CHS information valid
            movzx   eax, word [bx + D_CYLS]
            mov     [es:di + 4], eax
            movzx   eax, word [bx + D_HEADS]
            mov     [es:di + 8], eax
            movzx   eax, word [bx + D_SPT]
            mov     [es:di + 12], eax
            mov     eax, [bx + D_TOTAL]
            mov     [es:di + 16], eax
            mov     dword [es:di + 20], 0
            mov     word [es:di + 24], 512
            cmp     word [es:di], 0x1e
            jb      .short
            mov     dword [es:di + 26], 0xffffffff  ; no DPTE
            mov     word [es:di], 0x1e
            jmp     .ok
.short:     mov     word [es:di], 0x1a
.ok:        pop     es
            pop     ds
            jmp     fn_ok
.bad:       pop     es
            pop     ds
            mov     ah, 0x01
            jmp     fn_done

; ---------------------------------------------------------------------------
; Messages.
; ---------------------------------------------------------------------------

; Print the ASCIIZ string at CS:SI.
print:
            push    ax
            push    bx
            push    si
            mov     ah, 0x0e
            mov     bx, 0x0007
.next:      mov     al, [cs:si]
            test    al, al
            jz      .done
            int     0x10
            inc     si
            jmp     .next
.done:      pop     si
            pop     bx
            pop     ax
            ret

; Print EAX in decimal.
print_dec:
            pushad
            mov     ebx, 10
            xor     cx, cx
.div:       xor     edx, edx
            div     ebx
            push    dx
            inc     cx
            test    eax, eax
            jnz     .div
            mov     ah, 0x0e
            mov     bx, 0x0007
.out:       pop     dx
            mov     al, dl
            add     al, '0'
            int     0x10
            loop    .out
            popad
            ret

; Print AL as two hex digits.
print_hex8:
            push    ax
            push    bx
            push    cx
            mov     bx, 0x0007
            mov     cl, al
            shr     al, 4
            call    .digit
            mov     al, cl
            and     al, 0x0f
            call    .digit
            pop     cx
            pop     bx
            pop     ax
            ret
.digit:     add     al, '0'
            cmp     al, '9'
            jbe     .p
            add     al, 7
.p:         mov     ah, 0x0e
            int     0x10
            ret

show_drives:
            xor     cx, cx
.next:      cmp     cl, [V_COUNT]
            jae     .done
            mov     si, str_drive
            call    print
            mov     al, [V_FIRST]
            add     al, cl
            call    print_hex8
            mov     bx, cx
            shl     bx, 4
            add     bx, V_DRIVES
%ifdef SCSI
            mov     si, str_tgt
            call    print
            movzx   eax, byte [bx + D_TGT]
            call    print_dec
            mov     si, str_comma
%else
            mov     si, str_colon
%endif
            call    print
            mov     eax, [bx + D_TOTAL]
            shr     eax, 11                 ; MB
            call    print_dec
            mov     si, str_mb
            call    print
            inc     cx
            jmp     .next
.done:      ret

rom_code_end:
