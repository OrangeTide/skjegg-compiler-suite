// canvas2d-check.js : run a Canvas-2D program that animates through a
// requestAnimationFrame callback, and assert the frames and pixels.  Guards
// increment 3 end to end: the linker pulling canvas2d/skjgfx from the C archive,
// the callback compiled to a wasm call_indirect, the engine's exported
// skj_frame, and the present import.  The wasmtime lanes do not reach the
// canvas imports.
//
// Args: <repo root> <canvas2d .wasm>
const ROOT = Deno.args[0], WASM = Deno.args[1];
(0, eval)(Deno.readTextFileSync(ROOT + "/pages/playground/wasi-shim.js"));
const { createWASI } = globalThis;

const mod = new WebAssembly.Module(Deno.readFileSync(WASM));
let memory = null, last = null, presents = 0;
const wasi = createWASI({
  args: ["canvas2d"], files: {},
  onStderr: (s) => Deno.stderr.writeSync(new TextEncoder().encode(s)),
});
const inst = new WebAssembly.Instance(mod, {
  wasi_snapshot_preview1: wasi.imports,
  skj_canvas: {
    present: function (ptr, w, h) {
      const u8 = new Uint8Array(memory.buffer);
      presents++;
      if (ptr < 0 || ptr + w * h * 4 > u8.length) { last = { oob: true }; return; }
      const px = (x, y) => { const o = ptr + (y * w + x) * 4; return [u8[o], u8[o+1], u8[o+2], u8[o+3]]; };
      last = {
        w, h,
        bg: px(0, 0),        // background
        rect: px(12, 12),    // inside the red rect
        rect2: px(20, 17),   // red rect interior
        tri: px(47, 10),     // inside the green triangle
        outside: px(41, 2),  // outside the triangle
      };
    },
    now_ms: function () { return 0; },
    poll_event: function () { return 0; },
  },
});
memory = inst.exports.memory;
const initRc = wasi.start(inst);

const frame = inst.exports.skj_frame;
let cont = 1, n = 0;
for (let i = 0; i < 10 && cont; i++) { cont = frame(i * 16); n++; }

const eq = (a, b) => JSON.stringify(a) === JSON.stringify(b);
const ok = initRc === 0 && typeof frame === "function" && n === 3 && presents === 3 &&
  cont === 0 && last && last.w === 64 && last.h === 48 &&
  eq(last.bg, [0, 0, 0, 255]) &&
  eq(last.rect, [255, 0, 0, 255]) &&
  eq(last.rect2, [255, 0, 0, 255]) &&
  eq(last.tri, [0, 255, 0, 255]) &&
  eq(last.outside, [0, 0, 0, 255]);
console.log("init " + initRc + " frames " + n + " presents " + presents +
  " cont " + cont + " " + JSON.stringify(last));
console.log(ok ? "PASS  canvas2d engine + rAF loop" : "FAIL  canvas2d engine");
if (!ok) Deno.exit(1);
