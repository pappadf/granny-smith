// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Unit tests for parse.{c,h} — the unified literal parser.

#include "object.h"
#include "parse.h"
#include "status.h"
#include "test_assert.h"

#include "value.h"
#include <stdint.h>

#include <stdio.h>
#include <string.h>

static value_t parse_str(const char *s) {
    return parse_literal_whole_string(s, NULL, 0);
}

// Decimal integer.
TEST(test_int_decimal) {
    value_t v = parse_str("42");
    ASSERT_EQ_INT(VK_UINT, v.kind);
    ASSERT_EQ_INT(42, (int)v.u);
    value_free(&v);

    v = parse_str("-13");
    ASSERT_EQ_INT(VK_INT, v.kind);
    ASSERT_EQ_INT(-13, (int)v.i);
    value_free(&v);
}

// Hex integer in all spellings.
TEST(test_int_hex) {
    value_t v = parse_str("0x1234");
    ASSERT_EQ_INT(VK_UINT, v.kind);
    ASSERT_EQ_INT(0x1234, (int)v.u);
    value_free(&v);

    v = parse_str("$DEAD_BEEF");
    ASSERT_EQ_INT(VK_UINT, v.kind);
    ASSERT_TRUE(v.u == 0xDEADBEEFu);
    value_free(&v);
}

// Binary integer.
TEST(test_int_binary) {
    value_t v = parse_str("0b1010");
    ASSERT_EQ_INT(VK_UINT, v.kind);
    ASSERT_EQ_INT(10, (int)v.u);
    value_free(&v);
}

// Octal and 0d prefix.
TEST(test_int_octal_dec) {
    value_t v = parse_str("0o17");
    ASSERT_EQ_INT(VK_UINT, v.kind);
    ASSERT_EQ_INT(15, (int)v.u);
    value_free(&v);

    v = parse_str("0d100");
    ASSERT_EQ_INT(VK_UINT, v.kind);
    ASSERT_EQ_INT(100, (int)v.u);
    value_free(&v);
}

// Underscore digit separators are ignored.
TEST(test_int_underscores) {
    value_t v = parse_str("1_000_000");
    ASSERT_EQ_INT(VK_UINT, v.kind);
    ASSERT_EQ_INT(1000000, (int)v.u);
    value_free(&v);
}

// `u` and `i` suffixes force kind.
TEST(test_int_suffix) {
    value_t v = parse_str("100u");
    ASSERT_EQ_INT(VK_UINT, v.kind);
    value_free(&v);

    v = parse_str("100i");
    ASSERT_EQ_INT(VK_INT, v.kind);
    value_free(&v);
}

// A digit invalid for the base, or any trailing letter, is an error rather
// than the end of a shorter literal (`0b12` used to read as 1).
TEST(test_int_trailing_alnum_rejected) {
    const char *bad[] = {"0b12", "0o18", "12abc", "100u32", "0x1fg"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        value_t v = parse_str(bad[i]);
        ASSERT_TRUE(val_is_error(&v));
        value_free(&v);
    }
}

// Floats: decimal, scientific, hex-float.
TEST(test_floats) {
    value_t v = parse_str("1.0");
    ASSERT_EQ_INT(VK_FLOAT, v.kind);
    ASSERT_TRUE(v.f == 1.0);
    value_free(&v);

    v = parse_str("1e6");
    ASSERT_EQ_INT(VK_FLOAT, v.kind);
    ASSERT_TRUE(v.f == 1e6);
    value_free(&v);

    v = parse_str("1.5e-3");
    ASSERT_EQ_INT(VK_FLOAT, v.kind);
    value_free(&v);

    v = parse_str("0x1.8p+1");
    ASSERT_EQ_INT(VK_FLOAT, v.kind);
    ASSERT_TRUE(v.f == 3.0); // 0x1.8 * 2 = 3.0
    value_free(&v);
}

// Literal keywords. `true`/`false` are the only boolean spellings in
// shell v2 (§3.11) — `on`/`off`/`yes`/`no` were demoted to bool-slot
// input coercions and now parse as plain identifier strings. `none` is
// the VK_NONE literal.
TEST(test_bools) {
    value_t v = parse_str("true");
    ASSERT_EQ_INT(VK_BOOL, v.kind);
    ASSERT_TRUE(v.b);
    value_free(&v);

    v = parse_str("false");
    ASSERT_EQ_INT(VK_BOOL, v.kind);
    ASSERT_TRUE(!v.b);
    value_free(&v);

    v = parse_str("none");
    ASSERT_EQ_INT(VK_NONE, v.kind);
    value_free(&v);

    const char *demoted[] = {"on", "off", "yes", "no"};
    for (size_t i = 0; i < 4; i++) {
        v = parse_str(demoted[i]);
        ASSERT_EQ_INT(VK_STRING, v.kind);
        value_free(&v);
    }
}

// Strings: double-quoted with the standard escapes.
TEST(test_strings) {
    value_t v = parse_str("\"hello\"");
    ASSERT_EQ_INT(VK_STRING, v.kind);
    ASSERT_TRUE(strcmp(v.s, "hello") == 0);
    value_free(&v);

    v = parse_str("\"line1\\nline2\\ttab\"");
    ASSERT_EQ_INT(VK_STRING, v.kind);
    ASSERT_TRUE(strcmp(v.s, "line1\nline2\ttab") == 0);
    value_free(&v);

    v = parse_str("\"with \\\"quotes\\\" inside\"");
    ASSERT_EQ_INT(VK_STRING, v.kind);
    ASSERT_TRUE(strcmp(v.s, "with \"quotes\" inside") == 0);
    value_free(&v);

    v = parse_str("\"\\x4Aoy\"");
    ASSERT_EQ_INT(VK_STRING, v.kind);
    ASSERT_TRUE(strcmp(v.s, "Joy") == 0);
    value_free(&v);
}

// Unterminated string is an error.
TEST(test_string_unterminated) {
    value_t v = parse_str("\"oops");
    ASSERT_TRUE(val_is_error(&v));
    value_free(&v);
}

// Bytes via the NUMBER:N suffix produce a fixed-width big-endian buffer.
TEST(test_bytes_int_suffix) {
    value_t v = parse_str("0xDEAD_BEEF:4");
    ASSERT_EQ_INT(VK_BYTES, v.kind);
    ASSERT_EQ_INT(4, (int)v.bytes.n);
    ASSERT_EQ_INT(0xDE, v.bytes.p[0]);
    ASSERT_EQ_INT(0xAD, v.bytes.p[1]);
    ASSERT_EQ_INT(0xBE, v.bytes.p[2]);
    ASSERT_EQ_INT(0xEF, v.bytes.p[3]);
    value_free(&v);
}

// Literal edge cases that used to be silently reinterpreted (DBG-014)
TEST(test_literal_edge_cases_are_errors) {
    const char *bad[] = {"-5u", "1e", "1e+", "2.5e-", "0x12345:1", "256:1", "0x1_0000:2", "-129:1"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        value_t v = parse_str(bad[i]);
        if (!val_is_error(&v))
            printf("  '%s' parsed\n", bad[i]);
        ASSERT_TRUE(val_is_error(&v));
        value_free(&v);
    }
    // ...while the in-range forms still parse
    value_t v = parse_str("255:1");
    ASSERT_EQ_INT(VK_BYTES, v.kind);
    value_free(&v);
    v = parse_str("-1:2");
    ASSERT_EQ_INT(VK_BYTES, v.kind);
    ASSERT_EQ_INT(0xFF, v.bytes.p[0]);
    value_free(&v);
    v = parse_str("1e3");
    ASSERT_EQ_INT(VK_FLOAT, v.kind);
    value_free(&v);
    v = parse_str("5u");
    ASSERT_EQ_INT(VK_UINT, v.kind);
    value_free(&v);
}

// Enum tags resolve against the supplied table.
TEST(test_enum_lookup) {
    static const char *const phases[] = {"idle", "command", "data", "status"};
    value_t v = parse_literal_whole_string("data", phases, 4);
    ASSERT_EQ_INT(VK_ENUM, v.kind);
    ASSERT_EQ_INT(2, v.enm.idx);
    value_free(&v);

    v = parse_literal_whole_string("missing", phases, 4);
    ASSERT_TRUE(val_is_error(&v));
    value_free(&v);
}

// Reserved-word rejection for object_validate_name.
TEST(test_reserved_word_check) {
    char err[160];
    ASSERT_TRUE(object_validate_name("true", err, sizeof(err)) != STATUS_OK);
    ASSERT_TRUE(strstr(err, "reserved") != NULL);
    ASSERT_TRUE(object_validate_name("while", err, sizeof(err)) != STATUS_OK);
    ASSERT_TRUE(object_validate_name("if", err, sizeof(err)) != STATUS_OK);
    ASSERT_TRUE(object_validate_name("else", err, sizeof(err)) != STATUS_OK);
    ASSERT_TRUE(object_validate_name("function", err, sizeof(err)) != STATUS_OK);
    ASSERT_TRUE(object_validate_name("none", err, sizeof(err)) != STATUS_OK);
    ASSERT_TRUE(object_validate_name("local", err, sizeof(err)) != STATUS_OK);
    // `assert` is Lua's function, not a reserved word.
    ASSERT_TRUE(object_validate_name("assert", err, sizeof(err)) == STATUS_OK);

    // `on`/`yes` are not reserved words.
    ASSERT_TRUE(object_validate_name("on", err, sizeof(err)) == STATUS_OK);
    ASSERT_TRUE(object_validate_name("yes", err, sizeof(err)) == STATUS_OK);

    // Bad identifiers.
    ASSERT_TRUE(object_validate_name("", err, sizeof(err)) != STATUS_OK);
    ASSERT_TRUE(object_validate_name("1abc", err, sizeof(err)) != STATUS_OK);
    ASSERT_TRUE(object_validate_name("a.b", err, sizeof(err)) != STATUS_OK);
    ASSERT_TRUE(object_validate_name("a-b", err, sizeof(err)) != STATUS_OK);

    // Acceptable.
    ASSERT_TRUE(object_validate_name("pc", err, sizeof(err)) == STATUS_OK);
    ASSERT_TRUE(object_validate_name("d0", err, sizeof(err)) == STATUS_OK);
    ASSERT_TRUE(object_validate_name("MBState", err, sizeof(err)) == STATUS_OK);
    ASSERT_TRUE(object_validate_name("_secret", err, sizeof(err)) == STATUS_OK);
}

// A name longer than the readers' OBJ_IDENT_MAX is refused at bind time, so
// no binder can create a name `$name` cannot read back; the limit itself fits.
TEST(test_name_length_limit) {
    char err[160];
    char name[OBJ_IDENT_MAX + 2];
    memset(name, 'n', sizeof(name) - 1);
    name[OBJ_IDENT_MAX] = '\0'; // exactly the limit
    ASSERT_TRUE(object_validate_name(name, err, sizeof(err)) == STATUS_OK);
    name[OBJ_IDENT_MAX] = 'n'; // one over
    name[OBJ_IDENT_MAX + 1] = '\0';
    ASSERT_TRUE(object_validate_name(name, err, sizeof(err)) != STATUS_OK);
    ASSERT_TRUE(strstr(err, "too long") != NULL);
}

// Trailing garbage past a literal is an error.
TEST(test_trailing_garbage) {
    value_t v = parse_str("42 extra");
    ASSERT_TRUE(val_is_error(&v));
    value_free(&v);
}

// Empty input is an error.
TEST(test_empty) {
    value_t v = parse_str("");
    ASSERT_TRUE(val_is_error(&v));
    value_free(&v);
}

// Reserved-word identifiers (not bool spellings) inside parse_literal
// cannot be used as bare-identifier literals.
TEST(test_reserved_other_rejected_as_literal) {
    value_t v = parse_str("if");
    ASSERT_TRUE(val_is_error(&v));
    value_free(&v);
    v = parse_str("while");
    ASSERT_TRUE(val_is_error(&v));
    value_free(&v);
}

// === One integer grammar ===================================================

// strtoull saturates at ULLONG_MAX and sets ERANGE; unchecked, a typo in an
// address literal became a plausible-looking wrong value rather than an error.
TEST(test_integer_literal_rejects_out_of_range) {
    const char *p = "99999999999999999999";
    value_t v = parse_integer_literal(&p);
    ASSERT_TRUE(val_is_error(&v));
    value_free(&v);
}

// The negation path was implementation-defined above INT64_MAX and undefined
// for exactly 2^63 -- the one magnitude with no positive counterpart.
TEST(test_integer_literal_negation_boundaries) {
    bool ok = false;

    const char *a = "-9223372036854775808"; // INT64_MIN, legal
    value_t va = parse_integer_literal(&a);
    ASSERT_TRUE(!val_is_error(&va));
    ASSERT_TRUE(val_as_i64(&va, &ok) == INT64_MIN);
    value_free(&va);

    const char *b = "-9223372036854775809"; // one past, must be refused
    value_t vb = parse_integer_literal(&b);
    ASSERT_TRUE(val_is_error(&vb));
    value_free(&vb);
}

// The user-visible symptom of base-0 parsing: it made a leading zero octal in
// one spelling of a path index and decimal in the other, so `devices.010` and
// `devices[010]` selected different children of the same object.  One grammar
// now, and it is decimal unless a prefix says otherwise.
TEST(test_leading_zero_is_decimal_not_octal) {
    bool ok = false;
    const char *p = "010";
    value_t v = parse_integer_literal(&p);
    ASSERT_TRUE(!val_is_error(&v));
    ASSERT_EQ_INT((int)val_as_i64(&v, &ok), 10); // not 8
    value_free(&v);

    // ...and the explicit bases still work, so this is not "ignore prefixes".
    const char *h = "0x10";
    value_t vh = parse_integer_literal(&h);
    ASSERT_EQ_INT((int)val_as_i64(&vh, &ok), 16);
    value_free(&vh);

    const char *o = "0o10";
    value_t vo = parse_integer_literal(&o);
    ASSERT_EQ_INT((int)val_as_i64(&vo, &ok), 8);
    value_free(&vo);
}

// An identifier longer than the scanner's buffer is an error, not a
// silently shortened string (or enum lookup).
TEST(test_long_identifier_errors) {
    char src[100];
    memset(src, 'a', 70);
    src[70] = '\0';
    value_t v = parse_str(src);
    ASSERT_TRUE(val_is_error(&v));
    ASSERT_TRUE(strstr(v.err, "too long") != NULL);
    value_free(&v);
    src[63] = '\0'; // 63 characters: fits
    v = parse_str(src);
    ASSERT_EQ_INT(VK_STRING, v.kind);
    ASSERT_EQ_INT(63, (int)strlen(v.s));
}

// A digit invalid for the base ends the literal in an error rather than
// being swallowed (`0b12` is not 1), and the bytes-suffix width is read
// with the integer grammar (`:010` is ten bytes, not octal eight).
TEST(test_int_rejects_trailing_digits_and_letters) {
    const char *bad[] = {"0b12", "0o18", "100u32", "12abc", "0x1g"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        value_t v = parse_str(bad[i]);
        ASSERT_TRUE(val_is_error(&v));
        value_free(&v);
    }
    value_t v = parse_str("0x1:010");
    ASSERT_EQ_INT(VK_BYTES, v.kind);
    ASSERT_EQ_INT(10, (int)v.bytes.n);
    ASSERT_EQ_INT(1, v.bytes.p[9]);
    value_free(&v);
}

int main(void) {
    RUN(test_int_decimal);
    RUN(test_int_rejects_trailing_digits_and_letters);
    RUN(test_int_hex);
    RUN(test_int_binary);
    RUN(test_int_octal_dec);
    RUN(test_int_underscores);
    RUN(test_int_suffix);
    RUN(test_int_trailing_alnum_rejected);
    RUN(test_floats);
    RUN(test_bools);
    RUN(test_strings);
    RUN(test_string_unterminated);
    RUN(test_bytes_int_suffix);
    RUN(test_literal_edge_cases_are_errors);
    RUN(test_enum_lookup);
    RUN(test_reserved_word_check);
    RUN(test_name_length_limit);
    RUN(test_trailing_garbage);
    RUN(test_empty);
    RUN(test_reserved_other_rejected_as_literal);
    RUN(test_integer_literal_rejects_out_of_range);
    RUN(test_integer_literal_negation_boundaries);
    RUN(test_leading_zero_is_decimal_not_octal);
    RUN(test_long_identifier_errors);
    return 0;
}
