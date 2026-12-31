# Integration test: the LaserWriter 3.1 driver (System 3.2) prints
#
# The oldest driver at hand, from the System 3.2 "Printer Installation" floppy
# on a Plus.  It is not like the later ones (appletalk-print and its -71, -lw8
# rows): it installs its dictionary for good (exitserver), reads the printer's
# font list one flushed line per PAP message, up to one of "*", and sends
# bitmaps -- the icons of the Finder's catalog -- as hex read from
# (%stdin)(r) file.
#
# GATED ON THE INTERPRETER, like the other print rows: a PLATEN=0 binary has
# no bridge, so the row logs a skip and passes.  To run it for real:
#
#   make -C tests/integration test-appletalk-print-32 PLATEN=1
#
# The PDF lands in the results directory (--print-dir).

TEST_NAME := LaserWriter 3.1 print (platen)
TEST_DESC := Plus + System 3.2 "Printer Installation" -> Chooser -> LaserWriter -> Print Catalog -> a one-page PDF.

TEST_ROM := roms/plus-v3-4d1f8172.rom

# The Chooser wants an unlocked startup disk: a copy of the floppy.
TEST_SETUP := cp "$(TEST_DATA)/systems/SSW-3.2-400K/Printer Installation v1.1.image" "$(TEST_TMPDIR)/printer.image"

TEST_ARGS := model=plus ram=4096 --print-dir=$(TEST_RESULTS_DIR) --var FLOPPY=$(TEST_TMPDIR)/printer.image

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
