// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// parse.h
// Unified literal parser.
//
// Accepted forms:
//   integers:  42, 0x1234, 0b1010, 0o17, 0d100, $1234, with optional
//              underscore digit separators (1_000_000) and `u`/`i`
//              suffix (`100u` → VK_UINT, `100i` → VK_INT).
//   floats:    1.0, 1e6, .5, 1.5e-3 (also 0x1.8p+1 hex floats per
//              strtod). A bare `42` without `.` or `e` parses to int.
//   booleans:  true, false (`on`/`off`/`yes`/`no` are not literals: a
//              bool-typed slot coerces those strings in validate_slot)
//   none:      none
//   strings:   "..." with backslash escapes (\n \t \r \\ \" \' \xHH \0)
//   bytes:     "hello":bytes  or  0xDEAD_BEEF:N (N, 1..16, read with the
//              integer grammar above)
//
// A numeric literal is at most PARSE_NUMBER_MAX characters (digits for an
// integer, the whole spelling for a float); a longer one is an error, not
// truncated. An integer literal must end at a non-identifier character.
//   enum tag:  bare identifier resolved against a caller-supplied table
//
// The parser does **not** resolve paths or aliases: it reads the literal
// text a method argument or an attribute write arrives as (the terminal's
// bare words, a configuration value).

#ifndef GS_OBJECT_PARSE_H
#define GS_OBJECT_PARSE_H

#include <stdbool.h>
#include <stddef.h>

#include "value.h"

#ifdef __cplusplus
extern "C" {
#endif

// Forward.
struct parse_pos;

// Longest numeric literal accepted; ample for a 64-bit `0b` literal.
#define PARSE_NUMBER_MAX 79

// Parse a complete literal occupying the whole string `s` (with any
// surrounding whitespace). Returns VK_ERROR if any trailing characters
// remain past the literal.  `enum_table`/`n_enum` may be NULL/0; when
// supplied, a bare identifier matching one of the entries parses as a
// VK_ENUM with that index.
value_t parse_literal_whole_string(const char *s, const char *const *enum_table, size_t n_enum);

// Parse just an integer literal at *p: on success consumes the digits and
// any underscore separators, applies the `u`/`i` suffix, and returns VK_UINT
// or VK_INT.  Returns VK_ERROR if the cursor is not on an integer literal.
value_t parse_integer_literal(const char **p);

// The end of the number literal at p, read as parse_literal_whole_string
// reads one (sign, `0x`/`0b`/`0o`/`0d`/`$` prefix, `_` separators, `u`/`i`
// suffix, float forms, `:N` bytes suffix), or p when p starts none.  The
// literal may stop before a character that would make the word malformed:
// a word is one number only when this reaches its end.
const char *parse_number_end(const char *p);

// === Identifiers =============================================================

// Longest identifier (alias, command or member name) the readers accept:
// every lexer that copies a name does so into a buffer of
// OBJ_IDENT_MAX + 1 and fails on a longer one, and object_validate_name
// refuses to bind one, so no name can be created that cannot be read back.
#define OBJ_IDENT_MAX 63

// === Keywords ================================================================

// Reserved words may not be used as member, alias or command names: Lua's
// reserved words (a script could not spell `a.end`), and `none`, a command
// line's literal.
//
// Returns true if `name` collides with a reserved word.
bool object_is_reserved_word(const char *name);

// The keywords (shell.keywords, completion), in table order, each with a
// one-line syntax.  `is_statement`: it heads a Lua statement, so completion
// offers it at the start of a line.
size_t object_keyword_count(void);
const char *object_keyword(size_t i);
const char *object_keyword_syntax(size_t i);
bool object_keyword_is_statement(size_t i);

#ifdef __cplusplus
}
#endif

#endif // GS_OBJECT_PARSE_H
