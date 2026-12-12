// compiler-worker.js : runs a self-hosted skjegg front-end compiler (skj-*.wasm)
// in a Web Worker.  It is language-neutral: each "compile" message names the
// compiler wasm to use, the tool name and argv, and the source.  The worker
// caches each compiler module by URL, writes the source into the WASI memfs,
// runs the compiler with argv [tool, ...args, "-o", outName, srcName], and posts
// back the produced bytes (a complete module for TinScheme, a relocatable object
// for the object+link languages) or the stderr diagnostics on a nonzero exit.
//
// The object+link languages hand their object to link-worker.js next; TinScheme
// emits a complete module that run-worker.js runs directly.

/* global createWASI */
importScripts("wasi-shim.js");

// url -> WebAssembly.Module, or the in-flight Promise while it loads.
var moduleCache = {};

function getModule(url) {
    if (moduleCache[url]) return moduleCache[url];
    var p = fetch(url)
        .then(function (r) {
            if (!r.ok) throw new Error(url + ": HTTP " + r.status);
            return r.arrayBuffer();
        })
        .then(function (buf) {
            var m = new WebAssembly.Module(buf);
            moduleCache[url] = m;
            return m;
        });
    moduleCache[url] = p;
    return p;
}

// Resolve the compiler module for a message: either a fetched URL (cached) or a
// module passed inline as bytes (e.g. a compiler the page has just built).
function resolveModule(msg) {
    if (msg.moduleBytes) return Promise.resolve(new WebAssembly.Module(msg.moduleBytes));
    return Promise.resolve(getModule(msg.compilerUrl));
}

// Run the compiler module once over one source, returning { bytes, stderr } or
// throwing with the stderr/exit code.  files is the shared memfs (headers plus
// sources); the compiler writes its object to outName inside a fresh memfs.
function compileOne(mod, toolName, args, files, srcName, outName) {
    var stderr = "";
    var local = {};
    for (var k in files)
        if (Object.prototype.hasOwnProperty.call(files, k)) local[k] = files[k];
    var argv = [toolName].concat(args || []).concat(["-o", outName, srcName]);
    var wasi = createWASI({
        args: argv, files: local,
        onStderr: function (s) { stderr += s; },
    });
    var inst = new WebAssembly.Instance(mod, { wasi_snapshot_preview1: wasi.imports });
    var rc = wasi.start(inst);
    var out = wasi.files[outName];
    if (rc === 0 && out && out.length > 0) return { bytes: out, stderr: stderr };
    var e = new Error(stderr || ("compiler exited with code " + rc));
    e.code = rc; e.stderr = stderr;
    throw e;
}

self.onmessage = function (ev) {
    var msg = ev.data;
    if (msg.type === "compile") {
        resolveModule(msg).then(function (mod) {
            var files = {};
            // Bundle files (e.g. C headers) are seeded first so the compiler can
            // open them (#include <stdio.h> with -Iinclude); the source overwrites
            // any same-named entry.
            if (msg.memfs) {
                for (var k in msg.memfs)
                    if (Object.prototype.hasOwnProperty.call(msg.memfs, k))
                        files[k] = msg.memfs[k];
            }
            files[msg.srcName] = msg.source;
            var r = compileOne(mod, msg.toolName, msg.args, files,
                               msg.srcName, msg.outName);
            self.postMessage(
                { type: "compiled", bytes: r.bytes.buffer, link: !!msg.link,
                  stderr: r.stderr },
                [r.bytes.buffer]
            );
        }).catch(function (e) {
            self.postMessage({ type: "error", code: e.code,
                               stderr: (e.stderr || "") + "\n" + String(e) });
        });
        return;
    }

    // A multi-file project build: compile every unit against one shared memfs of
    // sources and headers, reporting progress, then hand the objects to the page
    // to link.  This is how the playground compiles a whole compiler.
    if (msg.type === "compile-project") {
        resolveModule(msg).then(function (mod) {
            var objects = [];
            var transfer = [];
            for (var i = 0; i < msg.units.length; i++) {
                var u = msg.units[i];
                self.postMessage({ type: "project-progress",
                                   done: i, total: msg.units.length, unit: u.src });
                var r = compileOne(mod, msg.toolName, u.args || msg.args,
                                   msg.files, u.src, u.out);
                objects.push({ name: u.out, bytes: r.bytes });
                transfer.push(r.bytes.buffer);
            }
            self.postMessage({ type: "project-compiled", objects: objects,
                               total: msg.units.length }, transfer);
        }).catch(function (e) {
            self.postMessage({ type: "error", code: e.code,
                               stderr: (e.stderr || "") + "\n" + String(e) });
        });
        return;
    }
};
