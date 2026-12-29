// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Byte reads of an image: a range that is not block-aligned bounces through a
// block, a range of whole blocks goes straight through, and both see the
// delta.  See Makefile.

#include "fake_disk.h"
#include "image.h"
#include "source.h"
#include "test_assert.h"
#include "value.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define DISK_BYTES (2048u * 512u) // a 1 MB hard disk

static uint8_t g_disk[DISK_BYTES];

// Byte i of the base is (i * 7) & 0xFF.
static image_t *open_disk(void) {
    for (size_t i = 0; i < sizeof g_disk; i++)
        g_disk[i] = (uint8_t)(i * 7);
    image_t *img = fake_disk_open("bytes.img", g_disk, sizeof g_disk, IMAGE_KIND_HD, true);
    ASSERT_TRUE(img != NULL);
    return img;
}

// A byte range that straddles a block boundary comes back exactly.
TEST(test_read_bytes_unaligned) {
    image_t *img = open_disk();
    uint8_t out[100];
    ASSERT_EQ_INT(0, image_read_bytes(img, 470, out, sizeof(out)));
    for (size_t i = 0; i < sizeof(out); i++)
        ASSERT_EQ_INT((uint8_t)((470 + i) * 7), out[i]);
    fake_disk_close(img);
}

// A write lands in the delta, and byte reads -- whole blocks and pieces of
// one -- and the image's byte source see it; the base is untouched.
TEST(test_reads_see_the_delta) {
    image_t *img = open_disk();
    uint8_t block[512];
    memset(block, 0xA5, sizeof block);
    ASSERT_EQ_INT(512, (int)disk_write_data(img, 3 * 512, block, sizeof block));
    uint8_t out[1024];
    ASSERT_EQ_INT(0, image_read_bytes(img, 3 * 512, out, 512));
    ASSERT_TRUE(memcmp(out, block, 512) == 0);
    ASSERT_EQ_INT(0, image_read_bytes(img, 3 * 512 - 10, out, 20)); // across the edge
    ASSERT_EQ_INT((uint8_t)((3 * 512 - 10) * 7), out[0]);
    ASSERT_EQ_INT(0xA5, out[10]);
    source_t *src = image_source(img);
    ASSERT_EQ_INT((int)DISK_BYTES, (int)source_size(src));
    ASSERT_EQ_INT(0, source_read_exact(src, 3 * 512 + 100, out, 4));
    ASSERT_EQ_INT(0xA5, out[0]);
    source_release(src);
    ASSERT_EQ_INT((uint8_t)(3 * 512 * 7), g_disk[3 * 512]);
    fake_disk_close(img);
}

// The format a drive laid down on a medium is the medium's: none on a fresh
// image, kept once set, and carried by its parameters and their value -- what
// an ejected disk and a checkpoint's description keep -- and back.  A value
// with no laid format (none was ever laid) reads as none; one out of range is
// refused.
TEST(test_laid_format_goes_with_the_medium) {
    image_t *img = open_disk();
    ASSERT_EQ_INT(-1, image_laid_format(img));
    image_set_laid_format(img, 2);
    ASSERT_EQ_INT(2, image_laid_format(img));
    image_medium_t m;
    ASSERT_TRUE(image_medium_of(img, &m));
    ASSERT_EQ_INT(2, m.laid_format);
    value_t v = image_medium_value(&m);
    image_medium_t back;
    ASSERT_TRUE(image_medium_from_value(&v, &back));
    ASSERT_EQ_INT(2, back.laid_format);
    image_medium_clear(&back);
    value_free(&v);
    m.laid_format = -1;
    v = image_medium_value(&m);
    ASSERT_TRUE(image_medium_from_value(&v, &back));
    ASSERT_EQ_INT(-1, back.laid_format);
    image_medium_clear(&back);
    value_free(&v);
    // The wrapper's parameters, with a CD's and a whole disk's own.
    m.wrap = (image_wrap_params_t){
        .kind = 3, .cd = true, .volume_blocks = 900, .n_parts = 2, .parts = {{100, 300}, {0x1F0, 400}}
    };
    v = image_medium_value(&m);
    ASSERT_TRUE(image_medium_from_value(&v, &back));
    ASSERT_TRUE(memcmp(&back.wrap, &m.wrap, sizeof m.wrap) == 0);
    image_medium_clear(&back);
    value_free(&v);
    m.wrap = (image_wrap_params_t){0};
    m.laid_format = 999;
    v = image_medium_value(&m);
    ASSERT_TRUE(!image_medium_from_value(&v, &back));
    value_free(&v);
    image_medium_clear(&m);
    fake_disk_close(img);
}

int main(void) {
    RUN(test_read_bytes_unaligned);
    RUN(test_reads_see_the_delta);
    RUN(test_laid_format_goes_with_the_medium);
    fprintf(stderr, "image: all tests passed\n");
    return 0;
}
