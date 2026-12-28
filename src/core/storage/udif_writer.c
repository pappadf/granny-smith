// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// udif_writer.c
// The streaming UDIF writer and verifier.  See udif_writer.h; the on-disk
// fields are the ones image_udif.c reads.

#include "udif_writer.h"

#include "codec.h"
#include "common.h"
#include "host_file.h"
#include "image_udif.h"
#include "image_volume.h"
#include "mac_disk_layout.h"
#include "vbuf.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint32_t type;
    uint64_t sector, count, offset, length;
} wext_t;

#define UDIF_WRITE_BUFFER (1u << 20) // bytes of output gathered per host write

struct udif_writer {
    FILE *f;
    char *fbuf; // f's buffer (UDIF_WRITE_BUFFER): freed after f is closed
    char *path;
    char *source_name;
    char *origin;
    uint32_t chunk_sectors;
    size_t chunk_bytes;
    int level;
    udif_codec_t codec;

    uint8_t *partial; // one chunk being gathered
    size_t partial_len;
    uint8_t *zbuf; // compressed output
    size_t zcap;
    codec_enc_t *enc; // the chunk encoder (zlib or xz), when level > 0

    wext_t *ext;
    size_t n_ext, cap_ext;

    uint64_t bytes_in; // decoded bytes so far
    uint64_t sectors; // sectors emitted (whole chunks)
    uint64_t data_len; // data-fork bytes written
    uint64_t zero_bytes;
    uint32_t crc_dec; // CRC-32 of the decoded bytes
    uint32_t crc_data; // CRC-32 of the data fork
    const char *table_name; // what the first chunk shows the disk to be
    int err;
};

// Name the block table for what the disk starts with, in hdiutil's
// spelling, so tools that open the payload pick the right reader (7-Zip
// treats an "Apple_HFS" table as a bare HFS volume).
static const char *table_name_for(const uint8_t *p, size_t n) {
    // A Driver Descriptor Map alone already makes a partitioned disk.
    if (n >= 2 && RD_BE16(p) == DDM_SIG_ER)
        return "whole disk (Apple_partition_scheme : 0)";
    // Otherwise what the first chunk shows the disk to be.
    volume_kind_t kind = volume_sniff(p, n, n).kind;
    if (kind == VOL_APM)
        return "whole disk (Apple_partition_scheme : 0)";
    if (volume_kind_is_hfs(kind))
        return "whole disk (Apple_HFS : 0)";
    if (kind == VOL_ISO)
        return "whole disk (ISO9660 : 0)";
    return "whole disk (Unknown Partition : 0)";
}

static void set_err(char *err, size_t cap, const char *fmt, const char *a, int e) {
    if (err && cap)
        snprintf(err, cap, fmt, a, strerror(e));
}

udif_writer_t *udif_writer_open(const char *path, const udif_writer_opts_t *opts, char *err, size_t errcap) {
    udif_writer_opts_t o = opts ? *opts : (udif_writer_opts_t){0};
    if (!o.chunk_sectors)
        o.chunk_sectors = UDIF_WRITER_CHUNK_SECTORS;
    if (o.chunk_sectors < 8 || o.chunk_sectors > 2048 || (o.chunk_sectors & (o.chunk_sectors - 1))) {
        if (err && errcap)
            snprintf(err, errcap, "chunk of %u sectors: must be a power of two in 8..2048", o.chunk_sectors);
        return NULL;
    }
    if (o.codec != UDIF_CODEC_ZLIB && o.codec != UDIF_CODEC_XZ) {
        set_err(err, errcap, "unknown codec%s (%s)", "", EINVAL);
        return NULL;
    }
    if (o.level < 0)
        o.level = o.codec == UDIF_CODEC_XZ ? 6 : 1;
    if (o.level > 9)
        o.level = 9;
    if (!path || !*path) {
        set_err(err, errcap, "no path%s (%s)", "", EINVAL);
        return NULL;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        set_err(err, errcap, "cannot create '%s': %s", path, errno);
        return NULL;
    }
    udif_writer_t *w = calloc(1, sizeof(*w));
    if (!w) {
        close(fd);
        unlink(path);
        set_err(err, errcap, "'%s': %s", path, ENOMEM);
        return NULL;
    }
    w->f = fdopen(fd, "wb");
    // Write the file in large pieces: each write is a host call (on the web
    // build an OPFS write proxied to another thread), and stdio's default
    // buffer would make one per compressed chunk or smaller.
    w->fbuf = w->f ? malloc(UDIF_WRITE_BUFFER) : NULL;
    if (w->fbuf)
        setvbuf(w->f, w->fbuf, _IOFBF, UDIF_WRITE_BUFFER);
    w->path = gs_strdup(path);
    w->source_name = o.source_name ? gs_strdup(o.source_name) : NULL;
    w->origin = o.origin && *o.origin ? gs_strdup(o.origin) : NULL;
    w->chunk_sectors = o.chunk_sectors;
    w->chunk_bytes = (size_t)o.chunk_sectors * UDIF_SECTOR_SIZE;
    w->level = o.level;
    w->codec = o.codec;
    codec_id_t id = o.codec == UDIF_CODEC_XZ ? CODEC_XZ : CODEC_ZLIB;
    w->partial = malloc(w->chunk_bytes);
    w->zcap = codec_enc_bound(id, w->chunk_bytes);
    w->zbuf = malloc(w->zcap);
    w->enc = o.level > 0 ? codec_enc_new(id, w->chunk_bytes, o.level, NULL) : NULL;
    if (!w->f || !w->path || !w->partial || !w->zbuf || (o.level > 0 && !w->enc) ||
        (o.origin && *o.origin && !w->origin)) {
        if (!w->f)
            close(fd);
        set_err(err, errcap, "'%s': %s", path, ENOMEM);
        udif_writer_abort(w);
        return NULL;
    }
    return w;
}

static int push_extent(udif_writer_t *w, wext_t e) {
    wext_t *n = gs_grow(w->ext, &w->cap_ext, w->n_ext + 1, sizeof(*n), 256);
    if (!n)
        return -ENOMEM;
    w->ext = n;
    w->ext[w->n_ext++] = e;
    return 0;
}

// Extend the trailing ZERO extent, or start one.
static int add_zero(udif_writer_t *w, uint64_t sectors) {
    if (w->sectors == 0)
        w->table_name = table_name_for(NULL, 0);
    w->zero_bytes += sectors * UDIF_SECTOR_SIZE;
    w->crc_dec = codec_crc32_zeros(w->crc_dec, sectors * UDIF_SECTOR_SIZE);
    if (w->n_ext && w->ext[w->n_ext - 1].type == UDIF_CHUNK_ZERO) {
        w->ext[w->n_ext - 1].count += sectors;
    } else {
        int rc = push_extent(w, (wext_t){UDIF_CHUNK_ZERO, w->sectors, sectors, w->data_len, 0});
        if (rc)
            return rc;
    }
    w->sectors += sectors;
    return 0;
}

static int write_out(udif_writer_t *w, const void *p, size_t n) {
    if (n && fwrite(p, 1, n, w->f) != n)
        return errno ? -errno : -EIO;
    return 0;
}

// Emit one chunk of `n` bytes (a whole number of sectors).
static int emit_chunk(udif_writer_t *w, const uint8_t *p, size_t n) {
    uint64_t secs = n / UDIF_SECTOR_SIZE;
    if (w->sectors == 0)
        w->table_name = table_name_for(p, n);
    if (mem_is_zero(p, n))
        return add_zero(w, secs);
    w->crc_dec = codec_crc32(w->crc_dec, p, n);
    const uint8_t *out = p;
    size_t out_len = n;
    uint32_t type = UDIF_CHUNK_RAW;
    if (w->enc) {
        // Kept compressed only where that is smaller.
        int64_t z = codec_enc_run(w->enc, p, n, w->zbuf, w->zcap);
        if (z > 0 && (size_t)z < n) {
            out = w->zbuf;
            out_len = (size_t)z;
            type = w->codec == UDIF_CODEC_XZ ? UDIF_CHUNK_LZMA : UDIF_CHUNK_ZLIB;
        }
    }
    int rc = write_out(w, out, out_len);
    if (rc)
        return rc;
    w->crc_data = codec_crc32(w->crc_data, out, out_len);
    rc = push_extent(w, (wext_t){type, w->sectors, secs, w->data_len, out_len});
    if (rc)
        return rc;
    w->data_len += out_len;
    w->sectors += secs;
    return 0;
}

int udif_writer_append(udif_writer_t *w, const void *buf, size_t len) {
    if (!w)
        return -EINVAL;
    if (w->err)
        return w->err;
    const uint8_t *p = buf;
    w->bytes_in += len;
    while (len > 0) {
        if (w->partial_len == 0 && len >= w->chunk_bytes) {
            // Whole chunks straight from the caller's buffer.
            int rc = emit_chunk(w, p, w->chunk_bytes);
            if (rc)
                return w->err = rc;
            p += w->chunk_bytes;
            len -= w->chunk_bytes;
            continue;
        }
        size_t n = w->chunk_bytes - w->partial_len;
        if (n > len)
            n = len;
        memcpy(w->partial + w->partial_len, p, n);
        w->partial_len += n;
        p += n;
        len -= n;
        if (w->partial_len == w->chunk_bytes) {
            int rc = emit_chunk(w, w->partial, w->chunk_bytes);
            w->partial_len = 0;
            if (rc)
                return w->err = rc;
        }
    }
    return 0;
}

int udif_writer_append_zeros(udif_writer_t *w, uint64_t len) {
    if (!w)
        return -EINVAL;
    if (w->err)
        return w->err;
    // Top up a partial chunk byte-wise, then whole chunks as one ZERO run.
    static const uint8_t zeros[4096];
    while (len > 0 && w->partial_len > 0) {
        size_t n = len < sizeof(zeros) ? (size_t)len : sizeof(zeros);
        int rc = udif_writer_append(w, zeros, n);
        if (rc)
            return rc;
        len -= n;
    }
    uint64_t whole = len / w->chunk_bytes * w->chunk_bytes;
    if (whole) {
        int rc = add_zero(w, whole / UDIF_SECTOR_SIZE);
        if (rc)
            return w->err = rc;
        w->bytes_in += whole;
        len -= whole;
    }
    while (len > 0) {
        size_t n = len < sizeof(zeros) ? (size_t)len : sizeof(zeros);
        int rc = udif_writer_append(w, zeros, n);
        if (rc)
            return rc;
        len -= n;
    }
    return 0;
}

void udif_writer_progress(const udif_writer_t *w, udif_writer_stats_t *out) {
    if (!w || !out)
        return;
    memset(out, 0, sizeof(*out));
    out->bytes_in = w->bytes_in;
    out->sectors = w->sectors;
    out->stored_bytes = w->data_len;
    out->zero_bytes = w->zero_bytes;
    out->extents = w->n_ext;
    out->crc = w->crc_dec;
}

static void writer_free(udif_writer_t *w) {
    if (!w)
        return;
    if (w->f)
        fclose(w->f);
    free(w->fbuf);
    free(w->path);
    free(w->source_name);
    free(w->origin);
    free(w->partial);
    free(w->zbuf);
    codec_enc_free(w->enc);
    free(w->ext);
    free(w);
}

void udif_writer_abort(udif_writer_t *w) {
    if (!w)
        return;
    if (w->f) {
        fclose(w->f);
        w->f = NULL;
    }
    if (w->path)
        unlink(w->path);
    writer_free(w);
}

// --- The property list -------------------------------------------------------

// Text as XML character data.
static void sb_xml(vbuf_t *s, const char *p) {
    for (; *p; p++) {
        if (*p == '<')
            vbuf_append_str(s, "&lt;");
        else if (*p == '>')
            vbuf_append_str(s, "&gt;");
        else if (*p == '&')
            vbuf_append_str(s, "&amp;");
        else if ((unsigned char)*p >= 0x20 || *p == '\t')
            vbuf_append(s, p, 1);
    }
}

// Base64, in lines of 52 characters with the plist's tab indent, as
// hdiutil wraps them.
static void sb_base64(vbuf_t *s, const uint8_t *d, size_t n) {
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t col = 0;
    vbuf_append_str(s, "\t\t\t\t");
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)d[i] << 16;
        if (i + 1 < n)
            v |= (uint32_t)d[i + 1] << 8;
        if (i + 2 < n)
            v |= d[i + 2];
        char q[4] = {a[(v >> 18) & 63], a[(v >> 12) & 63], i + 1 < n ? a[(v >> 6) & 63] : '=',
                     i + 2 < n ? a[v & 63] : '='};
        vbuf_append(s, q, 4);
        col += 4;
        if (col >= 52 && i + 3 < n) {
            vbuf_append_str(s, "\n\t\t\t\t");
            col = 0;
        }
    }
    vbuf_append_str(s, "\n");
}

// The 'mish' block table for the extents written.
static uint8_t *build_mish(const udif_writer_t *w, size_t *out_len) {
    size_t n = MISH_HEADER_SIZE + (w->n_ext + 1) * MISH_ENTRY_SIZE;
    uint8_t *b = calloc(1, n);
    if (!b)
        return NULL;
    WR_BE32(b + MISH_OFF_SIGNATURE, MISH_SIGNATURE);
    WR_BE32(b + MISH_OFF_VERSION, MISH_VERSION);
    WR_BE64(b + MISH_OFF_SECTOR, 0);
    WR_BE64(b + MISH_OFF_SECTOR_COUNT, w->sectors);
    WR_BE64(b + MISH_OFF_DATA_OFFSET, 0);
    WR_BE32(b + MISH_OFF_BUFFERS, w->chunk_sectors + 8);
    // -2, as in hdiutil's own whole-disk table (-layout NONE).
    WR_BE32(b + MISH_OFF_DESCRIPTOR, 0xFFFFFFFEu);
    WR_BE32(b + MISH_OFF_CHECKSUM_TYPE, UDIF_CHECKSUM_CRC32);
    WR_BE32(b + MISH_OFF_CHECKSUM_BITS, 32);
    WR_BE32(b + MISH_OFF_CHECKSUM, w->crc_dec);
    WR_BE32(b + MISH_OFF_CHUNK_COUNT, (uint32_t)(w->n_ext + 1));
    for (size_t i = 0; i <= w->n_ext; i++) {
        uint8_t *e = b + MISH_HEADER_SIZE + i * MISH_ENTRY_SIZE;
        if (i == w->n_ext) {
            WR_BE32(e + MISH_ENTRY_OFF_TYPE, UDIF_CHUNK_END);
            WR_BE64(e + MISH_ENTRY_OFF_SECTOR, w->sectors);
            WR_BE64(e + MISH_ENTRY_OFF_OFFSET, w->data_len);
            continue;
        }
        const wext_t *x = &w->ext[i];
        WR_BE32(e + MISH_ENTRY_OFF_TYPE, x->type);
        WR_BE64(e + MISH_ENTRY_OFF_SECTOR, x->sector);
        WR_BE64(e + MISH_ENTRY_OFF_COUNT, x->count);
        WR_BE64(e + MISH_ENTRY_OFF_OFFSET, x->offset);
        WR_BE64(e + MISH_ENTRY_OFF_LENGTH, x->length);
    }
    *out_len = n;
    return b;
}

static char *build_plist(const udif_writer_t *w, size_t *out_len) {
    size_t mlen = 0;
    uint8_t *mish = build_mish(w, &mlen);
    if (!mish)
        return NULL;
    vbuf_t s = {0};
    vbuf_append_str(&s, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                        "<plist version=\"1.0\">\n<dict>\n"
                        "\t<key>resource-fork</key>\n\t<dict>\n\t\t<key>blkx</key>\n\t\t<array>\n\t\t\t<dict>\n"
                        "\t\t\t\t<key>Attributes</key>\n\t\t\t\t<string>0x0050</string>\n"
                        "\t\t\t\t<key>CFName</key>\n\t\t\t\t<string>");
    vbuf_append_str(&s, w->table_name ? w->table_name : table_name_for(NULL, 0));
    vbuf_append_str(&s, "</string>\n"
                        "\t\t\t\t<key>Data</key>\n\t\t\t\t<data>\n");
    sb_base64(&s, mish, mlen);
    free(mish);
    vbuf_append_str(&s, "\t\t\t\t</data>\n"
                        "\t\t\t\t<key>ID</key>\n\t\t\t\t<string>0</string>\n"
                        "\t\t\t\t<key>Name</key>\n\t\t\t\t<string>");
    vbuf_append_str(&s, w->table_name ? w->table_name : table_name_for(NULL, 0));
    vbuf_append_str(&s, "</string>\n"
                        "\t\t\t</dict>\n\t\t</array>\n");
    // The 'plst' resource hdiutil writes beside 'blkx', byte for byte: 1032
    // bytes, zero but for 1s at 0x205 and 0x207.
    uint8_t plst[1032] = {0};
    plst[0x205] = 1;
    plst[0x207] = 1;
    vbuf_append_str(&s, "\t\t<key>plst</key>\n\t\t<array>\n\t\t\t<dict>\n"
                        "\t\t\t\t<key>Attributes</key>\n\t\t\t\t<string>0x0050</string>\n"
                        "\t\t\t\t<key>Data</key>\n\t\t\t\t<data>\n");
    sb_base64(&s, plst, sizeof(plst));
    vbuf_append_str(&s, "\t\t\t\t</data>\n"
                        "\t\t\t\t<key>ID</key>\n\t\t\t\t<string>0</string>\n"
                        "\t\t\t\t<key>Name</key>\n\t\t\t\t<string></string>\n"
                        "\t\t\t</dict>\n\t\t</array>\n\t</dict>\n"
                        "\t<key>gs-profile</key>\n\t<integer>1</integer>\n");
    if (w->bytes_in != w->sectors * UDIF_SECTOR_SIZE) {
        char num[32];
        snprintf(num, sizeof(num), "%llu", (unsigned long long)w->bytes_in);
        vbuf_append_str(&s, "\t<key>gs-byte-length</key>\n\t<integer>");
        vbuf_append_str(&s, num);
        vbuf_append_str(&s, "</integer>\n");
    }
    if (w->source_name && *w->source_name) {
        vbuf_append_str(&s, "\t<key>gs-source</key>\n\t<string>");
        sb_xml(&s, w->source_name);
        vbuf_append_str(&s, "</string>\n");
    }
    // Where the bytes came from, as the caller put it (a URL, for one the
    // page downloaded): opaque here, reported back by udif_info.
    if (w->origin) {
        vbuf_append_str(&s, "\t<key>gs-origin</key>\n\t<string>");
        sb_xml(&s, w->origin);
        vbuf_append_str(&s, "</string>\n");
    }
    vbuf_append_str(&s, "</dict>\n</plist>\n");
    if (s.oom) {
        vbuf_free(&s);
        return NULL;
    }
    *out_len = s.len;
    return vbuf_take(&s);
}

// 16 random bytes for the segment ID (a v4 UUID).
static void random_uuid(uint8_t out[16]) {
    random_bytes(out, 16);
    // RFC 4122 version 4 (random), variant 1
    out[6] = (uint8_t)((out[6] & 0x0F) | 0x40);
    out[8] = (uint8_t)((out[8] & 0x3F) | 0x80);
}

int udif_writer_finish(udif_writer_t *w, udif_writer_stats_t *stats) {
    if (!w)
        return -EINVAL;
    int rc = w->err;
    // The tail: a partial chunk, padded to a whole sector.
    if (!rc && w->partial_len) {
        size_t pad = (UDIF_SECTOR_SIZE - w->partial_len % UDIF_SECTOR_SIZE) % UDIF_SECTOR_SIZE;
        memset(w->partial + w->partial_len, 0, pad);
        rc = emit_chunk(w, w->partial, w->partial_len + pad);
        w->partial_len = 0;
    }
    if (!rc && w->sectors == 0)
        rc = -EINVAL;
    if (!rc && w->sectors > UINT32_MAX)
        rc = -EFBIG; // more than any reader of ours (or storage) can open
    size_t xlen = 0;
    char *xml = NULL;
    if (!rc) {
        xml = build_plist(w, &xlen);
        if (!xml)
            rc = -ENOMEM;
    }
    // An all-zero disk has an empty data fork, which would put the plist at
    // offset 0: valid, but dmg2img takes an XML offset of 0 to mean "no
    // plist" and calls the image corrupt.  One sector of padding, outside
    // the data fork, moves it.
    uint64_t xml_off = w->data_len;
    if (!rc && xml_off == 0) {
        static const uint8_t pad[UDIF_SECTOR_SIZE];
        rc = write_out(w, pad, sizeof(pad));
        xml_off = sizeof(pad);
    }
    if (!rc)
        rc = write_out(w, xml, xlen);
    free(xml);
    if (!rc) {
        uint8_t k[UDIF_TRAILER_SIZE] = {0};
        memcpy(k + KOLY_OFF_SIGNATURE, KOLY_SIGNATURE_STR, 4);
        WR_BE32(k + KOLY_OFF_VERSION, KOLY_VERSION);
        WR_BE32(k + KOLY_OFF_HEADER_SIZE, UDIF_TRAILER_SIZE);
        WR_BE32(k + KOLY_OFF_FLAGS, 1); // flattened
        WR_BE64(k + KOLY_OFF_RUNNING, 0);
        WR_BE64(k + KOLY_OFF_DATA_OFFSET, 0);
        WR_BE64(k + KOLY_OFF_DATA_LENGTH, w->data_len);
        WR_BE64(k + KOLY_OFF_RSRC_OFFSET, 0);
        WR_BE64(k + KOLY_OFF_RSRC_LENGTH, 0);
        WR_BE32(k + KOLY_OFF_SEGMENT_NUM, 1);
        WR_BE32(k + KOLY_OFF_SEGMENT_COUNT, 1);
        random_uuid(k + KOLY_OFF_SEGMENT_ID);
        WR_BE32(k + KOLY_OFF_CHECKSUM_TYPE, UDIF_CHECKSUM_CRC32);
        WR_BE32(k + KOLY_OFF_CHECKSUM_BITS, 32);
        WR_BE32(k + KOLY_OFF_CHECKSUM, w->crc_data);
        WR_BE64(k + KOLY_OFF_XML_OFFSET, xml_off);
        WR_BE64(k + KOLY_OFF_XML_LENGTH, xlen);
        // The master checksum: CRC-32 over the block tables' checksums,
        // each as its big-endian 4 bytes.
        uint8_t ck[4];
        WR_BE32(ck, w->crc_dec);
        WR_BE32(k + KOLY_OFF_MASTER_TYPE, UDIF_CHECKSUM_CRC32);
        WR_BE32(k + KOLY_OFF_MASTER_BITS, 32);
        WR_BE32(k + KOLY_OFF_MASTER, codec_crc32(0, ck, 4));
        // A partition image, as hdiutil marks its own one-table images
        // (-layout NONE): a device image (1) must carry a partition map
        // hdiutil can read block-table IDs from, and is refused without one.
        WR_BE32(k + KOLY_OFF_VARIANT, 2);
        WR_BE64(k + KOLY_OFF_SECTORS, w->sectors);
        rc = write_out(w, k, sizeof(k));
    }
    if (!rc && fflush(w->f) != 0)
        rc = errno ? -errno : -EIO;
    if (!rc) {
        fsync(fileno(w->f));
        if (stats) {
            udif_writer_progress(w, stats);
            stats->stored_bytes = xml_off + xlen + UDIF_TRAILER_SIZE;
        }
        if (fclose(w->f) != 0)
            rc = errno ? -errno : -EIO;
        w->f = NULL;
    }
    if (rc) {
        udif_writer_abort(w);
        return rc;
    }
    writer_free(w);
    return 0;
}

int udif_codec_parse(const char *name, udif_codec_t *out) {
    if (!name || !*name || strcmp(name, "zlib") == 0)
        *out = UDIF_CODEC_ZLIB;
    else if (strcmp(name, "xz") == 0)
        *out = UDIF_CODEC_XZ;
    else
        return -EINVAL;
    return 0;
}

int udif_create_empty(const char *path, uint64_t size) {
    char err[160];
    udif_writer_opts_t o = {.level = 0};
    udif_writer_t *w = udif_writer_open(path, &o, err, sizeof(err));
    if (!w)
        return access(path, F_OK) == 0 ? -EEXIST : -EIO;
    int rc = udif_writer_append_zeros(w, size);
    if (rc) {
        udif_writer_abort(w);
        return rc;
    }
    return udif_writer_finish(w, NULL);
}

// --- Verification -------------------------------------------------------------

#define UDIF_VERIFY_WINDOW (1u << 20) // bytes of the data fork read at a time

// Reads of a data fork through one window: the chunks of an image lie in
// order in its data fork, so a pass over them reads the file in large
// pieces rather than once per chunk.  `end` is where the data fork ends.
typedef struct {
    source_t *src;
    uint64_t end;
    uint8_t *buf;
    uint64_t at;
    size_t len;
} read_window_t;

static int window_read(read_window_t *w, uint64_t off, void *dst, size_t n) {
    if (off >= w->at && n <= w->len && off - w->at <= w->len - n) {
        memcpy(dst, w->buf + (off - w->at), n);
        return 0;
    }
    if (n > UDIF_VERIFY_WINDOW || off >= w->end)
        return source_read_exact(w->src, off, dst, n);
    size_t fill = w->end - off < UDIF_VERIFY_WINDOW ? (size_t)(w->end - off) : UDIF_VERIFY_WINDOW;
    if (fill < n)
        fill = n;
    w->len = 0;
    int rc = source_read_exact(w->src, off, w->buf, fill);
    if (rc)
        return rc;
    w->at = off;
    w->len = fill;
    memcpy(dst, w->buf, n);
    return 0;
}

// The bytes of `src` written in steps of this size.
#define UDIF_COPY_STEP (1u << 20)

// A write failure's reason, as a conversion reports it.
static void copy_errmsg(char *err, size_t cap, const char *what, const char *name, int rc) {
    if (rc == -ENOSPC || rc == -EDQUOT)
        snprintf(err, cap, "not enough storage to %s '%s'", what, name);
    else
        snprintf(err, cap, "%s '%s' failed: %s", what, name, strerror(rc < 0 ? -rc : EIO));
}

int udif_write_source(source_t *src, const char *name, const char *dest, const udif_writer_opts_t *opts,
                      progress_fn progress, void *progress_ctx, udif_writer_stats_t *stats, char *err, size_t errcap) {
    uint64_t total = source_size(src);
    uint8_t *buf = malloc(UDIF_COPY_STEP);
    if (!buf)
        return -ENOMEM;
    udif_writer_t *w = udif_writer_open(dest, opts, err, errcap);
    if (!w) {
        free(buf);
        return -EIO;
    }
    int rc = 0;
    uint32_t crc = 0;
    for (uint64_t at = 0; !rc && at < total;) {
        if (progress && progress(progress_ctx, at, total) != 0) {
            rc = -ECANCELED;
            snprintf(err, errcap, "cancelled");
            break;
        }
        size_t n = total - at < UDIF_COPY_STEP ? (size_t)(total - at) : UDIF_COPY_STEP;
        rc = source_read_exact(src, at, buf, n);
        if (rc) {
            snprintf(err, errcap, "read of '%s' at %llu failed", name, (unsigned long long)at);
            break;
        }
        crc = codec_crc32(crc, buf, n);
        if ((rc = udif_writer_append(w, buf, n)) != 0)
            copy_errmsg(err, errcap, "write", name, rc);
        at += n;
    }
    free(buf);
    if (rc) {
        udif_writer_abort(w);
        return rc;
    }
    if (progress)
        progress(progress_ctx, total, total); // the whole of it: the last report
    udif_writer_stats_t st = {0};
    rc = udif_writer_finish(w, &st);
    if (stats)
        *stats = st;
    if (rc) {
        copy_errmsg(err, errcap, "finish", name, rc);
        return rc;
    }
    // Read what was written back through the verifier: the decoded bytes
    // must be the ones read (whole sectors: a tail is zero-padded).
    source_t *out = source_host(dest, NULL);
    udif_writer_stats_t vs;
    char msg[200] = {0};
    rc = out ? udif_verify(out, &vs, msg, sizeof msg) : -EIO;
    source_release(out);
    uint32_t want = codec_crc32_zeros(crc, st.sectors * UDIF_SECTOR_SIZE - total);
    if (rc == 0 && (vs.crc != st.crc || vs.crc != want))
        rc = -EILSEQ, snprintf(msg, sizeof msg, "decoded checksum %08x, the source's is %08x", vs.crc, want);
    if (rc) {
        snprintf(err, errcap, "'%s' did not verify: %s", dest, msg);
        remove(dest);
    }
    return rc;
}

int udif_verify(source_t *data, udif_writer_stats_t *stats, char *err, size_t errcap) {
#define FAIL(rc_, ...)                                                                                                 \
    do {                                                                                                               \
        if (err && errcap)                                                                                             \
            snprintf(err, errcap, __VA_ARGS__);                                                                        \
        rc = (rc_);                                                                                                    \
        goto out;                                                                                                      \
    } while (0)
    int rc = 0;
    uint8_t *in = NULL, *outb = NULL;
    read_window_t win = {.src = data};
    udif_map_t *map = NULL;
    udif_writer_stats_t st = {0};
    size_t in_cap = 0, out_cap = 0;
    uint64_t size = data ? source_size(data) : 0;
    udif_trailer_t tr;
    const char *why = NULL;
    int lrc = udif_load(data, &tr, NULL, NULL, &map, &why);
    // Out of memory and an unreadable block map keep their codes; any other
    // flaw is an image that is not (usable) UDIF.
    if (lrc != 0)
        FAIL(lrc == -ENOMEM || lrc == -EIO ? lrc : -EINVAL, "%s", why ? why : UDIF_NO_TRAILER);
    if (tr.data_fork_offset > size || tr.data_fork_length > size - tr.data_fork_offset)
        FAIL(-EINVAL, "the data fork lies outside the file");
    win.end = tr.data_fork_offset + tr.data_fork_length;
    win.buf = malloc(UDIF_VERIFY_WINDOW);
    if (!win.buf)
        FAIL(-ENOMEM, "out of memory");

    // The data fork's CRC, streamed.
    if (tr.checksum_type == UDIF_CHECKSUM_CRC32) {
        uint32_t crc = 0;
        for (uint64_t at = 0; at < tr.data_fork_length;) {
            size_t n =
                tr.data_fork_length - at < UDIF_VERIFY_WINDOW ? (size_t)(tr.data_fork_length - at) : UDIF_VERIFY_WINDOW;
            if (source_read_exact(data, tr.data_fork_offset + at, win.buf, n) != 0)
                FAIL(-EIO, "cannot read the data fork at %llu", (unsigned long long)at);
            crc = codec_crc32(crc, win.buf, n);
            at += n;
        }
        if (crc != tr.checksum)
            FAIL(-EILSEQ, "data fork checksum %08x, the trailer says %08x", crc, tr.checksum);
    }

    for (size_t t = 0; t < map->n_tables; t++) {
        const udif_table_t *tbl = &map->tables[t];
        uint32_t crc = 0;
        udif_iter_t it;
        udif_iter_init(&it, &tr, map, t);
        for (int step; (step = udif_iter_next(&it)) != 0;) {
            const udif_chunk_t *c = it.chunk;
            uint64_t bytes = c->count * UDIF_SECTOR_SIZE;
            st.extents++;
            if (c->type == UDIF_CHUNK_ZERO || c->type == UDIF_CHUNK_IGNORE) {
                st.zero_bytes += bytes;
                if (c->type == UDIF_CHUNK_ZERO)
                    crc = codec_crc32_zeros(crc, bytes);
                continue;
            }
            if (bytes > (256u << 20) || c->length > (256u << 20))
                FAIL(-EFBIG, "chunk at sector %llu is too large to verify",
                     (unsigned long long)(tbl->base_sector + c->sector));
            if (step < 0)
                FAIL(-EINVAL, "chunk at sector %llu lies outside the image or the data fork",
                     (unsigned long long)(tbl->base_sector + c->sector));
            uint64_t in_off = it.in_off;
            if (c->length > in_cap) {
                free(in);
                in_cap = (size_t)c->length;
                in = malloc(in_cap ? in_cap : 1);
            }
            if (bytes > out_cap) {
                free(outb);
                out_cap = (size_t)bytes;
                outb = malloc(out_cap ? out_cap : 1);
            }
            if (!in || !outb)
                FAIL(-ENOMEM, "out of memory");
            if (window_read(&win, in_off, in, (size_t)c->length) != 0)
                FAIL(-EIO, "cannot read the chunk at sector %llu", (unsigned long long)(tbl->base_sector + c->sector));
            int drc = udif_decode_chunk(c, in, (size_t)c->length, outb, (size_t)bytes);
            if (drc != 0)
                FAIL(drc == -ENOTSUP ? -ENOTSUP : -EILSEQ, "chunk at sector %llu (type %#x) does not decode",
                     (unsigned long long)(tbl->base_sector + c->sector), c->type);
            crc = codec_crc32(crc, outb, (size_t)bytes);
        }
        if (tbl->checksum_type == UDIF_CHECKSUM_CRC32 && crc != tbl->checksum)
            FAIL(-EILSEQ, "block table '%s': checksum %08x, the table says %08x", tbl->name, crc, tbl->checksum);
        if (map->n_tables == 1)
            st.crc = crc;
    }
    st.sectors = tr.sectors;
    st.bytes_in = tr.sectors * UDIF_SECTOR_SIZE;
    st.stored_bytes = size;
out:
    if (stats)
        *stats = st;
    udif_map_free(map);
    free(in);
    free(outb);
    free(win.buf);
    return rc;
#undef FAIL
}

// --- Info -----------------------------------------------------------------------

int udif_info(source_t *data, udif_info_t *out) {
    if (!data || !out)
        return -EINVAL;
    memset(out, 0, sizeof(*out));
    udif_trailer_t tr;
    udif_map_t *map = NULL;
    char *xml = NULL;
    size_t xl = 0;
    int rc = udif_load(data, &tr, &xml, &xl, &map, NULL);
    if (!rc) {
        out->sectors = tr.sectors;
        out->byte_length = tr.sectors * UDIF_SECTOR_SIZE;
        out->data_fork_bytes = tr.data_fork_length;
        out->tables = (uint32_t)map->n_tables;
        char v[64];
        out->is_gs_profile = udif_plist_value(xml, xl, "gs-profile", v, sizeof(v));
        if (udif_plist_value(xml, xl, "gs-byte-length", v, sizeof(v))) {
            uint64_t n = strtoull(v, NULL, 10);
            if (n && n <= out->byte_length)
                out->byte_length = n;
        }
        udif_plist_value(xml, xl, "gs-source", out->source_name, sizeof(out->source_name));
        udif_plist_value(xml, xl, "gs-origin", out->origin, sizeof(out->origin));
        udif_iter_t it;
        udif_iter_init(&it, &tr, map, UDIF_ALL_TABLES);
        while (udif_iter_next(&it) != 0) {
            const udif_chunk_t *c = it.chunk;
            out->extents++;
            uint64_t bytes = c->count * UDIF_SECTOR_SIZE;
            if (c->type == UDIF_CHUNK_ZERO || c->type == UDIF_CHUNK_IGNORE)
                out->zero_bytes += bytes;
            else if (c->type != UDIF_CHUNK_RAW && bytes > out->max_chunk_bytes)
                out->max_chunk_bytes = bytes;
        }
        if (map->n_tables == 1)
            out->crc = map->tables[0].checksum;
    }
    udif_map_free(map);
    free(xml);
    return rc;
}
