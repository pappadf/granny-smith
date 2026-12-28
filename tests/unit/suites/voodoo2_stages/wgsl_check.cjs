// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Runs the WGSL stages of app/web2/src/gpu/voodoo2.wgsl.ts over the shared
// vector table (vectors.txt, which the C stages reproduce in test.c) on a
// real WebGPU implementation: headless Chromium with SwiftShader.  Each
// stage gets a compute entry point appended to the shader module, so the
// functions under test are the module's own, unchanged: from the combine
// and dither shapes up to the texel fetch, the texture chain and the whole
// pixel pipe (pixel_pipe, the fragment entry's body), over the uniform
// blocks and textures the translator builds.
//
//   node wgsl_check.cjs        (make -C tests/unit/suites/voodoo2_stages wgsl)
//
// Exit 0: every vector matches; 1: a mismatch (listed); 2: no WebGPU.

const fs = require('fs');
const path = require('path');
const http = require('http');
const { chromium } = require('playwright');

const root = path.resolve(__dirname, '../../../..');
const ts = fs.readFileSync(path.join(root, 'app/web2/src/gpu/voodoo2.wgsl.ts'), 'utf8');
const m = ts.match(/export const VOODOO2_WGSL = \/\* wgsl \*\/ `([\s\S]*?)`;/);
if (!m || m[1].includes('${')) {
  console.error('wgsl_check: VOODOO2_WGSL not found as a plain template literal');
  process.exit(1);
}

// Vectors, by stage: inputs and outputs as numbers.  The `texture` lines
// are the TMUs' levels as the translator uploads them, the `state` lines the
// uniform blocks it builds; the texel, chain and pixel vectors name their
// state.
const stages = {};
const textures = [];
const states = {};
for (const line of fs.readFileSync(path.join(__dirname, 'vectors.txt'), 'utf8').split('\n')) {
  if (!line.trim()) continue;
  const [lhs, rhs] = line.split(' = ');
  const [name, ...ins] = lhs.split(' ');
  const outs = rhs.split(' ').map(Number);
  if (name === 'texture') {
    const [tmu, level, w, h] = ins.map(Number);
    textures.push({ tmu, level, w, h, texels: outs });
  } else if (name === 'state') {
    states[Number(ins[0])] = outs;
  } else {
    (stages[name] ??= []).push({ ins: ins.map(Number), outs, line });
  }
}

const f32bits = (x) => new Uint32Array(new Float32Array([x]).buffer)[0];
// One TMU's iterators and steps (s, t, 1/W, then the X and the Y steps) as
// the shader's reals: s and t raw / 2^18, 1/W raw / 2^30.
const tmuReals = (v) => v.map((x, k) => f32bits(x / 2 ** (k % 3 === 2 ? 30 : 18)));
// Each stage: its input words (u32, as the shader reads them), the WGSL
// body computing the outputs from `a` (array<u32, IN>), the output count,
// and what it is grouped by: `fbz` (the uniform's first word) or `state`
// (a whole uniform block and the textures).
const IN = 32, OUT = 5;
const plan = {
  combine: { inw: (v) => v, nout: 1, body: 'o[0] = i32(combine(a[0], a[1], a[2], a[3], a[4]));' },
  pack565: { inw: (v) => v.slice(1), nout: 3, group: 'fbz',
    body: 'let e = pack_expand(a[0], a[1], a[2], a[3], a[4]); o[0] = i32(e.x); o[1] = i32(e.y); o[2] = i32(e.z);' },
  iter_rgba: { inw: (v) => [f32bits(v[0] / 4096), v[1]], nout: 1, body: 'o[0] = i32(iter_rgba(bitcast<f32>(a[0]), a[1] != 0u));' },
  iter_z: { inw: (v) => [f32bits(v[0] / 4096), v[1]], nout: 1, body: 'o[0] = i32(iter_z(bitcast<f32>(a[0]), a[1] != 0u));' },
  iter_w8: { inw: (v) => [f32bits(v[0] / 2 ** 30), v[1]], nout: 1, body: 'o[0] = i32(iter_w8(bitcast<f32>(a[0]), a[1] != 0u));' },
  wfloat: { inw: (v) => v, nout: 1, body: 'o[0] = wfloat(a[0], a[1]);' },
  blend_mul: { inw: (v) => v, nout: 1, body: 'o[0] = i32(blend_mul(a[0], a[1]));' },
  tex_coord: { inw: (v) => [v[0] >>> 0, v[1], v[2]], nout: 1, body: 'o[0] = i32(tex_coord(bitcast<i32>(a[0]), a[1], a[2] != 0u));' },
  // v2_tmu_sample: TMU, s and t in 1/64 texels, the level, magnify
  texel: { inw: (v) => [v[1], v[2] >>> 0, v[3] >>> 0, v[4], v[5]], nout: 1, group: 'state',
    body: `let tmu = a[0];
  let s = f32(bitcast<i32>(a[1])) / 64.0; let t = f32(bitcast<i32>(a[2])) / 64.0;
  o[0] = bitcast<i32>(tmu_sample(tmu, u.tmu[tmu], s, t, a[3], a[4] != 0u));` },
  // v2_texture_chain_full: the pixel, both TMUs' iterators and steps
  chain: { inw: (v) => [v[1], v[2], ...tmuReals(v.slice(3, 12)), ...tmuReals(v.slice(12, 21))], nout: 1, group: 'state',
    body: `let t0 = vec3<f32>(bitcast<f32>(a[2]), bitcast<f32>(a[3]), bitcast<f32>(a[4]));
  let d0x = vec3<f32>(bitcast<f32>(a[5]), bitcast<f32>(a[6]), bitcast<f32>(a[7]));
  let d0y = vec3<f32>(bitcast<f32>(a[8]), bitcast<f32>(a[9]), bitcast<f32>(a[10]));
  let t1 = vec3<f32>(bitcast<f32>(a[11]), bitcast<f32>(a[12]), bitcast<f32>(a[13]));
  let d1x = vec3<f32>(bitcast<f32>(a[14]), bitcast<f32>(a[15]), bitcast<f32>(a[16]));
  let d1y = vec3<f32>(bitcast<f32>(a[17]), bitcast<f32>(a[18]), bitcast<f32>(a[19]));
  o[0] = bitcast<i32>(texture_chain(t0, t1, d0x, d0y, d1x, d1y, a[0], a[1]));` },
  // The whole pixel pipe: the pixel, r g b a, z, 1/W, both TMUs'
  // iterators and steps; stored (1) or not, the colour, the depth code
  pixel: { inw: (v) => [v[1], v[2], ...v.slice(3, 7).map((x) => f32bits(x / 4096)), f32bits(v[7] / 4096),
      f32bits(v[8] / 2 ** 30), ...tmuReals(v.slice(9, 18)), ...tmuReals(v.slice(18, 27))], nout: 5, group: 'state',
    body: `var vi: VOut;
  vi.pos = vec4<f32>(f32(a[0]) + 0.5, f32(a[1]) + 0.5, 0.5, 1.0);
  vi.rgba = vec4<f32>(bitcast<f32>(a[2]), bitcast<f32>(a[3]), bitcast<f32>(a[4]), bitcast<f32>(a[5]));
  vi.zw = vec2<f32>(bitcast<f32>(a[6]), bitcast<f32>(a[7]));
  vi.t0 = vec3<f32>(bitcast<f32>(a[8]), bitcast<f32>(a[9]), bitcast<f32>(a[10]));
  let d0x = vec3<f32>(bitcast<f32>(a[11]), bitcast<f32>(a[12]), bitcast<f32>(a[13]));
  let d0y = vec3<f32>(bitcast<f32>(a[14]), bitcast<f32>(a[15]), bitcast<f32>(a[16]));
  vi.t1 = vec3<f32>(bitcast<f32>(a[17]), bitcast<f32>(a[18]), bitcast<f32>(a[19]));
  let d1x = vec3<f32>(bitcast<f32>(a[20]), bitcast<f32>(a[21]), bitcast<f32>(a[22]));
  let d1y = vec3<f32>(bitcast<f32>(a[23]), bitcast<f32>(a[24]), bitcast<f32>(a[25]));
  let p = pixel_pipe(vi, d0x, d0y, d1x, d1y);
  if (p.keep) {
    o[0] = 1;
    o[1] = i32(round(p.color.r * 255.0)); o[2] = i32(round(p.color.g * 255.0)); o[3] = i32(round(p.color.b * 255.0));
    o[4] = i32(round(p.depth * 65535.0));
  }` },
};

let entries = '\n@group(1) @binding(0) var<storage, read> vin: array<u32>;\n' +
  '@group(1) @binding(1) var<storage, read_write> vout: array<i32>;\n';
for (const [name, p] of Object.entries(plan)) {
  entries += `@compute @workgroup_size(1) fn test_${name}(@builtin(global_invocation_id) id: vec3<u32>) {
  var a: array<u32, ${IN}>;
  for (var k = 0u; k < ${IN}u; k++) { a[k] = vin[id.x * ${IN}u + k]; }
  var o: array<i32, ${OUT}>;
  ${p.body}
  for (var k = 0u; k < ${OUT}u; k++) { vout[id.x * ${OUT}u + k] = o[k]; }
}
`;
}
const shader = m[1] + entries;

// The jobs the page runs: one dispatch per stage and group.
const jobs = [];
for (const [name, p] of Object.entries(plan)) {
  const vecs = stages[name] || [];
  const groups = p.group ? [...new Set(vecs.map((v) => v.ins[0]))] : [null];
  for (const g of groups) {
    const sel = vecs.filter((v) => g === null || v.ins[0] === g);
    const words = [];
    for (const v of sel) { const w = p.inw(v.ins); for (let k = 0; k < IN; k++) words.push((w[k] ?? 0) >>> 0); }
    let uniform = null;
    if (p.group === 'fbz') { uniform = new Array(128).fill(0); uniform[0] = g; } // Uniforms.fbz is the first word
    if (p.group === 'state') uniform = states[g];
    jobs.push({ name, uniform, tex: p.group === 'state', n: sel.length, words, sel: sel.map((v) => v.line),
      outs: sel.map((v) => v.outs), nout: p.nout });
  }
}

async function main() {
  const srv = http.createServer((q, r) => { r.setHeader('content-type', 'text/html'); r.end('<html></html>'); });
  await new Promise((ok) => srv.listen(0, '127.0.0.1', ok));
  const browser = await chromium.launch({ headless: true, args: ['--enable-unsafe-webgpu', '--enable-features=Vulkan', '--use-vulkan=swiftshader', '--use-angle=swiftshader'] });
  const page = await browser.newPage();
  await page.goto(`http://127.0.0.1:${srv.address().port}/`);
  const res = await page.evaluate(async ({ shader, jobs, textures, IN, OUT }) => {
    if (!navigator.gpu) return { error: 'no navigator.gpu' };
    const adapter = await navigator.gpu.requestAdapter();
    if (!adapter) return { error: 'no WebGPU adapter' };
    const dev = await adapter.requestDevice();
    dev.pushErrorScope('validation');
    const mod = dev.createShaderModule({ code: shader });
    const info = await mod.getCompilationInfo();
    const errs = info.messages.filter((x) => x.type === 'error');
    if (errs.length) return { error: errs.map((x) => `${x.lineNum}: ${x.message}`).join('\n') };
    // The TMUs' textures, their levels from the first one held
    const tex = [0, 1].map((tmu) => {
      const lv = textures.filter((t) => t.tmu === tmu).sort((x, y) => x.level - y.level);
      const t = dev.createTexture({ size: [lv[0].w, lv[0].h], mipLevelCount: lv.length, format: 'rgba8unorm',
        usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST });
      lv.forEach((l, i) => dev.queue.writeTexture({ texture: t, mipLevel: i }, new Uint32Array(l.texels),
        { bytesPerRow: l.w * 4 }, [l.w, l.h]));
      return t;
    });
    const out = [];
    for (const j of jobs) {
      if (!j.n) { out.push([]); continue; }
      const pl = dev.createComputePipeline({ layout: 'auto', compute: { module: mod, entryPoint: `test_${j.name}` } });
      const vin = dev.createBuffer({ size: j.words.length * 4, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_DST });
      dev.queue.writeBuffer(vin, 0, new Uint32Array(j.words));
      const bytes = j.n * OUT * 4;
      const vout = dev.createBuffer({ size: bytes, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC });
      const rb = dev.createBuffer({ size: bytes, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST });
      const enc = dev.createCommandEncoder();
      const pass = enc.beginComputePass();
      pass.setPipeline(pl);
      pass.setBindGroup(1, dev.createBindGroup({ layout: pl.getBindGroupLayout(1), entries: [
        { binding: 0, resource: { buffer: vin } }, { binding: 1, resource: { buffer: vout } }] }));
      if (j.uniform) {
        const ub = dev.createBuffer({ size: 512, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
        const u = new Uint32Array(128); u.set(j.uniform);
        dev.queue.writeBuffer(ub, 0, u);
        const g0 = [{ binding: 0, resource: { buffer: ub } }];
        if (j.tex) g0.push({ binding: 1, resource: tex[0].createView() }, { binding: 2, resource: tex[1].createView() });
        pass.setBindGroup(0, dev.createBindGroup({ layout: pl.getBindGroupLayout(0), entries: g0 }));
      }
      pass.dispatchWorkgroups(j.n);
      pass.end();
      enc.copyBufferToBuffer(vout, 0, rb, 0, bytes);
      dev.queue.submit([enc.finish()]);
      await rb.mapAsync(GPUMapMode.READ);
      out.push(Array.from(new Int32Array(rb.getMappedRange().slice(0))));
    }
    const verr = await dev.popErrorScope();
    return verr ? { error: verr.message } : { out };
  }, { shader, jobs, textures, IN, OUT });
  await browser.close();
  srv.close();
  if (res.error) {
    console.error(`wgsl_check: ${res.error}`);
    process.exit(res.error.startsWith('no ') ? 2 : 1);
  }
  let bad = 0, total = 0;
  jobs.forEach((j, ji) => {
    for (let i = 0; i < j.n; i++) {
      total++;
      const got = res.out[ji].slice(i * OUT, i * OUT + j.nout);
      if (got.some((g, k) => (g >>> 0) !== (j.outs[i][k] >>> 0))) {
        if (bad++ < (process.env.SHOWALL ? 1e9 : 20)) console.log(`MISMATCH ${j.sel[i]}  (WGSL: ${got.join(' ')})`);
      }
    }
  });
  console.log(`wgsl_check: ${total - bad}/${total} vectors match the C stages`);
  process.exit(bad ? 1 : 0);
}
main().catch((e) => { console.error(e); process.exit(1); });
