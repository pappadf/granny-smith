-- Apple Network Server PCI topology and the built-in device identities.
--
-- Config-port note, inherited verbatim from `tnt-pci-slots`: the Bandit
-- address and data ports are LITTLE-ENDIAN (the guest drives them with
-- lwbrx/stwbrx) while machine.memory.peek/poke are raw big-endian bus
-- views, so every literal below is the byte-swapped form of the value
-- software sees.  The one-hot IDSEL is the physical AD line wired to that
-- slot's IDSEL pin: device N is bit N.

-- A byte-swapped 32-bit value — the bus view of a little-endian port.
local function swap32(v)
    return (((v >> 24) & 0xFF)) | (((v >> 16) & 0xFF) << 8) | (((v >> 8) & 0xFF) << 16) | ((v & 0xFF) << 24)
end

-- One type-0 config read on Bandit 1, returned in software's byte order.
local function cfg1(dev, off)
    machine.memory.poke.l(0xF2800000, swap32((1 << dev) | off))
    return swap32(machine.memory.peek.l(0xF2C00000))
end

-- One type-0 config read on Bandit 2.
local function cfg2(dev, off)
    machine.memory.poke.l(0xF4800000, swap32((1 << dev) | off))
    return swap32(machine.memory.peek.l(0xF4C00000))
end

local function topology(model)
    machine.boot{model = model, ram = 32768, rom = vars.ROM}

    -- --- The profile, as the configuration layer sees it ---------------------
    assert(catalog.profile(model).capabilities.pci, F"${model} must advertise PCI")

    -- --- The six PCI sockets -------------------------------------------------
    -- Apple settles the split in two places: "The Network Server uses two
    -- separate PCI buses for on-board I/O (and two slots) and card expansion
    -- (four slots)" and "For PCI Bus 2, PCI Slot 3 is moved to the second
    -- Bandit."  Independently confirmed by the six per-slot Open Firmware
    -- boot commands printed in "Using the PCI RAID Card", which show slots
    -- 1-2 on `pci1` at @d/@e and slots 3-6 on `pci2` at @d/@e/@f/@10.
    --
    -- The firmware names are the ROM's own `slot-names` strings.  Note the bus
    -- number in them is zero-based while Apple's prose and its device
    -- aliases are one-based.
    assert(machine.board.pci_bridge[0].slot[1].label == "PCI slot 1", F"${model} slot 1 label")
    assert(machine.board.pci_bridge[0].slot[1].firmware_name == "SLOT1_PCI0", F"${model} slot 1 firmware name")
    assert(machine.board.pci_bridge[0].slot[1].bus == 0, F"${model} slot 1 is on Bandit 1")
    assert(machine.board.pci_bridge[0].slot[1].device == 13, F"${model} slot 1 IDSEL")
    assert(machine.board.pci_bridge[0].slot[2].label == "PCI slot 2", F"${model} slot 2 label")
    assert(machine.board.pci_bridge[0].slot[2].firmware_name == "SLOT2_PCI0", F"${model} slot 2 firmware name")
    assert(machine.board.pci_bridge[0].slot[2].bus == 0, F"${model} slot 2 is on Bandit 1")
    assert(machine.board.pci_bridge[0].slot[2].device == 14, F"${model} slot 2 IDSEL")
    assert(machine.board.pci_bridge[1].slot[3].label == "PCI slot 3", F"${model} slot 3 label")
    assert(machine.board.pci_bridge[1].slot[3].firmware_name == "SLOT3_PCI1", F"${model} slot 3 firmware name")
    assert(machine.board.pci_bridge[1].slot[3].bus == 1, F"${model} slot 3 moved to Bandit 2")
    assert(machine.board.pci_bridge[1].slot[3].device == 13, F"${model} slot 3 IDSEL")
    assert(machine.board.pci_bridge[1].slot[4].bus == 1, F"${model} slot 4 is on Bandit 2")
    assert(machine.board.pci_bridge[1].slot[4].device == 14, F"${model} slot 4 IDSEL")
    assert(machine.board.pci_bridge[1].slot[5].bus == 1, F"${model} slot 5 is on Bandit 2")
    assert(machine.board.pci_bridge[1].slot[5].device == 15, F"${model} slot 5 IDSEL")
    assert(machine.board.pci_bridge[1].slot[6].label == "PCI slot 6", F"${model} slot 6 label")
    assert(machine.board.pci_bridge[1].slot[6].firmware_name == "SLOT6_PCI1", F"${model} slot 6 firmware name")
    assert(machine.board.pci_bridge[1].slot[6].bus == 1, F"${model} slot 6 is on Bandit 2")
    assert(machine.board.pci_bridge[1].slot[6].device == 16, F"${model} slot 6 IDSEL")

    -- --- The interrupt rewiring, which is the boot-critical delta ------------
    -- Apple's table (Hardware Developer Notes §4.2, p. 16) against the 9500's:
    -- exactly three lines move.  EXT1, previously Reserved, takes BOTH
    -- Bandits' ganged bus-timeout error interrupt; EXT2 and EXT6, previously
    -- Ban1_Int and Ban2_Int, take the two fast/wide SCSI controllers.
    --
    -- THE TRAP: slot 3 sits on Bandit 2 but keeps EXT5 (Grand Central 25) —
    -- the line a 9500 gives Bandit 1's THIRD slot.  A model that derives a
    -- slot's line from its bridge is wrong for exactly this one slot and
    -- right for the other five, which is the worst failure shape available.
    assert(machine.board.pci_bridge[0].slot[1].irq == 23, F"${model} slot 1 on EXT3")
    assert(machine.board.pci_bridge[0].slot[2].irq == 24, F"${model} slot 2 on EXT4")
    assert(machine.board.pci_bridge[1].slot[3].irq == 25, F"${model} slot 3 keeps EXT5 despite moving bridge")
    assert(machine.board.pci_bridge[1].slot[4].irq == 27, F"${model} slot 4 on EXT7")
    assert(machine.board.pci_bridge[1].slot[5].irq == 28, F"${model} slot 5 on EXT8")
    assert(machine.board.pci_bridge[1].slot[6].irq == 29, F"${model} slot 6 on EXT9")

    -- --- The three soldered-down devices on Bandit 1 -------------------------
    -- Six devices on one bridge with no PCI-to-PCI bridge: two sockets, the
    -- 54M30 at IDSEL 15, Grand Central at 16 (attached by grand_central.c,
    -- so it has no slot entry), and the two 53C825As at 17 and 18.
    assert(machine.board.pci_bridge[0].slot[7].firmware_name == "VIDEO", F"${model} builtin video slot")
    assert(machine.board.pci_bridge[0].slot[7].bus == 0, F"${model} the 54M30 is on Bandit 1")
    assert(machine.board.pci_bridge[0].slot[7].device == 15, F"${model} 54M30 IDSEL")
    -- "The 54M30 does not have an interrupt" — allocating it a Grand Central
    -- external would corrupt the map, so it declares none.
    assert(machine.board.pci_bridge[0].slot[7].irq == 0, F"${model} the 54M30 must claim no interrupt line")
    assert(machine.board.pci_bridge[0].slot[7].card.name == "Cirrus 54M30", F"${model} 54M30 not seated")
    -- The 53C825As are SCSI controllers soldered to Bandit 1, so they are
    -- not slots: `scsi[0]` and `scsi[1]` under it, in device order (their
    -- IDSELs are the config cycles below), each with its strapped Grand
    -- Central external in its interrupt LINE register.
    assert(machine.board.pci_bridge[0].scsi[0].name == "53C825A #0", F"${model} 53C825A #0 not seated")
    assert(machine.board.pci_bridge[0].scsi[0].config.interrupt_line == 22, F"${model} 53C825A #0 on EXT2 (FW0_Int)")
    assert(machine.board.pci_bridge[0].scsi[1].name == "53C825A #1", F"${model} 53C825A #1 not seated")
    assert(machine.board.pci_bridge[0].scsi[1].config.interrupt_line == 26, F"${model} 53C825A #1 on EXT6 (FW1_Int)")
    assert(not gs.ok(function() return machine.board.pci_bridge[0].slot[8].number end), F"${model} a soldered controller is no slot")

    -- --- Raw config cycles, before a single instruction runs -----------------
    -- The 54M30: Cirrus Logic $1013 / $00A0, class $030000 (VGA display).
    -- Corroborated three ways — the ROM's own `54m30-config`, the Alpine
    -- family TRM's PCI ID reset value, and AIX 4.1.5's driver fileset
    -- `devices.pci.pci1013+a0`.
    assert(cfg1(15, 0x00) == 0x00A01013, F"${model} 54M30 vendor/device")
    assert((cfg1(15, 0x08) >> 8) == 0x030000, F"${model} 54M30 class code")

    -- The two 53C825As: Symbios $1000 / $0003, class $010000 (SCSI).
    -- THE REVISION ID IS MACHINE IDENTITY.  The "A" is a die revision, not a
    -- separate device ID, so the ROM carries a dedicated probe that tests
    -- BIT 4 of the Revision ID; $14 is the plain 53C825A's value (the 825AE
    -- is $26, whose bit 4 is clear).  Get this wrong and `?esb-evt2` never
    -- arms, the ROM does not take the Network Server path, and the machine
    -- is not an ANS at all.
    for _, d in ipairs({17, 18}) do
        assert(cfg1(d, 0x00) == 0x00031000, F"${model} 53C825A at IDSEL ${d}: vendor/device")
        assert((cfg1(d, 0x08) >> 8) == 0x010000, F"${model} 53C825A at IDSEL ${d}: class code")
        assert((cfg1(d, 0x08) & 0xFF) == 0x14, F"${model} 53C825A at IDSEL ${d}: Revision ID must be $14")
        assert((cfg1(d, 0x08) & 0x10) == 0x10, F"${model} 53C825A at IDSEL ${d}: Revision ID bit 4 gates 825a?")
        -- INTA, which the board straps to Grand Central EXT2 / EXT6.
        assert(((cfg1(d, 0x3C) >> 8) & 0xFF) == 1, F"${model} 53C825A at IDSEL ${d}: interrupt pin")
    end

    -- Grand Central's config header at IDSEL 16: Apple's $106B, device
    -- $0002 — the identity the Network Server Diagnostic Utility's PCI
    -- bridge test insists on ("Grand Central not found" otherwise).
    assert(cfg1(16, 0x00) == 0x0002106B, F"${model} Grand Central config identity")

    -- Empty sockets read all-ones and swallow writes; that IS the entire
    -- empty-slot model, and the reason a probe never hangs.
    for _, d in ipairs({13, 14}) do
        assert(cfg1(d, 0x00) == 0xFFFFFFFF, F"${model} empty socket at Bandit 1 IDSEL ${d}")
    end
    for _, d in ipairs({13, 14, 15, 16}) do
        assert(cfg2(d, 0x00) == 0xFFFFFFFF, F"${model} empty socket at Bandit 2 IDSEL ${d}")
    end
    -- Devices below 11 do not exist on either primary bus, and NOTHING sits
    -- at IDSEL 17/18 on Bandit 2 — the fast/wide controllers are Bandit 1's.
    assert(cfg1(8, 0x00) == 0xFFFFFFFF, F"${model} Bandit 1 device 8 must not exist")
    assert(cfg2(17, 0x00) == 0xFFFFFFFF, F"${model} Bandit 2 has no fast/wide controller")

    -- --- The card registry ---------------------------------------------------
    -- Adding a card driver is one extern plus one entry; the ANS work added
    -- three, and none of them may be offered on a socket (all BUILTIN).
    assert(gs.str(catalog.pci_cards) == "[tnt_control, mach64_gx, cirrus_54m30, sym53c825_0, sym53c825_1, voodoo2, voodoo2_webgpu, ati_rage_pro, rage128, rage128_webgpu, qd3d, sym53c825]", "card registry")

    -- --- The machine survives being written down -----------------------------
    -- A Network Server has no Control, so it has no Control VRAM — and the
    -- checkpoint stream must not go looking for it.  It once did, and
    -- `checkpoint.save` took the emulator down with a null read, on the one
    -- board in the family where the buffer is absent.
    assert(checkpoint.save(F"${vars.WORK_DIR}/${model}-slots.checkpoint"), F"${model} checkpoint save")
    assert(checkpoint.load(F"${vars.WORK_DIR}/${model}-slots.checkpoint"), F"${model} checkpoint load")
    assert(machine.board.pci_bridge[0].scsi[0].name == "53C825A #0", F"${model} the restored machine kept its fast/wide channels")
    assert(machine.board.pci_bridge[0].slot[7].card.name == "Cirrus 54M30", F"${model} the restored machine kept its video")

    echo(F"ans-pci-slots ${model}: six sockets + three builtins, interrupt map and identities verified")
end

topology("ans500")
topology("ans700")
quit()
