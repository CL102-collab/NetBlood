// SPDX-License-Identifier: GPL-2.0-only
import { createServer } from 'node:http';
import { readFile } from 'node:fs/promises';
import { join } from 'node:path';

const { chromium } = await import(process.env.PLAYWRIGHT_MODULE || 'playwright-core');
const work = process.argv[2];
const webgpu = process.argv[3] === '--webgpu';
const renderer = webgpu ? 'WebGPU' : 'WebGL';
const index = `<!doctype html>
<meta charset="utf-8">
<link rel="icon" href="data:,">
<canvas id="canvas" width="224" height="168"></canvas>
<script type="module">
import run from './backend.mjs';
await run({canvas: document.querySelector('#canvas'), arguments: ${JSON.stringify(webgpu ? ['--webgpu'] : [])}});
</script>`;
const files = new Map([
  ['/', 'text/html'],
  ['/backend.mjs', 'text/javascript'],
  ['/backend.wasm', 'application/wasm'],
]);
const server = createServer(async (request, response) => {
  const type = files.get(request.url);
  if (!type) {
    response.writeHead(404).end();
    return;
  }
  try {
    const data = request.url === '/' ? index : await readFile(join(work, request.url.slice(1)));
    response.writeHead(200, {
      'Content-Type': type,
      'Cross-Origin-Opener-Policy': 'same-origin',
      'Cross-Origin-Embedder-Policy': 'require-corp',
    }).end(data);
  } catch (error) {
    console.error(error);
    response.writeHead(500).end();
  }
});

let browser;
let timeout;
try {
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  // The headless compositor needs Vulkan backing for the Dawn canvas textures.
  const rendererArgs = webgpu ? [
    '--enable-unsafe-webgpu', '--enable-features=Vulkan', '--use-vulkan=swiftshader', '--disable-vulkan-surface',
  ] : ['--use-gl=angle'];
  browser = await chromium.launch({
    executablePath: process.env.CHROMIUM_BIN,
    args: [...rendererArgs, '--use-angle=swiftshader', '--enable-unsafe-swiftshader'],
  });
  const page = await browser.newPage();
  const result = new Promise((resolve, reject) => {
    timeout = setTimeout(() => reject(new Error(`Timed out waiting for ${renderer} test results`)), 120000);
    page.on('pageerror', reject);
    page.on('console', message => {
      const line = message.text();
      console.log(line);
      if (line === `PASS: browser ${renderer} renderer smoke checks`) resolve();
      if (message.type() === 'error' || /^(FAIL:|WebGL error|WebGPU error|WebGPU device lost)/.test(line)) {
        reject(new Error(line));
      }
    });
  });
  await Promise.all([page.goto(`http://127.0.0.1:${server.address().port}/`), result]);
} finally {
  clearTimeout(timeout);
  await browser?.close();
  server.close();
}
