// Run the committed Playground wasm and hold it to the native executor.
//
// The artifacts under site/playground/ are what GitHub Pages serves, and no
// runner has emsdk — so this checks the build that shipped rather than one it
// makes. All it needs is node and a culebra binary.
//
// Every case runs TWICE in one wasm instance, because that is what the page
// does: worker.js instantiates once and reuses it for every Run click, so
// anything the engine leaves in the Runtime outlives the run that made it.
// A single run is the shape a smoke test falls into naturally, and the one
// shape that cannot see it (docs/internals/vm.md §13.6).
//
//   node tools/playground/smoke.mjs <culebra-binary> [basic|full]

import fs from "node:fs";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { root, workRoot, loadPlayground } from "./wasm.mjs";

const [bin, variant = "basic"] = process.argv.slice(2);
if (!bin) {
  console.error("usage: smoke.mjs <culebra-binary> [basic|full]");
  process.exit(2);
}

const caseDir = path.join(root, "tools/playground/cases");
const cases = fs.readdirSync(caseDir).filter((f) => f.endsWith(".cul")).sort();
if (cases.length === 0) {
  console.error("smoke: no cases in tools/playground/cases");
  process.exit(2);
}

const playground = await loadPlayground(variant);

// stdout and stderr reach the page through one channel, so the native side is
// merged too. The cases keep the two apart — a case either prints or throws —
// so the merge cannot reorder anything.
// Both run a case from the same place by the same repo-relative path: native
// from the checkout's root, the wasm from where worker.js stages the checkout
// (workRoot). An error's trace then names the file alike.
function native(rel) {
  const r = spawnSync(path.resolve(bin), ["--vm", rel],
                      { cwd: root, encoding: "utf8" });
  return { out: r.stdout + r.stderr, failed: r.status !== 0 };
}

function wasm(rel, src) {
  return playground.run(`${workRoot}/${rel}`, src);
}

let bad = 0;

// One wasm-only property, with no native side to compare against: the engine's
// answer for where a program saves has to be inside the subtree worker.js
// mounts IDBFS on. `Sys.data_dir` resolves through HOME, which emscripten sets
// rather than this repo, so nothing here would notice the two drifting apart —
// and the failure is silent, since a write to the unmounted path succeeds and
// then disappears with the page. Asked before the cases run, because a case is
// free to move HOME (data_dir.cul does) and this must read the default. The
// mount point is read out of the shipped worker rather than restated here —
// otherwise the comparison only ever holds this file to itself.
const workerSrc = fs.readFileSync(
    path.join(root, "site/playground/worker.js"), "utf8");
const SAVE_ROOT = workerSrc.match(/^const SAVE_ROOT = "([^"]+)";$/m)?.[1];
if (!SAVE_ROOT) {
  console.error("smoke: no SAVE_ROOT in site/playground/worker.js");
  process.exit(2);
}
const probe = await wasm("save_root_probe.cul",
                         'println(Sys.data_dir("probe"))\n');
if (probe.out.trim() !== `${SAVE_ROOT}/probe`) {
  console.error(`FAIL save root: worker.js mounts IDBFS at ${SAVE_ROOT}, ` +
                `but Sys.data_dir("probe") answers ${probe.out.trim()}`);
  bad++;
}

for (const name of cases) {
  const file = path.join(caseDir, name);
  const rel = path.relative(root, file);
  const src = fs.readFileSync(file, "utf8");
  const want = native(rel);
  for (let run = 1; run <= 2; run++) {
    let got;
    try {
      got = await wasm(rel, src);
    } catch (e) {
      console.error(`FAIL ${name} run ${run}: wasm trapped: ${e?.message}`);
      bad++;
      continue;
    }
    if (got.out !== want.out || got.failed !== want.failed) {
      console.error(`FAIL ${name} run ${run}`);
      console.error(`  native --vm (failed=${want.failed}):\n${want.out}`);
      console.error(`  wasm ${variant} (failed=${got.failed}):\n${got.out}`);
      bad++;
    }
  }
}

if (bad > 0) {
  console.error(`playground smoke: ${bad} mismatch(es)`);
  process.exit(1);
}
console.log(
  `playground smoke OK (${variant}: ${cases.length} cases, twice each)`);
