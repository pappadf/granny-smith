import { defineConfig, type Plugin, type ViteDevServer, type PreviewServer } from 'vite';
import { svelte } from '@sveltejs/vite-plugin-svelte';
import { fileURLToPath } from 'node:url';
import { readFile, stat } from 'node:fs/promises';
import { join, resolve } from 'node:path';

const buildDir = resolve(fileURLToPath(new URL('../../build', import.meta.url)));

// Serve build/main.{mjs,wasm}, build/coi-serviceworker.js, the LaserWriter
// interpreter's module build/platen-<version>.{js,wasm} (`make
// platen-module`) and the MP4 export's decoder build/recdec.{js,wasm}
// (`make recdec-module`) from /<repo>/build/ directly via dev + preview
// middleware. No copy step is needed during dev; `make ui2` copies these
// into dist/ for production.
function serveBuildArtifacts(): Plugin {
  const matchers: RegExp[] = [
    /^\/main\.mjs(\?.*)?$/,
    /^\/main\.wasm(\?.*)?$/,
    /^\/coi-serviceworker\.js(\?.*)?$/,
    /^\/platen-[0-9A-Za-z.-]+\.(js|wasm)(\?.*)?$/,
    /^\/recdec\.(js|wasm)(\?.*)?$/,
  ];

  const handle = (
    req: { url?: string },
    res: {
      writeHead: (code: number, headers?: Record<string, string>) => void;
      end: (body?: Buffer | string) => void;
    },
    next: () => void,
  ) => {
    const url = req.url;
    if (!url) return next();
    if (!matchers.some((re) => re.test(url))) return next();
    const cleanUrl = url.split('?')[0];
    const filePath = join(buildDir, cleanUrl.replace(/^\//, ''));
    void (async () => {
      try {
        const st = await stat(filePath);
        if (!st.isFile()) return next();
        const data = await readFile(filePath);
        const ext = filePath.split('.').pop();
        const ct =
          ext === 'mjs' || ext === 'js'
            ? 'text/javascript'
            : ext === 'wasm'
              ? 'application/wasm'
              : 'application/octet-stream';
        res.writeHead(200, {
          'Content-Type': ct,
          'Content-Length': String(data.byteLength),
          'Cross-Origin-Embedder-Policy': 'require-corp',
        });
        res.end(data);
      } catch {
        next();
      }
    })();
  };

  return {
    name: 'gs-serve-build-artifacts',
    configureServer(server: ViteDevServer) {
      server.middlewares.use(handle);
    },
    configurePreviewServer(server: PreviewServer) {
      server.middlewares.use(handle);
    },
  };
}

const coiHeaders = {
  'Cross-Origin-Opener-Policy': 'same-origin',
  'Cross-Origin-Embedder-Policy': 'require-corp',
};

// @codemirror/view 6.44.1 (the version package-lock.json pins, and the
// only one available offline) ships a leftover debug line in
// InputState.handleEvent that logs every editor event ("event: keydown",
// "event: focus", ...) to the browser console.  Drop that one statement
// from the module as it is bundled (and as the dev server pre-bundles it);
// upgrading past it makes this a no-op, and it can go then.
const CM_VIEW_DEBUG_LOG = 'console.log("event:", event.type);';
function stripCodemirrorDebugLog(): Plugin {
  return {
    name: 'strip-codemirror-view-debug-log',
    enforce: 'pre',
    transform(code, id) {
      if (!/codemirror[/_]view/.test(id) || !code.includes(CM_VIEW_DEBUG_LOG)) return null;
      return { code: code.split(CM_VIEW_DEBUG_LOG).join(''), map: null };
    },
  };
}

export default defineConfig({
  // Relative base so the production bundle works when hosted under any
  // path. GitHub Pages deploys this under /gs-pages/<version>/ and
  // /gs-pages/latest/ — with the default '/' base the emitted asset
  // URLs are origin-rooted and 404 there.
  base: './',
  plugins: [svelte(), serveBuildArtifacts(), stripCodemirrorDebugLog()],
  resolve: {
    // The drawing and pivot packages (app/draw, app/pivot) are read from
    // their sources, as app/pivot reads app/draw: no build of either first.
    alias: [
      { find: '@', replacement: fileURLToPath(new URL('./src', import.meta.url)) },
      {
        find: /^@granny-smith\/pivot\/svelte$/,
        replacement: fileURLToPath(new URL('../pivot/src/component/index.ts', import.meta.url)),
      },
      {
        find: /^@granny-smith\/pivot$/,
        replacement: fileURLToPath(new URL('../pivot/src/index.ts', import.meta.url)),
      },
      {
        find: /^@granny-smith\/draw$/,
        replacement: fileURLToPath(new URL('../draw/src/index.ts', import.meta.url)),
      },
    ],
    // One Svelte runtime: the pivot component's sources import 'svelte'
    // too, which must resolve here, not to app/pivot's own install
    dedupe: ['svelte'],
  },
  build: {
    target: 'es2022',
    outDir: 'dist',
    emptyOutDir: true,
  },
  server: {
    // app/draw and app/pivot are served from their sources
    fs: { allow: [fileURLToPath(new URL('..', import.meta.url))] },
    port: 5173,
    strictPort: false,
    headers: coiHeaders,
  },
  preview: {
    port: 4173,
    headers: coiHeaders,
  },
});
