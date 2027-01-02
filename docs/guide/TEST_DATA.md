# Test Data Requirements

This document describes the proprietary test data required to run the full Granny Smith test suite, and how contributors can obtain or provide their own copies.

## 1. Overview

Granny Smith is a Macintosh emulator. To fully test the emulation, we need:

1. **ROM Images** - The Macintosh firmware
2. **System Software** - Apple's operating system disk images
3. **Application Software** - Test applications (optional)

These files are copyrighted and cannot be redistributed with this open source project.

## 2. Test Coverage Without Proprietary Data

Even without proprietary test data, you can still:

- ✅ Build the emulator (`make`)
- ✅ Run CPU instruction unit tests (`make -C tests/unit run`)

The CPU tests use open corpora included as submodules:
[ProcessorTests](https://github.com/SingleStepTests/ProcessorTests) in
`third-party/single-step-tests/`, and the `third-party/m68k-test/` and
`third-party/powerpc-test/` suites.

---

## 3. Required Files

Everything below lives under `tests/data/`, which is `.gitignored` and
synced from the private `gs-test-data` repository by
`scripts/fetch-test-data.sh`. The sections below describe the kinds of
media and the main files; they are **not a complete inventory**. The
complete, current list is what the tests name: `scripts/test-matrix.py
--tests` prints the per-test media mapping.

Large images are stored compressed as `<name>.7z` (for example
`system_7_6_170mb_24ac.img.7z`) and unpacked by the fetch script, so the
tests see `<name>`. A contributor providing their own copies may supply
either form; the `.7z` form needs `7z` installed.

### 3.1 ROM images (`tests/data/roms/`)

The table lists the main ROMs; the directory holds more (`scripts/test-matrix.py
--tests` names every one a test uses).

Machine ROMs. Filenames are readable labels and nothing parses them: what
a file is comes from the emulator's own identification. `rom-catalog`
(unit tier) checks that every file is recognised and that every CPU ROM's
own checksum verifies, so a damaged or unknown dump is caught rather than
silently booted. A ROM no emulated model uses yet is listed as not yet
emulated: the data may carry a ROM ahead of its model.

| File | Machines |
|---|---|
| `plus-v3-4d1f8172.rom` | Macintosh Plus |
| `iix-iicx-se30-97221136.rom` | Universal: SE/30, IIx, IIcx |
| `iici-368cadfe.rom` | IIci |
| `iisi-36b7fb6c.rom` | IIsi |
| `iifx-4147dd77.rom` | IIfx |
| `q700-q900-420dbff3.rom` | Quadra 700 and 900 |
| `q950-3dc27823.rom` | Quadra 950 |
| `q840av-q660av-5bf10fd1.rom` | Quadra 840AV, Centris 660AV |
| `pm6100-pm7100-pm8100-9feb69b3.rom` | Power Macintosh 6100/7100/8100 |
| `pm7500-pm8500-pm9500-96cd923d.rom` | Power Macintosh 7500/8500/9500 (v1 ROM) |
| `ans500-ans700-962f6c13.rom` | Apple Network Server 500/700 (Open Firmware 1.1.22) |
| `ans500-ans700-of1.1.20.1-962f6c13-c60da96de537f08a.rom` | Apple Network Server (Open Firmware 1.1.20.1) |
| `ans500-ans700-2.26nt-962f6c13-50348b3d0126096b.rom` | Apple Network Server (Open Firmware 2.26NT) |
| `ans500-ans700-2.26b6-9630c68b-a71fb907dd180b8a.rom` | Apple Network Server (Open Firmware 2.26B6) |
| `ans500-ans700-proto20-49b2be8f.rom` | Apple Network Server (2.0 prototype, Mac OS) |
| `pmg3dt-pmg3mt-78f57389.rom` | Power Macintosh G3 desktop / mini tower, Rev C ROM (`$77D.45F2`, Open Firmware 2.4) |
| `pmg3dt-pmg3mt-reva-79d68d63.rom` | Power Macintosh G3, Rev A ROM (`$77D.40F2`, Open Firmware 2.0f1) |
| `lisa2-revh-098917b2.rom` | Lisa 2 (rev H) |
| `macxl-3a-094c82f0.rom` | Macintosh XL |

NuBus **declaration ROMs** (`*.vrom`) live beside them — the 8•24 (JMFB),
8•24 GC, 24AC and the SE/30 built-in video — along with PCI **expansion
ROMs** (`*.prom`, the mach64 GX and the Rage 128 GL). Cards can also run on the
runtime-generated generic GS vROM instead; `iicx-gsvrom` covers that path.
`roms/refused/` holds expansion ROMs the core must recognise and *refuse*
(the Rage 128 Pro ROMs, a PC VGA BIOS) — kept out of the flat directory
whose every file `rom-catalog` requires recognised.

### 3.2 Prepared hard-disk images (`tests/data/systems/`)

These are the workhorses: full installs that boot on any supported
machine, so a test can pick its host freely. Naming grammar:
`system_<ver>_<size>_<trait>[_<trait>…].img` (`.dmg` when stored as a UDIF).

| File | Contents |
|---|---|
| `system_6_0_8_20mb_8_24gc.img` | System 6.0.8, 20 MB ST225N geometry, 8•24 GC support + AppleShare + 32-Bit QD |
| `system_7_1_20mb_24ac_cd_32bit.img` | System 7.1, 20 MB, 24AC drivers, CD-ROM support, 32-bit enabled |
| `system_7_1_20mb_24ac_cd_32bit_gc.img` | as above plus 8•24 GC support |
| `system_7_5_0_77mb_mode32_24ac.img` | System 7.5.0, 77 MB, MODE32 + 24AC drivers |
| `system_7_5_0_77mb_mode32_24ac_linked.img` | the same with program linking on: Macintosh Name `gs75`, Program Linking started, `<Guest>` allowed to link (`aevt-*`) |
| `system_7_6_170mb_24ac.img` | Mac OS 7.6, 170 MB HD160SC, minimum system + 24AC drivers |
| `system_7_6_170mb_24ac_qd3d.dmg` | a UDIF (`files.convert`), opened as-is: as above plus QuickDraw 3D 1.6 and the QuickDraw 3D Accelerator Card's driver and RAVE plug-in; a `QD3D Lab` folder holds alternate QD3D builds, MacsBug, RAVE tools and test apps (`tnt-qd3d`) |
| `system_7_1_77mb_av.img` | System 7.1 + System Enabler 088, 77 MB, full AV install (A•ROSE, PlainTalk, QuickTime) on built-in CIVIC video |
| `system_7_1_20mb_24ac_cd_32bit_penguin_sarge.dmg` | ULMO (xz) UDIF: `system_7_1_20mb_24ac_cd_32bit.img` plus Penguin 19 and Debian sarge's Linux 2.2.25 kernel in `:Linux:`, with Penguin's saved settings in `Startup Items`, so the machine boots Linux unattended (hold Command to stay in Mac OS); pairs with `debian_3_1_512mb_iici.dmg` at SCSI ID 1 (`iici-debian-sarge`) |
| `system_7_1_20mb_24ac_cd_32bit_penguin_bookworm.dmg` | the same with Linux 6.1 and its initrd (Penguin's SIZE raised to 40 MB); pairs with `debian_12_2gb_q950_xfce.dmg` (`q950-debian-bookworm`) |

Trait tokens in prepared-image names describe what is installed; the common
ones are `mode32`, `24ac`, `8_24gc` (also `gc`), `32bit`, `bare` (nothing
beyond the System), `plus`, `minimal`, `enabler040`/`enabler065`, **`linked` — program linking started and open to guests**, **`cd` — CD-ROM driver support installed in the
System Folder** (not "cdev"), and **`av` — a Quadra 840AV /
Centris 660AV install carrying System Enabler 088**, which the AV machines
cannot boot without (its `gbly` gates on machine IDs 72 and 54, so a stock
volume will not start them at all), and **`qd3d` — QuickDraw 3D and the
QuickDraw 3D Accelerator Card software installed**, and **`penguin_<distro>` — Penguin 19
and a Linux kernel in `:Linux:`, set to auto-boot the named Debian disk**.

The Debian disks themselves follow the same `<os>_<ver>_<size>_<traits>`
shape: `debian_3_1_512mb_iici.dmg` (sarge, ext2, IIci with an 8•24) and
`debian_12_2gb_q950_xfce.dmg` (Debian 12-era m68k with XFCE, ext4, Quadra 950),
each an Apple partition map whose second partition is the root filesystem.

## 4. Data revision pinning

Goldens are byte-exact, so a test only means something against the media it was
captured from. `tests/data` is a copy of the private `gs-test-data` repo, so
that repo's **commit hash is the data's identity** — there is no separate
manifest to maintain.

| Artifact | Role |
|---|---|
| `tests/data-version` | Tracked here. The gs-test-data revision this checkout's tests are tuned against. |
| `tests/data/.gs-test-data-marker` | Written by the fetch. Its `# Commit:` line records the revision actually on disk. |

```bash
./scripts/fetch-test-data.sh            # fetch the PINNED revision (reproducible)
./scripts/fetch-test-data.sh --update   # fetch latest AND move the pin
./scripts/fetch-test-data.sh --check    # 0 = ok, 1 = absent, 2 = wrong revision
./scripts/fetch-test-data.sh --status   # show pinned vs present
```

A plain fetch reproduces the pinned revision rather than taking whatever HEAD
happens to be. Adopting newer media is deliberate: `--update` rewrites
`tests/data-version`, so it arrives as a reviewable one-line diff next to
whatever goldens had to be recaptured for it.

`make integration-test` prints the revision in its run header: `test data:
<rev> (pinned)`, or, against a mismatched revision, `!! test data: <rev> but
tests/data-version pins <rev> -- goldens may not match this media` — so if
media does drift, the log says so instead of presenting it as a pile of
golden regressions.

If you supply your own media, none of this applies: data without the
marker's `Commit:` line gets no header line, and with no pin the header only
notes `(no pin recorded)`. Nothing fails either way.

The 7.5 and 7.6 images are consumed by rows that **skip gracefully** when
they are absent, so a checkout without them still runs green — the
coverage check reports those cells as media-gated rather than failing
(`python3 scripts/test-matrix.py --check --tier=matrix <log>`).

`hd1.zip` is **no longer used**: it was verified to be the same System
6.0.8 at the same geometry as `system_6_0_8_20mb_8_24gc.img`, whose
System Folder is a strict superset, so every consumer was re-pointed and
the suite's last `TEST_SETUP` unzip went away with it.

### 4.1 System floppies (`tests/data/systems/`)

Single-disk system images (`System_<ver>.dsk`, 400K/800K raw — exactly
409,600 or 819,200 bytes) plus the multi-disk installer sets
`SSW-2.0-400K/`, `SSW-3.2-400K/`, `SSW-4.2-800K/`, `SSW-6.08-800K/`,
`SSW-7.0-800K/`, `SSW-7.1-1.4M/`, `SSW-7.5-1.4M/`, `SSW-7.6-1.4M/`.

⚠️ **Two media labels are known to lie**, so do not trust a filename as
a system version:

| File | Claims | Actually boots |
|---|---|---|
| `System_7_1_0.dsk` | System 7.1 | a 6.0.7-class System (7.1 does not fit on 800K) |
| `SSW-7.0-800K/` boot disk | System 7.0 | a minimal 6.0.7 that *installs* 7.0 |

Deliberately unused as a result: `System_7_1_0.dsk` and the SSW-7.0 set.
Real 7.1 comes from the 1.4 M `SSW-7.1-1.4M/Disk Tools.img` or the
prepared 7.1 HD images.

### 4.2 Other media

| Path | Contents |
|---|---|
| `tests/data/apps/` | MacTest diagnostics, Marathon, MusicWorks, Norton System Info, Quake (the Voodoo2 rows), Virtual Wings on Mac OS 7.6 with QuickDraw 3D (`virtual_wings_qd3d.dmg`, a UDIF opened as-is: `tnt-qd3d`'s `qd3d-virtual-wings`) |
| `tests/data/Lisa/` | Lisa Office System 3.1, Xenix 3.0, MacWorks XL 3.0 (floppies + installed ProFile images) |
| `tests/data/aux/aux_3.0.1/` | A/UX 3.0.1 retail ISO and an installed 160 MB HD image |
| `tests/data/printjobs/` | captured PostScript print jobs for the printing rows (`appletalk-print`) |
| `tests/data/speech/` | Spoken-command WAVs for the AV speech-recognition rows (`sr-<phrase-slug>.wav`, PCM16 mono at the 24 kHz codec rate).  **Generated, not recorded** — a speech synthesizer reads a phrase and a script conditions it to the PlainTalk microphone's electrical contract; a capture from a phone carries its own AGC and cannot be levelled after the fact.  Used by `suite-av`'s `av-sr-command` and `av-sr-macro`. |

---

## 5. Directory Structure

```
tests/data/
├── roms/          machine ROMs (*.rom) + NuBus declaration ROMs (*.vrom)
├── systems/       prepared HD images, single system floppies, SSW-* sets
├── apps/          application/diagnostic media
├── Lisa/          Lisa Office System, Xenix, MacWorks XL
├── aux/           A/UX 3.0.1 installer ISO + installed HD image
├── printjobs/     captured PostScript print jobs
└── speech/        spoken-command WAVs for the AV speech-recognition rows
```

---

## 6. For Maintainers

### 6.1 Setting Up the Private Repository

The test data is stored in a private GitHub repository. To set this up:

1. **Create the private repository:**
   - Repository name: `gs-test-data`
   - Visibility: **Private**
   - Owner: Same as the main repository

2. **Structure the repository:**
   ```
   gs-test-data/
   ├── roms/
   │   └── plus-v3-4d1f8172.rom
   ├── systems/
   │   ├── System_6_0_5.dsk
   │   └── ...
   └── apps/
       └── ...
   ```

3. **Create a Fine-Grained Personal Access Token:**
   - Go to: GitHub → Settings → Developer settings → Personal access tokens → Fine-grained tokens
   - Token name: `gs-test-data-read`
   - Expiration: Choose appropriate (max 1 year, set calendar reminder to rotate)
   - Repository access: Select **Only select repositories** → `gs-test-data`
   - Permissions: Repository permissions → Contents: **Read-only**
   - Generate and copy the token immediately

4. **Configure the public repository secret:**
   - Go to your public repository → Settings → Secrets and variables → Actions
   - Create new repository secret:
     - Name: `GS_TEST_DATA_TOKEN`
     - Value: (paste the token)

5. **Configure Codespaces secrets (for your personal Codespaces):**
   - Go to: GitHub → Settings (your user settings) → Codespaces → Secrets
   - Add new secret:
     - Name: `GS_TEST_DATA_TOKEN`
     - Value: (paste the token)
     - Repository access: Select your public repository

### 6.2 Token Rotation

Fine-grained tokens expire. Set a calendar reminder to rotate before expiration:

1. Generate new token (same permissions)
2. Update the repository secret
3. Update your Codespaces secret
4. Delete the old token

---

## 7. Security Considerations

The `fetch-test-data.sh` script is designed to prevent token leakage:

- Token is never passed as a command-line argument
- Token is never printed to stdout/stderr
- Git credential helper is used to pass token securely
- `GIT_TERMINAL_PROMPT=0` prevents interactive prompts

**Never:**
- Commit tokens to any repository
- Print tokens in CI logs
- Share tokens in issues or PRs

---

## 8. Troubleshooting

### 8.1 "Test data not available" error

This means the `tests/data/` directory doesn't have the required files.

**If you're a maintainer:**
```bash
# Check if your token is set (shows length, not value)
if [ -n "$GS_TEST_DATA_TOKEN" ]; then 
  echo "Token is set (length: ${#GS_TEST_DATA_TOKEN})"
else 
  echo "Token is NOT set"
fi

# Try fetching manually
./scripts/fetch-test-data.sh --status
./scripts/fetch-test-data.sh
```

**If you're a contributor:**
You need to provide your own test data or run only the CPU unit tests.

### 8.2 "Permission denied" when fetching

Your token may have expired or lack the required permissions. Generate a new token with `contents:read` access to the private repository.

### 8.3 Tests fail with "missing file" errors

Check that all required files are present:
```bash
ls -la tests/data/roms/
ls -la tests/data/systems/
```

The most commonly needed file is `tests/data/roms/plus-v3-4d1f8172.rom` and `tests/data/systems/System_6_0_5.dsk`.
