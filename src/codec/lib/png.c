// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// png.c
// PNG encoder and decoder over RGBA8888 pixels.  See codec_png.h.

#include "codec_bytes.h"
#include "codec_png.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Constants
// ============================================================================

// Every PNG file begins with these eight bytes
static const uint8_t k_png_sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};

// IHDR colour types this codec reads
#define PNG_COLOR_GREY 0
#define PNG_COLOR_RGB  2
#define PNG_COLOR_RGBA 6

// The deflate level the encoder uses (what the emulator's screenshots have
// always been written at)
#define PNG_ZLIB_LEVEL 6

// ============================================================================
// Encoder
// ============================================================================

// Append one chunk (length, type, data, CRC over type and data) at `p`;
// returns the position after it
static uint8_t *put_chunk(uint8_t *p, const char *type, const uint8_t *data, uint32_t len) {
    codec_wr_be32(p, len);
    memcpy(p + 4, type, 4);
    // (the IDAT body may already be in place: deflated straight there)
    if (len && data != p + 8)
        memcpy(p + 8, data, len);
    // The CRC covers the type and the data, not the length
    codec_wr_be32(p + 8 + len, codec_crc32(0, p + 4, 4 + (size_t)len));
    return p + 12 + len;
}

int codec_png_encode_rgba(const uint8_t *rgba, uint32_t w, uint32_t h, uint8_t **out, size_t *out_len) {
    if (!rgba || !out || !out_len || !w || !h || w > CODEC_PNG_MAX_DIM || h > CODEC_PNG_MAX_DIM)
        return CODEC_ERR_ARG;
    *out = NULL;
    *out_len = 0;

    // The scanlines, each a filter byte (0: None) then the row
    size_t row = 1 + (size_t)w * 4;
    size_t raw_len = row * h;
    uint8_t *raw = malloc(raw_len);
    if (!raw)
        return CODEC_ERR_NOMEM;
    for (uint32_t y = 0; y < h; y++) {
        raw[y * row] = 0;
        memcpy(raw + y * row + 1, rgba + (size_t)y * w * 4, (size_t)w * 4);
    }

    // The file: signature, IHDR (13), IDAT (the zlib stream), IEND, plus
    // twelve bytes of framing per chunk
    size_t zcap = codec_enc_bound(CODEC_ZLIB, raw_len);
    size_t cap = sizeof k_png_sig + (12 + 13) + (12 + zcap) + 12;
    uint8_t *file = malloc(cap);
    if (!file) {
        free(raw);
        return CODEC_ERR_NOMEM;
    }
    uint8_t *p = file;
    memcpy(p, k_png_sig, sizeof k_png_sig);
    p += sizeof k_png_sig;

    uint8_t ihdr[13];
    codec_wr_be32(ihdr, w);
    codec_wr_be32(ihdr + 4, h);
    ihdr[8] = 8; // bit depth
    ihdr[9] = PNG_COLOR_RGBA;
    ihdr[10] = 0; // compression: deflate
    ihdr[11] = 0; // filter method 0
    ihdr[12] = 0; // not interlaced
    p = put_chunk(p, "IHDR", ihdr, sizeof ihdr);

    // Deflate straight into the IDAT chunk's body
    int64_t z = codec_encode(CODEC_ZLIB, PNG_ZLIB_LEVEL, raw, raw_len, p + 8, zcap);
    free(raw);
    if (z < 0 || (uint64_t)z > UINT32_MAX) {
        free(file);
        return z < 0 ? (int)z : CODEC_ERR_OVERFLOW;
    }
    p = put_chunk(p, "IDAT", p + 8, (uint32_t)z);
    p = put_chunk(p, "IEND", NULL, 0);

    *out = file;
    *out_len = (size_t)(p - file);
    return 0;
}

// ============================================================================
// Decoder
// ============================================================================

// The Paeth predictor (PNG §9.4): whichever of left, up and upper-left is
// closest to left + up - upper-left
static uint8_t paeth(uint8_t a, uint8_t b, uint8_t c) {
    int p = (int)a + (int)b - (int)c;
    int pa = abs(p - (int)a), pb = abs(p - (int)b), pc = abs(p - (int)c);
    if (pa <= pb && pa <= pc)
        return a;
    return pb <= pc ? b : c;
}

// Reverse the row filters of an inflated, non-interlaced 8-bit image in
// place: `rows` rows of `row_size` bytes, each a filter byte then the
// scanline, `bpp` bytes per pixel.  Top to bottom, so each row is predicted
// from the reconstructed row above.  False on a filter type outside 0..4.
static bool unfilter(uint8_t *data, size_t row_size, size_t rows, size_t bpp) {
    size_t n = row_size - 1;
    for (size_t y = 0; y < rows; y++) {
        uint8_t *row = data + y * row_size;
        uint8_t ft = row[0];
        uint8_t *cur = row + 1;
        // The row above (reconstructed already); the first row has none
        const uint8_t *up = y ? data + (y - 1) * row_size + 1 : NULL;
        if (ft > 4)
            return false;
        for (size_t i = 0; ft && i < n; i++) {
            uint8_t a = i >= bpp ? cur[i - bpp] : 0; // left
            uint8_t b = up ? up[i] : 0; // above
            uint8_t c = (up && i >= bpp) ? up[i - bpp] : 0; // upper-left
            switch (ft) {
            case 1:
                cur[i] = (uint8_t)(cur[i] + a);
                break;
            case 2:
                cur[i] = (uint8_t)(cur[i] + b);
                break;
            case 3:
                cur[i] = (uint8_t)(cur[i] + (uint8_t)(((unsigned)a + b) >> 1));
                break;
            default:
                cur[i] = (uint8_t)(cur[i] + paeth(a, b, c));
                break;
            }
        }
        row[0] = 0; // now plain data
    }
    return true;
}

int codec_png_decode_rgba(const uint8_t *png, size_t len, uint32_t *w, uint32_t *h, uint8_t **rgba) {
    if (!png || !w || !h || !rgba)
        return CODEC_ERR_ARG;
    *rgba = NULL;
    if (len < sizeof k_png_sig || memcmp(png, k_png_sig, sizeof k_png_sig) != 0)
        return CODEC_ERR_DATA;

    // Walk the chunks: IHDR first, the IDAT bodies concatenated, IEND last
    uint32_t width = 0, height = 0;
    uint8_t depth = 0, color = 0, interlace = 0;
    bool have_ihdr = false, have_iend = false;
    uint8_t *idat = NULL;
    size_t idat_len = 0;
    size_t pos = sizeof k_png_sig;
    while (!have_iend) {
        if (len - pos < 12) {
            free(idat);
            return CODEC_ERR_TRUNCATED;
        }
        uint32_t clen = codec_be32(png + pos);
        // The chunk body plus its CRC must lie inside the file
        if (clen > len - pos - 12) {
            free(idat);
            return CODEC_ERR_TRUNCATED;
        }
        const uint8_t *type = png + pos + 4, *body = png + pos + 8;
        if (memcmp(type, "IHDR", 4) == 0) {
            if (clen < 13 || have_ihdr) {
                free(idat);
                return CODEC_ERR_DATA;
            }
            width = codec_be32(body);
            height = codec_be32(body + 4);
            depth = body[8];
            color = body[9];
            interlace = body[12];
            have_ihdr = true;
        } else if (memcmp(type, "IDAT", 4) == 0) {
            if (!have_ihdr) {
                free(idat);
                return CODEC_ERR_DATA;
            }
            uint8_t *grown = clen ? realloc(idat, idat_len + clen) : idat;
            if (clen && !grown) {
                free(idat);
                return CODEC_ERR_NOMEM;
            }
            idat = grown;
            if (clen)
                memcpy(idat + idat_len, body, clen);
            idat_len += clen;
        } else if (memcmp(type, "IEND", 4) == 0) {
            have_iend = true;
        }
        pos += 12 + (size_t)clen;
    }

    // The forms this decoder reads
    int rc = 0;
    size_t bpp = color == PNG_COLOR_RGBA ? 4 : color == PNG_COLOR_RGB ? 3 : 1;
    if (!have_ihdr || !idat_len || !width || !height)
        rc = CODEC_ERR_DATA;
    else if (width > CODEC_PNG_MAX_DIM || height > CODEC_PNG_MAX_DIM || depth != 8 || interlace != 0 ||
             (color != PNG_COLOR_GREY && color != PNG_COLOR_RGB && color != PNG_COLOR_RGBA))
        rc = CODEC_ERR_UNSUPPORTED;
    if (rc) {
        free(idat);
        return rc;
    }

    // Inflate to exactly the rows the header promises
    size_t row_size = 1 + (size_t)width * bpp;
    size_t raw_want = row_size * height, raw_len = 0;
    int err = 0;
    uint8_t *raw = codec_decode_alloc(CODEC_ZLIB, idat, idat_len, raw_want, &raw_len, &err);
    free(idat);
    if (!raw)
        return err ? err : CODEC_ERR_DATA;
    if (raw_len != raw_want || !unfilter(raw, row_size, height, bpp)) {
        free(raw);
        return CODEC_ERR_DATA;
    }

    // Expand to RGBA
    uint8_t *px = malloc((size_t)width * height * 4);
    if (!px) {
        free(raw);
        return CODEC_ERR_NOMEM;
    }
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t *src = raw + (size_t)y * row_size + 1; // past the filter byte
        uint8_t *dst = px + (size_t)y * width * 4;
        for (uint32_t x = 0; x < width; x++, dst += 4, src += bpp) {
            if (bpp == 1) {
                dst[0] = dst[1] = dst[2] = src[0];
                dst[3] = 255;
            } else {
                dst[0] = src[0];
                dst[1] = src[1];
                dst[2] = src[2];
                dst[3] = bpp == 4 ? src[3] : 255;
            }
        }
    }
    free(raw);
    *w = width;
    *h = height;
    *rgba = px;
    return 0;
}
