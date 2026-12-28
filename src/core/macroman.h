// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// macroman.h
// MacRoman <-> UTF-8 transcoder.  Lives in its own translation unit so
// any future consumers (resource-fork parser, HFS+ catalog walker, ...)
// can share one table without forcing fs_hfs.c to expose its
// internals.  The table covers 0x80..0xFF; bytes < 0x80 round-trip as
// plain ASCII.

#pragma once

#ifndef GS_MACROMAN_H
#define GS_MACROMAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Transcode `src_len` bytes of MacRoman text into UTF-8 written to `dst`
// of capacity `dst_cap`.  Always NUL-terminates (when dst_cap > 0).
// Unsupported bytes never appear because the table covers all 256 values.
void macroman_to_utf8(const uint8_t *src, size_t src_len, char *dst, size_t dst_cap);

// The inverse: transcode the NUL-terminated UTF-8 string `utf8` into
// MacRoman bytes in `dst` (no NUL added).  Returns the number of bytes
// written, or -EINVAL if `utf8` is not valid UTF-8 (1-3 byte sequences), has
// a character MacRoman cannot represent, or needs more than `dst_cap` bytes.
int macroman_from_utf8(const char *utf8, uint8_t *dst, size_t dst_cap);

// === Mac file names on a host filesystem ===================================
//
// One convention for every place a Mac name becomes a host file name and
// back: the name is UTF-8 on the host, and a Mac '/' -- legal in
// an HFS name, a separator in a host path -- is a host ':' (and a host ':',
// illegal in a Mac name, is a Mac '/').  macOS stores Finder names the same
// way, and fs_hfs.c exposes HFS names through the VFS the same way.

// The host name for the Mac name `mac` (MacRoman, `len` bytes), NUL-terminated
// in `dst`.  False if the name holds a NUL or a ':' (neither is legal in a Mac
// name) or does not fit in `dst_cap`.
bool macroman_name_to_host(const uint8_t *mac, size_t len, char *dst, size_t dst_cap);

// The Mac name for host name `host`, in at most `dst_cap` bytes (no NUL
// added); its length, or a negative errno if it has a character MacRoman cannot hold or does
// not fit.  Accents stored decomposed (NFD, as macOS often stores names) are
// composed first.  A host name that is not valid UTF-8 is taken as raw MacRoman
// -- how names written before the server transcoded look.
int macroman_name_from_host(const char *host, uint8_t *dst, size_t dst_cap);

// === Mac file names in the VFS ============================================
//
// How the read-only volume walkers (HFS, HFS+, MFS) show and match names:
// UTF-8, a Mac '/' shown as ':' (as above), compared the way the Finder
// compares them.

// The VFS name for the Mac name `mac` (MacRoman, `len` bytes): UTF-8 with
// each '/' shown as ':'.  Always NUL-terminated (when cap > 0); truncated,
// never overflowed.
void mac_name_to_vfs(const uint8_t *mac, size_t len, char *out, size_t cap);

// Whether two UTF-8 names name the same file under a Unicode-style rule:
// case-blind over ASCII and over the Latin-1 small letters U+00E0..U+00FE
// (but U+00F7), with '/' and ':' alike so a name holding a slash on disk is
// addressable through a '/'-separated path.  Used where names are Unicode
// (HFS+, Joliet, archive members).  This is wider than the classic File
// Manager's rule -- it folds è, ê, í, ... which the File Manager keeps
// distinct -- and it does not fold œ/Œ; classic HFS and MFS names use
// macroman_name_eq instead.  Upper and lower case of the folded letters are
// the same length in UTF-8, so names still compare byte for byte.
bool mac_name_eq(const char *a, const char *b);

// mac_name_eq over the `al` bytes at `a` and the `bl` at `b` (no NULs needed).
bool mac_name_eqn(const char *a, size_t al, const char *b, size_t bl);

// The folded form of the `len` bytes at `name` into `out` (`len` bytes, not
// terminated): two names are mac_name_eq exactly when their folded forms
// are the same bytes, so the folded form can key a hash table.
void mac_name_fold_into(const char *name, size_t len, char *out);

// The comparison key of the VFS name `name` (UTF-8, ':' for a Mac '/') on
// a classic HFS or MFS volume: its MacRoman bytes, each upper-cased by
// macroman_fold -- the File Manager's rule (RelString / UprString: a-z and
// the 13 accented letters with a capital).  Writes at most `cap` bytes and
// returns the length, or a negative errno when MacRoman cannot hold the name.
int macroman_name_key(const char *name, uint8_t *dst, size_t cap);

// Whether two UTF-8 VFS names name the same file on a classic HFS or MFS
// volume: equal comparison keys (macroman_name_key).  A name MacRoman
// cannot hold equals only itself, byte for byte.
bool macroman_name_eq(const char *a, const char *b);

// === UTF-16 ==================================================================

// Decode `units` UTF-16 big-endian code units (HFS+ and Joliet names) to
// UTF-8 in `dst`, always NUL-terminated when dstcap > 0.  A surrogate pair
// becomes its one character; a lone surrogate becomes U+FFFD.  Output is
// truncated, never overflowed, and never ends inside a character.
void utf16be_to_utf8(const uint8_t *src, size_t units, char *dst, size_t dstcap);

// === Case =====================================================================

// The uppercase equivalent of MacRoman byte `c` by Inside AppleTalk Appendix
// D, Table D-2: a-z and 13 accented letters (é -> É, ñ -> Ñ, ...).  AppleTalk
// names (NBP entities, AFP names) are equal when they match after folding;
// diacriticals stay significant (é is not e).
uint8_t macroman_fold(uint8_t c);

#endif // GS_MACROMAN_H
