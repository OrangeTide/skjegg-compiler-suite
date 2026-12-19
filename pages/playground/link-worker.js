// link-worker.js : runs the self-hosted skjegg WASM linker (skj-ld.wasm) in a
// Web Worker.  The object+link languages (BASIC, Pascal, MooScript) compile to a
// relocatable WASM object; this worker links that object against the language's
// runtime objects into a complete module that run-worker.js runs.
//
// A "link" message carries the compiled object bytes and either a list of
// runtime objects (url + memfs name) or, for a bulkier runtime like C's libc, a
// single gzipped `ar` archive (msg.archive): one fetch, compressed, that the
// worker gunzips to the `.a` and hands whole to the linker.  skj-ld.wasm reads
// archives and pulls only the members a program actually references, so the
// worker writes the archive as one memfs file and lets the linker dead-strip;
// it no longer splits the archive itself.  Either way the worker runs the linker
// with argv ["skj-ld", "-o", outName, objName, ...inputs] and posts back the
// produced module bytes or the stderr diagnostics on a nonzero exit.

/* global createWASI */
importScripts("wasi-shim.js");

var moduleCache = {};   // url -> WebAssembly.Module | Promise
var bytesCache = {};    // url -> Uint8Array | Promise
var archiveCache = {};  // url -> Uint8Array (the gunzipped .a) | Promise

// Decompress a gzip stream with the platform's built-in DecompressionStream.
function gunzip(u8) {
    var ds = new DecompressionStream("gzip");
    var stream = new Blob([u8]).stream().pipeThrough(ds);
    return new Response(stream).arrayBuffer().then(function (buf) {
        return new Uint8Array(buf);
    });
}

// Fetch and gunzip a `.a.gz`, returning the whole `ar` archive bytes.  The
// linker parses the archive and selects members, so no splitting happens here.
function getArchive(url) {
    if (archiveCache[url]) return archiveCache[url];
    var p = fetch(url).then(function (r) {
        if (!r.ok) throw new Error(url + ": HTTP " + r.status);
        return r.arrayBuffer();
    }).then(function (buf) {
        return gunzip(new Uint8Array(buf));
    }).then(function (ar) {
        archiveCache[url] = ar;
        return ar;
    });
    archiveCache[url] = p;
    return p;
}

// The memfs name for an archive url: its basename without the `.gz` (rt/c.a.gz
// -> c.a).  Matches what index.html prints in the console.
function archiveName(url) {
    return url.replace(/^.*\//, "").replace(/\.gz$/, "");
}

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

function getBytes(url) {
    if (bytesCache[url]) return bytesCache[url];
    var p = fetch(url)
        .then(function (r) {
            if (!r.ok) throw new Error(url + ": HTTP " + r.status);
            return r.arrayBuffer();
        })
        .then(function (buf) {
            var u = new Uint8Array(buf);
            bytesCache[url] = u;
            return u;
        });
    bytesCache[url] = p;
    return p;
}

self.onmessage = function (ev) {
    var msg = ev.data;
    if (msg.type !== "link") return;

    var stderr = "";
    var runtime = msg.runtime || [];
    // The runtime inputs are a list of individually-served objects (each a url
    // the worker fetches, or inline bytes the page already fetched and
    // gunzipped), plus optionally one gzipped ar archive (msg.archive) the linker
    // pulls members from on demand.  A language may use either or both: C ships
    // only its libc archive, Pascal only loose objects, and Kobold a force-linked
    // start object (which carries main) alongside its runtime archive.  The
    // archive goes last so the loose objects' symbols win and it resolves only
    // what is left.
    var rtsPromise = Promise.all(runtime.map(function (rt) {
              if (rt.bytes)
                  return Promise.resolve({ name: rt.name,
                                           bytes: new Uint8Array(rt.bytes) });
              return Promise.resolve(getBytes(rt.url)).then(function (b) {
                  return { name: rt.name, bytes: b };
              });
          })).then(function (rts) {
              if (!msg.archive)
                  return rts;
              return Promise.resolve(getArchive(msg.archive)).then(function (ar) {
                  return rts.concat([{ name: archiveName(msg.archive),
                                       bytes: ar }]);
              });
          });

    Promise.all([Promise.resolve(getModule(msg.linkerUrl)), rtsPromise])
      .then(function (res) {
        var mod = res[0];
        var rts = res[1];
        var files = {};
        var names = [];
        // Either one object (single-file languages) or a set of objects (a
        // multi-file project build, e.g. a whole compiler).
        if (msg.objects) {
            msg.objects.forEach(function (o) {
                files[o.name] = new Uint8Array(o.bytes);
                names.push(o.name);
            });
        } else {
            files[msg.objName] = new Uint8Array(msg.objBytes);
            names.push(msg.objName);
        }
        rts.forEach(function (rt) {
            files[rt.name] = rt.bytes;
            names.push(rt.name);
        });
        // --export-if-defined lets a program export an optional entry (e.g. the
        // canvas frame callback skj_frame) without failing when it is absent.
        var optexp = [];
        (msg.exportsIfDefined || []).forEach(function (n) {
            optexp.push("--export-if-defined", n);
        });
        var argv = [msg.toolName, "-o", msg.outName].concat(optexp).concat(names);
        var wasi = createWASI({
            args: argv,
            files: files,
            onStderr: function (s) { stderr += s; },
        });
        var inst = new WebAssembly.Instance(mod, {
            wasi_snapshot_preview1: wasi.imports,
        });
        var rc = wasi.start(inst);
        var out = wasi.files[msg.outName];
        if (rc === 0 && out && out.length > 0) {
            self.postMessage(
                { type: "linked", bytes: out.buffer, stderr: stderr },
                [out.buffer]
            );
        } else {
            self.postMessage({
                type: "error",
                code: rc,
                stderr: stderr || ("linker exited with code " + rc),
            });
        }
    }).catch(function (e) {
        self.postMessage({ type: "error", stderr: stderr + "\n" + String(e) });
    });
};
