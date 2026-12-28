# libpeeler — Architecture

peeler reads classic Macintosh archives and wrappers (StuffIt, Compact Pro,
BinHex, MacBinary) and the common ones that carry Mac files (zip, gzip,
tar) from a byte *source*, structure first: `peel_open` lists an archive
from its headers and directory alone, and `peel_open_fork` hands out each
fork as a source of its own -- a view of the archive when stored, a
decode-through source when compressed, filling a caller-supplied *sink*
only as far as reads reach.  Every decoder is a resumable codec
(`src/codec`).  The design -- sources, sinks and tiers, the format
registry and its detection order, forks, keys and the limits -- is
described in the granny-smith guide, `docs/guide/peeler.md`; this page
keeps only the conventions every function follows.

The formats themselves are specified in the granny-smith reference,
`docs/reference/formats/`: `stuffit.md`, `stuffit-method3.md`,
`stuffit-method13.md`, `stuffit-method15.md`, `compact-pro.md`,
`binhex.md`, `macbinary.md`.

## 1  The buffer API

`peel()`, `peel_path()` and the per-format `peel_hqx` / `peel_bin` /
`peel_sit` / `peel_cpt` / `peel_zip` / `peel_gz` / `peel_tar` take a whole
buffer and return owned buffers: what the CLI's default mode and the
simple callers use.  They are a thin layer over the structure-first API:
`peel()` sees through wrapper layers (BinHex, MacBinary, gzip) with
`peel_innermost_source` -- a wrapper's data fork first, then its resource
fork -- extracts every entry of the archive it reaches, empty files and
folders (`meta.is_dir`) included, and peels again any extracted file that
is itself a wrapper; a wrapper whose payload is no archive gives its one
file, named, with both forks.  Input that is no recognised format comes
back as one unnamed file.  Every fork is decoded by the same decoders the
structure API streams through.

## 2  Errors

Every fallible function takes `peel_err_t **err` as its last parameter.
On failure it allocates an error, writes it through `*err` and returns an
obvious sentinel (a NULL pointer, a zero count); on success `*err` is set
to NULL.  There is no global error state.

```c
peel_err_t *err = NULL;
peel_buf_t out = peel_hqx(input.data, input.size, &err);
if (err) {
    fprintf(stderr, "HQX failed: %s\n", peel_err_msg(err));
    peel_err_free(err);
    return 1;
}
```

Internally, `make_err(fmt, ...)` (`lib/err.c`) formats the message, and
each function returns early on an error.  Nothing uses `setjmp` /
`longjmp`: every compression layer is a codec decoder that reports
errors by return value, and the containers are shallow enough to return
them too.

## 3  Ownership

1. Input data is **borrowed** (a const pointer, or a retained source): the
   library never modifies or frees it.
2. Output is **owned by the caller**: buffers are freed with `peel_free`
   or `peel_file_list_free`, sources with `peel_source_release`, archives
   with `peel_close`.
3. Intermediate buffers (between chained wrappers) are managed inside
   `peel` and freed before it returns.
4. Error objects are owned by the caller and freed with `peel_err_free`.
