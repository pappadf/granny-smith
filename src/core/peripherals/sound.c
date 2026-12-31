// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// sound.c
// Implements the Macintosh Plus (and 512Ke/SE/Classic) PWM sound subsystem.

#include "sound.h"
#include "audio_out.h"
#include "checkpoint.h"
#include "gs_assert.h"
#include "log.h"
#include "memory.h"
#include "object.h"
#include "scheduler.h"
#include "sound_surface.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"

LOG_CLASS(pwm_sound, .role = "sound");

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// Scan-position anchor: the word the PWM scan reads next at the moment the
// VBL interrupt fires. The hardware reads word k during the horizontal
// blanking of line k, counting from the start of vertical blanking, so the
// frame's scan starts at word 0. Software that refills the whole buffer
// once per frame relies on this: Dark Castle writes the next frame's samples
// into words 40..369 and then 0..39 starting a few lines after the VBL
// interrupt, which plays back as one continuous stream only when the scan
// crosses from old to new data at word 40, i.e. with the scan at word 0 at
// VBL. A later anchor puts that crossing inside the burst and splices old and
// new data twice per frame (a 60 Hz click). The ROM Sound Driver's write
// offset (87 or 90 words, chosen from the machine type byte) is where it
// starts writing, not the scan position; the boot beep and MusicWorks are
// unchanged with this anchor.
#define VBL_OFFSET 0

#define BUF_SIZE 370

// The main buffer ends $300 below the top of RAM; the alternate one sits
// $5C00 below that (Guide 2e, ch. 2)
#define MAIN_BUF_FROM_TOP 0x300u
#define ALT_BUF_BELOW     0x5c00u

// PWM scan output rate: 370 samples per VBL at ~60.15 Hz (~22.255 kHz)
#define SOUND_SRC_RATE_HZ 22255

// The scan advances one word per horizontal scanline (352 CPU cycles: 704
// pixel clocks at half the 15.6672 MHz dot clock). Reading the whole buffer
// once per VBL tears against apps that stream into the buffer mid-frame,
// and even coarse sub-frame batches audibly crackle: MusicWorks' write
// frontier moves at nearly scan speed, so a batch that reads N words early
// flips back and forth across the frontier while the two crawl alongside
// each other, turning the single boundary sample real hardware produces
// into a burst of old/new alternations. The scan therefore runs at true
// per-scanline resolution: one word per event, 370 per frame, 352 cycles
// apart — the same event rate the ASC producer already runs (22,255/s).
// While sound is disabled the chain is parked: nothing is read, and the
// scan position is a function of the time since the VBL (sound_enable).
//
// A CPU running faster than the original (accelerated pacing) refills the
// buffer in a fraction of the frame, so its write frontier overtakes a scan
// at the authentic pace and splices the next frame into this one.  The race
// is the software's, timed in instructions from the VBL interrupt, so the
// reads keep the CPU's pace instead: words 352 / speed cycles apart.  The
// words read are the ones the original's scan reads, 370 a frame either way.
#define SCAN_WORDS       370 // scan events per frame, one word each
#define SCAN_WORD_CYCLES 352

struct sound {
    // Plain data first (for checkpointing via offsetof)
    unsigned int volume;
    bool enabled;
    uint16_t scan_idx; // next buffer word the PWM scan reads (0..369)
    uint16_t scan_left; // scan events remaining in the current frame (0: none until the VBL, or parked)
    uint64_t scan_anchor; // scheduler cycle count at the frame's VBL
    uint32_t scan_word_x256; // cycles between the words of this frame's scan, x256
    bool main_buffer; // PA3 vSndPg2 as the chip last saw it: the main buffer, else the alternate
    // Pointers / transient state last (excluded from checkpoint)
    uint16_t *buffer;
    memory_map_t *mem; // Memory map for buffer access
    scheduler_t *scheduler; // drives the sub-frame scan events
    sched_event_t ev_pwm_scan; // its event types (scheduler handles)
    struct object *object; // object-tree node; lifetime tied to this sound
    // Producer push batch and its meter (audio_out.h), transient: a restore
    // resets the statistics, which is why they count "since power-on" and
    // not "since boot".
    audio_batch_t out;
};

static void sound_flush(sound_t *sound);
static void sound_scan_resume(sound_t *sound);

// Selects either main or alternate sound buffer from RAM.
// The sound scanner reads from the top of *installed* RAM (the ROM places
// the buffer at MemTop-$300), so derive the address from the machine's RAM
// size — hardcoding the 4 MB maximum reads out of bounds on 1/2/2.5 MB
// machines (ram_native_pointer does not fold addresses through the RAM
// mirror the way CPU accesses do).
void sound_use_buffer(sound_t *sound, bool main) {
    uint32_t top = memory_ram_size(sound->mem);
    sound->main_buffer = main;
    if (main) {
        // [2] the address of the main sound buffer is top of ram - 0x300
        sound->buffer = (uint16_t *)ram_native_pointer(sound->mem, top - MAIN_BUF_FROM_TOP);
    } else {
        // [1] the address of the alternate sound buffer is SoundBase-$5C00
        sound->buffer = (uint16_t *)ram_native_pointer(sound->mem, top - MAIN_BUF_FROM_TOP - ALT_BUF_BELOW);
    }
}

// The main sound buffer's bytes, whichever buffer plays (sound.h)
const uint8_t *sound_main_buffer(const sound_t *sound, unsigned *words) {
    if (words)
        *words = sound ? BUF_SIZE : 0;
    if (!sound)
        return NULL;
    return ram_native_pointer(sound->mem, memory_ram_size(sound->mem) - MAIN_BUF_FROM_TOP);
}

// Sets the sound volume (0-7)
void sound_volume(sound_t *sound, unsigned int volume) {
    // Both callers bound it: compact.c passes (output & 7), and the object
    // surface rejects >= 8 with an error before it reaches here.
    GS_ASSERT(volume < 8);

    sound->volume = volume;
}

// Enables or disables the sound output
void sound_enable(sound_t *sound, bool enabled) {
    if (sound->enabled && !enabled) {
        LOG_OBJ(sound->object, 2, "sound disabled");
        sound->enabled = false;
        sound_flush(sound); // deliver any tail frames before going quiet
        return;
    }
    if (!sound->enabled && enabled) {
        LOG_OBJ(sound->object, 2, "sound enabled");
        sound->enabled = true;
        sound_scan_resume(sound); // the parked scan picks up where the hardware's is
        return;
    }

    sound->enabled = enabled;
}

// === Read-only views and mute helper ========================================

bool sound_get_enabled(const sound_t *sound) {
    return sound ? sound->enabled : false;
}
unsigned sound_get_volume(const sound_t *sound) {
    return sound ? sound->volume : 0;
}
unsigned sound_get_sample_rate(const sound_t *sound) {
    // Plus PWM sound runs at 22.255 kHz (1 buffer / VBL × BUF_SIZE).
    // The rate is fixed by the hardware/host platform layer.
    (void)sound;
    return sound ? SOUND_SRC_RATE_HZ : 0u;
}
// Flushes the pending push batch to the shared host audio stream
static void sound_flush(sound_t *sound) {
    if (sound->out.count <= 0)
        return;
    audio_batch_flush(&sound->out);
}

static void sound_scan_batch_event(void *source, uint64_t data);

// Schedules the scan event that reads word `k` of the frame (counted from
// the VBL) at its scanline: against the frame anchor, not relative to the
// previous event's fire time -- events land on instruction boundaries, so a
// relative +352 accumulates a few cycles of lag per event, enough for the
// chain to overrun the frame and lose its tail words to the next VBL's
// re-anchor (heard as a splice click every frame).
static void sound_scan_schedule(sound_t *sound, unsigned k) {
    uint64_t slot = sound->scan_anchor + (((uint64_t)sound->scan_word_x256 * k) >> 8);
    uint64_t now = scheduler_cpu_cycles(sound->scheduler);
    uint64_t delay = (slot > now) ? slot - now : 1;
    scheduler_new_cpu_event(sound->scheduler, sound->ev_pwm_scan, 0, delay, 0);
}

// Reads the next buffer word at its scanline time -- the progressive PWM
// scan.  The high byte of each word is the sound sample (8-bit offset
// binary); the low byte drives the disk PWM (not modeled here).  With sound
// disabled the chain parks (scan_left 0) instead of reading: the hardware's
// scan keeps moving, and sound_scan_resume finds where it is.
static void sound_scan_batch(sound_t *sound) {
    if (!sound->enabled) {
        sound->scan_left = 0;
        return;
    }
    uint8_t b = LOAD_BE16(&sound->buffer[sound->scan_idx]) >> 8;
    // The speaker hears the sample through the 3-bit volume (audio_out.h)
    int16_t s = audio_volume_apply((int16_t)(((int)b - 128) << 8), (int)sound->volume);
    if (audio_batch_put(&sound->out, s))
        sound_flush(sound);
    sound->scan_idx = (uint16_t)((sound->scan_idx + 1) % BUF_SIZE);

    if (sound->scan_left > 0)
        sound->scan_left--;
    if (sound->scan_left > 0) {
        if (sound->scheduler)
            sound_scan_schedule(sound, SCAN_WORDS - sound->scan_left);
    } else {
        // Frame's last word: deliver the partial push batch at the frame
        // boundary so capture/host never lag a frame behind
        sound_flush(sound);
    }
}

// Sound was enabled mid-frame: restart the parked chain at the next word
// the scan reads, word k = (now - anchor) / (cycles per word) + 1 of the frame.
// Past the frame's last word, nothing runs until the next VBL.
static void sound_scan_resume(sound_t *sound) {
    if (!sound->scheduler || sound->scan_left > 0)
        return;
    uint64_t now = scheduler_cpu_cycles(sound->scheduler);
    if (now < sound->scan_anchor)
        return;
    uint64_t k = ((now - sound->scan_anchor) << 8) / sound->scan_word_x256 + 1;
    if (k >= SCAN_WORDS)
        return;
    sound->scan_idx = (uint16_t)((VBL_OFFSET + k) % BUF_SIZE);
    sound->scan_left = (uint16_t)(SCAN_WORDS - k);
    sound_scan_schedule(sound, (unsigned)k);
}

// Scheduler callback for the sub-frame scan chain
static void sound_scan_batch_event(void *source, uint64_t data) {
    (void)data;
    sound_scan_batch((sound_t *)source);
}

// Anchors the PWM scan at the VBL interrupt: the scan reads word VBL_OFFSET
// next, then walks the whole buffer (wrapping 369 -> 0), one word per
// scanline across the frame.  The hardware scan never stops; the model's
// chain runs only while sound is enabled (it parks otherwise, see
// sound_scan_resume), so a mid-frame enable or disable takes effect at the
// next word.
void sound_vbl(sound_t *restrict sound) {
    if (sound->scheduler)
        remove_event(sound->scheduler, sound->ev_pwm_scan);

    // sound_init calls sound_use_buffer unconditionally, and
    // ram_native_pointer is mem->image + addr -- it cannot be NULL for a
    // live machine.
    GS_ASSERT(sound->buffer != NULL);
    sound->scan_idx = VBL_OFFSET;
    sound->scan_left = SCAN_WORDS;
    if (sound->scheduler) {
        sound->scan_anchor = scheduler_cpu_cycles(sound->scheduler);
        // Never slower than the scanlines: the scan has to end in its frame
        uint32_t speed = scheduler_cpu_speed_x256(sound->scheduler);
        sound->scan_word_x256 = (SCAN_WORD_CYCLES << 16) / (speed > SPEED_X256_ONE ? speed : SPEED_X256_ONE);
    }
    sound_scan_batch(sound);
}

// === machine.sound surface (sound_surface.h) =================================
//
// The Plus PWM has no DMA engine and no input path: `out_enabled` is the gate
// itself (the buffer is scanned whenever sound is on), `in_enabled` is false
// because the machine has no sound-input hardware at all, and `overruns` is 0
// because there is no producer/consumer boundary to overrun -- the VBL scan
// pushes whatever the buffer holds.

static uint32_t plus_snd_sample_rate(void *ctx) {
    return sound_get_sample_rate((sound_t *)ctx);
}
static uint32_t plus_snd_volume(void *ctx) {
    return sound_get_volume((sound_t *)ctx);
}
static void plus_snd_set_volume(void *ctx, uint32_t v) {
    sound_volume((sound_t *)ctx, (unsigned)v);
}
static bool plus_snd_muted(void *ctx) {
    return !sound_get_enabled((sound_t *)ctx);
}
static void plus_snd_set_muted(void *ctx, bool muted) {
    sound_enable((sound_t *)ctx, !muted);
}
static bool plus_snd_out_enabled(void *ctx) {
    return sound_get_enabled((sound_t *)ctx);
}
static bool plus_snd_in_enabled(void *ctx) {
    (void)ctx;
    return false; // no sound-input hardware on a Plus
}
static uint64_t plus_snd_frames(void *ctx) {
    return ((sound_t *)ctx)->out.meter.frames;
}
static int32_t plus_snd_peak(void *ctx) {
    return ((sound_t *)ctx)->out.meter.peak;
}
static uint64_t plus_snd_overruns(void *ctx) {
    (void)ctx;
    return 0; // the VBL scan cannot overrun: it pushes what is there
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(sound_t, buffer);

// Initializes the sound subsystem
sound_t *sound_init(struct object *node, memory_map_t *map, scheduler_t *scheduler) {
    sound_t *sound = (sound_t *)malloc(sizeof(sound_t));

    if (sound == NULL)
        return NULL;

    memset(sound, 0, sizeof(sound_t));

    // Store memory map reference
    sound->mem = map;
    sound->scheduler = scheduler;
    sound->scan_word_x256 = SCAN_WORD_CYCLES << 8;
    if (scheduler)
        sound->ev_pwm_scan = scheduler_new_event_type(scheduler, sound, "pwm_scan", &sound_scan_batch_event);

    // Default to a reasonable audible volume unless/until the guest sets it via VIA.
    // This avoids a confusing "no sound" experience at cold boot if the ROM hasn't
    // written the volume register yet.
    sound->volume = 4;

    sound_use_buffer(sound, true);

    // Open the shared host audio stream: mono int16 at the PWM scan rate
    audio_out_open(SOUND_SRC_RATE_HZ, 1);

    // Object-tree binding — instance_data is the sound itself.
    const sound_surface_t surface = {
        .sample_rate = plus_snd_sample_rate,
        .volume = plus_snd_volume,
        .muted = plus_snd_muted,
        .out_enabled = plus_snd_out_enabled,
        .in_enabled = plus_snd_in_enabled,
        .frames = plus_snd_frames,
        .peak = plus_snd_peak,
        .overruns = plus_snd_overruns,
        .set_muted = plus_snd_set_muted,
        .set_volume = plus_snd_set_volume,
        .ctx = sound,
    };
    sound->object = sound_object_new_as(node, &surface, "pwm_sound");

    return sound;
}

// Built by the engine (machine_build.h), as a pwm_sound surface
// (object_emit_with): the PWM over the machine's memory map.
static void *sound_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)params;
    return sound_init(self, cfg->memory_map, cfg->scheduler);
}
OBJECT_DESTROY_WITH(sound_build_destroy, sound_t, sound_delete)
// The block of the PWM's node: these operations', since its class is the
// shared sound surface's.
OBJECT_LIFE_SAVE_LOAD(sound_life, sound_t, sound_checkpoint, sound_load);
const object_build_ops_t sound_build_ops = {
    .construct = sound_build_construct, .destroy = sound_build_destroy, .life = &sound_life};

// Load a saved sound over one as built (sound_init without its checkpoint).
void sound_load(sound_t *sound, checkpoint_t *checkpoint) {
    // Read contiguous plain-data portion of sound_t (everything before pointer(s)).
    // Do NOT restore buffer contents here; RAM is checkpointed separately and
    // already contains both main and alternate buffers.  The buffer the chip
    // plays is its own state (main_buffer); the pointer follows it.
    checkpoint_load_prefix(checkpoint, sound, sound_t);
    sound_use_buffer(sound, sound->main_buffer);
}

// Frees resources associated with the sound subsystem
void sound_delete(sound_t *sound) {
    if (!sound)
        return;
    // Drop everything the scheduler still holds for this object before any
    // of it is torn down.
    scheduler_forget_source(sound->scheduler, sound);
    if (sound->object) {
        sound_object_delete(sound->object);
        sound->object = NULL;
    }
    free(sound);
}

// Saves sound state to a checkpoint
void sound_checkpoint(sound_t *restrict sound, checkpoint_t *checkpoint) {
    if (!sound || !checkpoint)
        return;
    // Write contiguous plain-data portion of sound_t in one operation
    checkpoint_save_prefix(checkpoint, sound, sound_t);
    // Do not write buffer contents; RAM is serialized by memory_map_checkpoint.
}

// The sound node in the machine's tree (see the header).
struct object *sound_object(sound_t *sound) {
    return sound ? sound->object : NULL;
}
