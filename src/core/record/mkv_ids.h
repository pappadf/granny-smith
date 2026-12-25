// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mkv_ids.h
// Matroska element IDs (RFC 9559 §5.1; EBML's own, RFC 8794), for the
// recorder's muxer (mkv_mux.c) and reader (mkv_read.c): one list, so the
// two cannot drift.

#pragma once

#ifndef MKV_IDS_H
#define MKV_IDS_H

#define ID_EBML               0x1A45DFA3u
#define ID_EBML_VERSION       0x4286u
#define ID_EBML_READ_VERSION  0x42F7u
#define ID_EBML_MAX_ID_LEN    0x42F2u
#define ID_EBML_MAX_SIZE_LEN  0x42F3u
#define ID_DOCTYPE            0x4282u
#define ID_DOCTYPE_VERSION    0x4287u
#define ID_DOCTYPE_READ_VER   0x4285u
#define ID_VOID               0xECu
#define ID_SEGMENT            0x18538067u
#define ID_SEEKHEAD           0x114D9B74u
#define ID_SEEK               0x4DBBu
#define ID_SEEK_ID            0x53ABu
#define ID_SEEK_POSITION      0x53ACu
#define ID_INFO               0x1549A966u
#define ID_TIMESTAMP_SCALE    0x2AD7B1u
#define ID_MUXING_APP         0x4D80u
#define ID_WRITING_APP        0x5741u
#define ID_DURATION           0x4489u
#define ID_TRACKS             0x1654AE6Bu
#define ID_TRACK_ENTRY        0xAEu
#define ID_TRACK_NUMBER       0xD7u
#define ID_TRACK_UID          0x73C5u
#define ID_TRACK_TYPE         0x83u
#define ID_FLAG_LACING        0x9Cu
#define ID_CODEC_ID           0x86u
#define ID_CODEC_PRIVATE      0x63A2u
#define ID_DEFAULT_DURATION   0x23E383u
#define ID_VIDEO              0xE0u
#define ID_PIXEL_WIDTH        0xB0u
#define ID_PIXEL_HEIGHT       0xBAu
#define ID_DISPLAY_WIDTH      0x54B0u
#define ID_DISPLAY_HEIGHT     0x54BAu
#define ID_AUDIO              0xE1u
#define ID_SAMPLING_FREQUENCY 0xB5u
#define ID_CHANNELS           0x9Fu
#define ID_BIT_DEPTH          0x6264u
#define ID_CLUSTER            0x1F43B675u
#define ID_CLUSTER_TIMESTAMP  0xE7u
#define ID_SIMPLE_BLOCK       0xA3u
#define ID_CUES               0x1C53BB6Bu
#define ID_CUE_POINT          0xBBu
#define ID_CUE_TIME           0xB3u
#define ID_CUE_TRACK_POS      0xB7u
#define ID_CUE_TRACK          0xF7u
#define ID_CUE_CLUSTER_POS    0xF1u
#define ID_BLOCK_GROUP        0xA0u
#define ID_BLOCK              0xA1u
#define ID_REFERENCE_BLOCK    0xFBu

#endif // MKV_IDS_H
