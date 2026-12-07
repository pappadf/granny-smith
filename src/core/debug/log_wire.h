// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// log_wire.h
// The flat binary form of log records for the web UI.  The encoder turns the record sink's calls into
// messages and hands each to a writer (em_main.c: the mailbox event ring).
//
// Every message is little-endian and a multiple of 4 bytes.  A string is
// {u32 len} + bytes, padded to 4.  The first word is the message type:
//
//   EPOCH   {type, epoch}
//   SITE    {type, id, level, kind, nfields, line} + file, class, event,
//           template, value, duration, from, to; then per field
//           {type, flags | width << 8, nnames} + name + nnames enum names;
//           then {nclasses} + the gate's class names.
//           kind is a log_kind_t, or LOG_WIRE_KIND_TEXT for a free-text site;
//           class is the gate's first class
//   SOURCE  {type, id} + path, class; class is the source object's own
//           (a SCSI target's bay is scsi_device)
//   A record's class: its SOURCE's class when that is one of its SITE's
//   classes (a ppc604 CPU on the shared ppc601/ppc604/ppc750 gate), else
//   the SITE's class (the bus's records on a target's bay are scsi_bus's);
//   a record with no source is of the SITE's class.  The text and JSON-lines
//   sinks apply the same rule.
//   RECORD  {type, site, source, span, parent, level, pc, instr lo, instr hi,
//           time_ns (f64)} + values: a free-text record carries its text (a
//           string); an event one value per field, numbers 8 bytes (integers
//           as 64-bit, F64 as a double), STR and BYTES as a string
#ifndef LOG_WIRE_H
#define LOG_WIRE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LOG_WIRE_EPOCH  1u
#define LOG_WIRE_SITE   2u
#define LOG_WIRE_SOURCE 3u
#define LOG_WIRE_RECORD 4u

// A free-text site's kind in SITE
#define LOG_WIRE_KIND_TEXT 255u

// The longest STR or BYTES value carried; longer values are cut
#define LOG_WIRE_VALUE_MAX (16u << 10)

// Takes one encoded message; false when it could not (the message is lost)
typedef bool (*log_wire_write_fn)(const void *msg, size_t len, void *user);

// Installs the encoder as the log's record sink, writing through `fn`
// (NULL removes it)
void log_wire_install(log_wire_write_fn fn, void *user);

// Messages the writer refused, since start
unsigned long log_wire_lost(void);

#endif // LOG_WIRE_H
