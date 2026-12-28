// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// host_keys.h
// A host keyboard, as the browser presents it, turned into key transitions
// for whatever machine is running.
//
// The web host used to keep two paths: DOM codes to ADB for a Mac, and DOM
// codes straight to COPS bytes for a Lisa, chosen by model id -- with the
// held-key bookkeeping only on the Lisa side, so a key-up the browser kept
// (an accelerator, a focus change) left a Mac's key down.  Now there is one
// path for every machine: DOM code -> ADB raw keycode (the model's key
// identity, machine_profile.h) -> system_input_key, which each machine
// translates for its own keyboard.  This file is platform-free so it builds
// natively and is unit-tested (tests/unit/suites/host_keys).

#ifndef HOST_KEYS_H
#define HOST_KEYS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// What host_keymap_dom_to_adb returns when no Apple key matches.
#define HOST_KEY_NONE (-1)

// The ADB raw keycode for a DOM KeyboardEvent.code ("KeyA", "ArrowLeft",
// ...), or HOST_KEY_NONE for a key no Apple keyboard has.
int host_keymap_dom_to_adb(const char *dom_code);

// The US-layout ADB raw keycode that types printable ASCII `c`, setting
// *shift (optional) when the character needs Shift; Tab and newline (either
// line ending) resolve to their keys.  HOST_KEY_NONE for a character the layout cannot
// type.  keyboard.type's resolver.
int host_keymap_ascii_to_adb(char c, bool *shift);

// The ADB raw keycode a key NAME means, or HOST_KEY_NONE: the named keys ("return",
// "esc", "delete" = the Mac's Delete $33, "forwarddelete"/"del", "help",
// the arrows and modifiers), any DOM code case-insensitively ("f8",
// "pagedown", "home", "numpad5"), the hex form "0x24", or one character
// (the key that types it, Shift ignored).  keyboard.press/down/up's
// resolver.
int host_keymap_name_to_adb(const char *name);

// The name of ADB raw keycode `adb_code`, written into `buf`: its first key
// name ("return", "esc", "left", "shift"), else the character it types
// unshifted ("a", "7", ";"), else its DOM code ("F8", "Numpad5"), else
// "0x%02x".  host_keymap_name_to_adb reads every one back.  Returns buf.
const char *host_keymap_adb_to_name(int adb_code, char *buf, size_t size);

// Where a key transition goes: 0 when the machine took it, <0 when it
// refused (a key its keyboard has not got).  The web host passes
// system_input_key.
typedef int (*host_key_sink_t)(int adb_code, bool down);

// The keys the host holds down: for each host key (by its ADB code), the
// code actually delivered for it (+1; 0 = not held) -- they differ when
// Control was delivered as Command -- and how many host keys hold it: the
// left and right Shift, Control, Option and Command keys share one code,
// and, as on the real keyboards (the pairs are wired in parallel), the
// guest sees the key up only when both are released.
typedef struct host_keys {
    uint8_t sent[128];
    uint8_t holders[128];
} host_keys_t;

// A host key went down.  Delivers it; if the machine refuses Control, retries
// as Command -- a generic rule, no model id: a keyboard without Control (the
// Lisa's) gets the key its software uses in Control's place (SCO Xenix reads
// Apple-D as Control-D).  Returns true when a key was delivered, so the
// caller consumes the event (an unconsumed Control-D is the browser's
// "bookmark").  A repeat of a held key (`repeat`, the host's auto-repeat)
// delivers nothing and returns true; a second host key of a held code (the
// other Shift) delivers nothing either, and holds the code until it too is
// released.
bool host_keys_down(host_keys_t *k, int adb_code, bool repeat, host_key_sink_t sink);

// A host key went up.  Delivers the up for whatever its down delivered --
// whether or not the page still has focus, so a key never sticks -- once
// the last host key holding the code is released.  Returns true when the
// key was held.
bool host_keys_up(host_keys_t *k, int adb_code, host_key_sink_t sink);

// Release every held key (focus or pointer lock lost: the ups will land
// elsewhere) -- except Caps Lock, a locking key the web frontend owns on
// every machine (app/web2 lib/capslock.ts).
void host_keys_release_all(host_keys_t *k, host_key_sink_t sink);

#endif // HOST_KEYS_H
