# Codec library

The codec library, [`src/codec/`](../../../src/codec/), is the one place the
tree compresses, decompresses and checksums data: a C99 library with one
public header, [`codec.h`](../../../src/codec/include/codec.h), and no
dependency beyond libc. Every algorithm the tree meets — disk-image chunks,
archive methods, compressed resources, the checkpoint file — has its single
implementation here; the formats that carry them (peeler's archives, the
image layer, the resource-fork parser, the checkpoint file) only parse their
containers.

## 1. Responsibilities & design

| Caller | Uses |
|---|---|
| peeler: StuffIt, Compact Pro, BinHex, zip and gzip (`src/peeler/lib/formats/`, each fork a decoder over its range of the archive, `lib/fork_decoder.c`) | the StuffIt methods, Compact Pro's LZH and RLE, RLE90, DEFLATE, gzip, CRC-16 and CRC-32 |
| UDIF chunks (`src/core/storage/image_udif.c`) | ADC, zlib, bzip2, LZFSE, xz, by chunk type |
| NDIF chunks (`image_ndif.c`) | ADC |
| QCOW2 clusters (`image_qcow2.c`) | raw DEFLATE |
| compressed resources (`resource_fork.c`, `tools/dump`) | dcmp 0, 2 and 3 |
| the checkpoint file (`src/core/checkpoint.c`) | GSRLE, both ways |
| the UDIF writer (`udif_writer.c`) | the zlib encoder (or, opted into, the xz encoder), CRC-32 (and its zero-run form) |
| the PNG codec (`lib/png.c`, §1.4), the ImageWriter's page store (`iw_page.c`) and the PDF writer (`pdf_writer.c`) | zlib, both ways |
| MOOF, AFP's append logs, BMAC, the Rage 128 CCE, the PCI option-ROM identity | CRC-32 |
| the screen recorder (`src/core/record/`) | ZMBV and FLAC, both ways (with streaming zlib inside ZMBV) |

The library is a sibling of peeler rather than part of it: peeler is an
archive reader, while the codecs are services its archives, the image layer
and the writers share. peeler depends on the library, never the other way
round, and nothing in the library includes anything from `src/core` or
`src/peeler`.

Every decoder and encoder is first-party, written from the formats'
published descriptions (and, for dcmp 0 and 2, Apple's released assembly);
no third-party implementation's code was translated into it. Independent
encoders (zlib, libbz2 and liblzma through Python, Apple's LZFSE encoder
through pyliblzfse) are used only to generate test vectors (§6).

The decoders take untrusted input — disk images and archives from anywhere
— so every length, distance, table index and state is bounds-checked
against the buffers it addresses, and a malformed stream is an error.

### 1.1 One decoder interface

Every decoder is a `codec_dec_t`, created for one stream by
`codec_dec_new(id, &opts, &err)` and run with `codec_dec_run(d, out, cap,
&n)` as many times as the caller likes: each run produces up to `cap` bytes
and stops wherever the buffer fills — mid-match, mid-block, mid-run — and
the next continues from exactly there. A reader therefore decodes as far as
it reads and no further, which is how peeler's decode-through sources serve
an archive member a read at a time. A run returns 1 once the stream has
ended and every byte of it has been produced, 0 while more remains (only
ever with the buffer full), or a negative `CODEC_ERR_*` code after the
bytes before the fault; `codec_dec_message()` says why in a few words.
The `CODEC_ERR_*` numbers overlap errno's (`CODEC_ERR_TRUNCATED` is -2,
`-ENOENT` on Linux), so a caller whose own contract is negative errno
translates through `codec_errno()`: `NOMEM`, `ARG` and `UNSUPPORTED` become
`-ENOMEM`, `-EINVAL` and `-ENOTSUP`, and every stream that does not decode
`-EIO`. The storage layer's chunk decoders (UDIF, NDIF, QCOW2) are those
callers.
`codec_dec_read(d, out, cap)` and `codec_dec_read_alloc(d, max, ...)` run a
decoder to the end of its stream (into a fixed buffer it must end within,
or a growing one), leaving it and its message the caller's; `codec_decode`
and `codec_decode_alloc` are the same over a decoder of their own.

**Input** (`opts.in`, a `codec_input_t`) is `len` bytes in memory, or pulled
through a `codec_pull_fn` as the decoder needs it; `in.close`, when set, is
called as the decoder is freed, so a decoder can own what it reads (never
when `codec_dec_new` fails: the context is then still the caller's). A pull
callback's failure is `CODEC_ERR_INPUT`, its own code kept
(`codec_dec_input_error`), so a source's error codes never read as codec
ones. `codec_dec_stack(inner, id, &opts, &err)` chains one decoder into
another, the outer owning the inner and failing with its code and message
when it fails: a Compact Pro fork is `CODEC_CPT_RLE` stacked on
`CODEC_CPT_LZH`, a BinHex file `CODEC_RLE90_BINHEX` on `CODEC_BINHEX`.
`codec_dec_consumed()` is exact once a stream has ended.

**Size** follows one rule. `opts.out_len` is the decoded size where the
container states it. When the stream is *exact*, it is that many bytes:
output past it is dropped and the stream ends there (its last match or run
cut, as the original decoders did), and one that ends short is `TRUNCATED`.
A stream with no end of its own — ADC, the StuffIt methods 2, 3, 13 and
15, Compact Pro's RLE, GSRLE — is always exact and needs `out_len`; any
other is exact when `opts.exact` asks (a StuffIt fork, whatever its
method); and a codec whose own header states the size (dcmp) makes itself
exact at it. Otherwise `out_len` is a limit, and decoding past it is
`OVERFLOW`.

**Parts and checks.** `opts.skip` drops the first decoded bytes, unseen,
so a decoder can be one part of a longer stream (a BinHex fork after its
header). `opts.check` names a checksum the container states over the
output — `CODEC_CHECK_CRC32` (zip), `CODEC_CHECK_CRC16_ARC` (StuffIt),
`CODEC_CHECK_CRC16_XMODEM` (BinHex) — verified once every byte is out
(`CHECKSUM` if it differs); the value is `opts.check_value`, or, with
`opts.check_stored`, the 2 or 4 bytes the stream decodes to right after the
output (BinHex's CRC after each fork).

The decoder is the one streaming type in the tree. A container's checks,
parts and chains are its options rather than a wrapper type: peeler hands
the decode-through sources a `codec_dec_t` for every streaming fork (its
`peel_fmt_t.decoder`), and drains the same decoder for the buffer API.
Dialects are ids, never flags (`DEFLATE` / `ZLIB` / `GZIP`, `XZ` /
`LZMA_ALONE`, `RLE90` / `RLE90_BINHEX`), and `codec_decode` reaches every
decoder by id, which is how a container maps its method field to a codec
(`udif_chunk_codec()` for UDIF, `sit_method_codec()` for StuffIt).

### 1.2 One encoder interface

Every encoder is a `codec_enc_t`: `codec_enc_new(id, max_len, level, &err)`
allocates its state once for inputs up to `max_len` at a level 1..9 (< 0 is
the codec's default), and `codec_enc_run` turns one whole input into one
complete stream, reusing that state — the UDIF writer compresses every
chunk of an image through one encoder. `codec_enc_bound(id, len)` is output
room that always suffices; a smaller buffer that turns out too small is
`OVERFLOW`, never a truncated stream. `codec_encode` is the one-shot form.
zlib, xz and GSRLE encode. Level 0 (`CODEC_LEVEL_STORED`) is zlib's stored
blocks: no compression, for a caller that cannot spend the time.

**Streaming zlib.** One zlib stream can also be written across many calls
(`codec_zstream_enc_*`), as ZMBV's frames need: the first chunk after `new`
or `reset` opens with the zlib header, and every chunk is non-final DEFLATE
blocks ended by a sync flush — an empty stored block, so the chunk ends on a
byte boundary with `00 00 FF FF` and decodes in full once the chunks before
it have (zlib's `inflate(Z_SYNC_FLUSH)` reads it so). Each chunk is
tokenised alone: matches never reach back into an earlier chunk, so the
encoder stays a one-shot pass and needs no sliding window. The stream has no
final block and no Adler-32; it is cut, not ended. The level may change
between chunks. `codec_zstream_dec_*` is the counterpart: a `CODEC_ZLIB`
decoder whose memory input is pointed at one chunk per call and which stops,
instead of reporting a truncated stream, when the chunk is used up at a
block boundary; its ring carries over, so it also reads streams whose
matches do reach back (zlib's).

### 1.3 One layout

Inside the library each codec's source file follows the same layout: the
format in its header comment; constants; types; bit and table helpers; the
decoder's fill (and init and free where it needs them) and its
`codec_dec_ops_t`. `<family>.c` decodes and `<family>_enc.c` encodes
(`deflate.c` / `deflate_enc.c`, `lzma.c` / `lzma_enc.c`, `gsrle.c` /
`gsrle_enc.c`); StuffIt's codecs are named by method, as its documentation
names them (`sit2.c` ... `sit15.c`, `CODEC_SIT2` ... `CODEC_SIT15`). The
framework they are written on is `lib/codec_internal.h`:

- **A decoder is declared.** Its `codec_dec_ops_t` gives its state size,
  its window and its burst (the most one symbol can write: 258 for
  DEFLATE, a 32 KiB match for StuffIt 13, one byte for Arsenic); `codec.c`
  allocates the zeroed state and the ring before `init` and frees both
  after `free`, so most codecs have neither. A codec whose window comes
  from its stream (LZMA's dictionary, a dcmp resource) sizes the ring
  itself once it knows (`codec_ring_alloc`).
- **One fill loop.** Every `fill` decodes `while (codec_room_for(d,
  BURST))`: room in the ring for one more symbol and, for an exact stream,
  its size not yet reached. It never suspends inside a symbol, and `codec.c`
  drains the ring into the caller's buffers and ends an exact stream at its
  size, so every decoder is resumable on the output side, and sized, without
  code of its own for it. The ring is also the history — an LZ decoder's
  window: `ring_copy` is the LZ77 copy (bulk where source and destination
  do not overlap or wrap), `ring_copy_zero` serves the windows that start
  zero-filled (StuffIt 13, Compact Pro), and `ring_span` walks what was
  written for a checksum (bzip2's block CRC, zlib's Adler-32, gzip's and
  xz's checks, `opts.check`).
- **The input** (`codec_in_t`) holds memory or a pull buffer and one 64-bit
  bit accumulator, read LSB-first (`lsb_*`: DEFLATE, StuffIt's LZW and
  method 13) or MSB-first (`msb_*`: bzip2, StuffIt's methods 3 and 15,
  Compact Pro's LZH, dcmp 3), refilled eight bytes at a time. Bits past the
  end read as zeros and are counted, so a decoder checks
  `codec_in_overrun()` at symbol boundaries rather than after every bit.
  (LZFSE's payloads read backwards and LZMA's range coder are the two
  readers of their own, as their formats are.)
- **Errors** go through `codec_fail(d, rc, msg)`, the first one kept — the
  Arsenic decoder too, deep in its arithmetic coder.
- **Canonical Huffman trees** (`codec_htree_*`) in a bounded node pool, for
  the formats whose codes a lookup table would mishandle (StuffIt 13's
  absent symbols take code values, and its codes reach 31 bits) or are
  rare (Compact Pro). The fast formats build lookup tables of their own.
- Byte order (`codec_le32`, `codec_be16`, `codec_wr_le64`, ...) and every
  checksum (`checksum.c`) come from one place, never a private copy. The
  byte-order helpers are the public header-only `include/codec_bytes.h`,
  which peeler's formats use too, so the libraries have one family of
  their own beside core's `RD_*`/`WR_*`.

### 1.4 Media codecs

Three codecs are not byte streams of the `codec_id_t` kind, and have APIs
of their own beside `codec.h`:

- **ZMBV** ([`codec_zmbv.h`](../../../src/codec/include/codec_zmbv.h)),
  the DOSBox capture video codec, frame by frame: an encoder
  (`codec_zmbv_enc_*`) and a decoder (`codec_zmbv_dec_*`) for 8 bpp
  palettised, 15, 16 and 32 bpp (§3).
- **FLAC** ([`codec_flac.h`](../../../src/codec/include/codec_flac.h)),
  RFC 9639, as a streaming encoder for 16-bit mono and stereo
  (`codec_flac_enc_*`: samples pushed as they come, one frame out per
  4096) and a decoder for the subset it writes (`codec_flac_dec_*`).
- **PNG** ([`codec_png.h`](../../../src/codec/include/codec_png.h)), over
  RGBA8888 pixels: `codec_png_encode_rgba` writes a whole file image (8-bit
  RGBA, rows unfiltered, one IDAT deflated at level 6) and
  `codec_png_decode_rgba` reads 8-bit greyscale, RGB and RGBA with every
  row filter and any IDAT split, refusing interlaced, palette and other
  depths.  It is the screen's (`machine.screen.save` / `match`, in
  `src/core/peripherals/display_class.c`), the recorder's frame export and
  the AV video-in's source frames.

ZMBV and FLAC are for the screen recorder's lossless Matroska files
([../core/record/record.md](../core/record/record.md)) and the tools that
read them back. ZMBV is named after DOSBox, the program that defined it,
only because the format is that program's: the files are written so that
existing players (FFmpeg and what is built on it) read them as they are,
and nothing else is taken from it.

## 2. Key types & files

| | |
|---|---|
| `codec_dec_t`, `codec_dec_opts_t` | a decoder for one stream, and the one streaming type (§1.1) |
| `codec_input_t` | a decoder's input: memory, or a pull callback (owned when `close` is set) |
| `codec_check_t` | a stated checksum over the decoded bytes, verified at the end |
| `codec_enc_t` | an encoder, its state reused across inputs (§1.2) |
| `codec_id_t` | `COPY`, `DEFLATE`, `ZLIB`, `GZIP`, `ADC`, `BZIP2`, `LZFSE`, `XZ`, `LZMA_ALONE`, `RLE90`, `RLE90_BINHEX`, `BINHEX`, `SIT2`, `SIT3`, `SIT13`, `SIT15`, `CPT_RLE`, `CPT_LZH`, `DCMP`, `GSRLE` |
| `codec_crc32`, `codec_crc32_zeros`, `codec_crc32_msb`, `codec_crc64`, `codec_adler32`, `codec_crc16_xmodem`, `codec_crc16_xmodem_byte`, `codec_crc16_arc`, `codec_crc8_smbus`, `codec_crc16_umts` | CRC-32 (reflected; zero runs in O(log n); also the BMAC multicast hash), CRC-32 MSB-first (bzip2), CRC-64/XZ, Adler-32, CRC-16/XMODEM (BinHex, MacBinary; per byte for the SWIM ISM and the MFM field CRC), CRC-16/ARC (StuffIt), CRC-8/SMBUS and CRC-16/UMTS (FLAC's header and frame CRCs); constant tables, slice-by-8 for the CRC-32s, callable from any thread |

| File | |
|---|---|
| `lib/codec.c` | the registry, the input and ring helpers, the Huffman pool, `codec_dec_run` and the one-shot and encoder wrappers, `CODEC_COPY` |
| `lib/deflate.c`, `lib/deflate_enc.c` | DEFLATE, zlib and gzip decoding; DEFLATE and zlib encoding |
| `lib/bzip2.c`, `lib/lzfse.c`, `lib/adc.c` | bzip2, LZFSE (with LZVN), ADC |
| `lib/lzma.c`, `lib/lzma_enc.c`, `lib/lzma_internal.h` | LZMA, LZMA2, xz and `.lzma`; the xz encoder; the model they share |
| `lib/rle90.c`, `lib/binhex.c` | 0x90 run lengths, StuffIt's and BinHex's dialects; BinHex's 6-bit text |
| `lib/sit2.c`, `lib/sit3.c`, `lib/sit13.c`, `lib/sit15.c` | StuffIt methods 2, 3, 13 and 15 |
| `lib/cpt.c` | Compact Pro's LZH and RLE |
| `lib/dcmp.c`, `lib/dcmp3_tables.h` | System 7 compressed resources |
| `lib/gsrle.c`, `lib/gsrle_enc.c` | the checkpoint file's run lengths, both ways |
| `lib/zmbv.c`, `lib/zmbv_enc.c`, `include/codec_zmbv.h` | ZMBV video, both ways |
| `lib/flac.c`, `lib/flac_enc.c`, `include/codec_flac.h` | FLAC audio, both ways (the decoder for the encoder's subset) |
| `lib/png.c`, `include/codec_png.h` | PNG images over RGBA8888, both ways |
| `lib/checksum.c` | every checksum |

## 3. Behaviour/algorithms

- **DEFLATE.** Huffman codes decode through two-level tables: a 10-bit
  (literal/length) or 8-bit (distance) root whose entries carry the
  symbol's base value and extra-bit count, so a length or distance is one
  lookup and one bit read; longer codes go through subtables. The hot loop
  keeps the bit accumulator and the ring cursor in locals and copies
  matches in bulk. `CODEC_ZLIB` checks the RFC 1950 header and, when the
  stream carries one, the Adler-32 trailer (a stream that stops right after
  its final block is accepted, as some writers omit the trailer).
  `CODEC_GZIP` reads every member — header with its optional extra field,
  name, comment and header CRC, the DEFLATE stream, the CRC-32 and size
  checked — and ignores what follows the last one that is not another
  member, as `gzip -d` does. The encoder is greedy LZ77 over hash chains (depth by level), each block
  written as dynamic Huffman, fixed Huffman or stored, whichever is
  smallest; its dynamic codes are length-limited and complete. The
  streaming form (§1.2) writes the same blocks, never final, and a sync
  flush after each chunk.
- **ZMBV.** The bitstream of DOSBox's capture codec (`src/libs/zmbv/zmbv.cpp`
  in DOSBox; FFmpeg's `libavcodec/zmbv.c` decodes it). Every frame is a
  flag byte (bit 0 keyframe, bit 1 palette delta). A keyframe adds a
  six-byte header — version 0.1, compression 1 (zlib), the pixel format (4
  = 8 bpp, 5 = 15 bpp, 6 = 16 bpp, 8 = 32 bpp), the block width and height —
  and starts a new zlib stream holding the 768-byte palette (8 bpp only) and
  the whole frame. An inter frame continues that stream with one
  sync-flushed chunk: the palette's XOR against the previous one (when bit 1
  is set), two bytes per block (`dx << 1 | has_delta`, `dy << 1`) padded to a
  multiple of four, then each flagged block's XOR against the previous frame
  (blocks clipped at the right and bottom edges). The encoder never searches
  for motion — every vector is zero — and keeps the previous frame itself.
  It is given either the new frame or the XOR of the changed rows, with the
  band of rows that may differ, and looks at nothing outside the band: a
  capture that already holds an XOR band hands it over without a second
  comparison. A frame with no changed block and no palette change is an
  inter frame with an all-zero table: 10 bytes for 640×480 with 64×64
  blocks at level 3. The caller decides which frames are keyframes (the
  first always is); a frame that does not fit the output changes nothing,
  so it can be retried. The decoder reads everything the encoder writes,
  any in-range motion vector and the uncompressed variant (compression 0)
  as well; vectors, deltas and sizes are checked against the frame.
- **FLAC encoding.** RFC 9639, 16-bit, mono or stereo, any rate up to
  655,350 Hz, a fixed block size of 4096 (the last frame shorter). Each
  channel of a frame is a `CONSTANT` subframe when every sample is the
  same (13 bytes a block of mono silence), else the smaller of `VERBATIM` and
  the `FIXED` predictors of order 0 to 4, whose residuals are Rice-coded in
  2^p partitions (p up to 8, as the block allows), each partition's
  parameter (4-bit, or 5-bit when one exceeds 14) chosen from its
  magnitude by the usual estimate and p by the total. Low bits that are
  zero in every sample of a channel go in the wasted-bits field, so 8-bit
  audio carried in int16 costs what the bare 8-bit values do. Stereo codes
  left/right, left/side, side/right and mid/side and keeps the smallest
  pair. A frame header carries the frame number (UTF-8 coded), the block
  size and the rate (by code, or 8 or 16 bits after the header) and a
  CRC-8; the frame ends in a CRC-16. There is no LPC. STREAMINFO is fixed
  before any audio: block size 4096 both ways and zero, "unknown", for the
  frame sizes, the total and the MD5 (RFC 9639 §8.2), so nothing has to
  be patched once the stream ends — a container's track header can hold
  it from the start. Samples are pushed in any amounts; a full block is
  coded on request, and a flush codes the short last one.
- **FLAC decoding.** One frame at a time: `CONSTANT`, `VERBATIM` and
  `FIXED` subframes, wasted bits, the four stereo assignments, 4- and
  5-bit Rice parameters and escaped partitions, 16-bit mono or stereo;
  `LPC` is `UNSUPPORTED`. Both CRCs are checked, every count is bounded
  by the block and the input, and the predictor runs in 64 bits.
- **bzip2.** Per block: the symbol map, the selectors (move-to-front coded),
  the delta-coded code lengths of up to six canonical Huffman tables, then
  the run-length and move-to-front coded symbols, each Huffman code found
  through a 10-bit lookup table per table (a canonical walk past it). The
  inverse Burrows-Wheeler transform runs as a linked walk over one 32-bit
  word per byte (symbol in the low byte, link above), and the initial
  run-length coding (four equal bytes then a count) is undone as the walk
  emits, a ring's room at a time. Each block's CRC and each stream's
  combined CRC are checked; concatenated streams decode as one, and bytes
  after the last that are not a stream are ignored (as `bzip2 -d` does).
  Randomised blocks (bzip2 before 0.9.5) are refused as unsupported.
- **LZFSE.** Stored (`bvx-`), LZVN (`bvxn`) and v2 (`bvx2`) blocks until
  `bvx$`; matches may reach into earlier blocks. A v2 block's header packs
  the counts, the initial states and the payloads' bit offsets into three
  64-bit words and codes the four frequency tables (literals, L, M, D) with
  a 2- to 14-bit prefix code. The finite-state (tANS) tables give each
  symbol its frequency's worth of consecutive states, each naming the bits
  to read for the next state. Literals decode first, by four interleaved
  states; then each (L, M, D) triple copies L literals and an M-byte match
  (D = 0 repeating the last distance), as many per fill as the ring holds.
  Both payloads are bit streams read backwards from their ends. The
  unpacked `bvx1` header is an encoder-internal form and is refused as
  unsupported.
- **LZMA / xz.** A binary range decoder with 11-bit adaptive probabilities
  drives the 12-state literal/match machine, the literal coders (selected by
  the previous byte and the position), the length coders and the distance
  coder (6-bit slot, then modelled, direct and aligned bits). The ring is
  the dictionary, sized to the stream's dictionary or the stated output,
  whichever is smaller. LZMA2 chunks reset the dictionary, the state or the
  properties as their control byte says, and each must decode exactly its
  stated sizes. The xz container is parsed fully — stream header, block
  headers (only an LZMA2 filter), their stated sizes, block padding,
  CRC-32 or CRC-64 checks (SHA-256 is skipped), the index (record count and
  CRC) and the stream footer — and concatenated streams with zero padding
  decode as one.
- **ADC.** Literal runs and short/long back-references, byte-aligned, in a
  64 KiB window; a reference before the start is an error.
- **RLE90.** A byte is itself; 0x90 escapes the next: 0 for a literal 0x90,
  N for the previous byte N − 1 more times. After an escaped 0x90 StuffIt
  repeats the byte before it and BinHex the 0x90 itself, and a count of 1
  is StuffIt's no-op but an error in BinHex (two ids, `CODEC_RLE90` and
  `CODEC_RLE90_BINHEX`).
- **BinHex text.** After the payload's opening colon, a 64-character
  alphabet carries 6 bits a character, line breaks and spaces ignored, to
  the closing colon; BinHex's run lengths stack on it.
- **StuffIt method 2 (LZW).** compress(1)-style, LSB-first, 9 to 14 bits; a
  clear code resets the dictionary and the rest of its group of eight codes
  is padding.
- **StuffIt method 3 (static Huffman).** A pre-order serialised tree, then
  the symbols walked a bit at a time; a single-leaf tree codes its symbol
  as no bits.
- **StuffIt method 13 (LZSS + Huffman).** Five predefined table sets or
  dynamic ones (code lengths through a fixed meta code; absent symbols
  still take code values), a 64 KiB window starting zero-filled, the two
  literal/length trees alternating after a match.
- **StuffIt method 15 (Arsenic).** An arithmetic decoder over adaptive
  frequency models decodes, per block, move-to-front indices with zero runs
  in bijective base 2; then the inverse Burrows-Wheeler transform, an
  optional de-randomisation and a final run-length stage. The block and
  stream framing and every length are bounded.
- **Compact Pro.** LZH: blocks of three canonical Huffman codes (lengths in
  nibbles) and literal/match tokens in an 8 KiB zero-filled window (offset
  0 is a whole window back); a block ends at a token cost of 0x1FFF0, and
  the input then skips to a byte boundary and 2 or 3 bytes more. RLE: 0x81
  escapes — 0x81 0x82 N repeats the previous byte N − 2 more times, 0x81
  0x81 is a literal 0x81 whose second byte escapes again.
- **dcmp.** The 0xA89F6572 header, then DonnBits (version 8, dcmp 0: byte
  opcodes, a var table of remembered strings, constant words), GreggyBits
  (version 9, dcmp 2: byte-to-word tables, static or saved, optionally
  bitmapped) or InstaCompOne (version 9, dcmp 3: LZ77 with static prefix
  codes, literals in runs, a distance code that widens as the output
  grows). The Installer's Installation Tomes are a second carrier of the
  dcmp 3 bitstream, with their own 10-byte stream header and chunk driver
  ([instacompone.md](../../reference/formats/instacompone.md)). Other decompressors are `UNSUPPORTED`, so callers keep the raw
  bytes. A resource is at most 16 MiB (`CODEC_DCMP_MAX_SIZE`). Its header
  states its size, which makes the stream exact at it, and its window is
  the whole resource (dcmp 3 refers back anywhere in it), so all three
  decompressors write straight into a ring that holds it, reading their
  input as they go; dcmp 3 through the shared MSB-first reader.
- **GSRLE.** Chunks of a marker, a 32-bit little-endian count and either
  that many literal bytes or one byte to repeat; the encoder makes a run of
  four or more equal bytes. A chunk past the stated size is an error.
- **xz encoding.** The decoder's model run backwards through a range
  encoder, over a heuristic parse: hash chains over 3-byte prefixes (as
  deep as the level asks), the four repeat distances tried at every
  position and preferred unless a new match is clearly longer, one byte of
  lazy matching, short repeats for a byte equal to the one at the last
  distance, and short matches far back dropped as not worth their distance
  bits. The output is one stream, one block, LZMA2 (lc 3, lp 0, pb 2):
  chunks close at 64 KiB coded or 2 MiB decoded, a chunk that does not
  shrink goes out stored with the model reset after it, and the CRC-64
  check, index and footer follow. xz-utils and Python's `lzma` read what it
  writes, and the UDIF interop workflow has hdiutil open its `.dmg`s.

### 3.1 Speed

Decoded MB/s on one x86-64 core (`-O2`), whole chunks as UDIF stores them:
System 7.5 64 KiB chunks / a Mac OS 9 image in 1 MiB chunks / 1 MiB of text,
with the library before this framework and Python's C libraries (zlib,
libbz2, liblzma) for reference:

| | before | now | reference |
|---|---|---|---|
| zlib | 152 / 152 / 636 | 257 / 318 / 2550 | 169 / 234 / 1705 |
| bzip2 | 41 / 30 / 34 | 68 / 45 / 37 | 33 / 26 / 25 |
| xz | 36 / 43 / 290 | 40 / 41 / 330 | 59 / 80 / 1514 |
| LZFSE | 233 / 263 / 2715 | 259 / 245 / 5491 | — |

## 4. Object-model / shell surface

None. The codecs are reached through their callers: `files.convert`,
`files.verify` and attaching a `.dmg` (UDIF), `files.archive.*` and the VFS
(peeler), checkpoints, and the resource views.

## 5. Checkpointing

None: the library holds no state between calls. (It encodes the checkpoint
file's blocks, but keeps nothing of its own in one.)

## 6. Testing

- `tests/unit/suites/codec` runs under ASan, UBSan and LeakSanitizer, and
  again on wasm32 (`make -C tests/unit run-wasm32`). Its vectors
  (`vectors.h`, from `make_vectors.py`) are encoded by independent encoders;
  the data they decode to is regenerated by `vec_gen.h`. Every vector must
  decode exactly, refuse a buffer one byte short, write nothing past its
  data, and decode the same streamed — output buffers of 1, 7 and 4093
  bytes, input from memory and pulled 1 and 977 bytes at a time; every
  proper prefix must fail (or, where the format lets a stream stop early,
  decode exactly); a flipped bit at every byte must not crash or overrun,
  and in bzip2 and xz must be caught by their checksums unless it lands in
  bits the decoder never reads. It also covers concatenated streams, the
  unsupported paths, exact consumption (a trailer after a DEFLATE stream),
  pull errors, chained and stacked decoders, `pull_close` ownership, stated
  checksums (given, and stored in the stream), exact sizes, skipped
  prefixes, gzip members (every DEFLATE vector, each header form,
  multi-member, trailing bytes, bad trailers), RLE90's two dialects,
  BinHex's text, Compact Pro's RLE, StuffIt's LZW, GSRLE, the checksums'
  published check values, and the
  encoders: every data set round-trips through zlib, xz and GSRLE at levels
  1, 6 and 9 (through a reused encoder and one-shot) and refuses a buffer
  one byte short, and a 5 MiB input crosses every LZMA2 limit. `stuffit.c`
  tests methods 3, 13 and 15 against streams built by encoders over the
  decoders' own tables and models (including the Arsenic arithmetic
  coder), and the Huffman pool's bounds.
- `tests/unit/suites/codec_media` (ASan, UBSan, and again on wasm32)
  covers PNG (an encode-decode round trip, and a file written the way other
  tools write one: RGB, every row filter, a split IDAT, an ancillary chunk,
  cut short at every few bytes, interlaced and refused), the streaming
  zlib encoder — chunks of every kind of data, empty
  ones included, at stored, 1, 3 and 9, each ending in the sync flush and
  inflating to its own bytes through `codec_zstream_dec` and, natively,
  the system zlib (`inflate(Z_SYNC_FLUSH)`); overflow, reset and truncation
  — and ZMBV: every format at 512×342, 640×480 (the last block row 32
  high), 100×70, 33×17 and 1×1, block sizes 64×64, 16×16 and 7×5, levels
  stored to 9, from whole frames, XOR bands and whole-frame bands, with
  palette changes, keyframes forced both ways and unchanged frames, every
  decoded picture and palette compared; the decoder against every prefix
  and a corruption at every byte of a short stream, and (on wasm32) a
  picture whose buffers would wrap a 32-bit `size_t` refused — and FLAC: silence
  (a constant non-zero level), 8-bit audio in the top byte (which must
  cost exactly what the bare 8-bit values do), full-scale noise and a sine
  in mono, at lengths of whole blocks, 1, 100, 4095 and whole blocks plus
  a short last one; stereo correlated, uncorrelated and identical
  channels (the side channel taken where it pays); every way a header
  states the rate; each frame's CRC-16 recomputed, every decoded sample
  compared, a flipped bit and a cut frame refused; STREAMINFO's bytes.
- `tests/unit/suites/peeler` and `peeler_corpus` (and `make -C src/peeler
  test`, 40 cases: 22 real archives and 18 generated fixtures) decode every method through the containers;
  `zipgz.c` covers DEFLATE with a writer of its own (every block type,
  resuming at every output boundary, truncation, bad codes).
- `tests/unit/suites/udif` decodes every compressed chunk type and reads a
  whole in-memory image with a chunk of every type through the image layer;
  `ndif` covers ADC, `resfork` dcmp 0 and 2 (and the 16 MiB bound; dcmp 3
  was checked against the original decoder over 300,000 streams when it
  moved onto the ring),
  `checkpoint` GSRLE across its 4 MiB pieces.
- `tests/unit/suites/udif_writer` covers the DEFLATE encoder (every level,
  the block-form choice, length-limited codes), Adler-32 and the zero-run
  CRC, and xz images (`writer_xz_round_trips`). The `image-udif-boot`
  integration row exports a booted disk with `codec="xz"` and checks it
  decodes to the zlib export's bytes.
- The UDIF interop workflow ([`udif-interop.yml`](../../../.github/workflows/udif-interop.yml))
  has hdiutil open the writer's samples, xz ones included, and convert
  some to UDCO, UDZO, UDBZ, ULFO and ULMO on macOS; the `udif_writer` suite
  (`GS_UDIF_FOREIGN_DIR`) reads each conversion back through the image
  layer on Linux, verifying hdiutil's checksums and comparing every byte.

## 7. Known debts

- bzip2 and xz now stream like every other decoder, but peeler does not yet
  unwrap `.bz2` and `.xz` files (or `.tar.bz2` / `.tar.xz`) as it does
  gzip: a container to add to peeler, not a codec.
- QCOW2's zstd clusters are refused: there is no zstd decoder.
- The xz encoder's parse is heuristic: about 5% larger than `xz -6`, on a
  par with `xz -0`. A price-based (optimal) parse would close most of it.
  The xz decoder runs at about half liblzma's speed on binary data and a
  fifth on text (§3.1).

## 8. See also

- [`../../reference/formats/udif.md`](../../reference/formats/udif.md) — the
  UDIF chunk types.
- [`../../reference/formats/zmbv.md`](../../reference/formats/zmbv.md),
  [`flac.md`](../../reference/formats/flac.md) — the ZMBV bitstream and the
  FLAC subset the media codecs write and read.
- [`../core/storage/image.md`](../core/storage/image.md) — the image layer
  and the UDIF writer.
- [`../../guide/peeler.md`](../../guide/peeler.md) — peeler, the archive
  library built on this one.
- [`stuffit.md`](../../reference/formats/stuffit.md),
  [`stuffit-method3.md`](../../reference/formats/stuffit-method3.md),
  [`stuffit-method13.md`](../../reference/formats/stuffit-method13.md),
  [`stuffit-method15.md`](../../reference/formats/stuffit-method15.md),
  [`compact-pro.md`](../../reference/formats/compact-pro.md) and
  [`binhex.md`](../../reference/formats/binhex.md) — the formats the classic
  codecs decode.
