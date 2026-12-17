// Playground worker: owns the WASM instance so the page never blocks.
// Stop = the main thread terminates this worker and spawns a fresh one.

import { engineImports, mixerDecoder } from "./audio-engine.js";
import { workerMidi } from "./web-midi.js";
import { workerPage } from "./web-page.js";
import { workerWake } from "./worker-wake.js";

// Two builds ship (see build.sh): culebra-full adds JSPI, which is what makes
// the TUI tab's Term.read_key and Canvas.present able to wait — without it a
// TUI script sees no keys and a Canvas game never yields to the worker's
// message queue, so neither takes input. JSPI alone decides the build.
//
// The WebGPU device is a separate axis. It used to gate the build too, which
// cost every JSPI browser that could not produce a device (Firefox on Linux,
// hardware acceleration off, a VM) the interactive TUI and Canvas as well as
// the GPU — a much larger loss than the one being avoided. tensorlib reports
// gpu_available() false when no device is handed in and routes every op to
// the CPU, so the full build is safe without one.
//
// Pick by capability, never by browser version (Chrome 137 shipping JSPI is
// exactly what broke version-sniffing detectors elsewhere).
const hasJSPI = typeof WebAssembly.Suspending === "function";

// The device is acquired here, in JS, and handed to wasm fully formed, which
// is what lets every C++ entry point stay synchronous — the async surface is
// this file, not the library. Without it tensorlib's WebGPU init dereferences
// an undefined device ("cannot read properties of undefined (reading
// 'queue')").
async function acquireDevice() {
  if (!hasJSPI || !navigator.gpu) return null;
  try {
    const adapter = await navigator.gpu.requestAdapter();
    return adapter ? await adapter.requestDevice() : null;
  } catch {
    return null;
  }
}

// Not awaited yet: the device no longer picks the build, so its two round
// trips have nothing the import is waiting on and can run alongside it.
const devicePromise = acquireDevice();
const useFullBuild = hasJSPI;

const { default: createCulebra } = await import(
  useFullBuild ? "./culebra-full.js" : "./culebra-basic.js"
);
// Only set the key when there is a device: emdawnwebgpu hands whatever it
// finds under it to importJsDevice, which has no null check.
const device = await devicePromise;
const mod = await createCulebra(
  device ? { preinitializedWebGPUDevice: device } : {}
);

// --- Durable save directory -----------------------------------------------
//
// `Sys.data_dir(app)` resolves through HOME, which emscripten sets to
// /home/web_user — so the engine needs no wasm branch of its own and a
// program that saves natively saves here too, from the same source. What
// MEMFS cannot do is outlive the page, so that one subtree is IDBFS:
// populated before the first run, flushed after each one. Everything else
// stays MEMFS — /work is re-staged per run and holds nothing worth keeping.
const SAVE_ROOT = "/home/web_user/.local/share";
let saveDurable = false;
// syncfs is not reentrant over one mount, so flushes queue rather than race.
let saveFlush = Promise.resolve();

function syncfs(populate) {
  return new Promise((resolve, reject) => {
    mod.FS.syncfs(populate, (err) => (err ? reject(err) : resolve()));
  });
}

function flushSaves() {
  if (!saveDurable) return saveFlush;
  saveFlush = saveFlush.then(() => syncfs(false)).catch(() => {});
  return saveFlush;
}

try {
  // `-lidbfs.js` registers the backend on FS.filesystems; Module.IDBFS is the
  // same object when the glue exports it, and neither is worth guessing at.
  const idbfs = mod.FS.filesystems?.IDBFS || mod.IDBFS;
  mod.FS.mkdirTree(SAVE_ROOT);
  mod.FS.mount(idbfs, {}, SAVE_ROOT);
  await syncfs(true);  // whatever an earlier visit left
  saveDurable = true;
} catch (err) {
  // Private browsing, storage turned off, or a build without IDBFS. The
  // directory still exists and still takes writes — it just does not survive
  // the page. A program must not fail over where it happens to be running.
  saveDurable = false;
}

// --- TUI key/mouse input --------------------------------------------------
//
// Term.read_key (full build only; see term.h) suspends the wasm call via
// JSPI until self.__waitForKey resolves. The main thread forwards xterm.js's
// onData bytes here as "key" messages (app.js) — a keystroke or an SGR mouse
// report arrives as one onData call and is passed through verbatim;
// culebra's _parse_event already tells them apart. A key arriving with
// nobody waiting (the interpreter is busy between polls) is queued rather
// than dropped, so fast typing/clicking isn't lost.
const keyQueue = [];
let pendingKeyResolve = null;

function deliverKey(key) {
  if (pendingKeyResolve) {
    const resolve = pendingKeyResolve;
    pendingKeyResolve = null;
    resolve(key);
  } else {
    keyQueue.push(key);
  }
}

self.__waitForKey = (timeoutMs) => {
  if (keyQueue.length > 0) return Promise.resolve(keyQueue.shift());
  return new Promise((resolve) => {
    let done = false;
    const timer = setTimeout(() => {
      if (done) return;
      done = true;
      pendingKeyResolve = null;
      resolve("");
    }, timeoutMs);
    pendingKeyResolve = (key) => {
      if (done) return;
      done = true;
      clearTimeout(timer);
      resolve(key);
    };
  });
};

// --- Canvas frame pacing / input ------------------------------------------
//
// Canvas.present() (canvas.h, full build) suspends via JSPI on self.__nextFrame
// until the main thread's requestAnimationFrame loop forwards a "tick", pacing
// the game to the display. Unlike keys these are NOT queued: present() waits for
// the *next* tick after it's called, so an unheeded tick between frames is just
// dropped. A setTimeout fallback keeps a backgrounded tab (where rAF stalls)
// from wedging the run.
// A page that opens on its first screen (app.js's view-only pages) asks for
// the run to stop at the first present(): the frame is drawn, and nothing
// advances until the play button's "resume". The rAF fallback below is what
// the hold has to get past — its whole point is that a stalled tab keeps
// going, and here the stall is deliberate.
let pendingFrameResolve = null;
let holdFirstFrame = false;
let heldFrameResolve = null;
self.__nextFrame = () => {
  if (holdFirstFrame) {
    return new Promise((resolve) => {
      heldFrameResolve = () => {
        holdFirstFrame = false;
        heldFrameResolve = null;
        resolve();
      };
    });
  }
  return new Promise((resolve) => {
    let done = false;
    const timer = setTimeout(() => {
      if (done) return;
      done = true;
      pendingFrameResolve = null;
      resolve();
    }, 100);
    pendingFrameResolve = () => {
      if (done) return;
      done = true;
      clearTimeout(timer);
      resolve();
    };
  });
};

// Input state the wasm side polls synchronously (canvas.h's _wasm_canvas_*).
self.__canvasButtons = 0;
self.__canvasMouseX = 0;
self.__canvasMouseY = 0;
self.__canvasMouseButtons = 0;
// Audio playback state, per handle: set optimistically by stdlib/audio_web.h's
// EM_JS calls, corrected by the main thread's "soundState" / "musicState"
// messages (a failed decode, a one-shot or a non-looping track ending).
self.__musicPlaying = {};
self.__soundsPlaying = {};

// Tones, schedules and graphs play on the page's AudioWorklet
// (audio-worklet.js), which stdlib/audio_web.h sends each call over the port
// the page hands over ("audioPort"); the worklet answers where the stream is
// and how long each schedule has held. A Sound loaded is decoded here for the
// mixer, by the decoders a native build has (audio-engine.wasm, an instance
// of its own), into __soundPcm, which a schedule's slots are filled from.
self.__audioPort = null;
self.__audioStatus = null;
self.__soundPcm = {};

// MIDI (the page's Web MIDI, for stdlib/audio_web.h) and Page.socket (the
// page itself, for page_web.h), waking one wait as they come.
const wake = workerWake(self);
const onMidi = workerMidi(self, postMessage, wake);
const onPage = workerPage(self, wake);

self.__decodeForMixer = await (async () => {
  try {
    const { instance } = await WebAssembly.instantiateStreaming(fetch("./audio-engine.wasm"), engineImports);
    return mixerDecoder(instance.exports);
  } catch {
    return null;  // no decoder: a schedule's Sounds stay silent, as an undecodable one is
  }
})();

// Two independent facts now, so the page reports them separately: `backend`
// is whether waits work (TUI keys, Canvas frames), `gpu` is where Tensor runs.
postMessage({
  type: "ready",
  backend: useFullBuild ? "full" : "basic",
  gpu: device !== null,
});

// Output streams live: wasm_main.cc's StreamingBuf posts "output" messages
// directly (via EM_ASM's plain `postMessage`, i.e. this same worker's global
// scope) the moment std::cout/cerr flushes — those never pass through this
// onmessage handler at all. This handler only owns the run/key protocol.
let running = false;

// --- in-memory filesystem ----------------------------------------------------
// MEMFS mirrors the repository layout under /work, so a program's own path and
// the paths it reads are the same strings they would be in a checkout. That is
// what lets an example's source be byte-identical here and natively:
// `FS.dirname(Sys.script) + "/assets/x.png"` resolves either way.
const MEMFS_ROOT = "/work";
// And a program runs from there, as from a checkout's root: a path it opens
// relative to that resolves the same, and an error's trace names its file as
// `examples/x.cul` would be named there, not `work/examples/x.cul`.
mod.FS.mkdirTree(MEMFS_ROOT);
mod.FS.chdir(MEMFS_ROOT);

function mkdirp(dir) {
  let cur = "";
  for (const part of dir.split("/")) {
    if (!part) continue;
    cur += "/" + part;
    try { mod.FS.mkdir(cur); } catch (err) { /* already there */ }
  }
}

// Every path the page sends is repo-relative and lands under /work. A `..`
// would climb out of it — as far as the IDBFS mount, which outlives the page
// — so none is accepted. Today no link can produce one (the browser folds
// `..` out of the URL before the entry is fetched, so such a project never
// loads), but that is a property of the fetch, not of this function.
function underWork(rel) {
  if (rel.split("/").includes("..")) throw new Error("path leaves the project: " + rel);
  return MEMFS_ROOT + "/" + rel;
}

function writeFile(path, data) {
  mkdirp(path.slice(0, path.lastIndexOf("/")));
  mod.FS.writeFile(path, data);
}

// Fetch every file the project carries beside its entry and drop it where the
// program expects it — imported modules as much as data, since the loader
// opens both the same way. Paths are repo-relative and `base` is where they
// are served from: the page's own directory for a catalog example, a CDN
// prefix for a project loaded from GitHub (app.js's project model).
const staged = new Set();

async function stageProgram(msg) {
  const rel = msg.path || "main.cul";
  const path = underWork(rel);
  writeFile(path, msg.src);          // so FS.read(Sys.script) works too
  // Files are immutable, so each is fetched once; the batch goes out at once
  // rather than one round trip per file.
  const pending = (msg.files || []).filter((file) => !staged.has(msg.base + file));
  const bodies = await Promise.all(pending.map(async (file) => {
    const res = await fetch(msg.base + file);
    if (!res.ok) throw new Error("file " + file + ": HTTP " + res.status);
    return new Uint8Array(await res.arrayBuffer());
  }));
  pending.forEach((file, i) => {
    writeFile(underWork(file), bodies[i]);
    staged.add(msg.base + file);
  });
  return path;
}

onmessage = async (e) => {
  const { type } = e.data;
  if (type === "key") {
    deliverKey(e.data.key);
    return;
  }
  if (type === "tick") {
    if (pendingFrameResolve) pendingFrameResolve();
    return;
  }
  if (type === "resume") {
    if (heldFrameResolve) heldFrameResolve();
    else holdFirstFrame = false;   // the hold had not been reached yet
    return;
  }
  if (type === "input") {
    self.__canvasButtons = e.data.buttons;
    // Arbitrary-key state (Canvas.key / key_queue / typed): the held names
    // replace wholesale; presses and typed characters append to capped queues
    // (oldest first out), matching the native backend's 256-entry cap.
    if (e.data.keys) self.__canvasKeysHeld = new Set(e.data.keys);
    const KEY_QUEUE_CAP = 256;
    if (e.data.keyEvents) {
      const q = self.__canvasKeyQueue || (self.__canvasKeyQueue = []);
      q.push(...e.data.keyEvents);
      if (q.length > KEY_QUEUE_CAP) q.splice(0, q.length - KEY_QUEUE_CAP);
    }
    if (e.data.chars) {
      const q = self.__canvasCharQueue || (self.__canvasCharQueue = []);
      q.push(...e.data.chars);
      if (q.length > KEY_QUEUE_CAP) q.splice(0, q.length - KEY_QUEUE_CAP);
    }
    return;
  }
  if (type === "canvasMouse") {
    self.__canvasMouseX = e.data.x;
    self.__canvasMouseY = e.data.y;
    self.__canvasMouseButtons = e.data.buttons;
    return;
  }
  if (onMidi(e.data) || onPage(e.data)) return;
  if (type === "audioPort") {
    // The worklet's word on the stream: [where it is, then id and held
    // samples for each schedule], dated by the worklet on the wall clock.
    self.__audioPort = e.data.port;
    self.__audioPort.onmessage = (w) => {
      const s = w.data.status;
      const held = {};
      for (let i = 1; i + 1 < s.length; i += 2) held[s[i]] = s[i + 1];
      self.__audioStatus = { pos: s[0], at: w.data.at, held };
    };
    return;
  }
  if (type === "musicState") {
    self.__musicPlaying[e.data.id] = e.data.playing;
    return;
  }
  if (type === "soundState") {
    // A one-shot ended (or failed to decode) on the main thread; correct the
    // optimistic play-state the wasm side wrote.
    self.__soundsPlaying[e.data.id] = e.data.playing;
    return;
  }
  if (type === "canvasScreenScale") {
    // Read synchronously by _wasm_canvas_screen_scale (canvas.h) to size the
    // screen layer. Unlike termSize, which is settled before the program runs,
    // this changes mid-run: the pane is resized, or the Canvas tab is shown
    // for the first time and finally has a width to measure.
    self.__canvasScreenScale = e.data.scale;
    return;
  }
  if (type === "termSize") {
    // Read synchronously by _wasm_term_cols/rows (term.h) — a Worker has its
    // own global scope, so app.js can't set these directly and sends them
    // as a message instead. Must arrive before the program runs.
    self.__termCols = e.data.cols;
    self.__termRows = e.data.rows;
    return;
  }
  if (type === "flush") {
    // The page is going away (app.js's pagehide). Best effort by nature: the
    // browser may kill this worker before the write lands, which is why a run
    // also flushes on its own cadence below.
    await flushSaves();
    return;
  }
  if (type !== "run" || running) return;  // ignore a Run while one is in flight
  running = true;
  keyQueue.length = 0;
  pendingKeyResolve = null;
  pendingFrameResolve = null;
  holdFirstFrame = !!e.data.holdFirstFrame;
  heldFrameResolve = null;
  self.__canvasButtons = 0;
  self.__canvasMouseButtons = 0;
  self.__canvasKeysHeld = new Set();
  self.__canvasKeyQueue = [];
  self.__canvasCharQueue = [];
  self.__musicPlaying = {};
  self.__soundsPlaying = {};

  // `collect` names files the program writes for the page (repo-relative, as
  // `files` are): each is handed back with "done", and one a run did not write
  // must not be the last run's, so they go first.
  const collect = e.data.collect || [];
  for (const rel of collect) {
    try { mod.FS.unlink(underWork(rel)); } catch { /* not there */ }
  }

  const t0 = performance.now();
  let rc = 1;
  // A game loop never returns, so flushing only at the end would never flush
  // it at all. Canvas.present yields to this worker's event loop every frame
  // (JSPI), which is what lets a timer fire while a run is in flight.
  const saveTimer = saveDurable ? setInterval(flushSaves, 5000) : 0;
  try {
    // JSPI makes run_culebra return a promise in the full build; TUI/GPU
    // waits suspend beneath it. Nothing in the C++ call chain is async.
    const path = await stageProgram(e.data);
    // Newline-separated rather than an array: ccall marshals one string, and an
    // argument that contains a newline is not a thing examples.json can spell.
    const args = (e.data.args || []).join("\n");
    rc = await mod.ccall("run_culebra", "number", ["string", "string", "string"],
                         [e.data.src, path, args], { async: useFullBuild });
  } catch (err) {
    postMessage({ type: "output", text: "internal error: " + err });
  }
  clearInterval(saveTimer);
  const ms = performance.now() - t0;  // the program's time, not the flush's
  await flushSaves();
  running = false;
  const files = {};
  for (const rel of collect) {
    try { files[rel] = mod.FS.readFile(underWork(rel)); } catch { /* not written */ }
  }
  postMessage({ type: "done", rc, ms, files }, Object.values(files).map((b) => b.buffer));
};
