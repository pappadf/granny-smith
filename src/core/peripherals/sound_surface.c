// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// sound_surface.c
// The shared `machine.sound` class — see sound_surface.h for why there is one.

#include "sound_surface.h"

#include "audio_out.h"
#include "machine_profile.h" // machine_object()
#include "object.h"
#include "object_order.h"
#include "value.h"

#include <stdlib.h>
#include <string.h>

// The surface is copied into the object's instance data so a caller may hand
// us a stack literal at construction.
static sound_surface_t *surf(struct object *self) {
    return (sound_surface_t *)object_data(self);
}

static DEF_GETTER(snd_sample_rate) {
    sound_surface_t *s = surf(self);
    return val_uint(4, s->sample_rate(s->ctx));
}

static DEF_GETTER(snd_volume) {
    sound_surface_t *s = surf(self);
    return val_uint(1, s->volume(s->ctx));
}

// `enabled` is the output GATE, and is the inverse of muted.  It is not
// out_enabled: a machine can have its DMA running into a muted output, which
// is exactly what the Sound control panel's mute checkbox does.
static DEF_GETTER(snd_enabled_get) {
    sound_surface_t *s = surf(self);
    return val_bool(!s->muted(s->ctx));
}

static value_t snd_enabled_set(struct object *self, const member_t *m, value_t v) {
    (void)m;
    sound_surface_t *s = surf(self);
    if (!s->set_muted)
        return val_err("enabled: this engine's gate is guest-controlled and cannot be set from here");
    s->set_muted(s->ctx, !v.b);
    return val_none();
}

static DEF_SETTER(snd_volume_set) {
    sound_surface_t *s = surf(self);
    if (!s->set_volume)
        return val_err("volume: this engine's level is a codec register the guest driver owns");
    if (in.u >= 8)
        return val_err("sound.volume: must be 0..7 (got %llu)", (unsigned long long)in.u);
    s->set_volume(s->ctx, (uint32_t)in.u);
    return val_none();
}

static DEF_GETTER(snd_out_enabled) {
    sound_surface_t *s = surf(self);
    return val_bool(s->out_enabled(s->ctx));
}

static DEF_GETTER(snd_in_enabled) {
    sound_surface_t *s = surf(self);
    return val_bool(s->in_enabled(s->ctx));
}

static DEF_GETTER(snd_frames) {
    sound_surface_t *s = surf(self);
    return val_uint(8, s->frames(s->ctx));
}

static DEF_GETTER(snd_peak) {
    sound_surface_t *s = surf(self);
    return val_int(s->peak(s->ctx));
}

static DEF_GETTER(snd_overruns) {
    sound_surface_t *s = surf(self);
    return val_uint(8, s->overruns(s->ctx));
}

static DEF_METHOD(snd_method_mute) {
    sound_surface_t *s = surf(self);
    if (!s->set_muted)
        return val_err("mute: this engine's gate is guest-controlled and cannot be set from here");
    s->set_muted(s->ctx, argv[0].b);
    return val_none();
}

static DEF_METHOD(snd_method_match) {
    return audio_out_match_value(argv[0].s);
}

static const arg_decl_t snd_mute_args[] = {
    {.name = "muted", .kind = VK_BOOL, .doc = "true to mute, false to unmute"},
};

static const arg_decl_t snd_match_args[] = {
    {.name = "reference", .kind = VK_STRING, .doc = "Reference WAV path (PCM int16)"},
};

static const member_t sound_members[] = {
    {.kind = MK_ATTR,
     .name = "sample_rate",
     .doc = "Output sample rate in Hz",
     .flags = M_CAT_ADVANCED,
     .attr = {.type = VK_UINT, .get = snd_sample_rate, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "volume",
     .doc = "Output level 0..7 (the Sound control panel scale)",
     .attr = {.type = VK_UINT, .get = snd_volume, .set = snd_volume_set}},
    {.kind = MK_ATTR,
     .name = "enabled",
     .doc = "Sound output gate — false when muted",
     .attr = {.type = VK_BOOL, .get = snd_enabled_get, .set = snd_enabled_set}},
    {.kind = MK_ATTR,
     .name = "out_enabled",
     .doc = "Output engine running (DMA armed / PWM feeding the host)",
     .attr = {.type = VK_BOOL, .get = snd_out_enabled, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "in_enabled",
     .doc = "Sound-input engine running (false where input is not modelled yet)",
     .attr = {.type = VK_BOOL, .get = snd_in_enabled, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "frames",
     .doc = "Output frames rendered to the host since power-on",
     .flags = M_CAT_ADVANCED,
     .attr = {.type = VK_UINT, .get = snd_frames, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "peak",
     .doc = "Loudest |sample| pushed to the host since power-on (0 = silence)",
     .flags = M_CAT_ADVANCED,
     .attr = {.type = VK_INT, .get = snd_peak, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "overruns",
     .doc = "Engine over/underruns since power-on",
     .flags = M_CAT_ADVANCED,
     .attr = {.type = VK_UINT, .get = snd_overruns, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "mute",
     .doc = "Mute or unmute the sound output",
     .method = {.args = snd_mute_args, .nargs = 1, .result = VK_NONE, .fn = snd_method_mute}},
    {.kind = MK_METHOD,
     .name = "match",
     .flags = M_CAT_ADVANCED,
     .doc = "Compare the last capture against a reference WAV (true if identical)",
     .method = {.args = snd_match_args, .nargs = 1, .result = VK_BOOL, .fn = snd_method_match}},
};

// One class per sound chip or cell over the same members (a class names the
// chip; `sound` serves the chips whose families have not taken theirs yet).
// The events of the sound cells that run their own clock (each saved): the
// compact Macintosh's line-rate scan and the DAVbus frame tick.
static const event_decl_t pwm_sound_events[] = {
    {"pwm_scan", true },
    {NULL,       false}
};
static const event_decl_t davbus_sound_events[] = {
    {"tick", true },
    {NULL,   false}
};
#define SOUND_CLASS(var, class_name, class_events, class_doc)                                                          \
    static const class_desc_t var = {                                                                                  \
        .events = class_events,                                                                                        \
        .name = class_name,                                                                                            \
        .role = "sound",                                                                                               \
        .members = sound_members,                                                                                      \
        .n_members = sizeof sound_members / sizeof sound_members[0],                                                   \
        .doc = class_doc,                                                                                              \
    }
SOUND_CLASS(sound_surface_class, "sound", NULL, "Sound output and capture");
SOUND_CLASS(pwm_sound_class, "pwm_sound", pwm_sound_events,
            "The compact Macintosh's PWM sound: a buffer in RAM read out at the line rate");
SOUND_CLASS(asc_sound_class, "asc", NULL, "The Apple Sound Chip (or EASC): FIFO and wavetable sound");
SOUND_CLASS(psc_sound_class, "psc_sound", NULL, "The PSC's sound engine, with the Singer codec");
SOUND_CLASS(amic_sound_class, "amic_sound", NULL, "The AMIC's sound engine, with the AWACS codec");
SOUND_CLASS(davbus_sound_class, "davbus", davbus_sound_events,
            "The DAVbus sound cell, with its AWACS or Screamer codec");

// The sound classes, by name.
static const class_desc_t *const sound_classes[] = {&sound_surface_class, &pwm_sound_class,  &asc_sound_class,
                                                    &psc_sound_class,     &amic_sound_class, &davbus_sound_class};

const class_desc_t *sound_class_named(const char *class_name) {
    for (size_t i = 0; class_name && i < sizeof sound_classes / sizeof sound_classes[0]; i++)
        if (strcmp(class_name, sound_classes[i]->name) == 0)
            return sound_classes[i];
    return &sound_surface_class;
}

struct object *sound_object_new(const sound_surface_t *s) {
    return sound_object_new_as(s, NULL);
}

struct object *sound_object_new_as(const sound_surface_t *s, const char *class_name) {
    const class_desc_t *cls = &sound_surface_class;
    for (size_t i = 0; class_name && i < sizeof sound_classes / sizeof sound_classes[0]; i++)
        if (strcmp(class_name, sound_classes[i]->name) == 0)
            cls = sound_classes[i];
    if (!s)
        return NULL;
    sound_surface_t *copy = (sound_surface_t *)malloc(sizeof(*copy));
    if (!copy)
        return NULL;
    *copy = *s;

    struct object *obj = object_claim(cls, copy, "sound", machine_object());
    if (!obj) {
        free(copy);
        return NULL;
    }
    object_set_label(obj, "Sound");
    object_set_order(obj, OBJ_ORDER_SOUND);
    // Deterministic capture sink for golden-WAV tests (sound.capture.*).
    audio_out_capture_attach(obj);
    return obj;
}

void sound_object_delete(struct object *obj) {
    if (!obj)
        return;
    void *copy = object_data(obj);
    // The capture node and the engine's own detail child (machine.sound.asc)
    // are children here, which object_delete would NOT tear down -- it
    // detaches the node from its parent but leaves that node's children
    // pointing at memory it is about to free.  Across a run that reboots
    // repeatedly (boot-config does it 28 times) those stale children
    // accumulate with dangling parents.  object_delete_tree is post-order and
    // takes the subtree.
    object_destroy(&obj);
    free(copy);
}
