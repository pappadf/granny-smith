// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// parse.c
// Unified literal parser. See parse.h for the grammar.

#include "parse.h"
#include "common.h"
#include "vbuf.h"

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Skip ASCII whitespace at *p in place.
static void skip_ws(const char **p) {
    while (**p && isspace((unsigned char)**p))
        (*p)++;
}

// Append c to a heap buffer (*buf, *len, *cap), growing as needed.
static bool buf_append_char(char **buf, size_t *len, size_t *cap, char c) {
    if (*len + 1 >= *cap) {
        char *nb = (char *)gs_grow(*buf, cap, *len + 2, 1, 32);
        if (!nb)
            return false;
        *buf = nb;
    }
    (*buf)[(*len)++] = c;
    (*buf)[*len] = '\0';
    return true;
}

// Decode one \-escape at *p (which points at the '\'): \n \t \r \0 \\ \" \'
// \xHH.  Advances *p past it and writes the byte to *out; false, *p
// unmoved, on a malformed escape.
static bool parse_decode_escape(const char **p, char *out) {
    if ((*p)[0] != '\\')
        return false;
    char c = (*p)[1];
    switch (c) {
    case 'n':
        *out = '\n';
        break;
    case 't':
        *out = '\t';
        break;
    case 'r':
        *out = '\r';
        break;
    case '0':
        *out = '\0';
        break;
    case '\\':
    case '"':
    case '\'':
        *out = c;
        break;
    case 'x': {
        // \xHH
        int hi = hex_digit((*p)[2]), lo = hi < 0 ? -1 : hex_digit((*p)[3]);
        if (lo < 0)
            return false;
        *out = (char)(hi << 4 | lo);
        *p += 4;
        return true;
    }
    default:
        return false;
    }
    *p += 2;
    return true;
}

// A quoted "..." string literal; *p points at the opening quote.  On
// success advances *p past the closing quote and returns VK_STRING with the
// escapes decoded.
static value_t parse_string_literal(const char **p) {
    if (!p || !*p || **p != '"')
        return val_err("expected '\"' to start string literal");
    const char *q = *p + 1;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    while (*q && *q != '"') {
        if (*q == '\\') {
            char c = 0;
            if (!parse_decode_escape(&q, &c)) {
                free(buf);
                return val_err("bad string escape");
            }
            if (!buf_append_char(&buf, &len, &cap, c)) {
                free(buf);
                return val_err("out of memory in string literal");
            }
        } else {
            if (!buf_append_char(&buf, &len, &cap, *q)) {
                free(buf);
                return val_err("out of memory in string literal");
            }
            q++;
        }
    }
    if (*q != '"') {
        free(buf);
        return val_err("unterminated string literal");
    }
    *p = q + 1;
    // Wrap the heap buffer into a VK_STRING. val_str strdups, so we then
    // free our own buffer — slightly wasteful, but keeps the "constructors
    // copy" rule consistent.
    value_t v = val_str(buf ? buf : "");
    free(buf);
    return v;
}

// Parse an integer literal: optional sign, optional base prefix, digits
// (with `_` as a separator), optional `u`/`i` suffix. On success
// advances *p and returns VK_UINT (default) or VK_INT (if signed/`i`).
value_t parse_integer_literal(const char **p) {
    if (!p || !*p)
        return val_err("expected integer literal");
    const char *q = *p;
    bool negative = false;
    if (*q == '-') {
        negative = true;
        q++;
    } else if (*q == '+') {
        q++;
    }

    int base = 10;
    if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
        base = 16;
        q += 2;
    } else if (q[0] == '0' && (q[1] == 'b' || q[1] == 'B')) {
        base = 2;
        q += 2;
    } else if (q[0] == '0' && (q[1] == 'o' || q[1] == 'O')) {
        base = 8;
        q += 2;
    } else if (q[0] == '0' && (q[1] == 'd' || q[1] == 'D')) {
        base = 10;
        q += 2;
    } else if (q[0] == '$') {
        base = 16;
        q += 1;
    }

    // Collect digits + underscores into a temporary buffer to ignore '_'.
    // PARSE_NUMBER_MAX (parse.h) caps the digits; a longer run is refused.
    char tmp[PARSE_NUMBER_MAX + 1];
    size_t ti = 0;
    bool any = false;
    while (*q && (isalnum((unsigned char)*q) || *q == '_')) {
        if (*q == '_') {
            q++;
            continue;
        }
        // Validate against base.
        char c = (char)tolower((unsigned char)*q);
        bool ok = (base == 16 && (isdigit((unsigned char)c) || (c >= 'a' && c <= 'f'))) ||
                  (base == 10 && isdigit((unsigned char)c)) || (base == 8 && c >= '0' && c <= '7') ||
                  (base == 2 && (c == '0' || c == '1'));
        if (!ok)
            break;
        if (ti + 1 >= sizeof(tmp))
            return val_err("integer literal too long");
        tmp[ti++] = *q;
        q++;
        any = true;
    }
    if (!any)
        return val_err("expected integer literal");
    tmp[ti] = '\0';

    // Suffix: u|i.
    bool force_signed = negative;
    bool force_unsigned = false;
    if (*q == 'u' || *q == 'U') {
        force_unsigned = true;
        q++;
    } else if (*q == 'i' || *q == 'I') {
        force_signed = true;
        q++;
    }
    // A literal ends at a non-identifier character. A digit invalid for the
    // base (`0b12`, `0o18`) or any other trailing letter is an error, not
    // the end of a shorter literal: `devices.0o18` must not select index 1.
    if (isalnum((unsigned char)*q) || *q == '_')
        return val_err("malformed integer literal");

    char *endp = NULL;
    errno = 0;
    unsigned long long uv = strtoull(tmp, &endp, base);
    if (endp == tmp)
        return val_err("malformed integer literal");
    // strtoull saturates at ULLONG_MAX and sets ERANGE.  Unchecked, a typo in
    // an address literal became a plausible-looking wrong value rather than an
    // error: 99999999999999999999 silently read as UINT64_MAX.
    if (errno == ERANGE)
        return val_err("integer literal out of range");
    // `-5u`: an unsigned literal has no sign.  Dropping it read the
    // magnitude back as a different value.
    if (negative && force_unsigned)
        return val_err("a negative literal cannot be unsigned");
    *p = q;

    if (force_unsigned || (!force_signed && !negative)) {
        return val_uint(8, (uint64_t)uv);
    }
    // Negate through uint64_t.  `-(int64_t)uv` is implementation-defined for
    // uv > INT64_MAX and undefined for uv == 2^63 exactly -- the one value
    // that has no positive counterpart.  parse_unary already does it this way.
    if (negative) {
        if (uv > (unsigned long long)INT64_MAX + 1ull)
            return val_err("integer literal out of range");
        return val_int((int64_t)(0 - (uint64_t)uv));
    }
    if (uv > (unsigned long long)INT64_MAX)
        return val_err("integer literal out of range");
    return val_int((int64_t)uv);
}

// Parse a float literal at *p. Returns VK_ERROR if not a float; on
// success advances *p. A literal qualifies as a float if it has a '.',
// or an 'e'/'E' exponent, or starts with `0x` and contains a 'p'/'P'.
static value_t parse_float_literal(const char **p) {
    const char *q = *p;
    if (*q == '+' || *q == '-')
        q++;
    bool has_dot = false, has_exp = false, has_digits = false;
    bool hex = false;
    if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
        hex = true;
        q += 2;
        while (isxdigit((unsigned char)*q) || *q == '_') {
            if (*q != '_')
                has_digits = true;
            q++;
        }
        if (*q == '.' && q[1] != '.') { // `..` (concatenation) is not a decimal point
            has_dot = true;
            q++;
            while (isxdigit((unsigned char)*q) || *q == '_') {
                if (*q != '_')
                    has_digits = true;
                q++;
            }
        }
        if (*q == 'p' || *q == 'P') {
            has_exp = true;
            q++;
            if (*q == '+' || *q == '-')
                q++;
            while (isdigit((unsigned char)*q))
                q++;
        }
        if (!has_exp)
            return val_err("not a float");
    } else {
        while (isdigit((unsigned char)*q) || *q == '_') {
            if (*q != '_')
                has_digits = true;
            q++;
        }
        if (*q == '.' && q[1] != '.') { // `..` (concatenation) is not a decimal point
            has_dot = true;
            q++;
            while (isdigit((unsigned char)*q) || *q == '_') {
                if (*q != '_')
                    has_digits = true;
                q++;
            }
        }
        if (*q == 'e' || *q == 'E') {
            has_exp = true;
            q++;
            if (*q == '+' || *q == '-')
                q++;
            // An exponent needs a digit: `1e` and `1e+` are not 1.0
            if (!isdigit((unsigned char)*q))
                return val_err("malformed float literal (exponent has no digits)");
            while (isdigit((unsigned char)*q))
                q++;
        }
        if (!has_dot && !has_exp)
            return val_err("not a float");
        if (!has_digits)
            return val_err("not a float");
    }
    (void)hex;

    // Defer to strtod on a copy that strips underscores.
    size_t span = (size_t)(q - *p);
    if (span > PARSE_NUMBER_MAX)
        return val_err("float literal too long");
    char tmp[PARSE_NUMBER_MAX + 1];
    size_t ti = 0;
    for (size_t i = 0; i < span; i++) {
        if ((*p)[i] != '_')
            tmp[ti++] = (*p)[i];
    }
    tmp[ti] = '\0';
    char *endp = NULL;
    double d = strtod(tmp, &endp);
    if (!endp || endp == tmp)
        return val_err("malformed float literal");
    *p = q;
    return val_float(d);
}

// Match keyword `kw` at *q only if it is followed by a non-identifier
// character. Returns the position past the keyword on match, NULL on
// no-match.
static const char *match_keyword(const char *q, const char *kw) {
    size_t n = strlen(kw);
    if (strncmp(q, kw, n) != 0)
        return NULL;
    char c = q[n];
    if (c == '\0' || !(isalnum((unsigned char)c) || c == '_'))
        return q + n;
    return NULL;
}

// A single literal at *p: advances *p past it, or returns VK_ERROR with *p
// on the failing position.  Trailing whitespace is not consumed.
// A number literal at *p (the literal parser's numeric branch): a float, or
// an integer with its optional `:N` bytes suffix.  On success advances *p.
static value_t parse_number(const char **p) {
    const char *q = *p;
    // Float requires either '.' anywhere up to the next non-numeric, or
    // an exponent letter. Probe by scanning ahead briefly.
    const char *scan = q;
    if (*scan == '+' || *scan == '-')
        scan++;
    bool maybe_float = false;
    if (*scan == '.' && scan[1] != '.')
        maybe_float = true;
    else if (scan[0] == '0' && (scan[1] == 'x' || scan[1] == 'X')) {
        const char *r = scan + 2;
        while (isxdigit((unsigned char)*r) || *r == '_' || *r == '.') {
            if (*r == '.') {
                if (r[1] != '.') // `..` (concatenation) is not a fraction
                    maybe_float = true;
                break;
            }
            r++;
        }
        if (!maybe_float) {
            while (isxdigit((unsigned char)*r) || *r == '_')
                r++;
            if (*r == 'p' || *r == 'P')
                maybe_float = true;
        }
    } else {
        const char *r = scan;
        while (isdigit((unsigned char)*r) || *r == '_')
            r++;
        if (*r == '.' && r[1] != '.') // `..` (concatenation) is not a fraction
            maybe_float = true;
        else if (*r == 'e' || *r == 'E')
            maybe_float = true;
    }
    if (maybe_float) {
        const char *save = *p;
        value_t fv = parse_float_literal(p);
        if (fv.kind == VK_FLOAT) {
            // No :bytes suffix on floats.
            return fv;
        }
        value_free(&fv);
        *p = save;
    }
    // Integer.
    const char *save = *p;
    value_t iv = parse_integer_literal(p);
    if (iv.kind == VK_INT || iv.kind == VK_UINT) {
        // Optional bytes suffix: NUMBER:N → big-endian VK_BYTES of N
        // bytes: "0xDEAD_BEEF:4" — N is the byte width, read with the
        // same integer grammar as the value (so `:010` is ten, not an
        // octal eight).
        if (**p == ':') {
            const char *after = *p + 1;
            long long n = 0;
            value_t nv = parse_integer_literal(&after);
            bool have_n = !val_is_error(&nv);
            if (have_n)
                n = (long long)val_as_i64(&nv, NULL);
            value_free(&nv);
            if (have_n && n > 0 && n <= 16) {
                // The value must fit in N bytes (a negative one as
                // two's complement): `0x12345:1` is refused, not cut
                // to 0x45
                if (n < 8) {
                    int bits = (int)n * 8;
                    bool fits = (iv.kind == VK_INT && iv.i < 0)
                                    ? (iv.i >> (bits - 1)) == -1
                                    : ((iv.kind == VK_INT ? (uint64_t)iv.i : iv.u) >> bits) == 0;
                    if (!fits) {
                        value_free(&iv);
                        return val_err("integer literal does not fit in %lld byte(s)", n);
                    }
                }
                *p = after;
                uint64_t u = (iv.kind == VK_INT) ? (uint64_t)iv.i : iv.u;
                uint8_t buf[16] = {0};
                for (int i = (int)n - 1; i >= 0; i--) {
                    buf[i] = (uint8_t)(u & 0xFF);
                    u >>= 8;
                }
                value_free(&iv);
                return val_bytes(buf, (size_t)n);
            }
        }
        return iv;
    }
    value_free(&iv);
    *p = save;
    return val_err("expected literal");
}

const char *parse_number_end(const char *p) {
    if (!p || !(*p == '+' || *p == '-' || *p == '.' || *p == '$' || isdigit((unsigned char)*p)))
        return p;
    const char *q = p;
    value_t v = parse_number(&q);
    bool ok = !val_is_error(&v);
    value_free(&v);
    return ok ? q : p;
}

static value_t parse_literal(const char **p, const char *const *enum_table, size_t n_enum) {
    if (!p || !*p)
        return val_err("null parser input");
    skip_ws(p);
    const char *q = *p;
    if (!*q)
        return val_err("empty literal");

    // String "..."
    if (*q == '"')
        return parse_string_literal(p);

    // Literal keywords (reserved words; cannot be shadowed). `on`/`off`/
    // `yes`/`no` are not global literals — bool-typed slots coerce those
    // strings in validate_slot.
    {
        const char *r;
        if ((r = match_keyword(q, "true"))) {
            *p = r;
            return val_bool(true);
        }
        if ((r = match_keyword(q, "false"))) {
            *p = r;
            return val_bool(false);
        }
        if ((r = match_keyword(q, "none"))) {
            *p = r;
            return val_none();
        }
    }

    // A number when it starts like one; otherwise identifier-as-enum.
    if (*q == '+' || *q == '-' || *q == '.' || *q == '$' || isdigit((unsigned char)*q))
        return parse_number(p);

    // Identifier — match against enum_table if provided.
    if (isalpha((unsigned char)*q) || *q == '_') {
        char ident[OBJ_IDENT_MAX + 1];
        size_t i = 0;
        while (*q && (isalnum((unsigned char)*q) || *q == '_')) {
            // Fail rather than truncate: a truncated name is another name
            if (i + 1 >= sizeof(ident))
                return val_err("identifier too long (max %zu)", sizeof(ident) - 1);
            ident[i++] = *q;
            q++;
        }
        ident[i] = '\0';
        if (object_is_reserved_word(ident)) {
            // Reserved words other than the boolean keywords above aren't
            // valid as bare-identifier literals.
            return val_err("'%s' is a reserved word", ident);
        }
        if (enum_table) {
            for (size_t k = 0; k < n_enum; k++) {
                if (enum_table[k] && strcmp(enum_table[k], ident) == 0) {
                    *p = q;
                    return val_enum((int)k, enum_table, n_enum);
                }
            }
            return val_err("'%s' is not in the enum table", ident);
        }
        // No enum context — return as a string. The caller decides
        // whether bare identifiers are allowed in its position.
        *p = q;
        return val_str(ident);
    }

    return val_err("unexpected character '%c'", *q);
}

value_t parse_literal_whole_string(const char *s, const char *const *enum_table, size_t n_enum) {
    if (!s)
        return val_err("null literal string");
    const char *p = s;
    value_t v = parse_literal(&p, enum_table, n_enum);
    if (val_is_error(&v))
        return v;
    skip_ws(&p);
    if (*p != '\0') {
        value_free(&v);
        return val_err("trailing garbage after literal: '%s'", p);
    }
    return v;
}

// === Keywords ================================================================
//
// The table sits here, in the lexical layer, so the literal parser can refuse
// reserved words without depending on the object model.

// Lua's reserved words, each with its one-line syntax (shell.keywords); the
// syntax sits next to the word so the two cannot drift.  One table for the
// reserved-word check, shell.keywords and completion.
//   reserved   may not name a member, alias or command (a script could
//              not spell it as `a.b`)
//   statement  heads a statement (offered at the start of a line)
enum { KW_RESERVED = 1, KW_STATEMENT = 2 };
static const struct {
    const char *word;
    const char *syntax;
    unsigned flags;
} KEYWORDS[] = {
    {"true",     "true — the boolean literal",                                                    KW_RESERVED               },
    {"false",    "false — the boolean literal",                                                   KW_RESERVED               },
    {"nil",      "nil — no value",                                                                KW_RESERVED               },
    // A command line's literal for no value (`debug.breakpoints.add 0x10 none`).
    {"none",     "none — no value, in a command line's arguments",                                KW_RESERVED               },
    {"local",    "local <name> = <expr>",                                                           KW_RESERVED | KW_STATEMENT},
    {"function", "function <name>(<param>, …) … end",                                           KW_RESERVED | KW_STATEMENT},
    {"if",       "if <expr> then … [elseif <expr> then …] [else …] end",                      KW_RESERVED | KW_STATEMENT},
    {"then",     "if <expr> then … end",                                                          KW_RESERVED               },
    {"elseif",   "elseif <expr> then …",                                                          KW_RESERVED               },
    {"else",     "else …",                                                                        KW_RESERVED               },
    {"end",      "… end — closes a block",                                                      KW_RESERVED               },
    {"while",    "while <expr> do … end",                                                         KW_RESERVED | KW_STATEMENT},
    {"do",       "do … end",                                                                      KW_RESERVED | KW_STATEMENT},
    {"for",      "for <name> = <from>, <to>[, <step>] do … end; for k, v in pairs(t) do … end", KW_RESERVED | KW_STATEMENT},
    {"in",       "for <names> in <iterator> do … end",                                            KW_RESERVED               },
    {"repeat",   "repeat … until <expr>",                                                         KW_RESERVED | KW_STATEMENT},
    {"until",    "repeat … until <expr>",                                                         KW_RESERVED               },
    {"break",    "break — leave the innermost loop",                                              KW_RESERVED | KW_STATEMENT},
    {"goto",     "goto <label>",                                                                    KW_RESERVED | KW_STATEMENT},
    {"return",   "return [<expr>, …]",                                                            KW_RESERVED | KW_STATEMENT},
    {"and",      "<a> and <b>",                                                                     KW_RESERVED               },
    {"or",       "<a> or <b>",                                                                      KW_RESERVED               },
    {"not",      "not <a>",                                                                         KW_RESERVED               },
};

#define N_KEYWORDS GS_ARRAY_LEN(KEYWORDS)

size_t object_keyword_count(void) {
    return N_KEYWORDS;
}

const char *object_keyword(size_t i) {
    return i < N_KEYWORDS ? KEYWORDS[i].word : NULL;
}

const char *object_keyword_syntax(size_t i) {
    return i < N_KEYWORDS ? KEYWORDS[i].syntax : NULL;
}

bool object_keyword_is_statement(size_t i) {
    return i < N_KEYWORDS && (KEYWORDS[i].flags & KW_STATEMENT);
}

bool object_is_reserved_word(const char *name) {
    if (!name)
        return false;
    for (size_t i = 0; i < N_KEYWORDS; i++)
        if ((KEYWORDS[i].flags & KW_RESERVED) && strcmp(name, KEYWORDS[i].word) == 0)
            return true;
    return false;
}
