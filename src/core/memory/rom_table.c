// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// rom_table.c
// Every CPU ROM Granny Smith knows about, keyed by content id (rom.h): its
// name, size and checksum exceptions.  Which models a ROM boots is not here:
// each machine profile names the ROMs it boots (hw_profile_t.roms), so a ROM
// no profile names is a real ROM for a machine that is not emulated, which
// rom.identify reports as recognised but not supported.  Adding a machine
// model adds nothing here unless its ROM is new.
//
// Rows come from images we hold and have verified, from a published list of
// ROM checksum fields, or from published checksum values alone; the row
// names are ours.  Canonical fixture filenames are not a core concern.

#include "common.h"
#include "rom.h"

#include <stddef.h>

// === The table ============================================================
//
// {family_name, id, rom_size, checksum_span, flags, variant}
// variant: set on every ROM that shares an emulated model with another ROM;
// kept short, since it is shown in a menu as "<model> (<variant>)".
// Within each kind: rows verified from images first, then rows from the
// published list, then rows known from checksum values alone.

const rom_info_t rom_table[] = {
    // --- Mac 68k: the header sum at offset 0 ---
    // verified from images
    {"Macintosh-512k ROM", "28ba4e50", 64 * 1024, 0, 0, "Rev 2"},
    {"Macintosh-128k ROM", "28ba61ce", 64 * 1024, 0, 0, "Rev 1"},
    {"Macintosh Plus (Rev 2, Lonely Heifers)", "4d1eeae1", 128 * 1024, 0, 0, "Rev 2"},
    {"Macintosh Plus (Rev 1, Lonely Hearts)", "4d1eeee1", 128 * 1024, 0, 0, "Rev 1"},
    {"Macintosh Plus (Rev 3, Loud Harmonicas)", "4d1f8172", 128 * 1024, 0, 0, "Rev 3"},
    {"PowerBook 100 ROM", "96645f9c", 256 * 1024, 0, 0},
    {"Mac Portable ROM", "96ca3846", 256 * 1024, 0, 0},
    // The same bytes in the IIx, IIcx, SE/30 and Macintosh II FDHD.
    {"Universal IIx/IIcx/SE/30 ROM", "97221136", 256 * 1024, 0, 0},
    // The Macintosh II's 256 KB 800K ROMs, both revisions (with the AMU or the
    // optional MC68851).
    {"MacII (800k v2) ROM", "9779d2c4", 256 * 1024, 0, 0, "v2"},
    {"MacII (800k v1) ROM", "97851db6", 256 * 1024, 0, 0, "v1"},
    {"Mac SE ROM", "b2e362a8", 256 * 1024, 0, 0},
    {"Mac SE FDHD ROM", "b306e171", 256 * 1024, 0, 0},
    {"Classic II ROM", "3193670e", 512 * 1024, 0, 0},
    {"Mac LC ROM", "350eacf0", 512 * 1024, 0, 0},
    {"Mac LCII ROM", "35c28f5f", 512 * 1024, 0, 0},
    // The IIci's and the IIsi's own 512 KB ROMs, not the universal ROM.
    {"Macintosh IIci ROM", "368cadfe", 512 * 1024, 0, 0},
    {"Macintosh IIsi ROM", "36b7fb6c", 512 * 1024, 0, 0},
    {"Macintosh IIfx ROM", "4147dd77", 512 * 1024, 0, 0},
    // The Classic's header sum stops at 256 KB, where its built-in ROM disk starts.
    {"Macintosh Classic ROM", "a49f9914", 512 * 1024, 256 * 1024, 0},
    {"Powerbook Duo 270 ROM", "0024d346", 1024 * 1024, 0, 0},
    {"Powerbook 280&280c ROM", "015621d7", 1024 * 1024, 0, 0},
    {"Performa 580 & 588 ROM", "064dc91d", 1024 * 1024, 0, 0},
    {"Quadra 630 ROM", "06684214", 1024 * 1024, 0, 0},
    {"Quadra 950 ROM", "3dc27823", 1024 * 1024, 0, 0},
    // Also shipped in the PowerBook 140/170 (portables are not emulated).
    {"Quadra 700/900 ROM", "420dbff3", 1024 * 1024, 0, 0},
    {"MacIIvx & IIvi ROM", "4957eb49", 1024 * 1024, 0, 0},
    {"Powerbook 160 & 165c & 180 & 180c ROM", "e33b2724", 1024 * 1024, 0, 0},
    {"LCIII (older) ROM", "ec904829", 1024 * 1024, 0, 0, "early"},
    {"Mac LCIII ROM", "ecbbc41c", 1024 * 1024, 0, 0, "later"},
    {"Color Classic ROM", "ecd99dc0", 1024 * 1024, 0, 0},
    {"Powerbook 210,230,250 ROM", "ecfa989b", 1024 * 1024, 0, 0},
    {"Color Classic II & LC 550 & Performa 275,550,560 & Macintosh TV ROM", "ede66cbd", 1024 * 1024, 0, 0},
    // The MEMC ROMs: the February 1993 Centris ROM and the revision the Quadra
    // 800 and the Quadra 610/650 shipped with.
    {"Centris 610,650 ROM", "f1a6f343", 1024 * 1024, 0, 0, "early"},
    {"Quadra 610,650,800 ROM", "f1acad13", 1024 * 1024, 0, 0, "later"},
    {"Powerbook 150 ROM", "fda22562", 1024 * 1024, 0, 0},
    {"Quadra 605 ROM", "ff7439ee", 1024 * 1024, 0, 0},
    {"Powerbook 190cs ROM", "4d27039c", 2048 * 1024, 0, 0},
    {"Quadra 840AV/660AV ROM", "5bf10fd1", 2048 * 1024, 0, 0},
    {"PowerBook 520&520c&540&540c ROM", "b6909089", 2048 * 1024, 0, 0},
    // from the published checksum list
    {"Unitron Mac 512 (clone) ROM", "2882f5fa", 64 * 1024, 0, 0},
    {"Macintosh prototype (Twiggy) ROM", "2884371d", 64 * 1024, 0, 0},
    {"PowerBook 550c (Japan) ROM", "b57687a5", 2048 * 1024, 0, 0},
    // --- Old World PowerPC (4 MiB): header sum and ConfigInfo 64-bit sum ---
    // verified from images
    // Bandai Pippin: the ConfigInfo sums cover a range other than the whole image.
    {"Bandai Pippin (Kinka 1.0) ROM", "2bef21b7-0bf68e274dc0720d", 4096 * 1024, 0, ROM_F_NO_SUM64},
    {"Bandai Pippin (Kinka Dev) ROM", "2bf65931-2b807a9748e78318", 4096 * 1024, 0, ROM_F_NO_SUM64},
    // Apple Network Server 500/700 ROMs.  TRAP: they share header sums with each
    // other (three are $962F6C13) and with the Power Macintosh 9500 v2 ROM
    // (2.26B6 is $9630C68B), and the production image carries the same version
    // string as the 9500 v2 ROM.  Only the full id -- header sum plus the
    // ConfigInfo 64-bit sum -- tells them apart.  Never identify one by version.
    {"Apple Network Server 500/700 ROM (2.0 prototype, Mac OS)", "49b2be8f-5f2aeeb25507b2cb", 4096 * 1024, 0, 0,
     "2.0 proto"},
    {"Power Mac & Performa 5200,5300,6200,6300 ROM", "63abfd3f-c5421fbaff3c5a9d", 4096 * 1024, 0, 0},
    {"Power Mac 6500 ROM", "6e92fe08-c784f8035da2d93a", 4096 * 1024, 0, 0},
    {"Performa 6400 ROM", "6f5724c0-6703442013f443d8", 4096 * 1024, 0, 0},
    // One board program serves the desktop, mini tower and Server G3; the
    // revision is an image property, not a model one.
    {"Power Macintosh G3 ROM (Rev C, 077D.45F2, Open Firmware 2.4)", "78f57389-7b8375af2e19914d", 4096 * 1024, 0, 0,
     "Rev C"},
    {"Power Macintosh G3 ROM (Rev A, 077D.40F2, Open Firmware 2.0f1)", "79d68d63-32d284c61fd4f342", 4096 * 1024, 0, 0,
     "Rev A"},
    {"PowerBook 1400cs ROM", "83a21950-b470fc5d287e39c1", 4096 * 1024, 0, 0},
    {"Powerbook 2300 & PB5x0 PPC Upgrade ROM", "83c54f75-c8b9658674ebb5ba", 4096 * 1024, 0, 0},
    {"Power Mac 7300 & 7600 & 8600 & 9600 (v1) ROM", "960e4be9-949c2c56d07516b7", 4096 * 1024, 0, 0, "1997 v1"},
    {"Power Mac 8600 & 9600 (v2) ROM", "960fc647-013bb98cd4ad16c4", 4096 * 1024, 0, 0, "1997 v2"},
    {"Apple Network Server 500/700 ROM (Open Firmware 2.26NT, Windows NT)", "962f6c13-50348b3d0126096b", 4096 * 1024, 0,
     0, "Win NT"},
    {"Apple Network Server 500/700 ROM (Open Firmware 1.1.20.1)", "962f6c13-c60da96de537f08a", 4096 * 1024, 0, 0,
     "1.1.20.1"},
    {"Apple Network Server 500/700 ROM (Open Firmware 1.1.22)", "962f6c13-d540b3dd5bcf9caa", 4096 * 1024, 0, 0,
     "1.1.22"},
    // The "Boot TNT 0.1" ROM, two revisions differing only in the HWInit and
    // Mac68KROM components; the same image serves the 7200, whose Platinum board
    // it identifies itself.
    {"Power Macintosh 7500/8500/9500 ROM (v2)", "9630c68b-4db4a42fea3b53b3", 4096 * 1024, 0, 0, "v2"},
    {"Apple Network Server 500/700 ROM (Open Firmware 2.26B6)", "9630c68b-a71fb907dd180b8a", 4096 * 1024, 0, 0,
     "2.26B6"},
    {"Power Macintosh 7500/8500/9500 ROM (v1)", "96cd923d-c241cd82bf90797a", 4096 * 1024, 0, 0, "v1"},
    {"Workgroup Server 9150-120 ROM", "9b037f6f-d20052bd25d88bd6", 4096 * 1024, 0, 0},
    {"Power Macintosh 7100 ROM (newer, Boot PDM 601 1.1)", "9b7a3aad-ed510ac937721e25", 4096 * 1024, 0, 0, "v1.1"},
    {"Workgroup Server 9150-80 ROM", "9c7c98f7-e9220fe5992ffdf2", 4096 * 1024, 0, 0},
    {"Power Macintosh 6100/7100/8100 ROM", "9feb69b3-dedc602cfc3b9221", 4096 * 1024, 0, 0, "v1.0"},
    {"PowerBook G3 Wallstreet PDQ ROM", "b46ffb63-69e8e6201908f35f", 4096 * 1024, 0, 0},
    {"PowerBook G3 Wallstreet ROM", "cbb01212-833504c219032ad5", 4096 * 1024, 0, 0},
    // from the published checksum list
    {"PowerBook G3 (Kanga) ROM", "2560f229-afabd023ad5fc165", 4096 * 1024, 0, 0},
    {"PowerBook 3400c ROM", "276ec1f1-05f6c10c61a3760d", 4096 * 1024, 0, 0},
    {"Bandai Pippin (Kinka 1.2) ROM", "3e10e14c-dced07b8dfabe232", 4096 * 1024, 0, ROM_F_NO_SUM64},
    {"Bandai Pippin (Kinka 1.3) ROM", "3e6b3ee4-f1c39bbb1627982b", 4096 * 1024, 0, ROM_F_NO_SUM64},
    {"CHRP Mac OS ROM 3.3b4", "4266511f-03134cffc7c9fc7e", 4096 * 1024, 0, 0},
    {"Power Express (TriPEx) ROM", "4604518f-efbc0e0922ebe984", 4096 * 1024, 0, 0},
    {"Power Mac 4400, Motorola StarMax 4400/7220 ROM", "58f03416-5208e606711dd704", 4096 * 1024, 0, 0},
    {"TNT development ROM (A5c1)", "67a1aa96-48877909cdce7677", 4096 * 1024, 0, 0},
    {"Power Mac G3 (Beige), rev D ROM", "78e842a8-7ce12c8aef3312fe", 4096 * 1024, 0, 0},
    {"Power Mac G3 (Beige), rev B ROM", "78fdb784-e8cd35c33d1c0b0b", 4096 * 1024, 0, 0},
    {"PowerBook 1400 ROM", "838c0831-b99cdb0cd1d6e068", 4096 * 1024, 0, 0},
    // from published checksum values only
    {"Mac OS ROM file (New World System Folder image)", "3b6531e1-e18f29e5880b3862", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "3b712c0f-80b7b413a86fb9f6", 4096 * 1024, 0, 0},
    {"Old World Power Macintosh ROM (no dump held)", "852cfbdf-811cb90fcd4cac65", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "b8b2c971-3c28e7cb0cdf7247", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "b8bea8b3-1f3fed032df9277a", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "b8c832f3-68991dd330bdbf29", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "b8d0b672-8918fbc074ab83d4", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "b9eb8c3d-37ff1fc591c27899", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "c753c667-5716eaf58bd3dda1", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "c75c6aab-d9d8584aebaed648", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "c7cb0323-fd4d237a53b399ad", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "c804f7f4-c456af44bf15c59a", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "c8e1be97-d666e7791a0313b8", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "c90b6289-a63fc25ec62408b0", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "c92f71d3-f71fd99f08063d40", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "cdb5d438-c75bbac00ffa2957", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "cde9cda4-e672c2885b5af6d0", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ce144c14-aa0a81552ece4ed0", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ce1b9fd2-613a847c5a93f1f7", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ce1cf7f7-6a8d3345ced59eef", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ce1fd217-6e49bdb3f55e4583", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ce2a2a5b-64278ec15492fff5", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ce8a3b5c-f0d9214daef11693", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "d36ba902-5cba340b0eeb2a67", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "d377adb7-1051c5a4583a46b2", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "e20aa0d0-19846d88d890eafe", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "e561e1f6-fc1c89dafc8510fd", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ea00f1b7-794eda200c4ee2c9", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "eabc97ef-ead67f526c472d8b", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "eacb3ca4-8e6380cf499094b3", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ec849611-7840123158b8943c", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ec86128e-380ad7bdcaa89dc7", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ec93ab73-995426703e59abff", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ec96aeb6-5c3097a900eebbe5", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecaf0460-22cde263f891fa1b", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecb73ad5-e8bf5f2e952e87c0", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecb7c4f9-0e6d36f70dba2607", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecb8e951-618a1da98364bf3f", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecb96443-1de4e772a4c70d9e", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecbd9bd2-ec3ca440cd55c910", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecc44a65-bed3a4b747213d92", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecc53d80-2714526e8d671114", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecc53d80-3b686b2094293982", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecc53d80-5d961b568bf847ea", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecc6f29a-abd8266a6d349401", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecce15c2-e6b8f27f97a78911", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecd3453f-cdf9eb8fe542da0e", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ecef6af1-cf149c7394b8c437", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ed26a1ef-a2a603b52bf6017b", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ed7f9fc2-27ab69c9f21df9d1", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "ee6bc7d9-71ea5cd85625c3a2", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "eece7cd0-bf44006b576a9770", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "eed28047-ac8a8f4cec6d8d3b", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "fcaad843-9525d4d735b28e12", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "fd12b69e-d3df605d1d1c72c3", 4096 * 1024, 0, 0},
    {"Mac OS ROM file (New World System Folder image)", "fd86d120-465bf79ac11efadb", 4096 * 1024, 0, 0},
    // --- Lisa / Macintosh XL: the check word at $3FFE ---
    // verified from images
    // Interleaved boot ROMs, each two 8 KB byte-slice chips
    // (docs/reference/machines/lisa/lisa.md §15).
    {"Apple Lisa 2 Boot ROM (rev H)", "3f7b", 16 * 1024, 0, 0},
    {"Macintosh XL Boot ROM (\"3A\")", "d905", 16 * 1024, 0, 0},
};

const size_t rom_table_count = GS_ARRAY_LEN(rom_table);
