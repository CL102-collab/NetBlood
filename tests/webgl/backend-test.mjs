// SPDX-License-Identifier: GPL-2.0-only
import { createServer } from 'node:http';
import { readFile } from 'node:fs/promises';
import { join } from 'node:path';

const { chromium } = await import(process.env.PLAYWRIGHT_MODULE || 'playwright-core');
const work = process.argv[2];
const index = `<!doctype html>
<meta charset="utf-8">
<link rel="icon" href="data:,">
<canvas id="canvas" width="224" height="168"></canvas>
<script type="module">
import run from './backend.mjs';
await run({canvas: document.querySelector('#canvas')});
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
try {
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  browser = await chromium.launch({
    executablePath: process.env.CHROMIUM_BIN,
    args: ['--use-gl=angle', '--use-angle=swiftshader', '--enable-unsafe-swiftshader'],
  });
  const page = await browser.newPage();
  const result = new Promise((resolve, reject) => {
    const timeout = setTimeout(() => reject(new Error('Timed out waiting for WebGL test results')), 60000);
    function done(error) {
      clearTimeout(timeout);
      if (error) reject(error);
      else resolve();
    }
    page.on('pageerror', done);
    page.on('console', message => {
      const line = message.text();
      console.log(line);
      if (line === 'PASS: browser WebGL renderer smoke checks') done();
      if (line.startsWith('FAIL:') || line.startsWith('WebGL error')) done(new Error(line));
    });
  });
  await Promise.all([page.goto(`http://127.0.0.1:${server.address().port}/`), result]);
} finally {
  await browser?.close();
  server.close();
}
