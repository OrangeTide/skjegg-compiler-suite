// canvas-gfx-check.js : run a program that draws with the shared <skjgfx.h>
// library and presents the result, and assert the exact pixels.  This guards
// the increment-3 library end to end: the linker pulling skjgfx from the C
// archive, the geometry landing the right pixels, and present carrying the
// buffer to the host.  The wasmtime lanes do not exercise the canvas imports.
//
// Args: <repo root> <canvas-gfx .wasm>
const ROOT = Deno.args[0], WASM = Deno.args[1];
(0, eval)(Deno.readTextFileSync(ROOT + "/pages/playground/wasi-shim.js"));
const { createWASI } = globalThis;

const mod = new WebAssembly.Module(Deno.readFileSync(WASM));
let got = null, memory = null;
const wasi = createWASI({
  args: ["canvas-gfx"], files: {},
  onStderr: (s) => Deno.stderr.writeSync(new TextEncoder().encode(s)),
});
const inst = new WebAssembly.Instance(mod, {
  wasi_snapshot_preview1: wasi.imports,
  skj_canvas: {
    present: function (ptr, w, h) {
      const u8 = new Uint8Array(memory.buffer);
      if (ptr < 0 || ptr + w * h * 4 > u8.length) { got = { oob: true }; return; }
      const px = (x, y) => { const o = ptr + (y * w + x) * 4; return [u8[o], u8[o+1], u8[o+2], u8[o+3]]; };
      got = {
        w, h,
        bg: px(1, 1),        // untouched background
        fill: px(12, 12),    // inside fill_rect(8,8,16,16)
        line: px(30, 40),    // on the white row-40 line
        rim: px(48, 20),     // on the circle rim (cx+r, cy)
      };
    },
    now_ms: function () { return 0; },
    poll_event: function () { return 0; },
  },
});
memory = inst.exports.memory;
const rc = wasi.start(inst);

const eq = (a, b) => JSON.stringify(a) === JSON.stringify(b);
const ok = rc === 0 && got && got.w === 64 && got.h === 48 &&
  eq(got.bg, [10, 12, 20, 255]) &&
  eq(got.fill, [200, 40, 40, 255]) &&
  eq(got.line, [255, 255, 255, 255]) &&
  eq(got.rim, [255, 255, 255, 255]);
console.log("exit " + rc + " " + JSON.stringify(got));
console.log(ok ? "PASS  canvas skjgfx library" : "FAIL  canvas skjgfx");
if (!ok) Deno.exit(1);
