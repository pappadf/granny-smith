#!/bin/bash
# See ../appletalk-print-spool/spool-run.sh.
exec bash ../appletalk-print-spool/spool-run.sh appletalk-print-spool config=appletalk-inactive.json hd="$TEST_TMPDIR/hd.img"
