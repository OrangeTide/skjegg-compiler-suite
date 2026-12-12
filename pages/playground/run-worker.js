// run-worker.js : runs a compiled program module (the .wasm the compiler
// produced) in a Web Worker and streams its stdout/stderr back.  A TinScheme
// program is a complete WASI module that writes through fd_write and exits via
// proc_exit, so the same WASI shim serves it with no memfs -- just stdout and
// stderr capture.
//
// Canvas (doc/internals/wasm-canvas-abi.md): the skj_canvas import module gives
// a program a way to draw and read input.  present blits an RGBA framebuffer
// from guest memory (posted as a frame; run.html draws it).  A program that
// exports skj_frame is animated: main() does setup and returns, and the worker
// then calls skj_frame once per ~16 ms (a worker has no requestAnimationFrame)
// until it returns 0 or the run is stopped.  now_ms and poll_event feed timing
// and input (queued from run.html) to the frame callback.
//
// Note: a program using delimited continuations (shift/reset) emits WasmFX
// stack switching, which not every engine supports; such a module may fail to
// instantiate even though it compiled.  A plain program runs anywhere.

/* global createWASI */
importScripts("wasi-shim.js");

var gMem = null;          // the running instance's memory
var gInst = null;         // the running instance
var gQueue = [];          // pending input events for poll_event
var gRunning = false;     // a frame loop is active
var gOut = [];            // stdout chunks
var gErr = "";            // stderr text

function finishRun(code) {
    var total = 0, i;
    for (i = 0; i < gOut.length; i++) total += gOut[i].length;
    var all = new Uint8Array(total), off = 0;
    for (i = 0; i < gOut.length; i++) { all.set(gOut[i], off); off += gOut[i].length; }
    self.postMessage({ type: "done", code: code,
                       stdout: new TextDecoder().decode(all), stderr: gErr });
}

// Drive the exported frame callback until it returns 0 or the run is stopped.
function startFrameLoop() {
    gRunning = true;
    function tick() {
        if (!gRunning) return;
        var cont;
        try { cont = gInst.exports.skj_frame(performance.now()); }
        catch (e) {
            gRunning = false;
            self.postMessage({ type: "run-error", message: String(e), stderr: gErr });
            return;
        }
        if (cont === 0) { gRunning = false; finishRun(0); return; }
        setTimeout(tick, 16);
    }
    tick();
}

var canvasImports = {
    present: function (ptr, w, h) {
        if (!gMem || w <= 0 || h <= 0) return;
        var u8 = new Uint8Array(gMem.buffer);
        var n = w * h * 4;
        if (ptr < 0 || ptr + n > u8.length) return;   // bounds check, drop it
        var copy = u8.slice(ptr, ptr + n);
        self.postMessage({ type: "frame", pixels: copy.buffer, w: w, h: h },
                         [copy.buffer]);
    },
    now_ms: function () { return performance.now(); },
    poll_event: function (ptr) {
        if (!gQueue.length || !gMem) return 0;
        var e = gQueue.shift();
        var d = new DataView(gMem.buffer);
        d.setInt32(ptr, e.type | 0, true);
        d.setInt32(ptr + 4, e.code | 0, true);
        d.setInt32(ptr + 8, e.x | 0, true);
        d.setInt32(ptr + 12, e.y | 0, true);
        return 1;
    },
};

self.onmessage = function (ev) {
    var msg = ev.data;
    if (msg.type === "event") { gQueue.push(msg.ev); return; }
    if (msg.type === "stop") { gRunning = false; return; }
    if (msg.type !== "run") return;

    gMem = null; gInst = null; gQueue = []; gRunning = false; gOut = []; gErr = "";
    try {
        var wasi = createWASI({
            args: ["program"],
            onStdout: function (bytes) { gOut.push(bytes); },
            onStderr: function (s) { gErr += s; },
        });
        var module = new WebAssembly.Module(new Uint8Array(msg.wasm));
        gInst = new WebAssembly.Instance(module, {
            wasi_snapshot_preview1: wasi.imports,
            skj_canvas: canvasImports,
        });
        gMem = gInst.exports.memory;
        var code = wasi.start(gInst);     // runs main (setup) and catches proc_exit

        if (gInst.exports.skj_frame) {
            if (msg.frame) { startFrameLoop(); return; }   // the runner tab drives it
            self.postMessage({ type: "needs-tab" });        // in-page: no canvas/loop
        }
        finishRun(code);
    } catch (e) {
        self.postMessage({ type: "run-error", message: String(e), stderr: gErr });
    }
};
