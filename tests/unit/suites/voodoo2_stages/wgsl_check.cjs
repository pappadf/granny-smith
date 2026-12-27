// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Runs the WGSL stages of app/web2/src/gpu/voodoo2.wgsl.ts over the shared
// vector table (vectors.txt, which the C stages reproduce in test.c) on a
// real WebGPU implementation: headless Chromium with SwiftShader.  Each
// stage gets a compute entry point appended to the shader module, so the
// functions under test are the module's own, unchanged.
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

// Vectors, by stage: inputs and outputs as numbers.
const stages = {};
for (const line of fs.readFileSync(path.join(__dirname, 'vectors.txt'), 'utf8').split('\n')) {
  if (!line.trim()) continue;
  const [lhs, rhs] = line.split(' = ');
  const [name, ...ins] = lhs.split(' ');
  (stages[name] ??= []).push({ ins: ins.map(Number), outs: rhs.split(' ').map(Number), line });
}

const f32bits = (x) => new Uint32Array(new Float32Array([x]).buffer)[0];
// Each stage: its input words (u32, as the shader reads them), the WGSL
// body computing the outputs from `a` (array<u32, 6>), and the output count.
const plan = {
  combine: { inw: (v) => v, nout: 1, body: 'o[0] = i32(combine(a[0], a[1], a[2], a[3], a[4]));' },
  pack565: { inw: (v) => v.slice(1), nout: 3, uniform: true,
    body: 'let e = pack_expand(a[0], a[1], a[2], a[3], a[4]); o[0] = i32(e.x); o[1] = i32(e.y); o[2] = i32(e.z);' },
  iter_rgba: { inw: (v) => [f32bits(v[0] / 4096), v[1]], nout: 1, body: 'o[0] = i32(iter_rgba(bitcast<f32>(a[0]), a[1] != 0u));' },
  iter_z: { inw: (v) => [f32bits(v[0] / 4096), v[1]], nout: 1, body: 'o[0] = i32(iter_z(bitcast<f32>(a[0]), a[1] != 0u));' },
  iter_w8: { inw: (v) => [f32bits(v[0] / 2 ** 30), v[1]], nout: 1, body: 'o[0] = i32(iter_w8(bitcast<f32>(a[0]), a[1] != 0u));' },
  wfloat: { inw: (v) => v, nout: 1, body: 'o[0] = wfloat(a[0], a[1]);' },
  blend_mul: { inw: (v) => v, nout: 1, body: 'o[0] = i32(blend_mul(a[0], a[1]));' },
  tex_coord: { inw: (v) => [v[0] >>> 0, v[1], v[2]], nout: 1, body: 'o[0] = i32(tex_coord(bitcast<i32>(a[0]), a[1], a[2] != 0u));' },
};

let entries = '\n@group(1) @binding(0) var<storage, read> vin: array<u32>;\n' +
  '@group(1) @binding(1) var<storage, read_write> vout: array<i32>;\n';
for (const [name, p] of Object.entries(plan)) {
  entries += `@compute @workgroup_size(1) fn test_${name}(@builtin(global_invocation_id) id: vec3<u32>) {
  var a: array<u32, 6>;
  for (var k = 0u; k < 6u; k++) { a[k] = vin[id.x * 6u + k]; }
  var o: array<i32, 3>;
  ${p.body}
  for (var k = 0u; k < 3u; k++) { vout[id.x * 3u + k] = o[k]; }
}
`;
}
const shader = m[1] + entries;

// The jobs the page runs: one dispatch per stage (per fbz for the dither).
const jobs = [];
for (const [name, p] of Object.entries(plan)) {
  const vecs = stages[name] || [];
  const groups = p.uniform ? [...new Set(vecs.map((v) => v.ins[0]))] : [null];
  for (const fbz of groups) {
    const sel = vecs.filter((v) => fbz === null || v.ins[0] === fbz);
    const words = [];
    for (const v of sel) { const w = p.inw(v.ins); for (let k = 0; k < 6; k++) words.push((w[k] ?? 0) >>> 0); }
    jobs.push({ name, fbz, n: sel.length, words, sel: sel.map((v) => v.line), outs: sel.map((v) => v.outs), nout: p.nout });
  }
}

async function main() {
  const srv = http.createServer((q, r) => { r.setHeader('content-type', 'text/html'); r.end('<html></html>'); });
  await new Promise((ok) => srv.listen(0, '127.0.0.1', ok));
  const browser = await chromium.launch({ headless: true, args: ['--enable-unsafe-webgpu', '--enable-features=Vulkan', '--use-vulkan=swiftshader', '--use-angle=swiftshader'] });
  const page = await browser.newPage();
  await page.goto(`http://127.0.0.1:${srv.address().port}/`);
  const res = await page.evaluate(async ({ shader, jobs }) => {
    if (!navigator.gpu) return { error: 'no navigator.gpu' };
    const adapter = await navigator.gpu.requestAdapter();
    if (!adapter) return { error: 'no WebGPU adapter' };
    const dev = await adapter.requestDevice();
    dev.pushErrorScope('validation');
    const mod = dev.createShaderModule({ code: shader });
    const info = await mod.getCompilationInfo();
    const errs = info.messages.filter((x) => x.type === 'error');
    if (errs.length) return { error: errs.map((x) => `${x.lineNum}: ${x.message}`).join('\n') };
    const out = [];
    for (const j of jobs) {
      if (!j.n) { out.push([]); continue; }
      const pl = dev.createComputePipeline({ layout: 'auto', compute: { module: mod, entryPoint: `test_${j.name}` } });
      const vin = dev.createBuffer({ size: j.words.length * 4, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_DST });
      dev.queue.writeBuffer(vin, 0, new Uint32Array(j.words));
      const vout = dev.createBuffer({ size: j.n * 12, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC });
      const rb = dev.createBuffer({ size: j.n * 12, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST });
      const enc = dev.createCommandEncoder();
      const pass = enc.beginComputePass();
      pass.setPipeline(pl);
      pass.setBindGroup(1, dev.createBindGroup({ layout: pl.getBindGroupLayout(1), entries: [
        { binding: 0, resource: { buffer: vin } }, { binding: 1, resource: { buffer: vout } }] }));
      if (j.fbz !== null) {
        const ub = dev.createBuffer({ size: 512, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
        const u = new Uint32Array(128); u[0] = j.fbz; // Uniforms.fbz is the block's first word
        dev.queue.writeBuffer(ub, 0, u);
        pass.setBindGroup(0, dev.createBindGroup({ layout: pl.getBindGroupLayout(0), entries: [{ binding: 0, resource: { buffer: ub } }] }));
      }
      pass.dispatchWorkgroups(j.n);
      pass.end();
      enc.copyBufferToBuffer(vout, 0, rb, 0, j.n * 12);
      dev.queue.submit([enc.finish()]);
      await rb.mapAsync(GPUMapMode.READ);
      out.push(Array.from(new Int32Array(rb.getMappedRange().slice(0))));
    }
    const verr = await dev.popErrorScope();
    return verr ? { error: verr.message } : { out };
  }, { shader, jobs });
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
      const got = res.out[ji].slice(i * 3, i * 3 + j.nout);
      if (got.some((g, k) => g !== j.outs[i][k])) {
        if (bad++ < 20) console.log(`MISMATCH ${j.sel[i]}  (WGSL: ${got.join(' ')})`);
      }
    }
  });
  console.log(`wgsl_check: ${total - bad}/${total} vectors match the C stages`);
  process.exit(bad ? 1 : 0);
}
main().catch((e) => { console.error(e); process.exit(1); });
