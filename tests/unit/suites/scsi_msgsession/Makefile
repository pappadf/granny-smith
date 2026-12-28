# scsi_msgsession.c — the MESSAGE OUT/IN conversation MESH and the 53C8xx
# SCRIPTS engine both need.
#
# Pure logic with no emulator dependencies, so the real parser links directly.
# The only live negotiation in the whole corpus is 29 SDTR exchanges inside
# one AIX boot, so this is its direct test.
TEST_NAME := scsi_msgsession
TEST_SRCS := test.c
TEST_HARNESS := isolated
EXTRA_SRCS := ../../../../src/core/peripherals/scsi_msgsession.c
include ../../common.mk
