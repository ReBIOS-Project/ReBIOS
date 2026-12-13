// SPDX-License-Identifier: GPL-2.0-only
//
// This file is part of ReBIOS.
// Copyright (C) 2026 Mintsuki and contributors
//
// ReBIOS is free software: you can redistribute it and/or modify it under the
// terms of the GNU General Public License version 2 as published by the Free
// Software Foundation.
//
// ReBIOS is distributed in the hope that it will be useful, but WITHOUT ANY
// WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
// FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
// details.
//
// You should have received a copy of the GNU General Public License along with
// ReBIOS. If not, see <https://www.gnu.org/licenses/>.

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <virt/vga.h>
#include <core.h>
#include <handoff.h>
#include <hw/lapic.h>
#include <hw/pci_assign.h>
#include <hw/pci_cfg.h>
#include <hw/pci_enum.h>
#include <hw/pci_regs.h>
#include <lib/bytes.h>
#include <lib/heap.h>
#include <lib/log.h>
#include <lib/spinlock.h>
#include <lib/time.h>
#include <lib/util.h>
#include <memory.h>
#include <sys/cpu.h>
#include <sys/mm.h>
#include <sys/simd.h>
#include <sys/smp.h>
#include <sys/thread.h>
#include <sys/x86.h>
#include <virt/gpt.h>
#include <virt/io.h>
#include <virt/layout.h>
#include <virt/mmio.h>
#include <virt/nsvm.h>
#include <virt/nvmx.h>
#include <virt/pci_plan.h>
#include <virt/pci_quirks.h>
#include <virt/pci_virt.h>
#include <virt/vcpu.h>
#include <virt/vga_draw.h>
#include <virt/vgabios.h>

#define WINDOW_BASE 0xa0000
#define WINDOW_SIZE 0x20000
#define PLANE_SIZE 0x10000
#define PORT_BASE 0x3b0
#define PORT_COUNT 0x30

#define SEQ_COUNT 5
#define SEQ_CLOCKING 0x01
#define SEQ_MAP_MASK 0x02
#define SEQ_CHAR_MAP 0x03
#define SEQ_MEMORY_MODE 0x04
#define SEQ_CLOCKING_8DOT 0x01
#define SEQ_CLOCKING_HALF 0x08
#define SEQ_CLOCKING_OFF 0x20
#define SEQ_MEMORY_SEQUENTIAL 0x04
#define SEQ_MEMORY_CHAIN4 0x08

#define CRTC_COUNT 0x19
#define CRTC_HTOTAL 0x00
#define CRTC_HDE 0x01
#define CRTC_VTOTAL 0x06
#define CRTC_OVERFLOW 0x07
#define CRTC_MAX_SCAN 0x09
#define CRTC_CURSOR_START 0x0a
#define CRTC_CURSOR_END 0x0b
#define CRTC_START_HIGH 0x0c
#define CRTC_START_LOW 0x0d
#define CRTC_CURSOR_HIGH 0x0e
#define CRTC_CURSOR_LOW 0x0f
#define CRTC_PRESET 0x08
#define CRTC_VRS 0x10
#define CRTC_VRE 0x11
#define CRTC_VDE 0x12
#define CRTC_OFFSET 0x13
#define CRTC_UNDERLINE 0x14
#define CRTC_MODE 0x17
#define CRTC_LINE_COMPARE 0x18
#define CRTC_VRE_PROTECT 0x80
#define CRTC_DOUBLE_SCAN 0x80
#define CRTC_CURSOR_OFF 0x20
#define CRTC_DWORD 0x40
#define CRTC_MODE_CMS 0x01
#define CRTC_MODE_SRS 0x02
#define CRTC_MODE_WRAP15 0x20
#define CRTC_MODE_BYTE 0x40

#define GC_COUNT 9
#define GC_SET_RESET 0x00
#define GC_ENABLE_SET_RESET 0x01
#define GC_COLOR_COMPARE 0x02
#define GC_ROTATE 0x03
#define GC_READ_MAP 0x04
#define GC_MODE 0x05
#define GC_MISC 0x06
#define GC_DONT_CARE 0x07
#define GC_BIT_MASK 0x08
#define GC_MODE_READ1 0x08
#define GC_MODE_INTERLEAVE 0x20
#define GC_MODE_256 0x40
#define GC_MISC_GRAPHICS 0x01

#define AC_COUNT 0x15
#define AC_MODE 0x10
#define AC_PLANE_ENABLE 0x12
#define AC_PANNING 0x13
#define AC_COLOR_SELECT 0x14
#define AC_INDEX_PAS 0x20
#define AC_MODE_LINE_GRAPHICS 0x04
#define AC_MODE_BLINK 0x08
#define AC_MODE_PAN_SPLIT 0x20
#define AC_MODE_P54 0x80

#define MISC_COLOR 0x01
#define MISC_CLOCK 0x0c
#define MISC_CLOCK_28 0x04

#define ST01_DISPLAY_OFF 0x01
#define ST01_RETRACE 0x08

// The dot clocks that the miscellaneous output register selects (IBM PS/2
// Hardware Interface Technical Reference, Common Interfaces, 84F9735, Figure
// 2-23), in Hz.
#define DOT_CLOCK_25 ((uint64_t)25175000)
#define DOT_CLOCK_28 ((uint64_t)28322000)
#define NS_PER_S ((uint64_t)1000000000)

// The cursor shows for 16 frames and hides for 16, characters with the blink
// attribute for 32 each.
#define CURSOR_FRAMES_SHIFT 4
#define BLINK_FRAMES_SHIFT 5

#define MAX_WIDTH 1024
#define MAX_HEIGHT 768
#define REFRESH_NS ((uint32_t)20000000)
// A frame begins no sooner than this many times as long as the processors took
// on the last one together, so that large pictures on slow processors leave
// the guest most of their time.
#define REDRAW_SHARE 4
// The longest piece of drawing that a processor's drawing thread does at once,
// with interrupts off as the guest's SIMD registers are set aside for it, but
// for the last line or row that it began.
#define PIECE_NS ((uint64_t)100000)
// A frame compares every line of a VBE mode's display this often, so that what
// the dirty flags do not show, devices' writes for instance, shows all the
// same.
#define COMPARE_ALL_NS ((uint64_t)1000000000)
// The longest the other processors wait out of the guest for the last pages of
// video memory to come back from the framebuffer.
#define LEAVE_PAUSE_NS ((uint64_t)250000)
// The lines of a frame that a processor takes at a time, an even number, as a
// double scan's second line is its first again.
#define SHARE_LINES 16
// A frame with fewer source lines to look at is one processor's alone.
#define SHARED_MIN 64

// The display tracks the guest's writes to the planes in chunks of plane
// address, 1 << CHUNK_SHIFT bytes each.
#define CHUNK_SHIFT 6
#define CHUNKS (PLANE_SIZE >> CHUNK_SHIFT)

#define NO_BANK UINT32_MAX

static struct {
    bool on;
    struct spinlock lock;
    uint8_t misc;
    uint8_t feature;
    uint8_t enable;
    uint8_t seq_index;
    uint8_t seq[SEQ_COUNT];
    uint8_t crtc_index;
    uint8_t crtc[CRTC_COUNT];
    uint8_t gc_index;
    uint8_t gc[GC_COUNT];
    uint8_t ac_index;
    bool ac_data_next;
    uint8_t ac[AC_COUNT];
    uint8_t pel_mask;
    uint8_t dac[256][3];
    uint8_t dac_read_index;
    uint8_t dac_write_index;
    uint8_t dac_step;
    bool dac_reading;
    uint8_t dac_latch[3];
    uint8_t latch[4];
    uint8_t *planes[4];
    bool dirty;
    // The chunks of plane address the guest wrote since the display last
    // showed them, and whether it wrote plane 2, which holds text modes'
    // fonts.
    uint64_t changed[CHUNKS / 64];
    bool font_changed;
    // The DAC takes 8 bits per primary, as VBE's function 08h can select.
    bool dac8;
    bool palette_dirty;
    // Where the guest's PCI configuration routes the legacy ranges, the ports
    // and the window, VGA_ROUTE_* (vga_route()): the ports' is read without
    // the lock as well.
    _Atomic(int) ports_route;
    int window_route;
} vga;

// The VBE modes, on video memory of their own, which the guest finds in the
// PCI memory of the bus that the display's VGA device is on.
static struct {
    bool present;
    uint8_t *vram;
    uintptr_t vram_phys;
    size_t vram_size;
    struct vga_vbe mode;
    size_t line_bytes;
    uint32_t start;
    // The bank the window at A0000h shows, while the interface is enabled.
    uint32_t window_bank;
    // Where the guest finds the video memory as its linear framebuffer, 0 if
    // nowhere.
    uintptr_t lfb;
    // While the guest's mode is the firmware framebuffer's own, shown from the
    // start of video memory, the first direct_size bytes of video memory are
    // that framebuffer, which nothing then has to copy to. Panning or flipping
    // pages ends that until the next mode set.
    size_t direct_size;
    bool direct;
    bool panned;
    // While the guest's mode leaves the framebuffer's, the framebuffer stays
    // the start of video memory to the guest as that comes back from it: the
    // pages still to read back, a bit for each, and the next to look at.
    bool leaving;
    uint64_t *leave_pages;
    size_t leave_next;
    // Whether the processor's dirty flags tell which pages of video memory the
    // guest wrote to, and those pages: since the frame shown began, and
    // through banks the window showed before, a bit for each.
    bool track;
    uint64_t *written;
    uint64_t *written_before;
    _Atomic(bool) written_before_any;
} vbe;

// The registers and palette a frame shows the planes through.
struct display_state {
    uint8_t clocking;
    uint8_t char_map;
    uint8_t gc_misc;
    uint8_t gc_mode;
    uint8_t crtc[CRTC_COUNT];
    uint8_t ac[AC_COUNT];
    uint8_t ac_pas;
    uint8_t pel_mask;
    bool dac8;
    uint8_t dac[256][3];
};

// The guest's register writes that the display shows from the scan line on
// that the beam reached next: the CRT controller's, the attribute
// controller's, its index's palette address source bit, the sequencer's
// clocking mode and character map select, the graphics controller's mode and
// miscellaneous registers, a DAC entry, and the PEL mask.
#define WRITE_CRTC 0
#define WRITE_AC 1
#define WRITE_AC_INDEX 2
#define WRITE_SEQ 3
#define WRITE_GC 4
#define WRITE_DAC 5
#define WRITE_PEL_MASK 6

// The writes a frame's log holds.
#define FRAME_WRITES 8192

struct frame_write {
    uint16_t line;
    uint8_t kind;
    uint8_t index;
    uint8_t value[3];
};

// A frame's writes, the frame beginning at the vertical retrace, when the CRT
// controller latches the start address (IBM PS/2 Hardware Interface Technical
// Reference, Common Interfaces, 84F9735, Figure 2-53), and the registers as it
// began. count is FRAME_WRITES + 1 where more came than the log holds.
struct frame_log {
    uint64_t frame;
    size_t count;
    struct display_state start;
    struct frame_write *writes;
};

// The frame the guest writes registers in, and the one before it; and where
// the last write fell, the frame and the scan line, which writes within a
// quarter of a scan line of it, in TSC ticks, share. A port access's writes
// share the time it was read at, once one of them needed it, and so whether
// the log takes them.
static struct {
    struct frame_log logs[2];
    size_t now;
    bool placed;
    uint64_t placed_tsc;
    uint64_t reuse_tsc;
    uint64_t frame;
    uint16_t line;
    bool access_timed;
    uint64_t access_tsc;
    bool access_ready;
} frames;

// How a VGA scan line of the frame is fetched: from the character clock at ma,
// in row row_scan, shown shift dots further left, or as the line above it
// again, as double scanning shows it; or blank; and the registers and colours
// it is made with: out.draw's where set is 0, else out.sets[set - 1]'s.
struct scan_plan {
    uint32_t ma;
    uint8_t row_scan;
    uint8_t shift;
    bool again;
    bool blank;
    uint16_t set;
};

// A rectangle of the framebuffer, empty where x0 is not below x1.
struct rect {
    uint32_t x0;
    uint32_t y0;
    uint32_t x1;
    uint32_t y1;
};

// The display, and how it is drawn: from the frame, which the VGA's planes
// make, or from a VBE mode's video memory, scaled into the back buffer, as
// large as the framebuffer and in its format, of which what changed goes to
// the framebuffer once the frame is all drawn.
static struct {
    // The VGA's frame, as made from the planes, and as last drawn.
    uint32_t *frame;
    uint32_t *shown;
    // The source's size, and the rectangle of the screen the display fills.
    uint32_t width;
    uint32_t height;
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
    // Scaled across as scale has it, and filtered down where filter_y is set.
    struct vga_draw_scale scale;
    bool filter_y;
    bool valid;
    // When the frame drawn began, how long the processors took on it, and when
    // the next may begin.
    uint64_t frame_start;
    _Atomic(uint64_t) frame_cost;
    uint64_t next_frame;
    uint32_t blink;
    uint32_t border;
    // The registers and palette the frame was last made with, what its scan
    // lines are made of and how, which of them are made again, whether the
    // display is blank, and the scan lines' common shape. Where the frame
    // shows the guest's writes from the scan lines they came at, sets holds
    // the registers and colours that each change made, and replayed is set.
    struct display_state state;
    struct vga_draw_frame draw;
    struct vga_draw_frame *sets;
    bool replayed;
    struct scan_plan plan[MAX_HEIGHT];
    bool made[MAX_HEIGHT];
    bool blank;
    bool graphics;
    struct vga_draw_scan scan;
    // What the VBE mode last showed: its mode, and the palette.
    bool vbe_valid;
    uint16_t vbe_bpp;
    size_t vbe_line_bytes;
    uint32_t vbe_start;
    uint32_t vbe_palette[256];
    // Whether the frame compares every line, whether the last went by the
    // dirty flags, and when a frame next compares every line anyway.
    bool vbe_compare_all;
    bool vbe_tracked;
    uint64_t vbe_compare_due;
    // Video memory as last drawn, as large as it, which the lines are compared
    // with.
    uint8_t *shadow;
    // The pixels of each source line that changed since the line was last
    // drawn, from first to end.
    uint32_t *changed_first;
    uint32_t *changed_end;
    // The back buffer, and the framebuffer's pixel format.
    uint8_t *back;
    unsigned int format;
} out;

// What a processor draws with: a VGA scan line, a display row, a source line
// of a VBE mode converted, two source lines scaled across, the display columns
// each holds, which was used last, and the frame they are of; and a band of
// SHARE_LINES display rows of a turned display.
struct vga_scratch {
    uint32_t *line;
    uint32_t *row;
    uint32_t *source;
    uint32_t *across[2];
    uint32_t across_line[2];
    uint32_t across_x0[2];
    uint32_t across_x1[2];
    size_t across_last;
    uint32_t generation;
    uint32_t *band;
    // The processor's drawing thread.
    struct thread thread;
};

// A share that a processor stopped partway through, and the line or row to go
// on from.
struct share_left {
    uint32_t share;
    uint32_t from;
};

// The frame being drawn, which every processor takes part in, SHARE_LINES
// lines at a time: first its source lines marked where they changed, then the
// display's rows drawn into the back buffer, then what changed copied to the
// framebuffer by one processor.
#define STEP_IDLE 0
#define STEP_DRAW 1
#define STEP_COPY 2

static struct {
    _Atomic(uint32_t) step;
    // Which frame it is, for what processors keep of one.
    _Atomic(uint32_t) generation;
    bool vbe;
    // Whether every line is drawn whatever changed.
    bool all;
    uint32_t mark_chunks;
    _Atomic(uint32_t) mark_next;
    _Atomic(uint32_t) mark_done;
    uint32_t draw_chunks;
    _Atomic(uint32_t) draw_next;
    _Atomic(uint32_t) draw_done;
    // The shares of source lines and of display rows that a processor stopped
    // partway through, which go on first, each listed once at most.
    struct spinlock left_lock;
    struct share_left *lines_left;
    _Atomic(uint32_t) lines_left_count;
    struct share_left *rows_left;
    _Atomic(uint32_t) rows_left_count;
    // The framebuffer's rectangle that each share of display rows changed,
    // which the copy goes through, and whether it copies the whole framebuffer
    // instead.
    struct rect *dirty;
    size_t dirty_count;
    bool whole;
    size_t copy_rect;
    uint32_t copy_row;
    // The processor that copies, which hands the copy on where its vCPU runs
    // while another's waits.
    _Atomic(struct cpu *) copier;
    // The processors taking part.
    _Atomic(uint32_t) busy;
} job;

// Whether a native driver has the GPU, as the guest's first access to its
// BARs, which a watch waits for, says: nothing is drawn from then on, as the
// driver may have the framebuffer, and nothing knows what state it leaves the
// GPU in.
static _Atomic(bool) gpu_taken;

// Each byte of a plane as its 8 dots' bits, the leftmost's in the lowest byte.
static uint64_t plane_spread[256];

static uint8_t rotate_right(uint8_t value, size_t count) {
    count &= 7;
    return (uint8_t)((value >> count) | (value << ((8 - count) & 7)));
}

// The graphics controller's function on data and the latches, for every plane.
static uint32_t logic(uint32_t data, uint32_t latches) {
    switch ((vga.gc[GC_ROTATE] >> 3) & 3) {
        case 1: {
            return data & latches;
        }
        case 2: {
            return data | latches;
        }
        case 3: {
            return data ^ latches;
        }
        default: {
            return data;
        }
    }
}

// The offset into the planes' address space of a CPU access, from the memory
// map the graphics controller selects; false where it decodes nothing.
static bool window_address(uint32_t offset, uint32_t *address) {
    switch ((vga.gc[GC_MISC] >> 2) & 3) {
        case 1: {
            *address = offset;
            return offset < 0x10000;
        }
        case 2: {
            *address = offset - 0x10000;
            return offset >= 0x10000 && offset < 0x18000;
        }
        case 3: {
            *address = offset - 0x18000;
            return offset >= 0x18000;
        }
        default: {
            *address = offset;
            return true;
        }
    }
}

// A byte for each plane, plane p's in bits 8p to 8p + 7: all ones in those of
// the planes a 4-bit mask selects.
static uint32_t plane_bytes(uint8_t planes) {
    return ((planes & 1) != 0 ? (uint32_t)0x000000ff : 0)
         | ((planes & 2) != 0 ? (uint32_t)0x0000ff00 : 0)
         | ((planes & 4) != 0 ? (uint32_t)0x00ff0000 : 0)
         | ((planes & 8) != 0 ? (uint32_t)0xff000000 : 0);
}

// Whether the graphics controller writes the processor's byte as it is to
// every plane: write mode 0, unrotated, replacing, without set/reset, every
// bit from the processor, as text modes and mode 13h keep it.
static bool write_identity(void) {
    return (vga.gc[GC_MODE] & 3) == 0 && (vga.gc[GC_ROTATE] & 0x1f) == 0
        && (vga.gc[GC_ENABLE_SET_RESET] & 0x0f) == 0 && vga.gc[GC_BIT_MASK] == 0xff;
}

// What the graphics controller makes of a CPU write's byte for each plane,
// from the latches as they are, as plane_bytes() lays them out.
static uint32_t write_results(uint8_t value) {
    if (write_identity()) {
        return value * (uint32_t)0x01010101;
    }
    uint8_t mode = vga.gc[GC_MODE] & 3;
    uint32_t latches = read_le32(vga.latch);
    if (mode == 1) {
        return latches;
    }
    uint8_t rotated = rotate_right(value, vga.gc[GC_ROTATE]);
    uint32_t set_reset = plane_bytes(vga.gc[GC_SET_RESET]);
    uint32_t mask = vga.gc[GC_BIT_MASK] * (uint32_t)0x01010101;
    uint32_t data;
    if (mode == 0) {
        uint32_t enable = plane_bytes(vga.gc[GC_ENABLE_SET_RESET]);
        data = (set_reset & enable) | (rotated * (uint32_t)0x01010101 & ~enable);
    } else if (mode == 2) {
        data = plane_bytes(value);
    } else {
        data = set_reset;
        mask &= rotated * (uint32_t)0x01010101;
    }
    return (logic(data, latches) & mask) | (latches & ~mask);
}

// A plane address the guest wrote to, in the planes of a 4-bit mask, for the
// display to show.
static void planes_changed(uint32_t address, uint8_t planes) {
    if (planes != 0) {
        uint32_t chunk = address >> CHUNK_SHIFT;
        vga.changed[chunk / 64] |= (uint64_t)1 << (chunk % 64);
        vga.font_changed |= (planes & 4) != 0;
    }
}

// The chunks of the plane addresses from low to high, all of which the guest
// wrote to, in the planes of a 4-bit mask, for the display to show.
static void planes_changed_range(uint32_t low, uint32_t high, uint8_t planes) {
    if (planes == 0) {
        return;
    }
    size_t last = high >> CHUNK_SHIFT;
    // A word of chunks at a time.
    for (size_t chunk = low >> CHUNK_SHIFT; chunk <= last; ) {
        size_t bit = chunk % 64;
        size_t n = last - chunk + 1 < 64 - bit ? last - chunk + 1 : 64 - bit;
        uint64_t bits = n == 64 ? ~(uint64_t)0 : (((uint64_t)1 << n) - 1) << bit;
        vga.changed[chunk / 64] |= bits;
        chunk += n;
    }
    vga.font_changed |= (planes & 4) != 0;
}

// length bytes at to of plane p's bytes of results, byte k the k % size'th,
// eight at a time where they can be.
static void fill_pattern(
    uint8_t *to,
    size_t length,
    const uint32_t *results,
    size_t size,
    size_t p
) {
    uint8_t pattern[8];
    for (size_t j = 0; j < 8; j++) {
        pattern[j] = (uint8_t)(results[j & (size - 1)] >> (8 * p));
    }
    size_t k = 0;
    for (; k < length && ((uintptr_t)(to + k) & 7) != 0; k++) {
        to[k] = pattern[k & 7];
    }
    // From an aligned k on, the eight bytes are the pattern turned by k.
    uint64_t word = 0;
    for (size_t j = 0; j < 8; j++) {
        word |= (uint64_t)pattern[(k + j) & 7] << (8 * j);
    }
    size_t quads = (length - k) / 8;
    bytes_fill_quads(to + k, word, quads);
    for (k += quads * 8; k < length; k++) {
        to[k] = pattern[k & 7];
    }
}

// fill_pattern() where the addressing takes every 2^bits'th byte, from first
// on, each to its address with those low bits clear: eight bytes at a time
// where they can be, the bytes between them kept.
static void fill_strided(
    uint8_t *plane,
    uint32_t base,
    size_t first,
    size_t length,
    const uint32_t *results,
    size_t size,
    size_t p,
    unsigned int bits
) {
    uint32_t period = (uint32_t)1 << bits;
    uint32_t low_bits = period - 1;
    size_t k = first;
    for (; k < length && ((base + (uint32_t)k) & ~low_bits & 7) != 0; k += period) {
        plane[(base + (uint32_t)k) & ~low_bits] = (uint8_t)(results[k & (size - 1)] >> (8 * p));
    }
    // From an aligned address on, every eight bytes take the same bytes.
    uint64_t mask = 0;
    uint64_t word = 0;
    for (size_t j = 0; j < 8; j += period) {
        mask |= (uint64_t)0xff << (8 * j);
        word |= (uint64_t)(uint8_t)(results[(k + j) & (size - 1)] >> (8 * p)) << (8 * j);
    }
    for (; k + 8 - period < length; k += 8) {
        uint64_t *at = (uint64_t *)(void *)(plane + ((base + (uint32_t)k) & ~low_bits));
        *at = (*at & ~mask) | word;
    }
    for (; k < length; k += period) {
        plane[(base + (uint32_t)k) & ~low_bits] = (uint8_t)(results[k & (size - 1)] >> (8 * p));
    }
}

// fill_strided() for the bytes of data as they are, byte k to the plane where
// fill_strided() stores byte k of the pattern.
static void copy_strided(
    uint8_t *plane,
    uint32_t base,
    size_t first,
    size_t length,
    const uint8_t *data,
    unsigned int bits
) {
    uint32_t period = (uint32_t)1 << bits;
    uint32_t low_bits = period - 1;
    size_t k = first;
    for (; k < length && ((base + (uint32_t)k) & ~low_bits & 7) != 0; k += period) {
        plane[(base + (uint32_t)k) & ~low_bits] = data[k];
    }
    // From an aligned address on, the bytes that reach eight of the plane's
    // are where they lie in eight bytes of data.
    uint64_t mask = 0;
    for (size_t j = 0; j < 8; j += period) {
        mask |= (uint64_t)0xff << (8 * j);
    }
    for (; k + 8 <= length; k += 8) {
        uint64_t *at = (uint64_t *)(void *)(plane + ((base + (uint32_t)k) & ~low_bits));
        uint64_t bytes = *(const uint64_t *)(const void *)(data + k);
        *at = (*at & ~mask) | (bytes & mask);
    }
    for (; k < length; k += period) {
        plane[(base + (uint32_t)k) & ~low_bits] = data[k];
    }
}

// planes_run() a plane at a time: with results, element byte i's for every
// element, and otherwise the bytes of data as they are, as the identity write
// state makes them; bits is how many low address bits choose planes.
static void planes_run_planes(
    uint32_t base,
    size_t length,
    size_t size,
    const uint8_t *data,
    const uint32_t *results,
    uint8_t map,
    unsigned int bits
) {
    uint32_t period = (uint32_t)1 << bits;
    uint32_t low_bits = period - 1;
    uint8_t touched = 0;
    for (size_t p = 0; p < 4; p++) {
        if ((map & ((uint32_t)1 << p)) == 0) {
            continue;
        }
        size_t first = (p - base) & low_bits;
        if (first >= length) {
            continue;
        }
        touched |= (uint8_t)((uint32_t)1 << p);
        uint8_t *plane = vga.planes[p];
        if (results == NULL && bits == 0) {
            bytes_copy(plane + base, data, length);
            continue;
        }
        if (results == NULL) {
            copy_strided(plane, base, first, length, data, bits);
            continue;
        }
        if (bits == 0) {
            fill_pattern(plane + base, length, results, size, p);
            continue;
        }
        fill_strided(plane, base, first, length, results, size, p, bits);
    }
    planes_changed_range(base & ~low_bits, (base + (uint32_t)length - 1) & ~low_bits, touched);
}

// planes_write() for length bytes of window addresses from base on, one after
// another and none past the planes' end, whose byte k is what the graphics
// controller makes of data[k], or of data[k % size] where same is true: as
// fast as the addressing mode allows, the byte reaching the same planes at the
// same address as there.
static void planes_run(
    uint32_t base,
    size_t length,
    size_t size,
    const uint8_t *data,
    bool same,
    uint8_t map
) {
    bool chain4 = (vga.seq[SEQ_MEMORY_MODE] & SEQ_MEMORY_CHAIN4) != 0;
    bool odd_even = !chain4 && (vga.seq[SEQ_MEMORY_MODE] & SEQ_MEMORY_SEQUENTIAL) == 0;
    // Each byte of an element, or of each element where they differ, as the
    // graphics controller makes it, plane p's in bits 8p to 8p + 7.
    uint32_t results[8];
    if (same) {
        for (size_t i = 0; i < size; i++) {
            results[i] = write_results(data[i]);
        }
    }
    // A plane at a time where it can: the bytes that reach plane p are those
    // whose addresses' low bits that choose planes, none, one, or two, have
    // p's value there, each at its address with those bits clear.
    if (same || write_identity()) {
        unsigned int bits = 0;
        if (chain4) {
            bits = 2;
        } else if (odd_even) {
            bits = 1;
        }
        planes_run_planes(base, length, size, data, same ? results : NULL, map, bits);
        return;
    }
    uint8_t touched = 0;
    size_t i = 0;
    for (size_t k = 0; k < length; k++) {
        uint32_t result = same ? results[i] : write_results(data[k]);
        i = i + 1 == size ? 0 : i + 1;
        uint32_t address = base + (uint32_t)k;
        // Chain-4 addressing takes one plane at each address, and odd/even
        // addressing two, a byte of the result each.
        if (chain4) {
            uint32_t p = address & 3;
            if ((map & ((uint32_t)1 << p)) != 0) {
                vga.planes[p][address & ~(uint32_t)3] = (uint8_t)(result >> (8 * p));
                touched |= (uint8_t)((uint32_t)1 << p);
            }
            continue;
        }
        if (odd_even) {
            uint32_t p = address & 1;
            uint8_t planes = map & (uint8_t)((uint32_t)5 << p);
            address &= ~(uint32_t)1;
            if ((planes & ((uint32_t)1 << p)) != 0) {
                vga.planes[p][address] = (uint8_t)(result >> (8 * p));
            }
            if ((planes & ((uint32_t)4 << p)) != 0) {
                vga.planes[p + 2][address] = (uint8_t)(result >> (8 * (p + 2)));
            }
            touched |= planes;
            continue;
        }
        touched |= map;
        for (size_t q = 0; q < 4; q++) {
            if ((map & ((uint32_t)1 << q)) != 0) {
                vga.planes[q][address] = (uint8_t)(result >> (8 * q));
            }
        }
    }
    uint32_t low = base;
    uint32_t high = base + (uint32_t)length - 1;
    if (chain4) {
        low &= ~(uint32_t)3;
        high &= ~(uint32_t)3;
    } else if (odd_even) {
        low &= ~(uint32_t)1;
        high &= ~(uint32_t)1;
    }
    planes_changed_range(low, high, touched);
}

// planes_run() where the same byte goes to every plane that sequential
// addressing reaches, as a fill: each plane's bytes set at once.
static void planes_fill(uint32_t base, size_t length, uint8_t value, uint8_t map) {
    uint32_t result = write_results(value);
    for (size_t p = 0; p < 4; p++) {
        if ((map & ((uint32_t)1 << p)) != 0) {
            bytes_fill(vga.planes[p] + base, (uint8_t)(result >> (8 * p)), length);
        }
    }
    planes_changed_range(base, base + (uint32_t)length - 1, map);
}

// CPU writes of count elements of size bytes, the first at offset into the
// window and each next one step bytes on, all within a page, which the memory
// map decodes all of or none of: element n's byte i is data[n * size + i], or
// data[i] for every element where same is true. Each byte reaches the planes
// that the map mask and the addressing mode select, with what the graphics
// controller makes of it from the latches, which writes leave as they are.
static void planes_write(
    uint32_t offset,
    int64_t step,
    size_t size,
    size_t count,
    const uint8_t *data,
    bool same
) {
    uint32_t first;
    if (!window_address(offset, &first)) {
        return;
    }
    uint8_t map = vga.seq[SEQ_MAP_MASK] & 0x0f;
    bool chain4 = (vga.seq[SEQ_MEMORY_MODE] & SEQ_MEMORY_CHAIN4) != 0;
    bool odd_even = !chain4 && (vga.seq[SEQ_MEMORY_MODE] & SEQ_MEMORY_SEQUENTIAL) == 0;
    uint32_t results[8];
    for (size_t n = 0; n < count; n++) {
        uint32_t at = first + (uint32_t)((uint64_t)step * n);
        for (size_t i = 0; i < size; i++) {
            if (n == 0 || !same) {
                results[i] = write_results(data[same ? i : n * size + i]);
            }
            uint32_t address = at + (uint32_t)i;
            // Chain-4 addressing takes one plane at each address, odd/even
            // addressing two, sequential addressing every plane.
            if (chain4) {
                uint32_t p = address & 3;
                address &= (PLANE_SIZE - 1) & ~(uint32_t)3;
                if ((map & ((uint32_t)1 << p)) != 0) {
                    planes_changed(address, (uint8_t)((uint32_t)1 << p));
                    vga.planes[p][address] = (uint8_t)(results[i] >> (8 * p));
                }
                continue;
            }
            if (odd_even) {
                uint32_t p = address & 1;
                uint8_t planes = map & (uint8_t)((uint32_t)5 << p);
                address &= (PLANE_SIZE - 1) & ~(uint32_t)1;
                planes_changed(address, planes);
                if ((planes & ((uint32_t)1 << p)) != 0) {
                    vga.planes[p][address] = (uint8_t)(results[i] >> (8 * p));
                }
                if ((planes & ((uint32_t)4 << p)) != 0) {
                    vga.planes[p + 2][address] = (uint8_t)(results[i] >> (8 * (p + 2)));
                }
                continue;
            }
            address &= PLANE_SIZE - 1;
            planes_changed(address, map);
            for (size_t p = 0; p < 4; p++) {
                if ((map & ((uint32_t)1 << p)) != 0) {
                    vga.planes[p][address] = (uint8_t)(results[i] >> (8 * p));
                }
            }
        }
    }
    vga.dirty = true;
}

// planes_write() for a string store's elements: those one after another,
// upwards, whose plane addresses run on without wrapping, as a fill or a run,
// and any others as planes_write() takes them.
static void planes_write_string(
    uint32_t offset,
    int64_t step,
    size_t size,
    size_t count,
    const uint8_t *data,
    bool same
) {
    uint32_t first;
    if (!window_address(offset, &first)) {
        return;
    }
    uint32_t base = first & (PLANE_SIZE - 1);
    size_t length = size * count;
    if (count < 2 || (size_t)step != size || base + length > PLANE_SIZE) {
        planes_write(offset, step, size, count, data, same);
        return;
    }
    uint8_t map = vga.seq[SEQ_MAP_MASK] & 0x0f;
    uint8_t addressing = vga.seq[SEQ_MEMORY_MODE] & (SEQ_MEMORY_CHAIN4 | SEQ_MEMORY_SEQUENTIAL);
    if (same && size == 1 && addressing == SEQ_MEMORY_SEQUENTIAL) {
        planes_fill(base, length, data[0], map);
    } else {
        planes_run(base, length, size, data, same, map);
    }
    vga.dirty = true;
}

static void mem_write(uint32_t offset, uint8_t value) {
    planes_write(offset, 1, 1, 1, &value, true);
}

static uint8_t mem_read(uint32_t offset) {
    uint32_t address;
    if (!window_address(offset, &address)) {
        return 0xff;
    }
    unsigned int plane;
    if ((vga.seq[SEQ_MEMORY_MODE] & SEQ_MEMORY_CHAIN4) != 0) {
        plane = address & 3;
        address &= ~(uint32_t)3;
    } else if ((vga.seq[SEQ_MEMORY_MODE] & SEQ_MEMORY_SEQUENTIAL) == 0) {
        plane = (vga.gc[GC_READ_MAP] & 2) | (address & 1);
        address &= ~(uint32_t)1;
    } else {
        plane = vga.gc[GC_READ_MAP] & 3;
    }
    address &= PLANE_SIZE - 1;

    for (size_t p = 0; p < 4; p++) {
        vga.latch[p] = vga.planes[p][address];
    }
    if ((vga.gc[GC_MODE] & GC_MODE_READ1) == 0) {
        return vga.latch[plane];
    }
    // Colour compare: ones where every plane that counts matches.
    uint8_t differ = 0;
    for (size_t p = 0; p < 4; p++) {
        if ((vga.gc[GC_DONT_CARE] & ((uint32_t)1 << p)) != 0) {
            differ |= vga.latch[p]
                    ^ ((vga.gc[GC_COLOR_COMPARE] & ((uint32_t)1 << p)) != 0 ? 0xff : 0x00);
        }
    }
    return (uint8_t)~differ;
}

// mem_read() for count elements of size bytes in read mode 0, one after
// another upwards from offset: the bytes of the planes that the addressing
// mode and the read map select, the latches left as the last byte's read
// leaves them. False, with nothing read, where they do not all lie in the
// planes so.
static bool planes_read_string(
    uint32_t offset,
    int64_t step,
    size_t size,
    size_t count,
    uint8_t *data
) {
    size_t length = size * count;
    uint32_t first;
    uint32_t last;
    if (count < 2 || (size_t)step != size || (vga.gc[GC_MODE] & GC_MODE_READ1) != 0) {
        return false;
    }
    if (!window_address(offset, &first) || !window_address(offset + (uint32_t)length - 1, &last)
     || first + length > PLANE_SIZE) {
        return false;
    }
    uint32_t low_bits = 0;
    if ((vga.seq[SEQ_MEMORY_MODE] & SEQ_MEMORY_CHAIN4) != 0) {
        low_bits = 3;
        for (size_t k = 0; k < length; k++) {
            uint32_t address = first + (uint32_t)k;
            data[k] = vga.planes[address & 3][address & ~low_bits];
        }
    } else if ((vga.seq[SEQ_MEMORY_MODE] & SEQ_MEMORY_SEQUENTIAL) == 0) {
        low_bits = 1;
        unsigned int odd = vga.gc[GC_READ_MAP] & 2;
        for (size_t k = 0; k < length; k++) {
            uint32_t address = first + (uint32_t)k;
            data[k] = vga.planes[odd | (address & 1)][address & ~low_bits];
        }
    } else {
        bytes_copy(data, vga.planes[vga.gc[GC_READ_MAP] & 3] + first, length);
    }
    uint32_t at = (first + (uint32_t)length - 1) & ~low_bits;
    for (size_t p = 0; p < 4; p++) {
        vga.latch[p] = vga.planes[p][at];
    }
    return true;
}

static bool vbe_on(void) {
    return vbe.present && vbe.mode.on;
}

// Video memory as the guest reaches it now.
static uint8_t *vram_at(size_t offset) {
    if (vbe.direct && offset < vbe.direct_size) {
        return (uint8_t *)(uintptr_t)core_handoff->video.framebuffer.base + offset;
    }
    return vbe.vram + offset;
}

static void vram_clear(size_t size) {
    uint64_t done = 0;
    if (vbe.direct) {
        done = size < vbe.direct_size ? size : vbe.direct_size;
        bytes_fill(vram_at(0), 0, done);
    }
    // What comes back from the framebuffer meanwhile is cleared too.
    if (vbe.leaving) {
        done = 0;
    }
    bytes_fill(vbe.vram + done, 0, size - done);
}

// Video memory's byte at offset as the guest reaches it now, and while the
// framebuffer's part comes back, there too.
static void vram_write(size_t offset, uint8_t byte) {
    *vram_at(offset) = byte;
    if (vbe.leaving && offset < vbe.direct_size) {
        vbe.vram[offset] = byte;
    }
}

// Maps size bytes of video memory from offset on at gpa, as the guest reaches
// them now.
static void map_vram(uintptr_t gpa, size_t offset, size_t size) {
    if (vbe.direct && offset < vbe.direct_size) {
        size_t n = vbe.direct_size - offset < size ? vbe.direct_size - offset : size;
        gpt_map(
            gpa, core_handoff->video.framebuffer.base + offset, n,
            GPT_RWX | (vbe.track ? GPT_DIRTY : 0), MT_WC
        );
        gpa += n;
        offset += n;
        size -= n;
    }
    if (size != 0) {
        gpt_map(gpa, vbe.vram_phys + offset, size, GPT_RWX | (vbe.track ? GPT_DIRTY : 0), MT_WB);
    }
}

// While a VBE mode is on, the window's first 64 KiB show a bank of its video
// memory, normally mapped there directly, and the rest nothing: where in video
// memory offset is, false for nothing.
static bool vbe_window_at(uint32_t offset, size_t *at) {
    *at = ((size_t)vbe.mode.bank << 16) + offset;
    return offset < PLANE_SIZE && *at < vbe.vram_size;
}

// In direct mode the window may show the framebuffer, which a guest
// instruction that the hypervisor carries out then reads through it: an
// exception to the hypervisor never reading the framebuffer, as the read is
// the guest's own.
static uint8_t window_byte_read(bool vbe_mode, uint32_t offset) {
    if (vbe_mode) {
        size_t at;
        return vbe_window_at(offset, &at) ? *vram_at(at) : 0xff;
    }
    return mem_read(offset);
}

// The pages of video memory that size bytes from offset into the window reach,
// as written for the next frame to show: the hypervisor's writes for the
// guest, as a run's, leave no dirty flags. With the VGA lock held.
static void window_mark_written(uint64_t offset, uint64_t size) {
    size_t at;
    if (!vbe.track || size == 0 || !vbe_window_at((uint32_t)offset, &at)) {
        return;
    }
    size_t end = at + (size < PLANE_SIZE - offset ? size : PLANE_SIZE - offset);
    if (end > vbe.vram_size) {
        end = vbe.vram_size;
    }
    for (size_t page = at / PAGE_SIZE; page < page_count(end); page++) {
        vbe.written_before[page / 64] |= (uint64_t)1 << (page % 64);
    }
    atomic_store_explicit(&vbe.written_before_any, true, memory_order_relaxed);
}

// window_mark_written() of count elements of size bytes, the first at offset
// and each next one step bytes on.
static void window_mark_elements(uint64_t offset, size_t size, int64_t step, size_t count) {
    if (count == 0) {
        return;
    }
    uint64_t last = offset + (uint64_t)step * (count - 1);
    uint64_t low = step < 0 ? last : offset;
    uint64_t high = (step < 0 ? offset : last) + size;
    window_mark_written(low, high - low);
}

static void window_byte_write(bool vbe_mode, uint32_t offset, uint8_t byte) {
    size_t at;
    if (!vbe_mode) {
        mem_write(offset, byte);
    } else if (vbe_window_at(offset, &at)) {
        vram_write(at, byte);
    }
}

static uint64_t window_read(struct vcpu *v, void *ctx, uint64_t offset, size_t size) {
    (void)v;
    (void)ctx;
    uint64_t value = 0;
    spinlock_acquire(&vga.lock);
    if (vga.window_route != VGA_ROUTE_EMULATED) {
        spinlock_release(&vga.lock);
        return size < 8 ? ((uint64_t)1 << (8 * size)) - 1 : UINT64_MAX;
    }
    bool vbe_mode = vbe_on();
    for (size_t i = 0; i < size; i++) {
        value |= (uint64_t)window_byte_read(vbe_mode, (uint32_t)(offset + i)) << (8 * i);
    }
    spinlock_release(&vga.lock);
    return value;
}

static void window_write(struct vcpu *v, void *ctx, uint64_t offset, size_t size, uint64_t value) {
    (void)v;
    (void)ctx;
    spinlock_acquire(&vga.lock);
    if (vga.window_route != VGA_ROUTE_EMULATED) {
        spinlock_release(&vga.lock);
        return;
    }
    if (!vbe_on()) {
        // Naturally aligned, the access is all within one of the windows the
        // memory map select chooses, or all outside it.
        uint8_t bytes[8];
        write_le64(bytes, value);
        planes_write((uint32_t)offset, (int64_t)size, size, 1, bytes, false);
    } else {
        for (size_t i = 0; i < size; i++) {
            window_byte_write(true, (uint32_t)(offset + i), (uint8_t)(value >> (8 * i)));
        }
        window_mark_written(offset, size);
    }
    spinlock_release(&vga.lock);
}

static void window_read_string(
    struct vcpu *v,
    void *ctx,
    uint64_t offset,
    size_t size,
    int64_t step,
    uint8_t *data,
    size_t count
) {
    (void)v;
    (void)ctx;
    spinlock_acquire(&vga.lock);
    if (vga.window_route != VGA_ROUTE_EMULATED) {
        memset(data, 0xff, size * count);
        spinlock_release(&vga.lock);
        return;
    }
    bool vbe_mode = vbe_on();
    if (vbe_mode || !planes_read_string((uint32_t)offset, step, size, count, data)) {
        for (size_t n = 0; n < count; n++) {
            uint32_t at = (uint32_t)(offset + (uint64_t)step * n);
            for (size_t i = 0; i < size; i++) {
                data[n * size + i] = window_byte_read(vbe_mode, at + (uint32_t)i);
            }
        }
    }
    spinlock_release(&vga.lock);
}

static void window_write_string(
    struct vcpu *v,
    void *ctx,
    uint64_t offset,
    size_t size,
    int64_t step,
    const uint8_t *data,
    bool same,
    size_t count
) {
    (void)v;
    (void)ctx;
    spinlock_acquire(&vga.lock);
    if (vga.window_route != VGA_ROUTE_EMULATED) {
        spinlock_release(&vga.lock);
        return;
    }
    if (!vbe_on()) {
        planes_write_string((uint32_t)offset, step, size, count, data, same);
    } else {
        for (size_t n = 0; n < count; n++) {
            uint32_t at = (uint32_t)(offset + (uint64_t)step * n);
            const uint8_t *element = same ? data : data + n * size;
            for (size_t i = 0; i < size; i++) {
                window_byte_write(true, at + (uint32_t)i, element[i]);
            }
        }
        window_mark_elements(offset, size, step, count);
    }
    spinlock_release(&vga.lock);
}

// MOVSB through write mode 1 with planar addressing, as screen-to-screen
// copies use it: each byte read loads the latches from its address in every
// plane, and each write stores them in the planes the map mask enables, the
// data the processor moves going nowhere.
static bool latch_copies(size_t size) {
    uint8_t addressing = vga.seq[SEQ_MEMORY_MODE] & (SEQ_MEMORY_CHAIN4 | SEQ_MEMORY_SEQUENTIAL);
    return size == 1 && (vga.gc[GC_MODE] & 3) == 1 && addressing == SEQ_MEMORY_SEQUENTIAL;
}

// latches_move() of count bytes one after another, upwards where step is 1 and
// downwards where it is -1, from plane addresses from on to to on, neither run
// wrapping: as each plane's memmove(), where no byte read is one the move
// wrote before, and the latches left with the last byte read. False, having
// moved nothing, for anything else.
static bool latches_block(uint32_t from, uint32_t to, int64_t step, size_t count, uint8_t planes) {
    from &= PLANE_SIZE - 1;
    to &= PLANE_SIZE - 1;
    uint32_t span = (uint32_t)count - 1;
    uint32_t from_low;
    uint32_t to_low;
    uint32_t last;
    if (step == 1) {
        if (from + span >= PLANE_SIZE || to + span >= PLANE_SIZE
         || (to > from && to - from < count)) {
            return false;
        }
        from_low = from;
        to_low = to;
        last = from + span;
    } else if (step == -1) {
        if (from < span || to < span || (from > to && from - to < count)) {
            return false;
        }
        from_low = from - span;
        to_low = to - span;
        last = from_low;
    } else {
        return false;
    }
    for (size_t p = 0; p < 4; p++) {
        vga.latch[p] = vga.planes[p][last];
    }
    for (size_t p = 0; p < 4; p++) {
        if ((planes & ((uint32_t)1 << p)) != 0) {
            bytes_move(vga.planes[p] + to_low, vga.planes[p] + from_low, count);
        }
    }
    planes_changed_range(to_low, to_low + span, planes);
    return true;
}

static void latches_move(uint32_t source, uint32_t destination, int64_t step, size_t count) {
    uint32_t from;
    uint32_t to;
    bool read = window_address(source, &from);
    bool written = window_address(destination, &to);
    uint8_t planes = vga.seq[SEQ_MAP_MASK] & 0x0f;
    if (read && written && count != 0 && latches_block(from, to, step, count, planes)) {
        vga.dirty = true;
        return;
    }
    for (size_t n = 0; n < count; n++) {
        uint32_t delta = (uint32_t)((uint64_t)step * n);
        if (read) {
            uint32_t address = (from + delta) & (PLANE_SIZE - 1);
            for (size_t p = 0; p < 4; p++) {
                vga.latch[p] = vga.planes[p][address];
            }
        }
        if (written) {
            uint32_t address = (to + delta) & (PLANE_SIZE - 1);
            planes_changed(address, planes);
            for (size_t p = 0; p < 4; p++) {
                if ((planes & ((uint32_t)1 << p)) != 0) {
                    vga.planes[p][address] = vga.latch[p];
                }
            }
        }
    }
    if (written) {
        vga.dirty = true;
    }
}

// planes_move() for bytes in odd/even addressing, as text modes' scrolls move
// them: the same bytes, planes, and order, the display told of the destination
// once where it does not wrap.
static void move_odd_even_bytes(
    uint32_t from,
    uint32_t to,
    int64_t step,
    size_t count,
    uint8_t map,
    uint8_t read_map
) {
    uint8_t write_planes[] = { map & 5, map & 0x0a };
    // By an address's low bit, the plane its byte comes from, and the two it
    // may go to, NULL for one the map mask leaves out.
    const uint8_t *source[] = { vga.planes[read_map & 2], vga.planes[(read_map & 2) | 1] };
    uint8_t *lower[] = { NULL, NULL };
    uint8_t *upper[] = { NULL, NULL };
    for (size_t bit = 0; bit < 2; bit++) {
        if ((map & ((uint32_t)1 << bit)) != 0) {
            lower[bit] = vga.planes[bit];
        }
        if ((map & ((uint32_t)4 << bit)) != 0) {
            upper[bit] = vga.planes[bit + 2];
        }
    }
    uint32_t address = 0;
    uint32_t next_from = from;
    uint32_t next_to = to;
    for (size_t n = 0; n < count; n++) {
        uint32_t at_from = next_from & (PLANE_SIZE - 1);
        uint32_t at_to = next_to & (PLANE_SIZE - 1);
        address = at_from & ~(uint32_t)1;
        uint8_t value = source[at_from & 1][address];
        uint32_t at = at_to & ~(uint32_t)1;
        if (lower[at_to & 1] != NULL) {
            lower[at_to & 1][at] = value;
        }
        if (upper[at_to & 1] != NULL) {
            upper[at_to & 1][at] = value;
        }
        next_from += (uint32_t)step;
        next_to += (uint32_t)step;
    }
    for (size_t p = 0; p < 4; p++) {
        vga.latch[p] = vga.planes[p][address];
    }
    uint32_t span = (uint32_t)(count - 1);
    uint32_t low = step > 0 ? to : to - span;
    if (step < 0 && to < span) {
        low = PLANE_SIZE;
    }
    if (low + span < PLANE_SIZE) {
        planes_changed_range(low & ~(uint32_t)1, (low + span) & ~(uint32_t)1, map);
        return;
    }
    for (size_t n = 0; n < count; n++) {
        uint32_t b = (to + (uint32_t)((uint64_t)step * n)) & (PLANE_SIZE - 1);
        planes_changed(b & ~(uint32_t)1, write_planes[b & 1]);
    }
}

// A move of count elements of size bytes, each step bytes after the last,
// where step is size or -size, while the graphics controller takes each byte
// read as it is and writes it as it is to every plane it reaches: each
// element's bytes read from the planes the reads take, the latches left with
// the last one's, and then written to those the writes reach, as the bytes one
// at a time would, without working out the graphics controller for each.
// False, having moved nothing, for anything else.
static bool planes_move(
    uint32_t source,
    uint32_t destination,
    size_t size,
    int64_t step,
    size_t count
) {
    uint32_t from;
    uint32_t to;
    if (!window_address(source, &from) || !window_address(destination, &to)) {
        return false;
    }
    if ((step != (int64_t)size && step != -(int64_t)size) || size > 8
     || (vga.gc[GC_MODE] & (GC_MODE_READ1 | 3)) != 0 || (vga.gc[GC_ROTATE] & 0x1f) != 0
     || (vga.gc[GC_ENABLE_SET_RESET] & 0x0f) != 0 || vga.gc[GC_BIT_MASK] != 0xff) {
        return false;
    }
    uint8_t map = vga.seq[SEQ_MAP_MASK] & 0x0f;
    uint8_t read_map = vga.gc[GC_READ_MAP] & 3;
    bool chain4 = (vga.seq[SEQ_MEMORY_MODE] & SEQ_MEMORY_CHAIN4) != 0;
    bool odd_even = !chain4 && (vga.seq[SEQ_MEMORY_MODE] & SEQ_MEMORY_SEQUENTIAL) == 0;
    if (odd_even && size == 1) {
        move_odd_even_bytes(from, to, step, count, map, read_map);
        vga.dirty = true;
        return true;
    }
    // The address bits that select planes rather than addresses in them.
    uint32_t plane_bits = 0;
    if (chain4) {
        plane_bits = 3;
    } else if (odd_even) {
        plane_bits = 1;
    }
    for (size_t n = 0; n < count; n++) {
        uint32_t delta = (uint32_t)((uint64_t)step * n);
        uint8_t element[8];
        uint32_t address = 0;
        for (size_t i = 0; i < size; i++) {
            uint32_t a = (from + delta + (uint32_t)i) & (PLANE_SIZE - 1);
            size_t plane = read_map;
            if (chain4) {
                plane = a & 3;
            } else if (odd_even) {
                plane = (read_map & 2) | (a & 1);
            }
            address = a & ~plane_bits;
            element[i] = vga.planes[plane][address];
        }
        if (n + 1 == count) {
            for (size_t p = 0; p < 4; p++) {
                vga.latch[p] = vga.planes[p][address];
            }
        }
        for (size_t i = 0; i < size; i++) {
            uint32_t b = (to + delta + (uint32_t)i) & (PLANE_SIZE - 1);
            uint8_t planes = map;
            if (chain4) {
                planes &= (uint8_t)((uint32_t)1 << (b & 3));
            } else if (odd_even) {
                planes &= (uint8_t)((uint32_t)5 << (b & 1));
            }
            b &= ~plane_bits;
            planes_changed(b, planes);
            for (size_t p = 0; p < 4; p++) {
                if ((planes & ((uint32_t)1 << p)) != 0) {
                    vga.planes[p][b] = element[i];
                }
            }
        }
    }
    vga.dirty = true;
    return true;
}

static void window_move_string(
    struct vcpu *v,
    void *ctx,
    uint64_t source,
    uint64_t destination,
    size_t size,
    int64_t step,
    size_t count
) {
    (void)v;
    (void)ctx;
    spinlock_acquire(&vga.lock);
    if (vga.window_route != VGA_ROUTE_EMULATED) {
        spinlock_release(&vga.lock);
        return;
    }
    bool vbe_mode = vbe_on();
    if (!vbe_mode && latch_copies(size)) {
        latches_move((uint32_t)source, (uint32_t)destination, step, count);
        spinlock_release(&vga.lock);
        return;
    }
    if (!vbe_mode && count > 1
     && planes_move((uint32_t)source, (uint32_t)destination, size, step, count)) {
        spinlock_release(&vga.lock);
        return;
    }
    for (size_t n = 0; n < count; n++) {
        uint32_t from = (uint32_t)(source + (uint64_t)step * n);
        uint32_t to = (uint32_t)(destination + (uint64_t)step * n);
        uint8_t element[8];
        for (size_t i = 0; i < size; i++) {
            element[i] = window_byte_read(vbe_mode, from + (uint32_t)i);
        }
        if (!vbe_mode) {
            planes_write(to, 1, size, 1, element, false);
            continue;
        }
        for (size_t i = 0; i < size; i++) {
            window_byte_write(true, to + (uint32_t)i, element[i]);
        }
    }
    if (vbe_mode) {
        window_mark_elements(destination, size, step, count);
    }
    spinlock_release(&vga.lock);
}

static const struct mmio_ops window_ops = {
    .read = window_read,
    .write = window_write,
    .reads_virtual = true,
    .writes_virtual = true,
    .runs = true,
    .read_string = window_read_string,
    .write_string = window_write_string,
    .move_string = window_move_string
};

static int ports_route(void) {
    return atomic_load_explicit(&vga.ports_route, memory_order_relaxed);
}

// The CRT controller's registers answer at 3Bxh or 3Dxh, as the miscellaneous
// output register selects, and no register answers while the ports do not
// reach the VGA.
static bool port_decoded(uint16_t port) {
    if (ports_route() != VGA_ROUTE_EMULATED) {
        return false;
    }
    bool colour = (vga.misc & MISC_COLOR) != 0;
    if (port < 0x3c0) {
        return !colour;
    }
    if (port >= 0x3d0) {
        return colour;
    }
    return true;
}

// The CRT controller's timings as its registers set them (84F9735, Figures
// 2-40 to 2-59): the dot clock, the clock's periods per character clock, the
// character clocks of a scan line and those shown, the scan lines of a frame
// and those shown, and where the vertical retrace begins and ends.
struct beam_timing {
    uint64_t dot_hz;
    uint32_t dots;
    uint32_t columns;
    uint32_t shown_columns;
    uint32_t lines;
    uint32_t shown_lines;
    uint32_t retrace_start;
    uint32_t retrace_end;
};

// Where the beam is: the frame, the scan line from the top of the active
// display, and the character clock from the start of the line.
struct beam {
    uint64_t frame;
    uint32_t line;
    uint32_t column;
};

static void beam_timing(struct beam_timing *t) {
    uint32_t overflow = vga.crtc[CRTC_OVERFLOW];
    t->dot_hz = (vga.misc & MISC_CLOCK) == MISC_CLOCK_28 ? DOT_CLOCK_28 : DOT_CLOCK_25;
    t->dots = ((vga.seq[SEQ_CLOCKING] & SEQ_CLOCKING_8DOT) != 0 ? 8 : 9)
            * ((vga.seq[SEQ_CLOCKING] & SEQ_CLOCKING_HALF) != 0 ? 2 : 1);
    t->columns = vga.crtc[CRTC_HTOTAL] + (uint32_t)5;
    t->shown_columns = vga.crtc[CRTC_HDE] + (uint32_t)1;
    t->lines = (vga.crtc[CRTC_VTOTAL] | (overflow & 0x01) << 8 | (overflow & 0x20) << 4)
             + (uint32_t)2;
    t->shown_lines = (vga.crtc[CRTC_VDE] | (overflow & 0x02) << 7 | (overflow & 0x40) << 3)
                   + (uint32_t)1;
    t->retrace_start = vga.crtc[CRTC_VRS] | (overflow & 0x04) << 6 | (overflow & 0x80) << 2;
    // The retrace ends at the first scan line after its start whose low 4 bits
    // are the end register's.
    uint32_t width = (vga.crtc[CRTC_VRE] - t->retrace_start) & 0x0f;
    t->retrace_end = t->retrace_start + (width != 0 ? width : 16);
}

// The beam at time now, the clock having run since time 0.
static void beam_at(const struct beam_timing *t, uint64_t now, struct beam *b) {
    uint64_t clocks = mul_div(now, t->dot_hz, NS_PER_S) / t->dots;
    uint64_t frame = (uint64_t)t->columns * t->lines;
    b->frame = clocks / frame;
    uint64_t in = clocks % frame;
    b->line = (uint32_t)(in / t->columns);
    b->column = (uint32_t)(in % t->columns);
}

// Whether scan line line is in the vertical retrace, which can run on into the
// next frame's first lines.
static bool in_retrace(const struct beam_timing *t, uint32_t line) {
    if (line >= t->retrace_start && line < t->retrace_end) {
        return true;
    }
    return t->retrace_end > t->lines && line < t->retrace_end - t->lines;
}

// Input status register 1 (84F9735, Figure 2-25): bit 0 whenever the beam is
// outside the active display, bit 3 during the vertical retrace.
static uint8_t input_status1(void) {
    vga.ac_data_next = false;
    struct beam_timing t;
    beam_timing(&t);
    struct beam b;
    beam_at(&t, time_ns(), &b);
    uint8_t status = 0;
    if (b.line >= t.shown_lines || b.column >= t.shown_columns) {
        status |= ST01_DISPLAY_OFF;
    }
    if (in_retrace(&t, b.line)) {
        status |= ST01_RETRACE;
    }
    return status;
}

static void display_state(struct display_state *s) {
    s->clocking = vga.seq[SEQ_CLOCKING];
    s->char_map = vga.seq[SEQ_CHAR_MAP];
    s->gc_misc = vga.gc[GC_MISC];
    s->gc_mode = vga.gc[GC_MODE] & (GC_MODE_256 | GC_MODE_INTERLEAVE);
    memcpy(s->crtc, vga.crtc, sizeof(s->crtc));
    memcpy(s->ac, vga.ac, sizeof(s->ac));
    s->ac_pas = vga.ac_index & AC_INDEX_PAS;
    s->pel_mask = vga.pel_mask;
    s->dac8 = vga.dac8;
    memcpy(s->dac, vga.dac, sizeof(s->dac));
}

// Where a write at TSC tsc falls: the frame, and the first scan line that
// shows it, the one after the beam's, or the next frame's first from the
// vertical retrace on.
static void write_place(uint64_t tsc) {
    struct beam_timing t;
    beam_timing(&t);
    struct beam b;
    beam_at(&t, time_ns_at(tsc), &b);
    frames.placed = true;
    frames.placed_tsc = tsc;
    frames.reuse_tsc = mul_div((uint64_t)t.columns * t.dots, time_tsc_hz(), t.dot_hz) / 4;
    if (b.line >= t.retrace_start) {
        frames.frame = b.frame + 1;
        frames.line = 0;
    } else {
        frames.frame = b.frame;
        frames.line = (uint16_t)(b.line < UINT16_MAX - 1 ? b.line + 1 : UINT16_MAX);
    }
}

// Begins frame frame's log, unless it is the one logged: the frame before it
// keeps its log where it is the last one logged, and otherwise has an empty
// one and the registers as they are, which no write changed since.
static void frame_begin(uint64_t frame) {
    struct frame_log *log = &frames.logs[frames.now];
    if (frame == log->frame) {
        return;
    }
    if (frame == log->frame + 1) {
        frames.now ^= 1;
    } else {
        struct frame_log *before = &frames.logs[frames.now ^ 1];
        before->frame = frame - 1;
        before->count = 0;
        display_state(&before->start);
    }
    log = &frames.logs[frames.now];
    log->frame = frame;
    log->count = 0;
    display_state(&log->start);
}

// Readies the log for a write, before the write changes the registers; false
// where a VBE mode is on, which shows none of them, and where the frame's log
// is full, the frame then being shown as it ends. A write that leaves its
// register as it was changes nothing the frame shows, and is not logged.
static bool write_ready(void) {
    if (frames.access_timed) {
        return frames.access_ready;
    }
    frames.access_timed = true;
    frames.access_ready = false;
    if (vbe_on()) {
        return false;
    }
    frames.access_tsc = rdtsc();
    uint64_t tsc = frames.access_tsc;
    if (!frames.placed || tsc - frames.placed_tsc > frames.reuse_tsc) {
        write_place(tsc);
    }
    const struct frame_log *log = &frames.logs[frames.now];
    if (frames.frame == log->frame) {
        frames.access_ready = log->count <= FRAME_WRITES;
        return frames.access_ready;
    }
    frame_begin(frames.frame);
    frames.access_ready = true;
    return true;
}

static void write_log(uint8_t kind, uint8_t index, const uint8_t *value, size_t size) {
    struct frame_log *log = &frames.logs[frames.now];
    if (log->count < FRAME_WRITES) {
        struct frame_write *w = &log->writes[log->count];
        w->line = frames.line;
        w->kind = kind;
        w->index = index;
        w->value[0] = value[0];
        w->value[1] = size > 1 ? value[1] : 0;
        w->value[2] = size > 2 ? value[2] : 0;
    }
    if (log->count <= FRAME_WRITES) {
        log->count++;
    }
}

// The frame before the one the beam is in, the whole frame that the display
// shows next, with the registers it began with and the guest's writes in it;
// NULL where the guest wrote more than a log holds.
static const struct frame_log *frame_last(void) {
    struct beam_timing t;
    beam_timing(&t);
    struct beam b;
    beam_at(&t, time_ns(), &b);
    frame_begin(b.line >= t.retrace_start ? b.frame + 1 : b.frame);
    frames.placed = false;
    const struct frame_log *log = &frames.logs[frames.now ^ 1];
    return log->count <= FRAME_WRITES ? log : NULL;
}

static uint8_t port_read(uint16_t port) {
    switch (port) {
        case 0x3c0: {
            return vga.ac_index;
        }
        case 0x3c1: {
            uint8_t index = vga.ac_index & 0x1f;
            return index < AC_COUNT ? vga.ac[index] : 0;
        }
        case 0x3c2: {
            return 0;
        }
        case 0x3c3: {
            return vga.enable;
        }
        case 0x3c4: {
            return vga.seq_index;
        }
        case 0x3c5: {
            return vga.seq_index < SEQ_COUNT ? vga.seq[vga.seq_index] : 0;
        }
        case 0x3c6: {
            return vga.pel_mask;
        }
        case 0x3c7: {
            return vga.dac_reading ? 0x03 : 0x00;
        }
        case 0x3c8: {
            return vga.dac_write_index;
        }
        case 0x3c9: {
            uint8_t value = vga.dac[vga.dac_read_index][vga.dac_step];
            if (++vga.dac_step == 3) {
                vga.dac_step = 0;
                vga.dac_read_index++;
            }
            return value;
        }
        case 0x3ca: {
            return vga.feature;
        }
        case 0x3cc: {
            return vga.misc;
        }
        case 0x3ce: {
            return vga.gc_index;
        }
        case 0x3cf: {
            return vga.gc_index < GC_COUNT ? vga.gc[vga.gc_index] : 0;
        }
        case 0x3b4:
        case 0x3d4: {
            return vga.crtc_index;
        }
        case 0x3b5:
        case 0x3d5: {
            return vga.crtc_index < CRTC_COUNT ? vga.crtc[vga.crtc_index] : 0;
        }
        case 0x3ba:
        case 0x3da: {
            return input_status1();
        }
        default: {
            return 0xff;
        }
    }
}

// A byte for the DAC's data register: a third of an entry, which the entry
// takes once it has all three.
static void dac_data_write(uint8_t value) {
    vga.dac_latch[vga.dac_step] = vga.dac8 ? value : value & 0x3f;
    if (++vga.dac_step != 3) {
        return;
    }
    const uint8_t *was = vga.dac[vga.dac_write_index];
    bool changed = was[0] != vga.dac_latch[0] || was[1] != vga.dac_latch[1]
                || was[2] != vga.dac_latch[2];
    bool logged = changed && write_ready();
    memcpy(vga.dac[vga.dac_write_index], vga.dac_latch, 3);
    if (logged) {
        write_log(WRITE_DAC, vga.dac_write_index, vga.dac_latch, 3);
    }
    vga.dac_step = 0;
    vga.dac_write_index++;
    vga.palette_dirty = true;
}

static void port_write(uint16_t port, uint8_t value) {
    switch (port) {
        case 0x3c0: {
            if (!vga.ac_data_next) {
                uint8_t index = value & 0x3f;
                // The palette address source bit blanks the display, or shows
                // it again.
                bool logged = ((vga.ac_index ^ index) & AC_INDEX_PAS) != 0 && write_ready();
                vga.ac_index = index;
                if (logged) {
                    write_log(WRITE_AC_INDEX, 0, &index, 1);
                }
            } else {
                uint8_t index = vga.ac_index & 0x1f;
                // The palette takes writes only while the display does not
                // read it.
                if (index < AC_COUNT && (index >= 0x10 || (vga.ac_index & AC_INDEX_PAS) == 0)) {
                    bool logged = vga.ac[index] != value && write_ready();
                    vga.ac[index] = value;
                    if (logged) {
                        write_log(WRITE_AC, index, &value, 1);
                    }
                }
            }
            vga.ac_data_next = !vga.ac_data_next;
            break;
        }
        case 0x3c2: {
            vga.misc = value;
            break;
        }
        case 0x3c3: {
            vga.enable = value;
            break;
        }
        case 0x3c4: {
            vga.seq_index = value & 0x07;
            break;
        }
        case 0x3c5: {
            uint8_t index = vga.seq_index;
            if (index < SEQ_COUNT) {
                bool shown = index == SEQ_CLOCKING || index == SEQ_CHAR_MAP;
                bool logged = shown && vga.seq[index] != value && write_ready();
                vga.seq[index] = value;
                if (logged) {
                    write_log(WRITE_SEQ, index, &value, 1);
                }
            }
            break;
        }
        case 0x3c6: {
            bool logged = vga.pel_mask != value && write_ready();
            vga.pel_mask = value;
            vga.palette_dirty = true;
            if (logged) {
                write_log(WRITE_PEL_MASK, 0, &value, 1);
            }
            break;
        }
        case 0x3c7: {
            vga.dac_read_index = value;
            vga.dac_step = 0;
            vga.dac_reading = true;
            break;
        }
        case 0x3c8: {
            vga.dac_write_index = value;
            vga.dac_step = 0;
            vga.dac_reading = false;
            break;
        }
        case 0x3c9: {
            dac_data_write(value);
            break;
        }
        case 0x3ce: {
            vga.gc_index = value & 0x0f;
            break;
        }
        case 0x3cf: {
            uint8_t index = vga.gc_index;
            if (index < GC_COUNT) {
                bool shown = index == GC_MODE || index == GC_MISC;
                bool logged = shown && vga.gc[index] != value && write_ready();
                vga.gc[index] = value;
                if (logged) {
                    write_log(WRITE_GC, index, &value, 1);
                }
            }
            break;
        }
        case 0x3b4:
        case 0x3d4: {
            vga.crtc_index = value & 0x3f;
            break;
        }
        case 0x3b5:
        case 0x3d5: {
            uint8_t index = vga.crtc_index;
            if (index >= CRTC_COUNT) {
                break;
            }
            // Protection leaves registers 0-7 alone, but the line compare bit
            // of the overflow register.
            if ((vga.crtc[CRTC_VRE] & CRTC_VRE_PROTECT) != 0 && index <= CRTC_OVERFLOW) {
                if (index != CRTC_OVERFLOW) {
                    break;
                }
                value = (uint8_t)((vga.crtc[index] & ~0x10) | (value & 0x10));
            }
            bool logged = vga.crtc[index] != value && write_ready();
            vga.crtc[index] = value;
            if (logged) {
                write_log(WRITE_CRTC, index, &value, 1);
            }
            break;
        }
        case 0x3ba:
        case 0x3da: {
            vga.feature = value;
            break;
        }
        default: {
            break;
        }
    }
    vga.dirty = true;
}

static void ports_access(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint32_t *value
) {
    (void)v;
    (void)ctx;
    uint16_t port = (uint16_t)(PORT_BASE + offset);
    // Outside the lock, as it may write to the guest's configuration space.
    if (ports_route() == VGA_ROUTE_HOST && pci_quirks_vga(port, size, in, value)) {
        return;
    }
    spinlock_acquire(&vga.lock);
    frames.access_timed = false;
    if (ports_route() == VGA_ROUTE_HOST) {
        *value = io_native(port, size, in, *value);
        spinlock_release(&vga.lock);
        return;
    }
    if (in) {
        uint32_t result = 0;
        for (size_t i = 0; i < size; i++) {
            uint16_t p = (uint16_t)(port + i);
            bool here = p < PORT_BASE + PORT_COUNT && port_decoded(p);
            result |= (uint32_t)(here ? port_read(p) : 0xff) << (8 * i);
        }
        *value = result;
    } else {
        for (size_t i = 0; i < size; i++) {
            uint16_t p = (uint16_t)(port + i);
            if (p < PORT_BASE + PORT_COUNT && port_decoded(p)) {
                port_write(p, (uint8_t)(*value >> (8 * i)));
            }
        }
    }
    spinlock_release(&vga.lock);
}

// ports_access() for count accesses at once, under one hold of the lock.
static void ports_access_block(
    struct vcpu *v,
    void *ctx,
    uint16_t offset,
    size_t size,
    bool in,
    uint8_t *data,
    size_t count
) {
    if (ports_route() == VGA_ROUTE_HOST) {
        for (size_t n = 0; n < count; n++) {
            uint8_t *element = data + n * size;
            uint32_t value = 0;
            for (size_t i = 0; i < size; i++) {
                value |= (uint32_t)element[i] << (8 * i);
            }
            ports_access(v, ctx, offset, size, in, &value);
            for (size_t i = 0; in && i < size; i++) {
                element[i] = (uint8_t)(value >> (8 * i));
            }
        }
        return;
    }
    spinlock_acquire(&vga.lock);
    frames.access_timed = false;
    uint16_t port = (uint16_t)(PORT_BASE + offset);
    // A palette's bytes for the DAC's data register, as OUTS writes them, go
    // to it without the other ports' dispatch.
    if (!in && size == 1 && port == 0x3c9 && ports_route() == VGA_ROUTE_EMULATED) {
        for (size_t n = 0; n < count; n++) {
            dac_data_write(data[n]);
        }
        spinlock_release(&vga.lock);
        return;
    }
    for (size_t n = 0; n < count; n++) {
        uint8_t *element = data + n * size;
        for (size_t i = 0; i < size; i++) {
            uint16_t p = (uint16_t)(port + i);
            bool here = p < PORT_BASE + PORT_COUNT && port_decoded(p);
            if (in) {
                element[i] = here ? port_read(p) : 0xff;
            } else if (here) {
                port_write(p, element[i]);
            }
        }
    }
    spinlock_release(&vga.lock);
}

static unsigned int mode_bits(void) {
    return vbe.mode.bpp == 15 ? 16 : vbe.mode.bpp;
}

// The mode's values brought back in range, and the scan line and display start
// that follow from them.
static void mode_fixup(void) {
    struct vga_vbe *m = &vbe.mode;
    if (!m->on) {
        return;
    }
    switch (m->bpp) {
        case 4:
        case 8:
        case 15:
        case 16:
        case 24:
        case 32: {
            break;
        }
        default: {
            m->bpp = 8;
            break;
        }
    }
    unsigned int bits = mode_bits();
    m->width &= (uint16_t)~(uint32_t)7;
    if (m->width == 0) {
        m->width = 8;
    }
    if (m->width > VGA_VBE_MAX_WIDTH) {
        m->width = VGA_VBE_MAX_WIDTH;
    }
    m->virt_width &= (uint16_t)~(uint32_t)7;
    if (m->virt_width > VGA_VBE_MAX_WIDTH) {
        m->virt_width = VGA_VBE_MAX_WIDTH;
    }
    if (m->virt_width < m->width) {
        m->virt_width = m->width;
    }
    uint32_t line = m->virt_width * bits / 8;
    uint64_t max_y = vbe.vram_size / line;
    if (m->height == 0) {
        m->height = 1;
    }
    if (m->height > VGA_VBE_MAX_HEIGHT) {
        m->height = VGA_VBE_MAX_HEIGHT;
    }
    if (m->height > max_y) {
        m->height = (uint16_t)max_y;
    }
    if (m->x_offset > VGA_VBE_MAX_WIDTH) {
        m->x_offset = VGA_VBE_MAX_WIDTH;
    }
    if (m->y_offset > VGA_VBE_MAX_HEIGHT) {
        m->y_offset = VGA_VBE_MAX_HEIGHT;
    }
    size_t start = (uint64_t)m->x_offset * bits / 8 + (uint64_t)m->y_offset * line;
    uint64_t shown = (uint64_t)m->height * line;
    if (start + shown > vbe.vram_size) {
        m->y_offset = 0;
        start = (uint64_t)m->x_offset * bits / 8;
        if (start + shown > vbe.vram_size) {
            m->x_offset = 0;
            start = 0;
        }
    }
    m->virt_height = max_y > 0xffff ? 0xffff : (uint16_t)max_y;
    vbe.line_bytes = line;
    vbe.start = (uint32_t)start;
}

// The window at A0000h shows the bank the mode selects while a VBE mode is on,
// mapped there directly, and is the VGA's while none is, or while the window
// does not reach the VGA.
static void window_update(void) {
    uint32_t bank = vga.window_route == VGA_ROUTE_EMULATED && vbe_on() ? vbe.mode.bank : NO_BANK;
    if (bank == vbe.window_bank) {
        return;
    }
    bool written = vbe.window_bank != NO_BANK
                && gpt_dirty(
                       WINDOW_BASE, PLANE_SIZE, vbe.written_before,
                       ((uint64_t)vbe.window_bank << 16) / PAGE_SIZE, true
                   );
    if (written) {
        atomic_store_explicit(&vbe.written_before_any, true, memory_order_relaxed);
    }
    if (bank == NO_BANK) {
        gpt_map(WINDOW_BASE, 0, PLANE_SIZE, 0, 0);
    } else {
        map_vram(WINDOW_BASE, (uint64_t)bank << 16, PLANE_SIZE);
    }
    vbe.window_bank = bank;
    gpt_flush();
}

// The scan line or the display start changed: a start away from the top pans
// until the next mode set.
static void mode_layout(void) {
    mode_fixup();
    if (vbe_on() && vbe.start != 0) {
        vbe.panned = true;
    }
    vga.dirty = true;
}

// Turns the mode on, its scan line as wide as it and its display start at the
// top, clearing what it shows of video memory unless keep.
static void mode_on(bool lfb, bool keep) {
    struct vga_vbe *m = &vbe.mode;
    m->on = true;
    m->lfb = lfb;
    m->keep = keep;
    m->virt_width = 0;
    m->x_offset = 0;
    m->y_offset = 0;
    mode_fixup();
    vbe.panned = false;
    if (!keep) {
        vram_clear((uint64_t)m->height * vbe.line_bytes);
    }
}

static void mode_off(void) {
    vbe.mode.on = false;
    vbe.mode.lfb = false;
    vbe.mode.keep = false;
    vbe.mode.bank = 0;
}

void vga_vbe_get(struct vga_vbe *mode) {
    spinlock_acquire(&vga.lock);
    *mode = vbe.mode;
    spinlock_release(&vga.lock);
}

void vga_vbe_set_mode(uint16_t width, uint16_t height, uint16_t bpp, bool lfb, bool keep) {
    spinlock_acquire(&vga.lock);
    mode_off();
    vbe.mode.width = width;
    vbe.mode.height = height;
    vbe.mode.bpp = bpp;
    mode_on(lfb, keep);
    vga.dac8 = false;
    vga.palette_dirty = true;
    window_update();
    vga.dirty = true;
    spinlock_release(&vga.lock);
}

void vga_vbe_set_off(void) {
    spinlock_acquire(&vga.lock);
    mode_off();
    vga.dac8 = false;
    vga.palette_dirty = true;
    window_update();
    vga.dirty = true;
    spinlock_release(&vga.lock);
}

void vga_vbe_set_bank(uint16_t bank) {
    spinlock_acquire(&vga.lock);
    vbe.mode.bank = (uint16_t)(bank & ((vbe.vram_size >> 16) - 1));
    window_update();
    vga.dirty = true;
    spinlock_release(&vga.lock);
}

void vga_vbe_set_virt_width(uint16_t width) {
    spinlock_acquire(&vga.lock);
    vbe.mode.virt_width = width;
    mode_layout();
    spinlock_release(&vga.lock);
}

void vga_vbe_set_start(uint16_t x, uint16_t y) {
    spinlock_acquire(&vga.lock);
    vbe.mode.x_offset = x;
    vbe.mode.y_offset = y;
    mode_layout();
    spinlock_release(&vga.lock);
}

void vga_vbe_restore(const struct vga_vbe *mode) {
    spinlock_acquire(&vga.lock);
    mode_off();
    if (mode->on) {
        vbe.mode.width = mode->width;
        vbe.mode.height = mode->height;
        vbe.mode.bpp = mode->bpp;
        mode_on(mode->lfb, true);
        vbe.mode.keep = mode->keep;
        vbe.mode.virt_width = mode->virt_width;
        vbe.mode.x_offset = mode->x_offset;
        vbe.mode.y_offset = mode->y_offset;
        mode_layout();
        vbe.mode.bank = (uint16_t)(mode->bank & ((vbe.vram_size >> 16) - 1));
    }
    window_update();
    vga.dirty = true;
    spinlock_release(&vga.lock);
}

size_t vga_vbe_vram_size(void) {
    return vbe.present ? vbe.vram_size : 0;
}

bool vga_dac8(void) {
    spinlock_acquire(&vga.lock);
    bool dac8 = vga.dac8;
    spinlock_release(&vga.lock);
    return dac8;
}

void vga_set_dac8(bool dac8) {
    spinlock_acquire(&vga.lock);
    vga.dac8 = dac8;
    vga.palette_dirty = true;
    vga.dirty = true;
    spinlock_release(&vga.lock);
}

bool vga_blinking(void) {
    spinlock_acquire(&vga.lock);
    bool blinking = (vga.ac[AC_MODE] & AC_MODE_BLINK) != 0;
    spinlock_release(&vga.lock);
    return blinking;
}

static uint32_t expand6(uint8_t v) {
    v &= 0x3f;
    return (uint32_t)((v << 2) | (v >> 4));
}

static uint32_t dac_rgb(const struct display_state *s, uint8_t index) {
    const uint8_t *c = s->dac[index & s->pel_mask];
    if (s->dac8) {
        return (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | c[2];
    }
    return expand6(c[0]) << 16 | expand6(c[1]) << 8 | expand6(c[2]);
}

// A 4-bit colour through the attribute controller's palette, as a DAC index.
static uint8_t ac_colour(const struct display_state *s, uint8_t colour) {
    uint8_t p = s->ac[colour & 0x0f];
    uint8_t select = s->ac[AC_COLOR_SELECT];
    if ((s->ac[AC_MODE] & AC_MODE_P54) != 0) {
        p = (uint8_t)((p & 0x0f) | ((select & 0x03) << 4));
    }
    return (uint8_t)((p & 0x3f) | ((select & 0x0c) << 4));
}

// The overscan colour register's DAC index, as the colour select register
// extends it.
static uint8_t ac_colour_border(const struct display_state *s) {
    return (uint8_t)((s->ac[0x11] & 0x3f) | ((s->ac[AC_COLOR_SELECT] & 0x0c) << 4));
}

// How many dots the attribute controller's pel panning shifts the display.
static unsigned int pel_panning(const struct display_state *s, unsigned int dots) {
    unsigned int pan = s->ac[AC_PANNING] & 0x0f;
    if (dots == 9) {
        return pan >= 8 ? 0 : pan + 1;
    }
    return pan & 7;
}

// The registers that scan lines are made with, and the attribute controller's
// palette's colours, but not the DAC's own.
static void draw_frame_fields(struct vga_draw_frame *f, const struct display_state *s) {
    f->dword = (s->crtc[CRTC_UNDERLINE] & CRTC_DWORD) != 0;
    f->byte = (s->crtc[CRTC_MODE] & CRTC_MODE_BYTE) != 0;
    f->wrap15 = (s->crtc[CRTC_MODE] & CRTC_MODE_WRAP15) != 0;
    f->cms = (s->crtc[CRTC_MODE] & CRTC_MODE_CMS) == 0;
    f->srs = (s->crtc[CRTC_MODE] & CRTC_MODE_SRS) == 0;
    f->cursor = (uint32_t)s->crtc[CRTC_CURSOR_HIGH] << 8 | s->crtc[CRTC_CURSOR_LOW];
    f->cursor_start = s->crtc[CRTC_CURSOR_START] & 0x1f;
    f->cursor_end = s->crtc[CRTC_CURSOR_END] & 0x1f;
    f->cursor_shown = (s->crtc[CRTC_CURSOR_START] & CRTC_CURSOR_OFF) == 0;
    f->underline = s->crtc[CRTC_UNDERLINE] & 0x1f;
    f->blink = (s->ac[AC_MODE] & AC_MODE_BLINK) != 0;
    f->line_graphics = (s->ac[AC_MODE] & AC_MODE_LINE_GRAPHICS) != 0;
    f->char_map = s->char_map;
    f->gc_mode = s->gc_mode;
    f->plane_enable = s->ac[AC_PLANE_ENABLE] & 0x0f;
    for (size_t i = 0; i < 16; i++) {
        f->ac_palette[i] = dac_rgb(s, ac_colour(s, (uint8_t)i));
    }
}

// The registers and colours that scan lines are made with.
static void draw_frame_set(struct vga_draw_frame *f, const struct display_state *s) {
    for (size_t p = 0; p < 4; p++) {
        f->planes[p] = vga.planes[p];
    }
    f->spread = plane_spread;
    for (size_t i = 0; i < 256; i++) {
        f->palette[i] = dac_rgb(s, (uint8_t)i);
    }
    draw_frame_fields(f, s);
}

// Whether the guest wrote any of the bytes a scan line fetches since the
// display last showed them.
static bool line_changed(uint32_t columns, uint32_t ma, unsigned int row_scan) {
    for (size_t c = 0; c < columns; c++) {
        uint32_t address = vga_draw_crtc_address(&out.draw, ma + (uint32_t)c, row_scan);
        uint32_t chunk = address >> CHUNK_SHIFT;
        if ((vga.changed[chunk / 64] & ((uint64_t)1 << (chunk % 64))) != 0) {
            return true;
        }
    }
    return false;
}

static void write_apply(struct display_state *s, const struct frame_write *w) {
    switch (w->kind) {
        case WRITE_CRTC: {
            s->crtc[w->index] = w->value[0];
            break;
        }
        case WRITE_AC: {
            s->ac[w->index] = w->value[0];
            break;
        }
        case WRITE_AC_INDEX: {
            s->ac_pas = w->value[0] & AC_INDEX_PAS;
            break;
        }
        case WRITE_SEQ: {
            if (w->index == SEQ_CLOCKING) {
                s->clocking = w->value[0];
            } else {
                s->char_map = w->value[0];
            }
            break;
        }
        case WRITE_GC: {
            if (w->index == GC_MODE) {
                s->gc_mode = w->value[0] & (GC_MODE_256 | GC_MODE_INTERLEAVE);
            } else {
                s->gc_misc = w->value[0];
            }
            break;
        }
        case WRITE_DAC: {
            memcpy(s->dac[w->index], w->value, 3);
            break;
        }
        default: {
            s->pel_mask = w->value[0];
            break;
        }
    }
}

// Whether the display shows nothing, the screen being off or the attribute
// controller's palette in the guest's hands.
static bool display_blank(const struct display_state *s) {
    return s->ac_pas == 0 || (s->clocking & SEQ_CLOCKING_OFF) != 0;
}

// The guest's writes up to scan line y, from *next on, applied to the
// registers that the lines are made with; a new set of registers and colours
// for the line where any came, *sets counting them. True where any came.
static bool replay_line(
    const struct frame_log *log,
    size_t *next,
    uint32_t y,
    struct display_state *s,
    size_t *sets
) {
    size_t first = *next;
    size_t count = log->count;
    bool colours = false;
    while (*next < count && log->writes[*next].line <= y) {
        const struct frame_write *w = &log->writes[*next];
        write_apply(s, w);
        // Through a PEL mask, an entry can show as many colours.
        bool every = w->kind == WRITE_PEL_MASK || (w->kind == WRITE_DAC && s->pel_mask != 0xff);
        colours = colours || every;
        (*next)++;
    }
    if (*next == first) {
        return false;
    }
    struct vga_draw_frame *f = &out.sets[*sets];
    *f = *sets == 0 ? out.draw : out.sets[*sets - 1];
    if (colours) {
        for (size_t i = 0; i < 256; i++) {
            f->palette[i] = dac_rgb(s, (uint8_t)i);
        }
    } else {
        for (size_t k = first; k < *next; k++) {
            const struct frame_write *w = &log->writes[k];
            if (w->kind == WRITE_DAC) {
                f->palette[w->index] = dac_rgb(s, w->index);
            }
        }
    }
    draw_frame_fields(f, s);
    (*sets)++;
    return true;
}

// Plans the frame as the CRT controller would scan it out from the registers
// at start: every scan line, or those that fetch what the guest wrote since
// the last time, the others staying as they were made then. With the guest's
// writes of the frame, log, each comes into the scan lines from the one it was
// made before on, as it does when the beam meets it; the start address and the
// preset row scan stay as the vertical retrace latched them (IBM PS/2 Hardware
// Interface Technical Reference, Common Interfaces, 84F9735, Figures 2-49 and
// 2-53), and the shape of the frame as it began. Returns how many it makes.
static size_t frame_plan(
    const struct display_state *start,
    const struct frame_log *log,
    uint32_t *width_out,
    uint32_t *height_out,
    bool cursor_on,
    bool blink_on,
    bool all
) {
    bool graphics = (start->gc_misc & GC_MISC_GRAPHICS) != 0;
    unsigned int dots = (graphics || (start->clocking & SEQ_CLOCKING_8DOT) != 0) ? 8 : 9;
    unsigned int repeat = (start->clocking & SEQ_CLOCKING_HALF) != 0 ? 2 : 1;
    uint32_t width = (start->crtc[CRTC_HDE] + (uint32_t)1) * dots * repeat;
    uint32_t overflow = start->crtc[CRTC_OVERFLOW];
    uint32_t vde = start->crtc[CRTC_VDE] | ((overflow & 0x02) << 7) | ((overflow & 0x40) << 3);
    uint32_t height = vde + 1;
    if (width > MAX_WIDTH) {
        width = MAX_WIDTH;
    }
    if (height > MAX_HEIGHT) {
        height = MAX_HEIGHT;
    }
    *width_out = width;
    *height_out = height;

    out.graphics = graphics;
    out.blank = log == NULL && display_blank(start);
    if (out.blank) {
        memset(out.made, all, height);
        return all ? height : 0;
    }
    draw_frame_set(&out.draw, start);

    // The registers as the scan line is made, which the log's writes change.
    struct display_state replayed;
    const struct display_state *s = start;
    if (log != NULL) {
        replayed = *start;
        s = &replayed;
    }
    size_t next = 0;
    size_t sets = 0;
    // The start address, with the CRT controller's byte panning, and the first
    // row's first scan line.
    uint32_t ma = ((uint32_t)start->crtc[CRTC_START_HIGH] << 8 | start->crtc[CRTC_START_LOW])
                + ((start->crtc[CRTC_PRESET] >> 5) & (uint32_t)3);
    unsigned int row_scan = start->crtc[CRTC_PRESET] & (uint32_t)0x1f;
    uint32_t columns = start->crtc[CRTC_HDE] + (uint32_t)1;
    out.scan = (struct vga_draw_scan){
        width + 2 * dots * repeat, columns + 1, 0, 0, dots, repeat, cursor_on, blink_on
    };
    bool split = false;
    size_t made = 0;
    for (size_t y = 0; y < height; y++) {
        bool changed = log != NULL && replay_line(log, &next, (uint32_t)y, &replayed, &sets);
        unsigned int max_scan = s->crtc[CRTC_MAX_SCAN] & 0x1f;
        bool double_scan = (s->crtc[CRTC_MAX_SCAN] & CRTC_DOUBLE_SCAN) != 0;
        uint32_t line_compare = s->crtc[CRTC_LINE_COMPARE]
                              | ((s->crtc[CRTC_OVERFLOW] & (uint32_t)0x10) << 4)
                              | ((s->crtc[CRTC_MAX_SCAN] & (uint32_t)0x40) << 3);
        if (y == line_compare) {
            ma = 0;
            row_scan = 0;
            split = true;
        }
        // A double scan's second line is its first again, unless the split
        // begins there or a write came between them.
        bool again = double_scan && (y & 1) != 0 && y != line_compare && !changed;
        out.made[y] = again ? out.made[y - 1] : all || line_changed(columns + 1, ma, row_scan);
        // The screen below a split can be kept from panning.
        unsigned int pan = pel_panning(s, dots) * repeat;
        unsigned int shift = split && (s->ac[AC_MODE] & AC_MODE_PAN_SPLIT) != 0 ? 0 : pan;
        out.plan[y] = (struct scan_plan){
            ma, (uint8_t)row_scan, (uint8_t)shift, again, log != NULL && display_blank(s),
            (uint16_t)sets
        };
        made += out.made[y] ? 1 : 0;
        if (!double_scan || (y & 1) != 0) {
            if (row_scan >= max_scan) {
                row_scan = 0;
                ma += s->crtc[CRTC_OFFSET] * (uint32_t)2;
            } else {
                row_scan++;
            }
        }
    }
    return made;
}

// The framebuffer's pixel formats that kernels draw in, and any other.
#define FORMAT_RGB 0
#define FORMAT_XBGR 1
#define FORMAT_RGB565 2
#define FORMAT_RGB555 3
#define FORMAT_BGR24 4
#define FORMAT_OTHER 5

static uint32_t channel(uint32_t value, size_t size, uint8_t shift) {
    if (size == 0) {
        return 0;
    }
    if (size < 8) {
        value >>= 8 - size;
    }
    return value << shift;
}

static uint32_t fb_pixel(uint32_t rgb) {
    const struct handoff_framebuffer *fb = &core_handoff->video.framebuffer;
    return channel((rgb >> 16) & 0xff, fb->red_size, fb->red_shift)
         | channel((rgb >> 8) & 0xff, fb->green_size, fb->green_shift)
         | channel(rgb & 0xff, fb->blue_size, fb->blue_shift);
}

static unsigned int fb_format(const struct handoff_framebuffer *fb) {
    bool bytes = fb->red_size == 8 && fb->green_size == 8 && fb->blue_size == 8
              && fb->green_shift == 8;
    bool fives = fb->red_size == 5 && fb->blue_size == 5 && fb->blue_shift == 0
              && fb->green_shift == 5;
    if (fb->bpp == 32 && bytes && fb->red_shift == 16 && fb->blue_shift == 0) {
        return FORMAT_RGB;
    }
    if (fb->bpp == 32 && bytes && fb->red_shift == 0 && fb->blue_shift == 16) {
        return FORMAT_XBGR;
    }
    if (fb->bpp == 24 && bytes && fb->red_shift == 16 && fb->blue_shift == 0) {
        return FORMAT_BGR24;
    }
    if (fb->bpp == 16 && fives && fb->green_size == 6 && fb->red_shift == 11) {
        return FORMAT_RGB565;
    }
    if (fb->bpp == 16 && fives && fb->green_size == 5 && fb->red_shift == 10) {
        return FORMAT_RGB555;
    }
    return FORMAT_OTHER;
}

static void back_put(uint8_t *row, uint32_t x, uint32_t pixel, uint8_t bpp) {
    switch (bpp) {
        case 32: {
            ((uint32_t *)row)[x] = pixel;
            break;
        }
        case 24: {
            uint8_t *p = row + x * 3;
            p[0] = (uint8_t)pixel;
            p[1] = (uint8_t)(pixel >> 8);
            p[2] = (uint8_t)(pixel >> 16);
            break;
        }
        default: {
            ((uint16_t *)row)[x] = (uint16_t)pixel;
            break;
        }
    }
}

// 0RGB pixels into a row of the back buffer from column x on, in the
// framebuffer's format, which may be the pixels' own.
static void back_row(
    const struct vga_draw_ops *ops,
    uint8_t *row,
    uint32_t x,
    const uint32_t *pixels,
    size_t count
) {
    const struct handoff_framebuffer *fb = &core_handoff->video.framebuffer;
    switch (out.format) {
        case FORMAT_RGB: {
            ops->copy((uint32_t *)row + x, pixels, count * sizeof(uint32_t));
            break;
        }
        case FORMAT_XBGR: {
            ops->to_xbgr((uint32_t *)row + x, pixels, count);
            break;
        }
        case FORMAT_RGB565: {
            ops->to_rgb565((uint16_t *)row + x, pixels, count);
            break;
        }
        case FORMAT_RGB555: {
            ops->to_rgb555((uint16_t *)row + x, pixels, count);
            break;
        }
        case FORMAT_BGR24: {
            ops->to_bgr24(row + (size_t)x * 3, pixels, count);
            break;
        }
        default: {
            for (size_t i = 0; i < count; i++) {
                back_put(row, x + (uint32_t)i, fb_pixel(pixels[i]), fb->bpp);
            }
            break;
        }
    }
}

void vga_screen_size(uint32_t *width, uint32_t *height) {
    const struct handoff_framebuffer *fb = &core_handoff->video.framebuffer;
    bool turned = fb->rotation != HANDOFF_ROTATE_0;
    *width = turned ? fb->height : fb->width;
    *height = turned ? fb->width : fb->height;
}

// The framebuffer's rectangle that display columns x0 to x1 of display rows y0
// to y1 cover.
static struct rect screen_rect(uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1) {
    const struct handoff_framebuffer *fb = &core_handoff->video.framebuffer;
    switch (fb->rotation) {
        case HANDOFF_ROTATE_90: {
            return (struct rect){
                fb->width - (out.y + y1), out.x + x0, fb->width - (out.y + y0), out.x + x1
            };
        }
        case HANDOFF_ROTATE_270: {
            return (struct rect){
                out.y + y0, fb->height - (out.x + x1), out.y + y1, fb->height - (out.x + x0)
            };
        }
        default: {
            return (struct rect){ out.x + x0, out.y + y0, out.x + x1, out.y + y1 };
        }
    }
}

static void rect_add(struct rect *to, struct rect r) {
    if (r.x0 >= r.x1) {
        return;
    }
    if (to->x0 >= to->x1) {
        *to = r;
        return;
    }
    to->x0 = r.x0 < to->x0 ? r.x0 : to->x0;
    to->y0 = r.y0 < to->y0 ? r.y0 : to->y0;
    to->x1 = r.x1 > to->x1 ? r.x1 : to->x1;
    to->y1 = r.y1 > to->y1 ? r.y1 : to->y1;
}

// The framebuffer's rectangle the display fills, as the configuration asks, at
// an aspect ratio of aspect_w:aspect_h where it is to be kept.
static void place(uint32_t width, uint32_t height, uint32_t aspect_w, uint32_t aspect_h) {
    const struct handoff *h = core_handoff;
    uint32_t fw;
    uint32_t fh;
    vga_screen_size(&fw, &fh);
    uint64_t w = fw;
    uint64_t hgt = fh;
    switch (h->config.vga_scaling) {
        case HANDOFF_VGA_SCALING_ASPECT: {
            if ((uint64_t)fw * aspect_h >= (uint64_t)fh * aspect_w) {
                w = (uint64_t)fh * aspect_w / aspect_h;
            } else {
                hgt = (uint64_t)fw * aspect_h / aspect_w;
            }
            break;
        }
        case HANDOFF_VGA_SCALING_CENTER: {
            w = width;
            hgt = height;
            break;
        }
        case HANDOFF_VGA_SCALING_MANUAL: {
            unsigned int scale = h->config.vga_scale != 0 ? h->config.vga_scale : 1;
            w = (uint64_t)width * scale;
            hgt = (uint64_t)height * scale;
            break;
        }
        case HANDOFF_VGA_SCALING_INTEGER: {
            uint32_t scale = fw / width < fh / height ? fw / width : fh / height;
            if (scale == 0) {
                scale = 1;
            }
            w = (uint64_t)width * scale;
            hgt = (uint64_t)height * scale;
            break;
        }
        default: {
            break;
        }
    }
    if (w > fw) {
        w = fw;
    }
    if (hgt > fh) {
        hgt = fh;
    }
    out.w = (uint32_t)w;
    out.h = (uint32_t)hgt;
    out.x = (fw - out.w) / 2;
    out.y = (fh - out.h) / 2;
    // A whole number of display pixels per pixel needs no filtering.
    bool filter = h->config.vga_filter == HANDOFF_VGA_FILTER_BILINEAR;
    vga_draw_scale_set(&out.scale, width, out.w, filter && width != 0 && out.w % width != 0);
    out.filter_y = filter && height != 0 && out.h % height != 0;
}

// Around the display, the overscan colour, as a monitor shows it: the back
// buffer's pixels outside the display's rectangle, which the whole framebuffer
// gets once the frame is drawn.
static void border_fill(const struct vga_draw_ops *ops, uint32_t rgb) {
    const struct handoff_framebuffer *fb = &core_handoff->video.framebuffer;
    uint32_t pixel = fb_pixel(rgb);
    struct rect display = screen_rect(0, out.w, 0, out.h);
    for (size_t y = 0; y < fb->height; y++) {
        uint8_t *row = out.back + y * fb->pitch;
        bool inside = y >= display.y0 && y < display.y1;
        uint32_t spans[][2] = {
            { 0, inside ? display.x0 : fb->width }, { inside ? display.x1 : fb->width, fb->width }
        };
        for (size_t k = 0; k < 2; k++) {
            uint32_t from = spans[k][0];
            uint32_t to = spans[k][1];
            if (from >= to) {
                continue;
            }
            if (fb->bpp == 32) {
                ops->fill((uint32_t *)row + from, pixel, to - from);
                continue;
            }
            for (size_t x = from; x < to; x++) {
                back_put(row, (uint32_t)x, pixel, fb->bpp);
            }
        }
    }
    job.whole = true;
}

// A VBE mode's display, its lines redrawn where their bytes changed, as
// nothing traps the guest's writes to its memory: on the pages that the dirty
// flags show written, where the processor keeps them.
static bool direct_wanted(void) {
    const struct handoff_framebuffer *fb = &core_handoff->video.framebuffer;
    return vbe.direct_size != 0 && vbe_on() && !vbe.panned
        && vbe.mode.bpp == 32 && vbe.mode.width == fb->width && vbe.mode.height == fb->height
        && vbe.line_bytes == fb->pitch && vbe.start == 0;
}

// The guest's linear framebuffer and window on video memory, its start in the
// firmware's framebuffer or not, the rest its own either way.
static void direct_map(void) {
    if (vbe.lfb != 0) {
        map_vram(vbe.lfb, 0, vbe.direct_size);
    }
    if (vbe.window_bank != NO_BANK) {
        map_vram(WINDOW_BASE, (uint64_t)vbe.window_bank << 16, PLANE_SIZE);
    }
    gpt_flush();
    // The framebuffer holds what the guest drew there, or will, which no frame
    // shown before matches.
    out.vbe_valid = false;
    out.valid = false;
}

// When the guest's mode leaves the framebuffer's, the start of video memory
// comes back from the framebuffer, with the streaming loads that read its
// write-combining memory at speed, a slice at a time while the guest goes on
// writing to it there. The pages it writes to meanwhile, which the dirty flags
// tell, come back again, until those left take at most LEAVE_PAUSE_NS with the
// other processors out of the guest, and the guest's mode then has video
// memory of its own. Without dirty flags, it all comes back at once.

// Adds the pages of the start of video memory that the guest wrote to since
// the last call, through its linear framebuffer and the window, now and
// before, to those to read back, their dirty flags cleared: with the other
// processors out of the guest, back in after gpt_flush().
static void leave_take_written(void) {
    size_t pages = vbe.direct_size / PAGE_SIZE;
    size_t words = vbe.vram_size / PAGE_SIZE / 64;
    if (vbe.lfb != 0) {
        gpt_dirty(vbe.lfb, vbe.direct_size, vbe.leave_pages, 0, true);
    }
    if (vbe.window_bank != NO_BANK) {
        gpt_dirty(
            WINDOW_BASE, PLANE_SIZE, vbe.leave_pages,
            ((uint64_t)vbe.window_bank << 16) / PAGE_SIZE, true
        );
    }
    for (size_t i = 0; i < words; i++) {
        vbe.leave_pages[i] |= vbe.written_before[i];
        vbe.written_before[i] = 0;
    }
    atomic_store_explicit(&vbe.written_before_any, false, memory_order_relaxed);
    // The pages after the framebuffer's are video memory's own.
    if (pages % 64 != 0) {
        vbe.leave_pages[pages / 64] &= ((uint64_t)1 << (pages % 64)) - 1;
    }
    for (size_t i = (pages + 63) / 64; i < words; i++) {
        vbe.leave_pages[i] = 0;
    }
}

// The first page from page on still to read back, the framebuffer's page count
// where none is.
static size_t leave_find(size_t page) {
    size_t pages = vbe.direct_size / PAGE_SIZE;
    for (; page < pages; page++) {
        if ((vbe.leave_pages[page / 64] & ((uint64_t)1 << (page % 64))) != 0) {
            break;
        }
    }
    return page;
}

static void leave_read(const struct vga_draw_ops *ops, size_t page) {
    const uint8_t *fb = (const uint8_t *)(uintptr_t)core_handoff->video.framebuffer.base;
    ops->read_fb(vbe.vram + page * PAGE_SIZE, fb + page * PAGE_SIZE, PAGE_SIZE);
    vbe.leave_pages[page / 64] &= ~((uint64_t)1 << (page % 64));
}

// With the other processors out of the guest: every page to read back, none
// written to since.
static void leave_start(void) {
    leave_take_written();
    for (size_t page = 0; page < vbe.direct_size / PAGE_SIZE; page++) {
        vbe.leave_pages[page / 64] |= (uint64_t)1 << (page % 64);
    }
    vbe.leave_next = 0;
    vbe.leaving = true;
    gpt_flush();
}

// The pages written to since the last look, and those left, with the other
// processors out of the guest for at most LEAVE_PAUSE_NS.
static void leave_finish(const struct vga_draw_ops *ops) {
    vcpu_pause_others();
    spinlock_acquire(&vga.lock);
    size_t pages = vbe.direct_size / PAGE_SIZE;
    size_t page = pages;
    // The guest's mode may be the framebuffer's again.
    if (!direct_wanted()) {
        leave_take_written();
        uint64_t until = time_ns() + LEAVE_PAUSE_NS;
        page = leave_find(0);
        while (page < pages && time_ns() < until) {
            leave_read(ops, page);
            page = leave_find(page + 1);
        }
    }
    vbe.leaving = page < pages;
    vbe.leave_next = 0;
    if (!vbe.leaving && !direct_wanted()) {
        vbe.direct = false;
        direct_map();
    } else {
        gpt_flush();
    }
    spinlock_release(&vga.lock);
    vcpu_resume_others();
}

// A piece of reading video memory back, and after a pass over it, the end
// where it is near, with interrupts off.
static void direct_leave_piece(void) {
    struct vcpu *v = this_cpu()->vcpu;
    const struct vga_draw_ops *ops = vga_draw_ops();
    size_t pages = vbe.direct_size / PAGE_SIZE;
    bool interrupts = (read_rflags() & RFLAGS_IF) != 0;
    cli();
    uint64_t until = time_ns() + PIECE_NS;
    bool passed = false;
    simd_begin(vga_draw_level());
    for (bool first = true; ; first = false) {
        if (!first && time_ns() >= until) {
            break;
        }
        spinlock_acquire(&vga.lock);
        // The guest's mode may be the framebuffer's again.
        if (direct_wanted()) {
            vbe.leaving = false;
        }
        size_t page = vbe.leaving ? leave_find(vbe.leave_next) : pages;
        if (page < pages) {
            leave_read(ops, page);
            vbe.leave_next = page + 1;
        }
        spinlock_release(&vga.lock);
        if (page == pages) {
            passed = vbe.leaving;
            break;
        }
    }
    // A stepping vCPU keeps the others paused itself.
    if (passed && !v->stepping) {
        leave_finish(ops);
    }
    simd_end();
    if (interrupts) {
        sti();
    }
}

// Moves the start of video memory into the firmware's framebuffer as the mode
// has it, with the other processors out of the guest, as what they write
// meanwhile would be lost, or starts it coming back.
static void direct_update(void) {
    spinlock_acquire(&vga.lock);
    bool want = direct_wanted();
    spinlock_release(&vga.lock);
    // A stepping vCPU keeps the others paused itself.
    if (want == vbe.direct || this_cpu()->vcpu->stepping) {
        return;
    }
    vcpu_pause_others();
    spinlock_acquire(&vga.lock);
    want = direct_wanted();
    uint8_t *fb = (uint8_t *)(uintptr_t)core_handoff->video.framebuffer.base;
    if (want && !vbe.direct) {
        memcpy(fb, vbe.vram, vbe.direct_size);
        vbe.direct = true;
        direct_map();
    } else if (!want && vbe.direct && vbe.track) {
        leave_start();
    } else if (!want && vbe.direct) {
        simd_begin(vga_draw_level());
        vga_draw_ops()->read_fb(vbe.vram, fb, vbe.direct_size);
        simd_end();
        vbe.direct = false;
        direct_map();
    }
    spinlock_release(&vga.lock);
    vcpu_resume_others();
}

// Takes which pages of video memory, size bytes from start on, the guest wrote
// to since the last frame, through its linear framebuffer or the window, as
// the dirty flags have them, and through banks the window showed before.
// Clearing the flags keeps the other vCPUs out of the guest until they flush
// their TLBs, which may keep translations that are dirty already.
static void vbe_take_written(uintptr_t start, size_t size) {
    memset(vbe.written, 0, vbe.vram_size / PAGE_SIZE / 8);
    size_t first = start / PAGE_SIZE;
    size_t end = page_count(start + size);
    if (end > vbe.vram_size / PAGE_SIZE) {
        end = vbe.vram_size / PAGE_SIZE;
    }
    uintptr_t lfb = vbe.lfb + first * PAGE_SIZE;
    size_t lfb_size = first < end ? (end - first) * PAGE_SIZE : 0;
    bool dirty = (vbe.lfb != 0 && gpt_dirty(lfb, lfb_size, NULL, 0, false))
              || gpt_dirty(WINDOW_BASE, PLANE_SIZE, NULL, 0, false);
    if (!dirty && !atomic_load_explicit(&vbe.written_before_any, memory_order_relaxed)) {
        return;
    }
    // A stepping vCPU keeps the others paused itself: the next frame sees to
    // it.
    bool take = dirty && !this_cpu()->vcpu->stepping;
    if (take) {
        vcpu_pause_others();
    }
    spinlock_acquire(&vga.lock);
    if (atomic_load_explicit(&vbe.written_before_any, memory_order_relaxed)) {
        for (size_t i = 0; i < vbe.vram_size / PAGE_SIZE / 64; i++) {
            vbe.written[i] |= vbe.written_before[i];
            vbe.written_before[i] = 0;
        }
        atomic_store_explicit(&vbe.written_before_any, false, memory_order_relaxed);
    }
    if (take && vbe.lfb != 0) {
        gpt_dirty(lfb, lfb_size, vbe.written, first, true);
    }
    if (take && vbe.window_bank != NO_BANK) {
        gpt_dirty(
            WINDOW_BASE, PLANE_SIZE, vbe.written, ((uint64_t)vbe.window_bank << 16) / PAGE_SIZE,
            true
        );
    }
    spinlock_release(&vga.lock);
    if (take) {
        gpt_flush();
        vcpu_resume_others();
    }
}

static bool vbe_written(uint64_t at, size_t bytes) {
    for (size_t page = at / PAGE_SIZE; page <= (at + bytes - 1) / PAGE_SIZE; page++) {
        if ((vbe.written[page / 64] & ((uint64_t)1 << (page % 64))) != 0) {
            return true;
        }
    }
    return false;
}

// Whether the guest changed the VBE mode since the redraw under way started.
static bool vbe_mode_changed(void) {
    spinlock_acquire(&vga.lock);
    bool changed = vbe.mode.width != out.width || vbe.mode.height != out.height
                || vbe.mode.bpp != out.vbe_bpp || vbe.line_bytes != out.vbe_line_bytes
                || vbe.start != out.vbe_start;
    spinlock_release(&vga.lock);
    return changed;
}

// The bytes of video memory that a line of a VBE mode's display shows.
static size_t vbe_bytes(void) {
    return (out.width * (out.vbe_bpp == 15 ? 16 : out.vbe_bpp) + 7) / 8;
}

// The source lines that display row y is made of, and the weight of the
// second; the same line twice where there is no second.
static void row_sources(uint32_t y, uint32_t *top, uint32_t *bottom, uint32_t *weight) {
    if (out.filter_y) {
        vga_draw_filter_position(y, out.h, out.height, top, weight);
        *bottom = *weight != 0 ? *top + 1 : *top;
        return;
    }
    *top = (uint32_t)((uint64_t)y * out.height / out.h);
    *bottom = *top;
    *weight = 0;
}

// The first display column whose source pixel is pixel or after it.
static uint32_t column_of(uint32_t pixel) {
    uint32_t low = 0;
    uint32_t high = out.w;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (out.scale.xmap[middle] < pixel) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low;
}

// The VBE mode's source pixels from to end of line sy as 0RGB, from video
// memory as last drawn.
static void vbe_convert(
    const struct vga_draw_ops *ops,
    uint32_t sy,
    uint32_t from,
    uint32_t end,
    uint32_t *rgb
) {
    const uint8_t *p = out.shadow + out.vbe_start + (uint64_t)sy * out.vbe_line_bytes;
    size_t count = end - from;
    switch (out.vbe_bpp) {
        case 8: {
            ops->convert8(rgb + from, p + from, count, out.vbe_palette);
            break;
        }
        case 15: {
            ops->convert15(rgb + from, p + (size_t)from * 2, count);
            break;
        }
        case 16: {
            ops->convert16(rgb + from, p + (size_t)from * 2, count);
            break;
        }
        case 24: {
            ops->convert24(rgb + from, p + (size_t)from * 3, count);
            break;
        }
        case 32: {
            ops->convert32(rgb + from, p + (size_t)from * 4, count);
            break;
        }
        default: {
            ops->fill(rgb + from, 0, count);
            break;
        }
    }
}

// Source line sy scaled across, display columns x0 to x1 of it at least, in
// one of the processor's two such lines, the one not used last making room.
static const uint32_t *across(
    const struct vga_draw_ops *ops,
    struct vga_scratch *s,
    uint32_t sy,
    uint32_t x0,
    uint32_t x1
) {
    for (size_t k = 0; k < 2; k++) {
        if (s->across_line[k] == sy && s->across_x0[k] <= x0 && s->across_x1[k] >= x1) {
            s->across_last = k;
            return s->across[k];
        }
    }
    size_t k = s->across_last ^ 1;
    const uint32_t *line = out.frame + (size_t)sy * out.width;
    if (job.vbe) {
        // The source pixels the columns take, the one after each included
        // where filtering.
        uint32_t from = out.scale.xmap[x0];
        uint32_t end = out.scale.xmap[x1 - 1] + (out.scale.filter ? 2 : 1);
        vbe_convert(ops, sy, from, end < out.width ? end : out.width, s->source);
        line = s->source;
    }
    ops->scale(s->across[k], line, &out.scale, x0, x1);
    s->across_line[k] = sy;
    s->across_x0[k] = x0;
    s->across_x1[k] = x1;
    s->across_last = k;
    return s->across[k];
}

// Marks which pixels of the VBE mode's line sy changed since the line was last
// drawn: all of a line that the frame draws again, else those that differ from
// video memory as last drawn, on pages the guest wrote to where the dirty
// flags tell, which then join it.
static void mark_vbe(const struct vga_draw_ops *ops, uint32_t sy) {
    size_t bytes = vbe_bytes();
    uint64_t at = out.vbe_start + (uint64_t)sy * out.vbe_line_bytes;
    if (at + bytes > vbe.vram_size
     || (!job.all && !out.vbe_compare_all && !vbe_written(at, bytes))) {
        return;
    }
    size_t first = 0;
    size_t end = bytes;
    if (!job.all) {
        ops->differ(vbe.vram + at, out.shadow + at, bytes, &first, &end);
        if (first >= end) {
            return;
        }
    }
    ops->copy(out.shadow + at + first, vbe.vram + at + first, end - first);
    unsigned int bits = out.vbe_bpp == 15 ? 16 : out.vbe_bpp;
    uint32_t pixel_first = 0;
    uint32_t pixel_end = out.width;
    if (bits >= 8) {
        size_t size = bits / 8;
        pixel_first = (uint32_t)(first / size);
        pixel_end = (uint32_t)((end + size - 1) / size);
    }
    out.changed_first[sy] = pixel_first;
    out.changed_end[sy] = pixel_end < out.width ? pixel_end : out.width;
}

// Makes the frame's scan line y again where the plan has it, and marks which
// of its pixels changed since it was last drawn.
static void mark_vga(const struct vga_draw_ops *ops, struct vga_scratch *s, uint32_t y) {
    if (!out.made[y]) {
        return;
    }
    uint32_t width = out.width;
    uint32_t *now = out.frame + (size_t)y * width;
    const struct scan_plan *plan = &out.plan[y];
    if (out.blank || plan->blank) {
        ops->fill(now, 0, width);
    } else if (plan->again && y % SHARE_LINES != 0) {
        ops->copy(now, now - width, width * sizeof(uint32_t));
    } else {
        struct vga_draw_scan scan = out.scan;
        scan.ma = plan->ma;
        scan.row_scan = plan->row_scan;
        const struct vga_draw_frame *f = plan->set == 0 ? &out.draw : &out.sets[plan->set - 1];
        if (out.graphics) {
            ops->graphics_line(s->line, f, &scan);
        } else {
            ops->text_line(s->line, f, &scan);
        }
        ops->copy(now, s->line + plan->shift, width * sizeof(uint32_t));
    }
    uint32_t *was = out.shown + (size_t)y * width;
    size_t first = 0;
    size_t end = width * sizeof(uint32_t);
    if (!job.all) {
        ops->differ(now, was, width * sizeof(uint32_t), &first, &end);
        if (first >= end) {
            return;
        }
    }
    uint32_t pixel_first = (uint32_t)(first / sizeof(uint32_t));
    uint32_t pixel_end = (uint32_t)((end + sizeof(uint32_t) - 1) / sizeof(uint32_t));
    ops->copy(was + pixel_first, now + pixel_first, (pixel_end - pixel_first) * sizeof(uint32_t));
    out.changed_first[y] = pixel_first;
    out.changed_end[y] = pixel_end;
}

// A piece of a processor's part in the frame, which ends after a line, a row,
// or a copied row once its time is up, or once an interrupt waits for the
// processor, which goes first: one of its vCPU's, the kick of a start-up IPI,
// or its timer's at the end of its share. Its first line or row always goes
// ahead.
struct piece {
    uint64_t until;
    bool begun;
};

static bool piece_over(struct piece *p) {
    if (!p->begun) {
        p->begun = true;
        return false;
    }
    // The hypervisor's vectors are all from F0h on (virt/vlapic.h).
    return time_ns() >= p->until || lapic_high_requested();
}

// Where a share of lines ends: SHARE_LINES on, or at the last.
static uint32_t share_end(uint32_t share, uint32_t lines) {
    uint32_t end = share * SHARE_LINES + SHARE_LINES;
    return end < lines ? end : lines;
}

static void share_leave(
    struct share_left *left,
    _Atomic(uint32_t) *count,
    uint32_t share,
    uint32_t from
) {
    spinlock_acquire(&job.left_lock);
    uint32_t n = atomic_load_explicit(count, memory_order_relaxed);
    left[n] = (struct share_left){ share, from };
    atomic_store_explicit(count, n + 1, memory_order_release);
    spinlock_release(&job.left_lock);
}

// A share to work on, one that a processor stopped partway through first, and
// the line or row to go on from. False where none is left.
static bool share_take(
    struct share_left *left,
    _Atomic(uint32_t) *count,
    _Atomic(uint32_t) *next,
    uint32_t chunks,
    uint32_t *share,
    uint32_t *from
) {
    if (atomic_load_explicit(count, memory_order_acquire) != 0) {
        spinlock_acquire(&job.left_lock);
        uint32_t n = atomic_load_explicit(count, memory_order_relaxed);
        if (n != 0) {
            *share = left[n - 1].share;
            *from = left[n - 1].from;
            atomic_store_explicit(count, n - 1, memory_order_release);
            spinlock_release(&job.left_lock);
            return true;
        }
        spinlock_release(&job.left_lock);
    }
    uint32_t taken = atomic_fetch_add_explicit(next, 1, memory_order_acq_rel);
    if (taken >= chunks) {
        return false;
    }
    *share = taken;
    *from = taken * SHARE_LINES;
    return true;
}

// Marks the share's source lines from line from, until the piece is over.
// Returns the line it got to.
static uint32_t mark_share(
    const struct vga_draw_ops *ops,
    struct vga_scratch *s,
    uint32_t share,
    uint32_t from,
    struct piece *p
) {
    uint32_t end = share_end(share, out.height);
    for (size_t y = from; y < end; y++) {
        if (piece_over(p)) {
            return (uint32_t)y;
        }
        out.changed_first[y] = 0;
        out.changed_end[y] = 0;
        if (job.vbe) {
            mark_vbe(ops, (uint32_t)y);
        } else {
            mark_vga(ops, s, (uint32_t)y);
        }
    }
    return end;
}

// The display columns of row y that its source lines changed, if any, and the
// lines and the weight of the second.
static bool row_span(
    uint32_t y,
    uint32_t *top,
    uint32_t *bottom,
    uint32_t *weight,
    uint32_t *x0,
    uint32_t *x1
) {
    row_sources(y, top, bottom, weight);
    uint32_t first = out.changed_first[*top];
    uint32_t end = out.changed_end[*top];
    if (*bottom != *top && out.changed_first[*bottom] < out.changed_end[*bottom]) {
        if (first >= end || out.changed_first[*bottom] < first) {
            first = out.changed_first[*bottom];
        }
        if (out.changed_end[*bottom] > end) {
            end = out.changed_end[*bottom];
        }
    }
    if (first >= end) {
        return false;
    }
    // A column filtered across takes the pixel after its own too.
    *x0 = column_of(out.scale.filter && first != 0 ? first - 1 : first);
    *x1 = column_of(end);
    return *x0 < *x1;
}

// Display row y's columns x0 to x1, as 0RGB, in a line of the processor's or
// straight into the back buffer's row where its format is the pixels' own.
static const uint32_t *row_pixels(
    const struct vga_draw_ops *ops,
    struct vga_scratch *s,
    uint32_t top,
    uint32_t bottom,
    uint32_t weight,
    uint32_t x0,
    uint32_t x1,
    uint32_t *into
) {
    const uint32_t *a = across(ops, s, top, x0, x1);
    if (bottom == top) {
        if (into != NULL) {
            ops->copy(into + x0, a + x0, (x1 - x0) * sizeof(uint32_t));
        }
        return a;
    }
    const uint32_t *b = across(ops, s, bottom, x0, x1);
    uint32_t *to = into != NULL ? into : s->row;
    ops->blend(to + x0, a + x0, b + x0, weight, x1 - x0);
    return to;
}

// Draws display rows r0 to r1 until the piece is over, adding what they
// changed to dirty. Returns the row it got to.
static uint32_t draw_rows(
    const struct vga_draw_ops *ops,
    struct vga_scratch *s,
    uint32_t r0,
    uint32_t r1,
    struct rect *dirty,
    struct piece *p
) {
    const struct handoff_framebuffer *fb = &core_handoff->video.framebuffer;
    for (size_t y = r0; y < r1; y++) {
        if (piece_over(p)) {
            return (uint32_t)y;
        }
        uint32_t top;
        uint32_t bottom;
        uint32_t weight;
        uint32_t x0;
        uint32_t x1;
        if (!row_span((uint32_t)y, &top, &bottom, &weight, &x0, &x1)) {
            continue;
        }
        uint8_t *row = out.back + (out.y + y) * fb->pitch;
        if (out.format == FORMAT_RGB) {
            row_pixels(ops, s, top, bottom, weight, x0, x1, (uint32_t *)row + out.x);
        } else {
            const uint32_t *pixels = row_pixels(ops, s, top, bottom, weight, x0, x1, NULL);
            back_row(ops, row, out.x + x0, pixels + x0, x1 - x0);
        }
        rect_add(dirty, screen_rect(x0, x1, (uint32_t)y, (uint32_t)y + 1));
    }
    return r1;
}

// The rows of a turned display, which run down the framebuffer's columns:
// rows r0 to r1 until the piece is over, over the columns any of them changed,
// in the processor's band, then turned into the back buffer, adding what they
// changed to dirty. Returns the row it got to.
static uint32_t draw_band(
    const struct vga_draw_ops *ops,
    struct vga_scratch *s,
    uint32_t r0,
    uint32_t r1,
    struct rect *dirty,
    struct piece *p
) {
    const struct handoff_framebuffer *fb = &core_handoff->video.framebuffer;
    uint32_t from = UINT32_MAX;
    uint32_t to = 0;
    for (size_t y = r0; y < r1; y++) {
        uint32_t top;
        uint32_t bottom;
        uint32_t weight;
        uint32_t x0;
        uint32_t x1;
        if (row_span((uint32_t)y, &top, &bottom, &weight, &x0, &x1)) {
            from = x0 < from ? x0 : from;
            to = x1 > to ? x1 : to;
        }
    }
    if (from >= to) {
        return r1;
    }
    size_t columns = to - from;
    uint32_t end = r0;
    for (; end < r1; end++) {
        if (piece_over(p)) {
            break;
        }
        uint32_t top;
        uint32_t bottom;
        uint32_t weight;
        row_sources(end, &top, &bottom, &weight);
        uint32_t *band_row = s->band + (size_t)(end - r0) * columns;
        const uint32_t *pixels = row_pixels(ops, s, top, bottom, weight, from, to, NULL);
        if (out.format == FORMAT_XBGR) {
            ops->to_xbgr(band_row, pixels + from, columns);
        } else if (out.format == FORMAT_RGB) {
            ops->copy(band_row, pixels + from, columns * sizeof(uint32_t));
        } else {
            for (size_t i = 0; i < columns; i++) {
                band_row[i] = fb_pixel(pixels[from + i]);
            }
        }
    }
    if (end == r0) {
        return r0;
    }
    struct rect band = screen_rect(from, to, r0, end);
    rect_add(dirty, band);
    if (fb->bpp != 32) {
        // Pixels of other sizes one at a time.
        for (size_t y = r0; y < end; y++) {
            for (size_t x = from; x < to; x++) {
                struct rect at = screen_rect(
                    (uint32_t)x, (uint32_t)x + 1, (uint32_t)y, (uint32_t)y + 1
                );
                back_put(
                    out.back + (size_t)at.y0 * fb->pitch, at.x0,
                    s->band[(y - r0) * columns + (x - from)], fb->bpp
                );
            }
        }
        return end;
    }
    // Column x of the display is a row of the framebuffer, and its rows run
    // along it: right to left turned clockwise, down the framebuffer's rows
    // and left to right turned anticlockwise, up them.
    ptrdiff_t pitch = (ptrdiff_t)(fb->pitch / sizeof(uint32_t));
    uint32_t *back = (uint32_t *)out.back;
    uint32_t rows = end - r0;
    if (fb->rotation == HANDOFF_ROTATE_90) {
        ops->transpose(
            back + (ptrdiff_t)band.y0 * pitch + band.x0, pitch,
            s->band + (size_t)(rows - 1) * columns, -(ptrdiff_t)columns,
            rows, columns
        );
    } else {
        ops->transpose(
            back + (ptrdiff_t)(band.y1 - 1) * pitch + band.x0, -pitch, s->band, (ptrdiff_t)columns,
            rows, columns
        );
    }
    return end;
}

// Draws the share's display rows from row from, until the piece is over.
// Returns the row it got to.
static uint32_t draw_share(
    const struct vga_draw_ops *ops,
    struct vga_scratch *s,
    uint32_t share,
    uint32_t from,
    struct piece *p
) {
    uint32_t r0 = share * SHARE_LINES;
    uint32_t r1 = share_end(share, out.h);
    if (from == r0) {
        job.dirty[share] = (struct rect){ 0, 0, 0, 0 };
    }
    if (core_handoff->video.framebuffer.rotation != HANDOFF_ROTATE_0) {
        return draw_band(ops, s, from, r1, &job.dirty[share], p);
    }
    return draw_rows(ops, s, from, r1, &job.dirty[share], p);
}

// Gets the copy ready once the last display row is drawn: of the whole
// framebuffer, of each share's rectangle, or of one around them all for a
// turned display, whose shares are the framebuffer's columns.
static void copy_ready(void) {
    const struct handoff_framebuffer *fb = &core_handoff->video.framebuffer;
    if (job.whole) {
        job.dirty[0] = (struct rect){ 0, 0, fb->width, fb->height };
        job.dirty_count = 1;
    } else if (fb->rotation != HANDOFF_ROTATE_0) {
        struct rect all = { 0, 0, 0, 0 };
        for (size_t i = 0; i < job.draw_chunks; i++) {
            rect_add(&all, job.dirty[i]);
        }
        job.dirty[0] = all;
        job.dirty_count = 1;
    } else {
        job.dirty_count = job.draw_chunks;
    }
    job.copy_rect = 0;
    job.copy_row = 0;
}

// The processor to copy the frame: the one that copies fastest of those whose
// vCPUs wait, as the processors that an OS for one processor never starts
// always do, else the one that copies fastest of all.
static struct cpu *copier_pick(void) {
    struct cpu *best = NULL;
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        struct cpu *cpu = smp_cpu(i);
        if (cpu->vga_scratch == NULL || !atomic_load_explicit(&cpu->idle, memory_order_relaxed)) {
            continue;
        }
        if (best == NULL || cpu->draw_copy_ticks < best->draw_copy_ticks) {
            best = cpu;
        }
    }
    return best != NULL ? best : vga_draw_copier();
}

// The processor other than this one that copies fastest of those whose vCPUs
// wait, or NULL where no other vCPU does.
static struct cpu *idle_other(void) {
    struct cpu *best = NULL;
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        struct cpu *cpu = smp_cpu(i);
        if (cpu == this_cpu() || cpu->vga_scratch == NULL
         || !atomic_load_explicit(&cpu->idle, memory_order_relaxed)) {
            continue;
        }
        if (best == NULL || cpu->draw_copy_ticks < best->draw_copy_ticks) {
            best = cpu;
        }
    }
    return best;
}

// Whether this processor's vCPU waits.
static bool idle_this(void) {
    return atomic_load_explicit(&this_cpu()->idle, memory_order_relaxed);
}

// Copies what the frame changed to the framebuffer from where the copy got to,
// a row at a time, until done or the piece is over. Returns whether done.
static bool copy_on(const struct vga_draw_ops *ops, struct piece *p) {
    const struct handoff_framebuffer *fb = &core_handoff->video.framebuffer;
    uint8_t *screen = (uint8_t *)(uintptr_t)fb->base;
    size_t size = fb->bpp / 8;
    for (; job.copy_rect < job.dirty_count; job.copy_rect++) {
        struct rect r = job.dirty[job.copy_rect];
        if (r.x0 >= r.x1) {
            continue;
        }
        if (job.copy_row < r.y0) {
            job.copy_row = r.y0;
        }
        for (; job.copy_row < r.y1; job.copy_row++) {
            if (piece_over(p)) {
                return false;
            }
            size_t offset = (size_t)job.copy_row * fb->pitch + r.x0 * size;
            ops->copy_fb(screen + offset, out.back + offset, (r.x1 - r.x0) * size);
        }
        job.copy_row = 0;
    }
    return true;
}

// Whether this processor has a part in the frame left to take. A processor
// whose vCPU runs leaves the frame to those whose vCPUs wait, if any do,
// waking one where none is at it, as one that nothing woke may sit halted, and
// hands the copy on to one.
static bool work_left(void) {
    switch (atomic_load_explicit(&job.step, memory_order_acquire)) {
        case STEP_DRAW: {
            if (atomic_load_explicit(&job.mark_next, memory_order_relaxed) >= job.mark_chunks
             && atomic_load_explicit(&job.draw_next, memory_order_relaxed) >= job.draw_chunks
             && atomic_load_explicit(&job.lines_left_count, memory_order_acquire) == 0
             && atomic_load_explicit(&job.rows_left_count, memory_order_acquire) == 0) {
                return false;
            }
            struct cpu *idle = idle_this() ? NULL : idle_other();
            if (idle != NULL && atomic_load_explicit(&job.busy, memory_order_acquire) == 0) {
                vcpu_wake(idle);
            }
            return idle == NULL;
        }
        case STEP_COPY: {
            if (this_cpu() != atomic_load_explicit(&job.copier, memory_order_acquire)) {
                return false;
            }
            struct cpu *idle = idle_this() ? NULL : idle_other();
            if (idle != NULL) {
                atomic_store_explicit(&job.copier, idle, memory_order_release);
                vcpu_wake(idle);
                return false;
            }
            return true;
        }
        default: {
            return false;
        }
    }
}

// A piece of this processor's part in the frame being drawn, with interrupts
// off, until no part is left for it or the piece is over: a share it stops
// partway through goes on first, by whichever processor takes the next. The
// processor that draws the last display row hands the copy to the one that
// copies fastest, which ends the frame.
static void work_piece(void) {
    struct cpu *cpu = this_cpu();
    struct vga_scratch *s = cpu->vga_scratch;
    bool interrupts = (read_rflags() & RFLAGS_IF) != 0;
    cli();
    // Taking part before looking, so that an abandon waits for the piece.
    atomic_fetch_add_explicit(&job.busy, 1, memory_order_acq_rel);
    if (!work_left()) {
        atomic_fetch_sub_explicit(&job.busy, 1, memory_order_acq_rel);
        if (interrupts) {
            sti();
        }
        return;
    }
    uint64_t start = time_ns();
    struct piece piece = { start + PIECE_NS, false };
    uint32_t generation = atomic_load_explicit(&job.generation, memory_order_acquire);
    if (s->generation != generation) {
        s->generation = generation;
        s->across_line[0] = UINT32_MAX;
        s->across_line[1] = UINT32_MAX;
    }
    const struct vga_draw_ops *ops = vga_draw_ops();
    simd_begin(vga_draw_level());
    bool done = false;
    for (;;) {
        if (piece.begun && piece_over(&piece)) {
            break;
        }
        vcpu_serve_pause();
        uint32_t step = atomic_load_explicit(&job.step, memory_order_acquire);
        if (step == STEP_COPY) {
            if (cpu == atomic_load_explicit(&job.copier, memory_order_acquire)) {
                done = copy_on(ops, &piece);
            }
            break;
        }
        if (step != STEP_DRAW) {
            break;
        }
        uint32_t share;
        uint32_t from;
        bool lines = share_take(
            job.lines_left, &job.lines_left_count, &job.mark_next, job.mark_chunks, &share, &from
        );
        if (lines) {
            uint32_t got = mark_share(ops, s, share, from, &piece);
            if (got < share_end(share, out.height)) {
                share_leave(job.lines_left, &job.lines_left_count, share, got);
                break;
            }
            atomic_fetch_add_explicit(&job.mark_done, 1, memory_order_acq_rel);
            continue;
        }
        // The display rows wait for every source line, which others may still
        // be marking.
        if (atomic_load_explicit(&job.mark_done, memory_order_acquire) < job.mark_chunks) {
            piece.begun = true;
            cpu_relax();
            continue;
        }
        bool rows = share_take(
            job.rows_left, &job.rows_left_count, &job.draw_next, job.draw_chunks, &share, &from
        );
        if (!rows) {
            break;
        }
        uint32_t got = draw_share(ops, s, share, from, &piece);
        if (got < share_end(share, out.h)) {
            share_leave(job.rows_left, &job.rows_left_count, share, got);
            break;
        }
        uint32_t drawn = atomic_fetch_add_explicit(&job.draw_done, 1, memory_order_acq_rel) + 1;
        if (drawn == job.draw_chunks) {
            copy_ready();
            struct cpu *copier = copier_pick();
            atomic_store_explicit(&job.copier, copier, memory_order_release);
            atomic_store_explicit(&job.step, STEP_COPY, memory_order_release);
            vcpu_wake(copier);
        }
    }
    simd_end();
    atomic_fetch_add_explicit(&out.frame_cost, time_ns() - start, memory_order_relaxed);
    if (done) {
        // A display's refresh at least, and REDRAW_SHARE times what the
        // processors took on it.
        uint64_t wait = atomic_load_explicit(&out.frame_cost, memory_order_relaxed) * REDRAW_SHARE;
        out.next_frame = out.frame_start + (wait > REFRESH_NS ? wait : REFRESH_NS);
        atomic_store_explicit(&job.step, STEP_IDLE, memory_order_release);
    }
    atomic_fetch_sub_explicit(&job.busy, 1, memory_order_acq_rel);
    if (interrupts) {
        sti();
    }
}

// Starts the frame's steps, with the number of source lines to look at. Where
// there are enough, the other processors whose vCPUs wait are kicked to take
// part, or every other processor where no vCPU waits; else one processor draws
// the frame, this one unless it runs the guest while another's vCPU waits.
static void job_start(bool vbe_mode, bool all, uint32_t lines) {
    job.vbe = vbe_mode;
    job.all = all;
    job.mark_chunks = (out.height + SHARE_LINES - 1) / SHARE_LINES;
    job.draw_chunks = (out.h + SHARE_LINES - 1) / SHARE_LINES;
    atomic_store_explicit(&job.mark_next, 0, memory_order_relaxed);
    atomic_store_explicit(&job.mark_done, 0, memory_order_relaxed);
    atomic_store_explicit(&job.draw_next, 0, memory_order_relaxed);
    atomic_store_explicit(&job.draw_done, 0, memory_order_relaxed);
    atomic_store_explicit(&job.lines_left_count, 0, memory_order_relaxed);
    atomic_store_explicit(&job.rows_left_count, 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&job.generation, 1, memory_order_acq_rel);
    atomic_store_explicit(&job.step, STEP_DRAW, memory_order_release);
    bool idle = idle_this();
    struct cpu *other = idle_other();
    if (lines < SHARED_MIN) {
        if (!idle && other != NULL) {
            vcpu_wake(other);
        }
        return;
    }
    bool idle_only = idle || other != NULL;
    for (size_t i = 0; i < smp_cpu_count(); i++) {
        struct cpu *cpu = smp_cpu(i);
        if (cpu == this_cpu() || cpu->vga_scratch == NULL) {
            continue;
        }
        if (!idle_only || atomic_load_explicit(&cpu->idle, memory_order_relaxed)) {
            vcpu_wake(cpu);
        }
    }
}

// Abandons the frame being drawn, once no processor takes part in it any more.
static void job_abandon(void) {
    atomic_store_explicit(&job.step, STEP_IDLE, memory_order_release);
    atomic_fetch_add_explicit(&job.generation, 1, memory_order_acq_rel);
    while (atomic_load_explicit(&job.busy, memory_order_acquire) != 0) {
        vcpu_serve_pause();
        cpu_relax();
    }
}

// Starts showing a VBE mode's display: every line where its mode or 8-bit
// palette changed, else the lines whose bytes changed, of those on pages
// written to where the dirty flags tell. False where no line can have.
static bool vbe_frame(uint64_t now) {
    if (vbe.direct) {
        return false;
    }
    spinlock_acquire(&vga.lock);
    uint32_t width = vbe.mode.width;
    uint32_t height = vbe.mode.height;
    uint16_t bpp = vbe.mode.bpp;
    size_t line_bytes = vbe.line_bytes;
    uint32_t start = vbe.start;
    bool palette = vga.palette_dirty;
    vga.palette_dirty = false;
    vga.dirty = false;
    if (bpp == 8 && (palette || !out.vbe_valid)) {
        struct display_state state;
        display_state(&state);
        for (size_t i = 0; i < 256; i++) {
            out.vbe_palette[i] = dac_rgb(&state, (uint8_t)i);
        }
    }
    spinlock_release(&vga.lock);

    bool all = !out.vbe_valid || width != out.width || height != out.height || bpp != out.vbe_bpp
            || line_bytes != out.vbe_line_bytes || start != out.vbe_start || (bpp == 8 && palette);
    job.whole = false;
    if (all) {
        out.width = width;
        out.height = height;
        out.vbe_bpp = bpp;
        out.vbe_line_bytes = line_bytes;
        out.vbe_start = start;
        // Its pixels are square.
        place(width, height, width, height);
        simd_begin(vga_draw_level());
        border_fill(vga_draw_ops(), 0);
        simd_end();
        out.vbe_valid = true;
        out.valid = false;
    }
    // The guest's guests write to memory past the dirty flags of the
    // hypervisor's EPT or nested page tables, and after them every line needs
    // comparing once.
    bool track = vbe.track && !nvmx_any_vmx_operation() && !nsvm_any_svm();
    out.vbe_compare_all = !track || !out.vbe_tracked || now >= out.vbe_compare_due;
    if (out.vbe_compare_all) {
        out.vbe_compare_due = now + COMPARE_ALL_NS;
    }
    out.vbe_tracked = track;
    if (track) {
        vbe_take_written(start, (uint64_t)height * line_bytes);
    }
    uint32_t lines = height;
    if (!all && !out.vbe_compare_all) {
        lines = 0;
        size_t bytes = vbe_bytes();
        for (size_t y = 0; y < height; y++) {
            if (vbe_written(start + (uint64_t)y * line_bytes, bytes)) {
                lines++;
            }
        }
        if (lines == 0) {
            return false;
        }
    }
    job_start(true, all, lines);
    return true;
}

// Starts showing the VGA's display where anything changed. False where nothing
// did.
static bool vga_frame(uint64_t now) {
    struct beam_timing timing;
    beam_timing(&timing);
    struct beam beam;
    beam_at(&timing, now, &beam);
    bool cursor_on = ((beam.frame >> CURSOR_FRAMES_SHIFT) & 1) == 0;
    bool blink_on = ((beam.frame >> BLINK_FRAMES_SHIFT) & 1) == 0;
    uint32_t blink = (cursor_on ? (uint32_t)1 : (uint32_t)0)
                   | (blink_on ? (uint32_t)2 : (uint32_t)0);
    if (!vga.dirty && blink == out.blink && out.valid && !out.replayed) {
        return false;
    }

    uint32_t width;
    uint32_t height;
    spinlock_acquire(&vga.lock);
    vga.dirty = false;
    struct display_state state;
    display_state(&state);
    // The last whole frame, from the registers it began with, the writes in it
    // coming in from the scan lines the beam met them on, where there are any,
    // which makes its every line again, and the next frame's after it.
    const struct frame_log *last = frame_last();
    const struct display_state *start = last != NULL ? &last->start : &state;
    const struct frame_log *log = last != NULL && last->count != 0 ? last : NULL;
    // A text mode's font and its blinking show on every line, whatever bytes
    // it fetches.
    bool text = (start->gc_misc & GC_MISC_GRAPHICS) == 0;
    bool remake = log != NULL || out.replayed
               || !out.valid || memcmp(start, &out.state, sizeof(struct display_state)) != 0
               || (text && (vga.font_changed || blink != out.blink));
    size_t made = frame_plan(start, log, &width, &height, cursor_on, blink_on, remake);
    out.replayed = log != NULL;
    out.state = *start;
    out.blink = blink;
    memset(vga.changed, 0, sizeof(vga.changed));
    vga.font_changed = false;
    // Writes in the frame under way show once it is whole.
    vga.dirty = frames.logs[frames.now].count != 0;
    uint32_t border = dac_rgb(start, ac_colour_border(start));
    spinlock_release(&vga.lock);

    // All of it again where its size or border changed.
    bool all = !out.valid || width != out.width || height != out.height || border != out.border;
    job.whole = false;
    if (all) {
        out.width = width;
        out.height = height;
        out.border = border;
        // As a VGA monitor shows every mode, at 4:3.
        place(width, height, 4, 3);
        simd_begin(vga_draw_level());
        border_fill(vga_draw_ops(), border);
        simd_end();
        out.valid = true;
        out.vbe_valid = false;
    }
    if (made == 0 && !all) {
        return false;
    }
    job_start(false, all, (uint32_t)made);
    return true;
}

// Whether the frame under way shows what the display no longer is.
static bool job_stale(void) {
    bool vbe_mode = vbe_on();
    return job.vbe != vbe_mode || (vbe_mode && vbe_mode_changed());
}

// Abandons the frame under way where it no longer shows what the display is,
// and starts the next one once it is due, but for none once a native driver
// has the GPU.
static void frame_next(void) {
    // The boot processor's drawing thread reads video memory back first.
    if (vbe.leaving) {
        return;
    }
    uint64_t now = time_ns();
    uint32_t step = atomic_load_explicit(&job.step, memory_order_acquire);
    if (atomic_load_explicit(&gpu_taken, memory_order_acquire)) {
        if (step != STEP_IDLE) {
            job_abandon();
        }
        return;
    }
    if (step != STEP_IDLE && job_stale()) {
        job_abandon();
        step = STEP_IDLE;
        out.next_frame = 0;
    }
    if (step != STEP_IDLE || now < out.next_frame) {
        return;
    }
    if (vbe.present) {
        direct_update();
    }
    atomic_store_explicit(&out.frame_cost, 0, memory_order_relaxed);
    out.frame_start = now;
    bool started = vbe_on() ? vbe_frame(now) : vga_frame(now);
    uint64_t setup = time_ns() - now;
    atomic_fetch_add_explicit(&out.frame_cost, setup, memory_order_relaxed);
    if (!started) {
        out.next_frame = now + REFRESH_NS;
    }
}

void vga_refresh(void) {
    // Processors this one paused may be in the middle of the frame, which
    // abandoning it would wait out.
    if (!vga.on || vcpu_others_paused() || !this_cpu()->bsp) {
        return;
    }
    frame_next();
}

// This processor's drawing left: its part in the frame, and for the boot
// processor, video memory to read back.
static bool draw_left(void) {
    return work_left() || (this_cpu()->bsp && vbe.leaving);
}

static void draw_main(void *arg) {
    (void)arg;
    for (;;) {
        while (draw_left()) {
            if (this_cpu()->bsp && vbe.leaving) {
                direct_leave_piece();
            } else {
                work_piece();
            }
        }
        thread_yield();
    }
}

// As Linux 7.3.8 finds the PCI device of the firmware's framebuffer
// (screen_info_pci_dev()): the first display controller with a memory BAR that
// holds all of it.
static struct pci_enum_function *display_gpu(const struct handoff_framebuffer *fb) {
    const struct pci_enum_topology *t = pci_enum_topology();
    if (t == NULL) {
        return NULL;
    }
    uint64_t end = fb->base + (uint64_t)fb->pitch * fb->height;
    for (size_t i = 0; i < t->function_count; i++) {
        struct pci_enum_function *f = &t->functions[i];
        if (f->base_class != PCI_BASE_CLASS_DISPLAY) {
            continue;
        }
        for (size_t k = 0; k < f->bar_count && k < ARRAY_COUNT(f->bars); k++) {
            const struct pci_enum_bar *bar = &f->bars[k];
            bool memory = bar->kind == PCI_ENUM_BAR_MEM32 || bar->kind == PCI_ENUM_BAR_MEM64;
            if (memory && fb->base >= bar->base && end <= bar->base + bar->size) {
                return f;
            }
        }
    }
    return NULL;
}

static void native_driver(void) {
    atomic_store_explicit(&gpu_taken, true, memory_order_release);
    // The frame on its way ends before the guest goes on, so that nothing it
    // writes from here on is drawn.
    job_abandon();
    printf("Emulated VGA: a native driver has the GPU, nothing drawn from now on\n");
}

bool vga_redrawing(void) {
    return vga.on && this_cpu()->vga_scratch != NULL && draw_left();
}

void vga_slice(void) {
    if (vga_redrawing()) {
        thread_run(&this_cpu()->vga_scratch->thread);
    }
}

bool vga_emulated(void) {
    return vga.on;
}

void vga_route(int ports, int window) {
    if (!vga.on) {
        return;
    }
    spinlock_acquire(&vga.lock);
    atomic_store_explicit(&vga.ports_route, ports, memory_order_relaxed);
    int was = vga.window_route;
    vga.window_route = window;
    // The window goes to the host 1:1, as it does where no VGA is emulated,
    // with a mapped bank, which window_update() takes back, out of it.
    window_update();
    if (window == VGA_ROUTE_HOST && was != VGA_ROUTE_HOST) {
        gpt_map(WINDOW_BASE, WINDOW_BASE, WINDOW_SIZE, GPT_RWX, MT_UC);
        gpt_flush();
    } else if (was == VGA_ROUTE_HOST && window != VGA_ROUTE_HOST) {
        gpt_map(WINDOW_BASE, 0, WINDOW_SIZE, 0, 0);
        vbe.window_bank = NO_BANK;
        window_update();
        gpt_flush();
    }
    spinlock_release(&vga.lock);
}

bool vga_ports_on_host(void) {
    return vga.on && ports_route() == VGA_ROUTE_HOST;
}

bool vga_port_emulated(uint16_t port, size_t size) {
    return vga.on && !vga_ports_on_host() && port >= PORT_BASE
        && (size_t)port + size <= PORT_BASE + PORT_COUNT;
}

uintptr_t vga_lfb(void) {
    return vbe.present ? vbe.lfb : 0;
}

// The VBE modes on the video memory the loader reserved, there for the guest
// where the layout found room.
static void vbe_init(void) {
    const struct handoff_video *video = &core_handoff->video;
    vbe.vram_phys = video->vram_base;
    vbe.vram = (uint8_t *)(uintptr_t)video->vram_base;
    vbe.vram_size = video->vram_size;
    vbe.window_bank = NO_BANK;
    vbe.track = gpt_track_dirty();
    if (vbe.track) {
        size_t bitmap_pages = page_count(vbe.vram_size / PAGE_SIZE / 8);
        vbe.written = page_alloc(bitmap_pages);
        vbe.written_before = page_alloc(bitmap_pages);
        vbe.leave_pages = page_alloc(bitmap_pages);
    }
    out.shadow = vbe.vram + vbe.vram_size;
    vbe.present = true;

    // The VBE modes' 32 bpp pixels hold blue, green, and red in their first
    // three bytes, and their scan lines are a multiple of 32 bytes. A turned
    // picture is never the framebuffer's own.
    const struct handoff_framebuffer *fb = &video->framebuffer;
    uint64_t frame = page_up((uint64_t)fb->pitch * fb->height);
    if (fb->present && fb->rotation == HANDOFF_ROTATE_0 && fb->bpp == 32
     && fb->red_size == 8 && fb->red_shift == 16 && fb->green_size == 8
     && fb->green_shift == 8 && fb->blue_size == 8 && fb->blue_shift == 0
     && fb->pitch % 32 == 0 && fb->base % PAGE_SIZE == 0 && frame <= fb->size
     && frame <= vbe.vram_size) {
        vbe.direct_size = frame;
    }

    vbe.lfb = layout_lfb();
    if (vbe.lfb == 0) {
        printf("No room for the emulated VGA's linear framebuffer\n");
        return;
    }
    map_vram(vbe.lfb, 0, vbe.vram_size);
    gpt_flush();
    printf(
        "Emulated VGA's linear framebuffer: %llu MiB at %#llx, writes found by %s\n",
        (unsigned long long)(vbe.vram_size >> 20), (unsigned long long)vbe.lfb,
        vbe.track ? "dirty flags" : "comparing lines"
    );
}

static const char *const scaling_names[] = {
    "stretched", "kept at 4:3", "centered", "scaled", "scaled sharply"
};

static bool emulation_wanted(void) {
    const struct handoff *h = core_handoff;
    switch (h->config.vga_emulation) {
        case HANDOFF_VGA_EMULATION_NEVER: {
            return false;
        }
        case HANDOFF_VGA_EMULATION_ALWAYS: {
            return true;
        }
        default: {
            return !h->video.vbios_present || !h->video.vbios_trusted;
        }
    }
}

// AMD's cards have their framebuffer aperture at BAR0 from the Radeon on, as
// Linux 7.3.8 takes it (radeon's r100.c and amdgpu's gmc_v6_0.c to
// gmc_v12_0.c), and their video BIOSes give the OS the linear framebuffer's
// address as the card has it, not as the guest's BAR0 does: a Vega 11's shows
// nothing otherwise. Where one runs, BAR0 keeps its host address for the
// guest, moved as high as the host has room first, as the guest's memory below
// 4 GiB ends under it.
#define VENDOR_AMD 0x1002
#define AMD_APERTURE_BAR 0

static struct pci_plan_fixed card_kept;

void vga_card_place(void) {
    struct handoff *h = core_handoff;
    if (!h->video.vga_present || !h->video.vbios_present || h->video.vga_vendor_id != VENDOR_AMD
     || emulation_wanted()) {
        return;
    }
    struct pci_enum_function *f = pci_enum_vga();
    if (f == NULL || f->vendor_id != VENDOR_AMD) {
        return;
    }
    uintptr_t was = f->bars[AMD_APERTURE_BAR].base;
    uintptr_t rom_was = f->rom.base;
    struct handoff_framebuffer *fb = &h->video.framebuffer;
    bool fb_inside = fb->present && fb->base >= was
                  && fb->base - was < f->bars[AMD_APERTURE_BAR].size;
    uintptr_t base;
    uintptr_t end;
    if (!pci_assign_top(f, AMD_APERTURE_BAR, &base, &end)) {
        printf(
            "PCI " PCI_CFG_ADDR_FMT " BAR0: AMD's framebuffer aperture cannot keep its host "
            "address for the video BIOS\n",
            PCI_CFG_ADDR_ARGS(f->addr)
        );
        return;
    }
    uintptr_t now = f->bars[AMD_APERTURE_BAR].base;
    if (now != was && fb_inside) {
        // The log draws on the framebuffer at its new address from here on.
        fb->base += now - was;
        size_t fb_size = (size_t)fb->pitch * fb->height;
        mm_map_device(fb->base, fb->size > fb_size ? fb->size : fb_size);
        log_move_screen((void *)(uintptr_t)fb->base);
    }
    if (now != was) {
        printf(
            "PCI " PCI_CFG_ADDR_FMT " BAR0: moved from %#llx to %#llx, as high below 4 GiB as "
            "the host has room\n",
            PCI_CFG_ADDR_ARGS(f->addr), (unsigned long long)was, (unsigned long long)now
        );
    }
    if (f->rom.base != rom_was) {
        printf(
            "PCI " PCI_CFG_ADDR_FMT " ROM: moved with BAR0 from %#llx to %#llx\n",
            PCI_CFG_ADDR_ARGS(f->addr), (unsigned long long)rom_was,
            (unsigned long long)f->rom.base
        );
    }
    printf(
        "PCI " PCI_CFG_ADDR_FMT " BAR0: AMD's framebuffer aperture, kept at its host address "
        "for the video BIOS, in %#llx-%#llx\n",
        PCI_CFG_ADDR_ARGS(f->addr), (unsigned long long)base, (unsigned long long)end
    );
    card_kept = (struct pci_plan_fixed){ f, AMD_APERTURE_BAR, base, end };
}

bool vga_card_kept(struct pci_plan_fixed *fixed) {
    if (card_kept.function == NULL) {
        return false;
    }
    *fixed = card_kept;
    return true;
}

static bool framebuffer_usable(const struct handoff_framebuffer *fb) {
    return fb->present && (fb->bpp == 32 || fb->bpp == 24 || fb->bpp == 16);
}

size_t vga_lfb_size(void) {
    const struct handoff *h = core_handoff;
    if (!emulation_wanted() || !framebuffer_usable(&h->video.framebuffer)) {
        return 0;
    }
    return h->video.vram_size;
}

// Where nothing stands in for it, the card that has the legacy VGA's resources
// decodes its ports, which the guest then reaches.
#define REAL_MONOCHROME_BASE 0x3b0
#define REAL_MONOCHROME_COUNT 0x0c
#define REAL_COLOUR_BASE 0x3c0
#define REAL_COLOUR_COUNT 0x20
static void give_real_vga(void) {
    const struct handoff_video *video = &core_handoff->video;
    if (video->vga_present) {
        io_pass(REAL_MONOCHROME_BASE, REAL_MONOCHROME_COUNT);
        io_pass(REAL_COLOUR_BASE, REAL_COLOUR_COUNT);
    }
}

static struct vga_scratch *scratch_alloc(void) {
    uint32_t screen_width;
    uint32_t screen_height;
    vga_screen_size(&screen_width, &screen_height);
    size_t line_pages = page_count(screen_width * sizeof(uint32_t));
    struct vga_scratch *s = kmalloc(sizeof(struct vga_scratch));
    s->line = page_alloc(page_count((MAX_WIDTH + 2 * 9 * 2) * sizeof(uint32_t)));
    s->row = page_alloc(line_pages);
    s->source = page_alloc(page_count(VGA_VBE_MAX_WIDTH * sizeof(uint32_t)));
    s->across[0] = page_alloc(line_pages);
    s->across[1] = page_alloc(line_pages);
    s->across_line[0] = UINT32_MAX;
    s->across_line[1] = UINT32_MAX;
    if (core_handoff->video.framebuffer.rotation != HANDOFF_ROTATE_0) {
        s->band = page_alloc(SHARE_LINES * line_pages);
    }
    thread_init(&s->thread, draw_main, NULL);
    return s;
}

bool vga_init(void) {
    const struct handoff *h = core_handoff;
    if (!emulation_wanted()) {
        give_real_vga();
        return false;
    }
    const struct handoff_framebuffer *fb = &h->video.framebuffer;
    if (!framebuffer_usable(fb)) {
        printf("No framebuffer to show an emulated VGA on\n");
        give_real_vga();
        return false;
    }

    if (h->video.back_base == 0) {
        printf("No memory for the emulated VGA's back buffer\n");
        give_real_vga();
        return false;
    }
    for (size_t p = 0; p < 4; p++) {
        vga.planes[p] = page_alloc(PLANE_SIZE / PAGE_SIZE);
        memset(vga.planes[p], 0, PLANE_SIZE);
    }
    size_t frame_pages = page_count(MAX_WIDTH * MAX_HEIGHT * sizeof(uint32_t));
    out.frame = page_alloc(frame_pages);
    out.shown = page_alloc(frame_pages);
    out.sets = page_alloc(page_count(MAX_HEIGHT * sizeof(struct vga_draw_frame)));
    for (size_t i = 0; i < 2; i++) {
        frames.logs[i].writes = page_alloc(page_count(FRAME_WRITES * sizeof(struct frame_write)));
    }
    uint32_t screen_width;
    uint32_t screen_height;
    vga_screen_size(&screen_width, &screen_height);
    vga_draw_scale_alloc(&out.scale, screen_width);
    size_t lines = VGA_VBE_MAX_HEIGHT > MAX_HEIGHT ? VGA_VBE_MAX_HEIGHT : MAX_HEIGHT;
    out.changed_first = page_alloc(page_count(lines * sizeof(uint32_t)));
    out.changed_end = page_alloc(page_count(lines * sizeof(uint32_t)));
    job.dirty = page_alloc(page_count((screen_height / SHARE_LINES + 1) * sizeof(struct rect)));
    job.lines_left = page_alloc(page_count((lines / SHARE_LINES + 1) * sizeof(struct share_left)));
    job.rows_left = page_alloc(
        page_count((screen_height / SHARE_LINES + 1) * sizeof(struct share_left))
    );
    out.back = (uint8_t *)(uintptr_t)h->video.back_base;
    out.format = fb_format(fb);
    mm_write_combining(fb->base, (uint64_t)fb->pitch * fb->height);
    for (size_t b = 0; b < 256; b++) {
        uint64_t spread = 0;
        for (size_t k = 0; k < 8; k++) {
            spread |= (uint64_t)((b >> (7 - k)) & 1) << (8 * k);
        }
        plane_spread[b] = spread;
    }
    // The framebuffer's bottom rows time the copies to it, black until the log
    // is drawn again once every processor has.
    size_t rows = fb->height < SHARE_LINES ? fb->height : SHARE_LINES;
    uint8_t *bottom = (uint8_t *)(uintptr_t)fb->base + (uint64_t)(fb->height - rows) * fb->pitch;
    vga_draw_init(bottom, fb->pitch, rows);
    vga.pel_mask = 0xff;
    vga.misc = MISC_COLOR;

    // The video BIOS has ports among the VGA's, which its come before.
    vgabios_init();
    atomic_store_explicit(&vga.ports_route, VGA_ROUTE_EMULATED, memory_order_relaxed);
    vga.window_route = VGA_ROUTE_EMULATED;
    struct io_handler ports = { PORT_BASE, PORT_COUNT, ports_access, NULL, false };
    io_register(&ports);
    struct io_block_handler port_strings = { PORT_BASE, PORT_COUNT, ports_access_block, NULL };
    io_register_block(&port_strings);
    mmio_register(WINDOW_BASE, WINDOW_SIZE, &window_ops, NULL);
    gpt_map(WINDOW_BASE, 0, WINDOW_SIZE, 0, 0);
    gpt_flush();
    if (h->video.vram_size != 0) {
        vbe_init();
    }
    vga.on = true;
    this_cpu()->vga_scratch = scratch_alloc();
    const struct pci_enum_function *gpu = display_gpu(fb);
    if (gpu != NULL) {
        pci_virt_watch(gpu->addr, native_driver);
    } else {
        printf("Emulated VGA: no display controller holds the framebuffer, none watched\n");
    }

    unsigned int scaling = h->config.vga_scaling < 5 ? h->config.vga_scaling : 0;
    const char *orientation = "";
    switch (fb->rotation) {
        case HANDOFF_ROTATE_90: {
            orientation = ", turned clockwise";
            break;
        }
        case HANDOFF_ROTATE_270: {
            orientation = ", turned anticlockwise";
            break;
        }
    }
    printf(
        "Emulating a VGA, %s on the %ux%u framebuffer at %#llx%s%s\n",
        scaling_names[scaling], fb->width, fb->height, (unsigned long long)fb->base, orientation,
        h->config.vga_filter == HANDOFF_VGA_FILTER_BILINEAR ? ", with bilinear filtering" : ""
    );
    pci_virt_vga_route();
    return true;
}

void vga_cpu_init(void) {
    if (!vga.on) {
        return;
    }
    vga_draw_cpu_init();
    this_cpu()->vga_scratch = scratch_alloc();
}

void vga_cpus_started(void) {
    if (vga.on) {
        vga_draw_cpus_started();
    }
}
