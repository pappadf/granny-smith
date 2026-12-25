// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// web2 e2e: the Logs panel over the record store.
//
// A Plus boots with the SCSI bus's class at level 3: the ROM probes the
// targets, and with no disk attached every selection times out.  The
// records reach the page as binary messages, the Logs table shows them with
// their source, a text filter narrows them, the CSV export holds them with
// the event's fields as columns, and the Timeline draws.  See
// docs/internals/core/debug/log.md.

import { test, expect } from "../helpers/test";
import * as fs from "node:fs";
import { gsCallInPage } from "../helpers/web2-eval";
import { bootPlus } from "../helpers/recorder";

test.describe("Logs panel", () => {
  test("SCSI selections of the ROM's probe reach the table, the export and the timeline", async ({
    page,
  }) => {
    await bootPlus(page, async () => {
      await gsCallInPage(page, "log.set", { class: "scsi_bus", level: 3 });
    });

    await page.locator('button.ptab[data-tab="logs"]').click();
    const rows = page.locator(".log-table .row");
    await expect(rows.first()).toBeVisible({ timeout: 60_000 });

    // Only the selections, by their text.  Wait for the filtered rows, not
    // just for any row: the unfiltered table is already showing rows when
    // the filter is typed, and reading it before the filter applies sees
    // records other than the selections.
    await page.getByLabel("Filter by text").fill("timeout");
    await expect
      .poll(
        async () => {
          const t = await rows.allTextContents();
          return t.length > 0 && t.every((s) => s.includes("timeout"));
        },
        { timeout: 30_000 },
      )
      .toBe(true);
    const texts = await rows.allTextContents();
    expect(texts.length).toBeGreaterThan(0);
    expect(texts.every((t) => t.includes("scsi"))).toBe(true);
    expect(texts.some((t) => /select \d+ -> \d+: timeout/.test(t))).toBe(true);

    // The export: a header with the select event's fields, one line per row
    await page.getByRole("button", { name: /Export/ }).click();
    const [download] = await Promise.all([
      page.waitForEvent("download"),
      page.locator(".gs-menu .gs-menu__item", { hasText: "CSV" }).click(),
    ]);
    const csv = fs.readFileSync(await download.path(), "utf8");
    const [head, ...lines] = csv.trimEnd().split("\n");
    expect(head.split(",")).toEqual(
      expect.arrayContaining([
        "seconds",
        "class",
        "source",
        "event",
        "initiator",
        "target",
        "result",
      ]),
    );
    expect(
      lines.some((l) => l.includes(",select,") && l.includes("timeout")),
    ).toBe(true);

    // The Timeline draws on a canvas
    await page.getByRole("button", { name: "Timeline" }).click();
    await expect(page.locator(".logs-body canvas").first()).toBeVisible({
      timeout: 15_000,
    });
  });
});
