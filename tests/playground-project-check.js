// Replicate the playground's project-build data path against the REAL wasms and
// the REAL wasi-shim: parse the bundle, compile every unit with skj-cc.wasm,
// link the objects with skj-ld.wasm, then self-test by compiling a snippet with
// the freshly built compiler. This exercises the same logic the workers run,
// minus the postMessage plumbing (the DOM harness covers the UI side).
const ROOT = Deno.args[0];
const SELF = ROOT + "/build/wasm-selfhost";
const BUNDLE = Deno.args[1];

// load the real shim -> sets globalThis.createWASI
const shimSrc = Deno.readTextFileSync(ROOT + "/pages/playground/wasi-shim.js");
(0, eval)(shimSrc);
const { createWASI } = globalThis;

const dec = new TextDecoder();
function compileOne(mod, tool, args, files, src, out) {
  let stderr = "";
  const local = {};
  for (const k in files) local[k] = files[k];
  const argv = [tool, ...args, "-o", out, src];
  const wasi = createWASI({ args: argv, files: local, onStderr: (s) => { stderr += s; } });
  const inst = new WebAssembly.Instance(mod, { wasi_snapshot_preview1: wasi.imports });
  const rc = wasi.start(inst);
  const o = wasi.files[out];
  if (rc === 0 && o && o.length > 0) return o;
  throw new Error("compile " + src + " rc=" + rc + " " + stderr);
}

const cflags = ["-DCC_WASM","-Ibuild","-Iir","-Ibackend","-Iwasm","-Iinclude","-Ilibc","-Iruntime","-Icc","-Icpp"];

// 1. parse the bundle, derive the memfs and the unit list (as the page does)
const bundle = JSON.parse(Deno.readTextFileSync(BUNDLE));
const files = {};
const units = [];
for (const f of bundle.files) {
  files[f.path] = f.content;
  if (f.unit) units.push({ src: f.path, out: "obj/" + f.path.replace(/\//g, "_").replace(/\.c$/, ".o") });
}
console.log("bundle: " + bundle.files.length + " files, " + units.length + " units");

// 2. compile every unit with the real skj-cc.wasm
const ccMod = new WebAssembly.Module(Deno.readFileSync(SELF + "/skj-cc.wasm"));
const t0 = performance.now();
const objects = [];
for (const u of units) {
  const bytes = compileOne(ccMod, "skj-cc", cflags, files, u.src, u.out);
  objects.push({ name: u.out, bytes });
}
console.log("compiled " + objects.length + " objects in " + ((performance.now() - t0) / 1000).toFixed(1) + "s");

// 3. link the objects with the real skj-ld.wasm (objects-array path)
const ldMod = new WebAssembly.Module(Deno.readFileSync(SELF + "/skj-ld.wasm"));
const lfiles = {};
const names = [];
for (const o of objects) { lfiles[o.name] = o.bytes; names.push(o.name); }
let lerr = "";
const lwasi = createWASI({ args: ["skj-ld", "-o", "skj-cc.wasm", ...names], files: lfiles, onStderr: (s) => { lerr += s; } });
const linst = new WebAssembly.Instance(ldMod, { wasi_snapshot_preview1: lwasi.imports });
const lrc = lwasi.start(linst);
const built = lwasi.files["skj-cc.wasm"];
if (lrc !== 0 || !built || !built.length) { console.log("LINK FAIL rc=" + lrc + " " + lerr); Deno.exit(1); }
console.log("linked skj-cc.wasm: " + built.length + " bytes");

// 4. self-test: compile a snippet with the freshly built compiler
const builtMod = new WebAssembly.Module(built);
files["selftest.c"] = "#include <stdio.h>\nint main(void){ return 0; }\n";
const obj2 = compileOne(builtMod, "skj-cc", ["-Iinclude"], files, "selftest.c", "selftest.o");
console.log("self-test: the built compiler produced a " + obj2.length + "-byte object");
console.log(obj2.length > 0 ? "\nPROJECT BUILD PATH OK" : "\nFAIL");
if (!(obj2.length > 0)) Deno.exit(1);
