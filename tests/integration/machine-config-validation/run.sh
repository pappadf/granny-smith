#!/usr/bin/env bash
# machine.boot config= validation: one headless run per case, the rejection
# message matched exactly (docs/reference/object-model.md, the boot table).
set -euo pipefail

mkdir -p "$WORK_DIR"
ROMS="$TEST_DATA/roms"
IICI="$ROMS/iici-368cadfe.rom"
IIX="$ROMS/iix-iicx-se30-97221136.rom"
Q900="$ROMS/q700-q900-420dbff3.rom"
TNT="$ROMS/pm7500-pm8500-pm9500-96cd923d.rom"
G3="$ROMS/pmg3dt-pmg3mt-78f57389.rom"
ANS="$ROMS/ans500-ans700-962f6c13.rom"
LISA="$ROMS/lisa2-revh-098917b2.rom"
PLUS="$ROMS/plus-v3-4d1f8172.rom"

fail=0
n=0

# boot_case <name> <model> <rom> <config JSON> <expected message | OK>
boot_case() {
    local name=$1 model=$2 rom=$3 config=$4 want=$5
    local script="$WORK_DIR/$name.lua" out="$WORK_DIR/$name.out"
    local escaped=${config//\\/\\\\}
    escaped=${escaped//\"/\\\"}
    printf 'machine.boot{model = "%s", rom = "%s", config = "%s"}\necho(F"BOOTED ${machine.id}")\nquit()\n' \
        "$model" "$rom" "$escaped" > "$script"
    "$HEADLESS_BIN" rom="$IICI" script="$script" --speed=turbo > "$out" 2>&1 || true
    n=$((n + 1))
    if [ "$want" = OK ]; then
        if grep -q "^BOOTED $model\$" "$out"; then return; fi
        echo "FAIL: $name: expected the boot to succeed"
    else
        if grep -qF "machine.boot: $want" "$out" && ! grep -q '^BOOTED' "$out"; then return; fi
        echo "FAIL: $name: expected \"$want\""
    fi
    sed -n '/running/,$p' "$out" | head -5
    fail=1
}

# The document as JSON, and the core's parser.
boot_case json iici "$IICI" '{"storage": [}' 'config: JSON: expected a value at offset 13'
boot_case key iici "$IICI" '{"bogus": 1}' "config: unknown member 'bogus'"
boot_case model iici "$IICI" '{"model": "iix"}' "model= and config's model disagree"

# V1: option values, and only the model's options.
boot_case v1-value iici "$IICI" '{"options":{"memory":"12345"}}' \
    'options.memory: "12345" is not one of the model'"'"'s memory sizes'
boot_case v1-option iici "$IICI" '{"options":{"bogus":"x"}}' "options: model 'iici' has no option 'bogus'"

# V2: a floppy position, named by its drive's path, takes its own drive types.
boot_case v2 iici "$IICI" '{"floppies":{"machine.floppy.drive[0]":"800k"}}' \
    'floppies["machine.floppy.drive[0]"]: "800k" is not a drive type this position takes'
boot_case v2-path iici "$IICI" '{"floppies":{"fd0":"hd"}}' "floppies: model 'iici' has no floppy drive 'fd0'"

# V3: a bay the model has (by its canonical path), a unit its bus has, one
# ID space across connectors, a device type the bus takes.  A device named by
# a bus id and a unit is a document of the old form.
boot_case v3-bay iici "$IICI" '{"storage":[{"bay":"machine.scsi.bus.device[nope]","type":"hd"}]}' \
    "storage[0]: model 'iici' has no bay 'machine.scsi.bus.device[nope]'"
boot_case v3-bus iici "$IICI" '{"storage":[{"bus":"scsi","unit":0,"type":"hd"}]}' \
    "storage[]: unknown member 'bus'"
boot_case v3-unit iici "$IICI" '{"storage":[{"bay":"machine.scsi.bus.device[7]","type":"hd"}]}' \
    'storage[0]: "SCSI" has no unit 7'
boot_case v3-shared q900 "$Q900" \
    '{"storage":[{"bay":"machine.scsi[0].bus.device[1]","type":"hd"},{"bay":"machine.scsi[1].bus.device[1]","type":"hd"}]}' \
    'storage[1]: ID 1 · External on "External SCSI" is already used on "Internal SCSI" (shared ID space)'
boot_case v3-type lisa "$LISA" '{"storage":[{"bay":"machine.disk","type":"cd"}]}' \
    'storage[0]: "ProFile port" takes no CD-ROM drive'
# ...and a SCSI CD-ROM drive may name a drive model the catalogue has; nothing
# else has a model.
boot_case v3-cd-model iici "$IICI" '{"storage":[{"bay":"machine.scsi.bus.device[3]","type":"cd","model":"nope"}]}' \
    "storage[0]: no CD-ROM drive model 'nope'"
boot_case v3-hd-model iici "$IICI" \
    '{"storage":[{"bay":"machine.scsi.bus.device[0]","type":"hd","model":"applecd600i"}]}' \
    'storage[0]: only a CD-ROM drive on a SCSI bus has a model'

# V4: a slot the model has, a card that fits it, one card per slot.
boot_case v4-slot iici "$IICI" '{"cards":[{"slot":"nubus_9","card":"mdc_8_24"}]}' \
    "cards[0]: model 'iici' has no slot 'nubus_9'"
boot_case v4-twice iici "$IICI" \
    '{"cards":[{"slot":"nubus_c","card":"mdc_8_24"},{"slot":"nubus_c","card":"824gc"}]}' \
    'cards[1]: "NuBus slot 4" is already occupied'
boot_case v4-fit pm7500 "$TNT" '{"cards":[{"slot":"pci_1","card":"mdc_8_24"}]}' \
    'cards[0]: "Macintosh Display Card 8•24" does not fit "PCI slot A1"'
boot_case v4-card iici "$IICI" '{"cards":[{"slot":"nubus_c","card":"nope"}]}' "cards[0]: no card 'nope'"

# V5: a declared card option takes its declared values.
boot_case v5 pm7500 "$TNT" '{"cards":[{"slot":"pci_1","card":"mach64_gx","options":{"vram":"3m"}}]}' \
    'cards[0].options.vram: "3m" is not one of the card'"'"'s values'

# V7: display devices of this configuration, their monitors and modes, and
# one connected monitor.
boot_case v7-two iici "$IICI" \
    '{"cards":[{"slot":"nubus_c","card":"mdc_8_24"}],"displays":{"builtin":{"monitor":"13in_rgb"},"nubus_c":{"monitor":"13in_rgb"}}}' \
    'displays: 2 monitors connected; this build supports 1'
boot_case v7-monitor iici "$IICI" '{"displays":{"builtin":{"monitor":"21in_rgb"}}}' \
    'displays.builtin: monitor "21in_rgb" is not one this device takes'
boot_case v7-device iici "$IICI" '{"displays":{"nubus_d":{"monitor":"13in_rgb"}}}' \
    'displays: "nubus_d" is not a display device of this configuration'
boot_case v7-mode iici "$IICI" \
    '{"cards":[{"slot":"nubus_c","card":"mdc_8_24"}],"displays":{"nubus_c":{"monitor":"13in_rgb","mode":"1152x870x8"}}}' \
    'displays.nubus_c: mode "1152x870x8" is not one of'
boot_case v7-builtin-mode iici "$IICI" '{"displays":{"builtin":{"monitor":"13in_rgb","mode":"640x480x8"}}}' OK
# A socketed Cirrus 54M30 takes a VGA monitor, moved off the built-in video.
boot_case v7-pci-vga pm8500 "$TNT" \
    '{"cards":[{"slot":"pci_3","card":"cirrus_54m30"}],"displays":{"pci_3":{"monitor":"vga"}}}' OK
# A PCI display card takes the monitors its kind lists, and nothing else.
boot_case v7-pci-monitor pm9500 "$TNT" \
    '{"cards":[{"slot":"pci_1","card":"mach64_gx"}],"displays":{"pci_1":{"monitor":"vga"}}}' \
    'displays.pci_1: monitor "vga" is not one this device takes'
boot_case v7-builtin-depth iici "$IICI" '{"displays":{"builtin":{"monitor":"13in_rgb","mode":"640x480x16"}}}' \
    'displays.builtin: mode "640x480x16" is not one of the built-in video'"'"'s modes on that monitor'

# V9: the startup device is in storage, on a bus the startup record can name.
boot_case v9-absent iici "$IICI" '{"startup":{"bay":"machine.scsi.bus.device[5]"}}' \
    'startup: no device in bay machine.scsi.bus.device[5] in storage'
boot_case v9-bus ans500 "$ANS" \
    '{"storage":[{"bay":"machine.board.pci_bridge[0].scsi[1].bus.device[4]","type":"hd"}],"startup":{"bay":"machine.board.pci_bridge[0].scsi[1].bus.device[4]"}}' \
    'startup: ID 4 · Front bay 4 on "Internal SCSI bus 1" — this machine'"'"'s startup record cannot name that bus'
# A model with no startup-device record (the Plus boots the highest SCSI ID)
# ignores the member rather than refusing a saved document that names one.
boot_case v9-none plus "$PLUS" '{"startup":{"bay":"machine.scsi.bus.device[0]"}}' OK

# V10: Open Firmware variables the model's NVRAM has, values they take.
boot_case v10-model iici "$IICI" '{"nvram":{"auto-boot?":"true"}}' \
    "nvram: model 'iici' has no Open Firmware NVRAM a configuration can set"
boot_case v10-name pmg3dt "$G3" '{"nvram":{"bogus-var":"1"}}' 'nvram.bogus-var: no such Open Firmware variable'
boot_case v10-value pmg3dt "$G3" '{"nvram":{"auto-boot?":"maybe"}}' 'nvram.auto-boot?: a boolean takes true or false'

# The valid twins.
boot_case ok-card iici "$IICI" \
    '{"cards":[{"slot":"nubus_c","card":"mdc_8_24"}],"displays":{"nubus_c":{"monitor":"13in_rgb","mode":"640x480x8"}}}' OK
boot_case ok-shared q900 "$Q900" \
    '{"storage":[{"bay":"machine.scsi[0].bus.device[1]","type":"hd"},{"bay":"machine.scsi[1].bus.device[2]","type":"hd"}],"startup":null}' OK
boot_case ok-empty iici "$IICI" '{"storage":[],"cards":[],"startup":null}' OK

# V10's twin: the variables are in the new machine's NVRAM before it runs.
script="$WORK_DIR/v10-set.lua"
printf 'machine.boot{model = "pmg3dt", rom = "%s", config = "{\\"nvram\\":{\\"boot-command\\":\\"0 bootr\\",\\"use-nvramrc?\\":true,\\"load-base\\":\\"600000\\"}}"}\n' "$G3" > "$script"
printf '%s\n' 'echo(F"NV ${machine.board.grackle.heathrow.nvram.getenv(\"boot-command\")}|${machine.board.grackle.heathrow.nvram.getenv(\"use-nvramrc?\")}|${machine.board.grackle.heathrow.nvram.getenv(\"load-base\")}")' 'quit()' >> "$script"
"$HEADLESS_BIN" rom="$IICI" script="$script" --speed=turbo > "$WORK_DIR/v10-set.out" 2>&1 || true
n=$((n + 1))
if ! grep -qx 'NV 0 bootr|true|600000' "$WORK_DIR/v10-set.out"; then
    echo "FAIL: v10-set: expected the document's variables in NVRAM"
    sed -n '/running/,$p' "$WORK_DIR/v10-set.out" | head -5
    fail=1
fi

# A CD-ROM drive's model is the drive the bus is built with: an AppleCD 600i
# in a IIci answers INQUIRY as one (the product field is space-padded to its
# sixteen bytes), and the bay names it.
script="$WORK_DIR/cd-model.lua"
printf 'machine.boot{model = "iici", rom = "%s", config = "{\\"storage\\":[{\\"bay\\":\\"machine.scsi.bus.device[3]\\",\\"type\\":\\"cd\\",\\"model\\":\\"applecd600i\\"}]}"}\n' "$IICI" > "$script"
printf '%s\n' 'echo(F"CD ${machine.scsi.bus.device[3].model}|${machine.scsi.bus.device[3].vendor}|${machine.scsi.bus.device[3].product}")' 'quit()' >> "$script"
"$HEADLESS_BIN" rom="$IICI" script="$script" --speed=turbo > "$WORK_DIR/cd-model.out" 2>&1 || true
n=$((n + 1))
if ! grep -qx 'CD applecd600i|MATSHITA|CD-ROM CR-8005A ' "$WORK_DIR/cd-model.out"; then
    echo "FAIL: cd-model: expected the configured AppleCD 600i on scsi unit 3"
    sed -n '/running/,$p' "$WORK_DIR/cd-model.out" | head -5
    fail=1
fi

# V8, which needs a legacy argument beside the document.
script="$WORK_DIR/v8.lua"
printf 'machine.boot{model = "iici", rom = "%s", video_card = "mdc_8_24", config = "{\\"cards\\":[]}"}\nquit()\n' "$IICI" > "$script"
"$HEADLESS_BIN" rom="$IICI" script="$script" --speed=turbo > "$WORK_DIR/v8.out" 2>&1 || true
n=$((n + 1))
if ! grep -qF "machine.boot: config's cards and the legacy card arguments" "$WORK_DIR/v8.out"; then
    echo "FAIL: v8: expected the mixing to be refused"
    fail=1
fi

# The monitor reaches a PCI card one way, its slot entry: it is no card
# option, and the configuration's monitor is the row the card is built with,
# whose code its sense lines read (the 21" grounds all three: 0; the 17"
# multiple-scan reads 6).
script="$WORK_DIR/pci-monitor.lua"
printf 'machine.boot{model = "pm9500", rom = "%s", pci_card = "mach64_gx", pci_option = "monitor=21in_rgb"}\nquit()\n' "$TNT" > "$script"
"$HEADLESS_BIN" rom="$IICI" script="$script" --speed=turbo > "$WORK_DIR/pci-monitor.out" 2>&1 || true
n=$((n + 1))
if ! grep -qF "machine.boot: slot 1's card 'mach64_gx' does not take option monitor=21in_rgb" "$WORK_DIR/pci-monitor.out"; then
    echo "FAIL: pci-monitor-option: expected monitor= to be refused as a card option"
    sed -n '/running/,$p' "$WORK_DIR/pci-monitor.out" | head -5
    fail=1
fi
for row in "21in_rgb 0" "multiscan_17 6"; do
    set -- $row
    script="$WORK_DIR/pci-sense-$1.lua"
    printf 'machine.boot{model = "pm9500", rom = "%s", config = "{\\"cards\\":[{\\"slot\\":\\"pci_1\\",\\"card\\":\\"mach64_gx\\"}],\\"displays\\":{\\"pci_1\\":{\\"monitor\\":\\"%s\\"}}}"}\n' "$TNT" "$1" > "$script"
    printf '%s\n' 'echo(F"MON ${machine.board.pci_bridge[0].slot[1].card.monitor.id}|${machine.board.pci_bridge[0].slot[1].card.monitor.sense_code}")' 'quit()' >> "$script"
    "$HEADLESS_BIN" rom="$IICI" script="$script" --speed=turbo > "$WORK_DIR/pci-sense-$1.out" 2>&1 || true
    n=$((n + 1))
    if ! grep -qx "MON $1|$2" "$WORK_DIR/pci-sense-$1.out"; then
        echo "FAIL: pci-sense-$1: expected the card strapped with $1, sense code $2"
        sed -n '/running/,$p' "$WORK_DIR/pci-sense-$1.out" | head -5
        fail=1
    fi
done

if [ "$fail" -ne 0 ]; then
    exit 1
fi
echo "machine-config-validation: $n cases"
