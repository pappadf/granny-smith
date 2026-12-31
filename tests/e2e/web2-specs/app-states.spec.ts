// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// web2 e2e: the real workbench in fixed states, screenshotted in every skin.  The UI gallery (tests/e2e/gallery) covers every component against
// fixture state; this spec covers what only a live core shows — the machine
// configuration form, the SYSTEM tree and command browser, the Debug view of a
// paused machine — so a styling change that claims to change nothing can be
// checked against the whole app.  Text that moves on its own (the emulated
// screen, the console's greeting, the disassembly of a machine paused at an
// arbitrary instruction) is masked.
//
// Baselines are platform-sensitive and are recorded only in the CI image
// (tests/e2e/README.md, "UI screenshots").

import { test, expect, type Page, type Locator } from "../helpers/test";
import * as fs from "node:fs";
import * as path from "node:path";
import { gsEvalInPage } from "../helpers/web2-eval";
import { stageOpfsFile } from "../helpers/web2-fs";
import { MANIFESTS } from "../../../app/web2/src/skins/manifests";

const PLUS_ROM = path.resolve(
  __dirname,
  "../../data/roms/plus-v3-4d1f8172.rom",
);
// The automation-only UI hook (app/web2/src/bus/testHook.ts).
interface GsUi {
  notify: (msg: string, severity: "info" | "warning" | "error") => void;
  showPdf: (doc: {
    name: string;
    title: string;
    pages: number;
    pdf: number[];
  }) => void;
}

// A one-page, empty PDF: the viewer's frame needs a document to show.
const MINIMAL_PDF = Array.from(
  Buffer.from(
    "%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n" +
      "2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj\n" +
      "3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 200 200]>>endobj\n" +
      "trailer<</Root 1 0 R>>\n%%EOF\n",
    "latin1",
  ),
);

// Every skin the build has; each shot is named after it (welcome-platinum).
const SKINS = MANIFESTS.map((m) => m.id);
// Chromium re-rasters anti-aliased edges, gradients and translucency a level
// or few apart depending on the page's compositing history (the same DOM,
// shot twice, differs): every skin allows that much colour noise per pixel.
const RASTER_NOISE = 0.05;
// ...and a handful of pixels beyond it.  Occasionally a single anti-aliased
// edge lands further off (on a fresh runner, four pixels at the top of the
// disabled Save State icon's circle, 16-24 grey levels darker than the
// baseline, with nothing else on the page moved).  Any real change -- a wording change, a
// moved control, a different colour -- alters far more than this many
// pixels, so the shots still catch it.
const RASTER_STRAYS = 8;
const TABS = [
  "terminal",
  "machine",
  "filesystem",
  "images",
  "checkpoints",
  "debug",
  "logs",
];

// Real pacing, not web2's default Faster: the toolbar's pacing control is
// in every screenshot, and the baselines show it at Real.
test.use({ viewport: { width: 1280, height: 800 }, gsSpeed: "paced" });

// The skin comes from the persisted preference; the preview
// notice is already dismissed, so no first-visit modal covers the page.
async function prepare(page: Page, skin: string): Promise<void> {
  await page.addInitScript(
    (k) => {
      localStorage.setItem("gs-skin", k);
      localStorage.setItem("gs-preview-notice-dismissed-v1", "1");
      localStorage.setItem("gs-panel-pos", "bottom");
    },
    skin,
  );
}

// Load the app and wait for the core.
async function open(page: Page, url = "/index.html"): Promise<void> {
  await page.goto(url);
  await page.waitForFunction(
    () => (window as { __gsReady?: boolean }).__gsReady === true,
    undefined,
    {
      timeout: 60_000,
    },
  );
}

// What changes between runs on its own: the console's greeting names the
// build, and a checkpoint is named after the time it was made.
function masks(page: Page): Locator[] {
  return [
    page.locator(".console-output"),
    page.locator(".checkpoints-view .tbody .td"),
  ];
}

// Screenshot the page once it has settled.
async function shot(
  page: Page,
  name: string,
  extra: Locator[] = [],
  hidden = "",
): Promise<void> {
  // The skin's fonts and overrides load after the first paint.
  await page.waitForSelector("html[data-skin-ready]", { state: "attached" });
  await page.evaluate(() => document.fonts.ready);
  // What a state hides goes in as a stylesheet on the page: toHaveScreenshot
  // takes no `style` option (only stylePath), so the one below is ignored,
  // and a chip that rendered before the shot stayed visible.
  if (hidden)
    await page.addStyleTag({
      content: `${hidden} { visibility: hidden !important; }`,
    });
  // The emulated screen is out of scope and its picture varies (the paused
  // Plus stops wherever the wall clock left it, and a WebGL canvas reads
  // back black or the last frame depending on when it was presented).  The
  // `style` option below never took effect, so the baselines show the
  // canvas black: blank it to that black here, for every capture.
  await page.addStyleTag({
    content: `#screen, #screen3d, #screen3d-r128 { filter: brightness(0) !important; }`,
  });
  // The pointer rests over the empty display background, hovering nothing.
  await page.mouse.move(1279, 60);
  await page.waitForTimeout(400);
  // Soft: a mismatch still fails the test, but the shots after it are taken
  // too, so one run reports (and uploads the actual image of) every changed
  // state -- a wording change shows in every tab shot, not just the first.
  await expect.soft(page).toHaveScreenshot(name, {
    maxDiffPixels: RASTER_STRAYS,
    threshold: RASTER_NOISE,
    animations: "disabled",
    caret: "hide",
    mask: [...masks(page), ...extra],
  });
}

for (const skin of SKINS) {
  test.describe(`app states (${skin})`, () => {
    test(`welcome and panel tabs, no machine (${skin})`, async ({ page }) => {
      test.setTimeout(180_000);
      await prepare(page, skin);
      await open(page);
      // The storage the Filesystem and Images tabs list.
      await stageOpfsFile(
        page,
        "/opfs/images/rom/plus-v3-4d1f8172.rom",
        PLUS_ROM,
      );
      await shot(page, `welcome-${skin}.png`);
      for (const tab of TABS) {
        await page.locator(`button.ptab[data-tab="${tab}"]`).click();
        await page.waitForTimeout(300);
        await shot(page, `tab-${tab}-${skin}.png`);
      }
    });

    test(`machine configuration (${skin})`, async ({ page }) => {
      test.setTimeout(120_000);
      await prepare(page, skin);
      await open(page);
      await stageOpfsFile(
        page,
        "/opfs/images/rom/plus-v3-4d1f8172.rom",
        PLUS_ROM,
      );
      await page.reload();
      await open(page);
      await page.locator(".card-row", { hasText: "New Machine" }).click();
      await expect(page.locator(".config-form select").first()).toBeVisible({
        timeout: 30_000,
      });
      await shot(page, `config-${skin}.png`);
    });

    test(`toasts and the print dialog (${skin})`, async ({ page }) => {
      test.setTimeout(120_000);
      await prepare(page, skin);
      await open(page);
      // One toast of each severity (the automation-only UI hook).
      await page.evaluate(() => {
        const ui = (window as unknown as { __gsUiForTests: GsUi })
          .__gsUiForTests;
        ui.notify("State saved", "info");
        ui.notify("Full screen blocked by the browser", "warning");
        ui.notify("Save State failed: disk full", "error");
      });
      await expect(page.locator(".toast.show")).toHaveCount(3);
      // The frosted toasts slide in over the display, and Chromium may keep
      // the layers of that slide, in which Midnight's display has square
      // corners.  A resize after it has the page composited anew.
      await page.waitForTimeout(400);
      const size = page.viewportSize()!;
      await page.setViewportSize({ ...size, width: size.width - 1 });
      await page.waitForTimeout(100);
      await page.setViewportSize(size);
      await shot(page, `toasts-${skin}.png`);
      // Dismiss them one by one (each close removes a toast from the list).
      while ((await page.locator(".toast").count()) > 0)
        await page.locator(".toast .close-btn").first().click();
      await expect(page.locator(".toast")).toHaveCount(0);
      // The Logs tab behind the dialog: the console's greeting names the
      // build, and its mask would be drawn over the dialog; the Logs table
      // holds nothing without a machine.
      await page.locator(`button.ptab[data-tab="logs"]`).click();
      // A printed document in the viewer; the browser's PDF viewer inside
      // the frame is not ours to pin, so it is masked.
      await page.evaluate((pdf) => {
        const ui = (window as unknown as { __gsUiForTests: GsUi })
          .__gsUiForTests;
        ui.showPdf({ name: "ReadMe.pdf", title: "Read Me", pages: 1, pdf });
      }, MINIMAL_PDF);
      await expect(page.locator(".pdf-frame")).toBeVisible();
      await shot(page, `print-dialog-${skin}.png`, [page.locator(".pdf-frame")]);
    });

    test(`URL boot downloading (${skin})`, async ({ page }) => {
      test.setTimeout(120_000);
      await prepare(page, skin);
      // The ROM never arrives: the page stays on its download progress.
      await page.route("**/never.rom", () => undefined);
      await open(page, "/index.html?rom=never.rom&model=plus");
      await expect(page.locator(".url-boot-layer")).toBeVisible();
      // The file's name is its slot and the time it was queued: masked.
      await shot(page, `url-boot-${skin}.png`, [
        page.locator(".url-boot .file .name"),
      ]);
    });

    test(`debug view of a paused machine (${skin})`, async ({ page }) => {
      test.setTimeout(180_000);
      await prepare(page, skin);
      const body = fs.readFileSync(PLUS_ROM);
      await page.route("**/url-machine.rom", (route) =>
        route.fulfill({
          status: 200,
          contentType: "application/octet-stream",
          body,
        }),
      );
      await open(page, "/index.html?rom=url-machine.rom&model=plus");
      await expect(page.locator(".gs-statusbar .sb-state .label")).toHaveText(
        "Running",
        {
          timeout: 60_000,
        },
      );
      // The zoom the snapshot was taken at: left alone, the page fits the
      // screen to the display area, which depends on the window.
      // Until a zoom is chosen the page refits on every resize of the area,
      // and a refit that lands between fill and Enter rewrites the field, so
      // Enter then commits the fitted value: retry until 200% sticks.
      const zoom = page.getByRole("textbox", { name: "Zoom level" });
      await expect(async () => {
        await zoom.fill("200%");
        await zoom.press("Enter");
        await expect(zoom).toHaveValue("200%", { timeout: 1_000 });
      }).toPass({ timeout: 15_000 });
      // In Real mode the speed governor slows the CPU when the host falls
      // behind, and a loaded CI runner does during the boot: the status bar
      // then reads 0.88x instead of 1x.  Floor the governor at 1x -- the
      // setting a budget-pinned run uses -- so the readout is the same
      // whatever the runner's load; it leaves with the pause (a paused
      // machine runs at no speed), so the shot's status bar has no readout.
      await gsEvalInPage(page, "machine.scheduler.min_speed", [1]);
      await expect(page.locator(".gs-statusbar .sb-speed .label")).toHaveText("1×");
      await gsEvalInPage(page, "machine.scheduler.stop");
      await expect(page.locator(".gs-statusbar .sb-state .label")).toHaveText(
        "Paused",
        {
          timeout: 15_000,
        },
      );
      await expect(page.locator(".gs-statusbar .sb-speed")).toHaveCount(0);
      await page.locator('button.ptab[data-tab="debug"]').click();
      for (const title of ["Registers", "Breakpoints"]) {
        const toggle = page
          .locator("header.header", { hasText: title })
          .locator("button.toggle");
        if ((await toggle.getAttribute("aria-expanded")) !== "true")
          await toggle.click();
      }
      await expect(page.locator(".disasm-pane .row").first()).toBeVisible({
        timeout: 15_000,
      });
      // Where the machine stopped varies: mask the values, keep the chrome.
      // The listing's rows are masked whole: its mnemonic column is as wide
      // as the longest mnemonic shown, so a mask per column would move with
      // the listing.  The CPU engine chip comes with the core's first perf
      // push, which may or may not have arrived: hidden either way.
      await shot(
        page,
        `debug-paused-${skin}.png`,
        [
          page.locator(".disasm-pane .banner, .disasm-pane .row"),
          page.locator("input.reg-value"),
          page.locator(".sb-drive"),
        ],
        ".sb-engine",
      );
    });
  });
}
