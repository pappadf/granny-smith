// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// shell_corpus.h
// The shared corpus of the command-line grammar: lines with the comment and
// argument words the one lexer (src/core/shell/syntax.c) must find in them.
// The highlighter's suite checks the C lexer against it, and the Lua bridge's
// suite checks that the runner sees the same split through gs._lex and
// gs._args -- so a change to the grammar is a change here first.

#ifndef SHELL_CORPUS_H
#define SHELL_CORPUS_H

// One line: the text after the head (its argument-mode words, then perhaps a
// comment), the byte offset the comment starts at (-1: none), and the words
// before the comment, separated by '\n' in `words`
typedef struct {
    const char *rest;
    int comment;
    const char *words;
} shell_corpus_line_t;

static const shell_corpus_line_t k_shell_corpus[] = {
    // Bare words, numbers, named arguments
    {"a b  c",                   -1, "a\nb\nc"                 },
    {"0x10 -3 name=value",       -1, "0x10\n-3\nname=value"    },
    // A comment: `#` or `--` at the start or after a blank, outside quotes; a
    // `#` inside a word is the word's
    {"a#b # note",               4,  "a#b"                     },
    {"x -- note",                2,  "x"                       },
    {"\"a # b\" 'c -- d'",       -1, "\"a # b\"\n'c -- d'"     },
    // A backslash escapes the next byte outside quotes too: `\ #` is a word
    // holding a blank and a hash, not a comment
    {"a\\ #b",                   -1, "a\\ #b"                  },
    // "..." skips a ${...} whole, quotes inside it included
    {"\"v=${ \"}\" }\" next",    -1, "\"v=${ \"}\" }\"\nnext"  },
    // A {name=value, ...} map literal is one word, blanks and all
    {"{a=1, b=\"x y\"} tail",    -1, "{a=1, b=\"x y\"}\ntail"  },
    {"fields={k=\"${x}\", n=2}", -1, "fields={k=\"${x}\", n=2}"},
    // A parenthesised expression and an alias path are one word each
    {"(1 + 2) $pc",              -1, "(1 + 2)\n$pc"            },
    {"$x[1 + 2].y",              -1, "$x[1 + 2].y"             },
    // Raw strings take only \'
    {"'it\\'s' z",               -1, "'it\\'s'\nz"             },
};

#define SHELL_CORPUS_N (int)(sizeof k_shell_corpus / sizeof k_shell_corpus[0])

#endif // SHELL_CORPUS_H
