// Synth Studio's program: the source the page hands its runner for one Play,
// and the way back from the line numbers of that program to the editor's.
//
// The editor's text (or the part of it selected) runs inside a function, so
// that its last expression is a value whatever comes before it; a tail then
// renders that value as a WAV. In the browser the tail writes it as a file,
// which the worker hands the page when the run ends (worker.js's `collect`);
// the desktop app (examples/synth-studio) runs the program with
// Isolate.spawn_source, which has no file to write beside, so there the WAV's
// bytes are the program's value. The page plays the WAV itself, so the
// sound outlives the run and Stop is the page's to do.
//
// No DOM and no imports, so node can load this for tools/playground/'s test,
// which runs what it builds on the wasm.

// Repo-relative, as every path the worker is given is (it lands under /work).
// The WAV is written beside the program, which is how the tail finds it.
const DIR = "studio";
const WAV = "out.wav";
export const ENTRY = `${DIR}/main.cul`;
export const OUT = `${DIR}/${WAV}`;

const HEAD = "let __studio_value = (fn () {";

// Lines HEAD puts before the editor's first. Locations in the program are this
// much further down than in the editor.
const LINE_OFFSET = 1;

// A value that ends on its own plays to its end; one that does not (an
// oscillator, a loop) plays for `seconds`. An Array is samples already, as
// Audio's own functions answer them: one channel, or `[left, right]`.
// `out` says how the WAV leaves: "file" or "value" (above).
function tail(seconds, out) {
  const wav = `__studio_wav(__studio_value, ${Number(seconds).toFixed(3)})`;
  const last = out === "value" ? wav : `FS.write(FS.join(FS.dirname(Sys.script), "${WAV}"), ${wav})`;
  return `})()
let __studio_wav = fn (value, seconds) {
  let sound = if value is Array {
    Audio.Sound(value)
  } else if value is SynthSignal | SynthEnvelope | SynthVoices {
    let sides = try {
      Synth.render(value, channels: 2)
    } catch ValueError {
      Synth.render(value, seconds, channels: 2)
    }
    Audio.Sound(sides)
  } else {
    throw "Studio plays the value of the last expression, a Synth part or an Array of samples; this one is {type_of(value)}"
  }
  sound.data()
}
${last}
`;
}

// `selection` is `{ from, to }` in the editor's text, or null for all of it.
// A selection runs after the whole lines above it, so it can use what they
// define; the part of its first line before it is blanked rather than dropped,
// which keeps every location in it where it is in the editor. `lines` is how
// many of the editor's lines the program carries.
export function buildProgram(source, selection, seconds, out = "file") {
  let body = source;
  if (selection && selection.to > selection.from) {
    const lineStart = source.slice(0, selection.from).lastIndexOf("\n") + 1;
    // A column counts UTF-8 bytes, so the blank is as many spaces.
    const lead = " ".repeat(new TextEncoder().encode(source.slice(lineStart, selection.from)).length);
    body = source.slice(0, lineStart) + lead + source.slice(selection.from, selection.to);
  }
  return { src: `${HEAD}\n${body}\n${tail(seconds, out)}`, lines: body.split("\n").length };
}

// What a run printed, for the editor: when it failed, the calls of its error
// that are in the program put back as the editor's, and `line` the innermost's
// (null when there is none). Only an error's own lines are read, `  at
// <entry>:LINE:COL` (without the entry where it has no trace) and the code
// under one, so what the program printed stays as it was. A call past the
// editor's lines is in the head or the tail: it says nothing about the code,
// so it is left out.
const CALL = new RegExp(
  String.raw`^(  at (?:${ENTRY.replace(/[.]/g, "\\.")}:)?)(\d+)(:\d+.*\n?)(?: +\d+( \| .*\n +\| .*\n?))?`, "gm");

export function editorReport(text, failed, lines) {
  if (!failed) return { text, line: null };
  let line = null;
  const out = text.replace(CALL, (whole, at, l, rest, code) => {
    const n = Number(l) - LINE_OFFSET;
    if (n < 1 || n > lines) return "";
    if (line === null) line = n;
    return `${at}${n}${rest}${code ? String(n).padStart(7) + code : ""}`;
  });
  return { text: out, line };
}

// --- the harmonics of what a Play rendered ---------------------------------
//
// A second program, run once the sound plays, reads the WAV the Play left and
// answers its pitch and the levels of its harmonics every FRAME_SECONDS, for
// the frames from `from` up to `to` (to the end when null): `{frames, hz,
// harmonics}`, `frames` how many the whole sound has, `hz[t]` the pitch in Hz
// (nil where there is none) and `harmonics[t]` HARMONICS levels in dBFS,
// DB_FLOOR at the least (nil where `hz[t]` is). So the page runs it a part at
// a time, the first one short, and need not wait for the whole. Each part is
// read with MARGIN frames of sound on either side, which makes its frames
// those of the whole sound read at once. The channels are heard as one, their
// mean. In the browser it reads the WAV beside it and writes its answer as
// JSON beside that; in the desktop app the WAV is its argument and its answer
// is its value, so it names no namespace the app is not built with
// (examples/synth-studio/main.cul).
const ANALYSIS = "analysis.json";
export const ANALYSIS_ENTRY = `${DIR}/analysis.cul`;
export const ANALYSIS_OUT = `${DIR}/${ANALYSIS}`;
export const FRAME_SECONDS = 0.01;
export const HARMONICS = 40;
export const DB_FLOOR = -80;
const MARGIN = 10;
// The pitches looked for: a bass's lowest note to a soprano's highest.
const PITCH_LOW = 40;
const PITCH_HIGH = 2000;

export function buildAnalysis(out = "file", from = 0, to = null) {
  const wav = out === "value" ? "Sys.argv[0]" : `FS.read(FS.join(FS.dirname(Sys.script), "${WAV}"))`;
  const analysis = `(fn (wav, from, to) {
  # The 16-bit WAV that Audio.Sound's data() writes: its samples from byte 44.
  __raise("ValueError", "Studio's analysis reads a 16-bit WAV") if wav.slice(36, 40) != "data"
  let channels = String.unpack("u16", wav, at: 22, count: 1)[0]
  let rate = String.unpack("u32", wav, at: 24, count: 1)[0]
  __raise("ValueError", "Studio's analysis reads a rate in hundreds of samples a second") if rate % 100 != 0
  let hop = rate / 100
  let samples = (wav.size() - 44) / (2 * channels)
  let frames = (samples + hop - 1) / hop
  let end = Math.min(to ?? frames, frames)
  let lo = Math.max(0, from - ${MARGIN})
  let hi = Math.min(frames, end + ${MARGIN})
  let count = Math.min(samples, hi * hop) - lo * hop
  let pcm = String.unpack("i16", wav, at: 44 + lo * hop * 2 * channels, count: count * channels)
  let mono = channels == 1
    ? pcm.map(|x| x / 32768.0)
    : iota(count).map(|i| (pcm[2 * i] + pcm[2 * i + 1]) / 65536.0)
  let pitch = Audio.pitch(mono, ${PITCH_LOW}.0, ${PITCH_HIGH}.0, rate)
  let found = Audio.harmonics(mono, pitch.hz, count: ${HARMONICS}, rate: rate)
  let floor = 10.0 ** (${DB_FLOOR}.0 / 20.0)
  let db = |a| a <= floor ? ${DB_FLOOR}.0 : Math.round(200.0 * Math.log(a) / Math.log(10.0)) / 10.0
  let mine = |xs| xs.slice(from - lo, end - lo)
  {
    frames: frames,
    hz: mine(pitch.hz).map(|f| f == nil ? nil : Math.round(f * 100.0) / 100.0),
    harmonics: mine(found.harmonics).map(|h| h == nil ? nil : h.map(db)),
  }
})(${wav}, ${from}, ${to ?? "nil"})`;
  return out === "value"
    ? `${analysis}\n`
    : `FS.write(FS.join(FS.dirname(Sys.script), "${ANALYSIS}"), JSON.stringify(${analysis}))\n`;
}
