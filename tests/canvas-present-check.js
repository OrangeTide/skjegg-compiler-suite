// canvas-present-check.js : instantiate a canvas program under the real
// wasi-shim and a present stub, and assert the host received the exact
// framebuffer. This guards the backend's __skj_canvas_ import prefix, the
// linker's pass-through of the skj_canvas import, and the run worker's reading
// of guest memory, none of which the wasmtime lanes exercise.
//
// Args: <repo root> <canvas .wasm>
const ROOT = Deno.args[0], WASM = Deno.args[1];
(0, eval)(Deno.readTextFileSync(ROOT + "/pages/playground/wasi-shim.js"));
const { createWASI } = globalThis;

const mod = new WebAssembly.Module(Deno.readFileSync(WASM));
let got = null, memory = null;
const wasi = createWASI({
  args: ["canvas"], files: {},
  onStderr: (s) => Deno.stderr.writeSync(new TextEncoder().encode(s)),
});
const inst = new WebAssembly.Instance(mod, {
  wasi_snapshot_preview1: wasi.imports,
  skj_canvas: {
    present: function (ptr, w, h) {
      const u8 = new Uint8Array(memory.buffer);
      if (ptr < 0 || ptr + w * h * 4 > u8.length) { got = { oob: true }; return; }
      const px = (x, y) => { const o = ptr + (y * w + x) * 4; return [u8[o], u8[o+1], u8[o+2], u8[o+3]]; };
      got = { w, h, p00: px(0, 0), p10_5: px(10, 5) };
    },
    // The host always supplies the whole skj_canvas module; a program that
    // includes <skjcanvas.h> imports these even when it only draws.
    now_ms: function () { return 0; },
    poll_event: function () { return 0; },
  },
});
memory = inst.exports.memory;
const rc = wasi.start(inst);

// expected: fb[y*W+x] = rgba(x*4, y*5, 128, 255)
const ok = rc === 0 && got && got.w === 64 && got.h === 48 &&
  JSON.stringify(got.p00) === JSON.stringify([0, 0, 128, 255]) &&
  JSON.stringify(got.p10_5) === JSON.stringify([40, 25, 128, 255]);
console.log("exit " + rc + " present " + JSON.stringify(got));
console.log(ok ? "PASS  canvas present import chain" : "FAIL  canvas present");
if (!ok) Deno.exit(1);
