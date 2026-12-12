// canvas-frame-check.js : drive the canvas animation loop (increment 2) under
// the real wasi-shim.  Run main() to init, confirm skj_frame was exported
// (--export-if-defined in the linker), then call skj_frame repeatedly the way
// the run worker does: each tick reads the event queue through poll_event and
// presents a frame, returning 1 to continue.  Feeding a key-down event must
// make it return 0 (the sample stops on a keypress).  This guards the
// now_ms/poll_event imports, the optional-export path, and the frame protocol,
// none of which the wasmtime lanes exercise.
//
// Args: <repo root> <canvas-frame .wasm>
const ROOT = Deno.args[0], WASM = Deno.args[1];
(0, eval)(Deno.readTextFileSync(ROOT + "/pages/playground/wasi-shim.js"));
const { createWASI } = globalThis;

const mod = new WebAssembly.Module(Deno.readFileSync(WASM));
let memory = null, present = null, clock = 0;
const queue = [];  // pending input events the guest will poll

const wasi = createWASI({
  args: ["canvas-frame"], files: {},
  onStderr: (s) => Deno.stderr.writeSync(new TextEncoder().encode(s)),
});
const inst = new WebAssembly.Instance(mod, {
  wasi_snapshot_preview1: wasi.imports,
  skj_canvas: {
    present: function (ptr, w, h) {
      const u8 = new Uint8Array(memory.buffer);
      if (ptr < 0 || ptr + w * h * 4 > u8.length) { present = { oob: true }; return; }
      const o = ptr + (8 * w + 10) * 4;  // pixel (10,8): inside the box for x in 0..8
      present = { w, h, p: [u8[o], u8[o+1], u8[o+2], u8[o+3]] };
    },
    now_ms: function () { return clock; },
    poll_event: function (ptr) {
      if (queue.length === 0) return 0;
      const e = queue.shift();
      const dv = new DataView(memory.buffer);
      dv.setInt32(ptr + 0, e.type, true);
      dv.setInt32(ptr + 4, e.code, true);
      dv.setInt32(ptr + 8, e.x, true);
      dv.setInt32(ptr + 12, e.y, true);
      return 1;
    },
  },
});
memory = inst.exports.memory;

const initRc = wasi.start(inst);
const frame = inst.exports.skj_frame;
const haveFrame = typeof frame === "function";

// Run the loop the way the worker does: tick until skj_frame returns 0.
let frames = 0, cont = 1;
for (let i = 0; i < 5 && cont; i++) { clock += 16; cont = frame(clock); frames++; }
const ranFrames = frames === 5 && cont === 1 && present && present.w === 64 &&
  JSON.stringify(present.p) === JSON.stringify([90, 200, 255, 255]);

// A key-down event ends the loop: skj_frame returns 0.
queue.push({ type: 1 /* SKJ_EV_KEY_DOWN */, code: 65, x: 0, y: 0 });
const stop = haveFrame ? frame(clock + 16) : 1;
const stopsOnKey = stop === 0;

const ok = initRc === 0 && haveFrame && ranFrames && stopsOnKey;
console.log("init " + initRc + " skj_frame " + (haveFrame ? "exported" : "MISSING") +
  " frames " + frames + " cont " + cont + " present " + JSON.stringify(present) +
  " stopOnKey " + stop);
console.log(ok ? "PASS  canvas frame loop + input" : "FAIL  canvas frame loop");
if (!ok) Deno.exit(1);
