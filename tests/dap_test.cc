// Headless test for the `culebra dap` Debug Adapter Protocol server.
//
// Spawns `culebra dap`, drives scripted DAP sessions over its stdin/stdout
// (Content-Length-framed JSON), and asserts the full feature set: line +
// conditional breakpoints, a named multi-frame call stack with per-frame
// variables / evaluate, setVariable (incl. honouring immutability), forwarding
// the program's stdout as an `output` event, and terminating on continue. No
// JSON library and no culebra linkage — substring checks on the raw DAP stream
// are enough, and the driver waits for the `stopped` event before requesting
// state (the inspection requests must follow the pause).
//
// The adapter answers every scenario from the VM's chunk debug tables
// (`dap --vm`, the only engine since Phase 4 B7-e).
//
// Usage: dap_test <path-to-culebra>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

static int to_child = -1, from_child = -1;
static pid_t child = -1;
static std::string acc;  // accumulated DAP stream from the child

static void fail(const char* what) {
  std::fprintf(stderr, "dap_test FAIL: %s\nstream so far:\n%s\n", what,
               acc.c_str());
  if (child > 0) ::kill(child, SIGKILL);
  std::exit(1);
}

static void send(const std::string& json) {
  std::string frame =
      "Content-Length: " + std::to_string(json.size()) + "\r\n\r\n" + json;
  size_t off = 0;
  while (off < frame.size()) {
    ssize_t n = ::write(to_child, frame.data() + off, frame.size() - off);
    if (n <= 0) fail("write to adapter");
    off += static_cast<size_t>(n);
  }
}

// Read from the child until `needle` appears in the accumulated stream, or a
// ~10s budget elapses.
static void read_until(const char* needle) {
  if (acc.find(needle) != std::string::npos) return;
  for (int waited = 0; waited < 10000;) {
    struct pollfd p{from_child, POLLIN, 0};
    int r = ::poll(&p, 1, 500);
    if (r < 0) fail("poll");
    if (r == 0) {
      waited += 500;
      continue;
    }
    char buf[4096];
    ssize_t n = ::read(from_child, buf, sizeof(buf));
    if (n <= 0) fail("adapter closed the stream early");
    acc.append(buf, static_cast<size_t>(n));
    if (acc.find(needle) != std::string::npos) return;
  }
  fail((std::string("timed out waiting for: ") + needle).c_str());
}

static void must_contain(const char* needle) {
  if (acc.find(needle) == std::string::npos)
    fail((std::string("missing in stream: ") + needle).c_str());
}

static const char* g_culebra = nullptr;
// The engine flag the adapter is spawned with. Always named, never left to
// the default (docs/internals/vm.md §2).
static constexpr const char* g_engine = "--vm";

// Write `src` to a temp file and return its path.
static std::string write_program(const char* name, const char* src) {
  const char* tmpdir = std::getenv("TMPDIR");
  std::string path =
      std::string(tmpdir && *tmpdir ? tmpdir : "/tmp") + "/" + name;
  FILE* f = std::fopen(path.c_str(), "w");
  if (!f) fail("cannot write temp program");
  std::fputs(src, f);
  std::fclose(f);
  return path;
}

// Fork a fresh `culebra dap`, wiring its stdio to to_child / from_child and
// resetting the accumulated stream. Each scenario runs against its own server.
static void spawn_adapter() {
  acc.clear();
  int in_pipe[2], out_pipe[2];
  if (::pipe(in_pipe) || ::pipe(out_pipe)) fail("pipe");
  child = ::fork();
  if (child < 0) fail("fork");
  if (child == 0) {
    ::dup2(in_pipe[0], 0);
    ::dup2(out_pipe[1], 1);
    ::close(in_pipe[0]); ::close(in_pipe[1]);
    ::close(out_pipe[0]); ::close(out_pipe[1]);
    ::execlp(g_culebra, g_culebra, "dap", g_engine, (char*)nullptr);
    _exit(127);
  }
  ::close(in_pipe[0]);
  ::close(out_pipe[1]);
  to_child = in_pipe[1];
  from_child = out_pipe[0];
}

static void disconnect_and_wait() {
  send("{\"type\":\"request\",\"command\":\"disconnect\"}");
  ::close(to_child);
  int status = 0;
  for (int i = 0; i < 20; i++) {
    if (::waitpid(child, &status, WNOHANG) == child) break;
    ::usleep(100000);
  }
}

static std::string S(const std::string& s) { return "\"" + s + "\""; }

// Scenario 1: line breakpoint, single frame, variables, evaluate, setVariable
// (incl. immutability), and live effect on continue.
static void scenario_basic() {
  // Breakpoint goes on line 3 (`let total`); x/y are bound there, total isn't.
  // `x` is mutable so setVariable can change it; `y` stays `let` (immutable).
  std::string path = write_program(
      "culebra_dap_basic.cul",
      "let mut x = 10\nlet y = 20\nlet total = x + y\nIO.inspect(total)\n");
  spawn_adapter();

  send("{\"type\":\"request\",\"command\":\"initialize\"}");
  read_until("\"event\":\"initialized\"");
  send("{\"type\":\"request\",\"command\":\"launch\",\"arguments\":{"
       "\"program\":" + S(path) + ",\"stopOnEntry\":false}}");
  send("{\"type\":\"request\",\"command\":\"setBreakpoints\","
       "\"arguments\":{\"source\":{\"path\":" + S(path) +
       "},\"breakpoints\":[{\"line\":3}]}}");
  send("{\"type\":\"request\",\"command\":\"configurationDone\"}");

  read_until("\"event\":\"stopped\"");
  must_contain("\"reason\":\"breakpoint\"");

  send("{\"type\":\"request\",\"command\":\"stackTrace\","
       "\"arguments\":{\"threadId\":1}}");
  read_until("\"command\":\"stackTrace\"");
  must_contain("\"line\":3");

  send("{\"type\":\"request\",\"command\":\"scopes\","
       "\"arguments\":{\"frameId\":1}}");
  read_until("\"command\":\"scopes\"");
  send("{\"type\":\"request\",\"command\":\"variables\","
       "\"arguments\":{\"variablesReference\":1}}");
  read_until("\"command\":\"variables\"");
  must_contain("\"name\":\"x\"");
  must_contain("\"value\":\"10\"");
  must_contain("\"name\":\"y\"");

  send("{\"type\":\"request\",\"command\":\"evaluate\","
       "\"arguments\":{\"expression\":\"x + y\",\"frameId\":1,"
       "\"context\":\"watch\"}}");
  read_until("\"command\":\"evaluate\"");
  must_contain("\"result\":\"30\"");

  send("{\"type\":\"request\",\"command\":\"setVariable\","
       "\"arguments\":{\"variablesReference\":1,\"name\":\"x\","
       "\"value\":\"99\"}}");
  read_until("\"command\":\"setVariable\"");
  must_contain("\"value\":\"99\"");

  // setVariable on the immutable `let y` is rejected (success=false).
  send("{\"type\":\"request\",\"command\":\"setVariable\","
       "\"arguments\":{\"variablesReference\":1,\"name\":\"y\","
       "\"value\":\"5\"}}");
  read_until("ImmutableError");
  must_contain("\"success\":false");

  send("{\"type\":\"request\",\"command\":\"continue\","
       "\"arguments\":{\"threadId\":1}}");
  read_until("\"event\":\"terminated\"");
  // total = x + y was computed after the edit, so the program prints 119
  // (99 + 20), confirming setVariable changed live execution.
  must_contain("\"event\":\"output\"");
  must_contain("119");
  disconnect_and_wait();
}

// Scenario 2: a named multi-frame call stack with per-frame variables and
// evaluate. Paused inside inner(), called by outer(), called from the top level.
static void scenario_call_stack() {
  std::string path = write_program(
      "culebra_dap_stack.cul",
      "fn inner(n) {\n"        // 1
      "  let z = n + 1\n"      // 2
      "  z\n"                  // 3  <- breakpoint; n + z bound here
      "}\n"                    // 4
      "fn outer(a) {\n"        // 5
      "  let b = inner(a)\n"   // 6
      "  b\n"                  // 7
      "}\n"                    // 8
      "let r = outer(10)\n"    // 9
      "IO.inspect(r)\n");         // 10
  spawn_adapter();

  send("{\"type\":\"request\",\"command\":\"initialize\"}");
  read_until("\"event\":\"initialized\"");
  send("{\"type\":\"request\",\"command\":\"launch\",\"arguments\":{"
       "\"program\":" + S(path) + ",\"stopOnEntry\":false}}");
  send("{\"type\":\"request\",\"command\":\"setBreakpoints\","
       "\"arguments\":{\"source\":{\"path\":" + S(path) +
       "},\"breakpoints\":[{\"line\":3}]}}");
  send("{\"type\":\"request\",\"command\":\"configurationDone\"}");
  read_until("\"event\":\"stopped\"");

  send("{\"type\":\"request\",\"command\":\"stackTrace\","
       "\"arguments\":{\"threadId\":1}}");
  read_until("\"command\":\"stackTrace\"");
  // Three named frames: inner (line 3) <- outer (line 6) <- main (line 9).
  must_contain("\"name\":\"inner\"");
  must_contain("\"name\":\"outer\"");
  must_contain("\"name\":\"main\"");

  // Top frame (inner): n and z are local.
  send("{\"type\":\"request\",\"command\":\"variables\","
       "\"arguments\":{\"variablesReference\":1}}");
  read_until("\"command\":\"variables\"");
  must_contain("\"name\":\"z\"");

  // Frame 2 (outer): its own local `a`, evaluated in that frame, is 10.
  send("{\"type\":\"request\",\"command\":\"evaluate\","
       "\"arguments\":{\"expression\":\"a\",\"frameId\":2,"
       "\"context\":\"watch\"}}");
  read_until("\"command\":\"evaluate\"");
  must_contain("\"result\":\"10\"");
  disconnect_and_wait();
}

// Scenario 3: a conditional breakpoint on the sole statement of a loop body
// (whose STATEMENT wrapper the optimizer collapses) stops only when the
// condition holds.
static void scenario_conditional_bp() {
  std::string path = write_program(
      "culebra_dap_cond.cul",
      "fn run() {\n"           // 1
      "  let mut sum = 0\n"    // 2
      "  for i in 0..5 {\n"    // 3
      "    sum = sum + i\n"    // 4  <- conditional breakpoint (i == 3)
      "  }\n"                  // 5
      "  sum\n"                // 6
      "}\n"                    // 7
      "IO.inspect(run())\n");     // 8
  spawn_adapter();

  send("{\"type\":\"request\",\"command\":\"initialize\"}");
  read_until("\"event\":\"initialized\"");
  send("{\"type\":\"request\",\"command\":\"launch\",\"arguments\":{"
       "\"program\":" + S(path) + ",\"stopOnEntry\":false}}");
  send("{\"type\":\"request\",\"command\":\"setBreakpoints\","
       "\"arguments\":{\"source\":{\"path\":" + S(path) +
       "},\"breakpoints\":[{\"line\":4,\"condition\":\"i == 3\"}]}}");
  send("{\"type\":\"request\",\"command\":\"configurationDone\"}");
  read_until("\"event\":\"stopped\"");

  // The loop only stopped because i reached 3.
  send("{\"type\":\"request\",\"command\":\"evaluate\","
       "\"arguments\":{\"expression\":\"i\",\"frameId\":1,"
       "\"context\":\"watch\"}}");
  read_until("\"command\":\"evaluate\"");
  must_contain("\"result\":\"3\"");

  send("{\"type\":\"request\",\"command\":\"continue\","
       "\"arguments\":{\"threadId\":1}}");
  read_until("\"event\":\"terminated\"");
  must_contain("10");  // sum of 0..4
  disconnect_and_wait();
}

// Scenario 4: the bodies a parser collapses past their STATEMENT wrapper —
// a one-expression lambda, a `cond` arm, a one-statement `try` — are still
// places a breakpoint lands, and a call from the debug console does not
// re-enter the machinery that is holding the thread.
static void scenario_collapsed_bodies() {
  std::string path = write_program(
      "culebra_dap_collapsed.cul",
      "fn pick(n) {\n"                  // 1
      "  cond {\n"                      // 2
      "    n > 1 => n * 10,\n"          // 3  <- breakpoint (a cond arm)
      "    _ => 0,\n"                   // 4
      "  }\n"                           // 5
      "}\n"                             // 6
      "let double = fn (v) { v + v }\n" // 7
      "let a = try { pick(2) } catch e { 0 }\n"  // 8
      "IO.inspect(double(a))\n");       // 9
  spawn_adapter();

  send("{\"type\":\"request\",\"command\":\"initialize\"}");
  read_until("\"event\":\"initialized\"");
  send("{\"type\":\"request\",\"command\":\"launch\",\"arguments\":{"
       "\"program\":" + S(path) + ",\"stopOnEntry\":false}}");
  send("{\"type\":\"request\",\"command\":\"setBreakpoints\","
       "\"arguments\":{\"source\":{\"path\":" + S(path) +
       "},\"breakpoints\":[{\"line\":3}]}}");
  send("{\"type\":\"request\",\"command\":\"configurationDone\"}");
  read_until("\"event\":\"stopped\"");

  // The arm's own line, inside pick, called from the try body on line 8.
  send("{\"type\":\"request\",\"command\":\"stackTrace\","
       "\"arguments\":{\"threadId\":1}}");
  read_until("\"command\":\"stackTrace\"");
  must_contain("\"name\":\"pick\",\"line\":3");
  must_contain("\"name\":\"main\",\"line\":8");

  // Calling a user function from the console runs it to completion instead of
  // stopping again at the breakpoint it passes through.
  send("{\"type\":\"request\",\"command\":\"evaluate\","
       "\"arguments\":{\"expression\":\"pick(3)\",\"frameId\":1,"
       "\"context\":\"repl\"}}");
  read_until("\"command\":\"evaluate\"");
  must_contain("\"result\":\"30\"");

  send("{\"type\":\"request\",\"command\":\"continue\","
       "\"arguments\":{\"threadId\":1}}");
  read_until("\"event\":\"terminated\"");
  must_contain("40");  // double(pick(2))
  disconnect_and_wait();
}

// Scenario 5: a generator is a frame of the call stack while its body runs:
// stopped inside it after a resume, the stack is the body on top of whoever
// resumed it, each with its own locals.
static void scenario_generator_frame() {
  std::string path = write_program(
      "culebra_dap_gen.cul",
      "fn count(n) {\n"          // 1
      "  mut k = 0\n"            // 2
      "  while k < n {\n"        // 3
      "    yield k\n"            // 4
      "    k += 1\n"             // 5  <- breakpoint: the second resume
      "  }\n"                    // 6
      "}\n"                      // 7
      "fn drive() {\n"           // 8
      "  mut seen = 40\n"        // 9
      "  for v in count(3) {\n"  // 10
      "    seen += v\n"          // 11
      "  }\n"                    // 12
      "  seen\n"                 // 13
      "}\n"                      // 14
      "IO.inspect(drive())\n");  // 15
  spawn_adapter();

  send("{\"type\":\"request\",\"command\":\"initialize\"}");
  read_until("\"event\":\"initialized\"");
  send("{\"type\":\"request\",\"command\":\"launch\",\"arguments\":{"
       "\"program\":" + S(path) + ",\"stopOnEntry\":false}}");
  send("{\"type\":\"request\",\"command\":\"setBreakpoints\","
       "\"arguments\":{\"source\":{\"path\":" + S(path) +
       "},\"breakpoints\":[{\"line\":5}]}}");
  send("{\"type\":\"request\",\"command\":\"configurationDone\"}");
  read_until("\"event\":\"stopped\"");

  send("{\"type\":\"request\",\"command\":\"stackTrace\","
       "\"arguments\":{\"threadId\":1}}");
  read_until("\"command\":\"stackTrace\"");
  must_contain("\"name\":\"count\",\"line\":5");
  // The resumer is at the last statement it ran: a `for`'s advance is not a
  // statement boundary of its own.
  must_contain("\"name\":\"drive\",\"line\":11");
  must_contain("\"name\":\"main\",\"line\":15");

  // The body's own local, in the frame it was restored to.
  send("{\"type\":\"request\",\"command\":\"evaluate\","
       "\"arguments\":{\"expression\":\"k + n\",\"frameId\":1,"
       "\"context\":\"watch\"}}");
  read_until("\"command\":\"evaluate\"");
  must_contain("\"result\":\"3\"");
  // And the resumer's, one frame out.
  send("{\"type\":\"request\",\"command\":\"evaluate\","
       "\"arguments\":{\"expression\":\"seen + 2\",\"frameId\":2,"
       "\"context\":\"watch\"}}");
  read_until("\"result\":\"42\"");

  send("{\"type\":\"request\",\"command\":\"setBreakpoints\","
       "\"arguments\":{\"source\":{\"path\":" + S(path) +
       "},\"breakpoints\":[]}}");
  send("{\"type\":\"request\",\"command\":\"continue\","
       "\"arguments\":{\"threadId\":1}}");
  read_until("\"event\":\"terminated\"");
  must_contain("43");  // 40 + 0 + 1 + 2
  disconnect_and_wait();
}

// Scenario 6: showing a value runs its `__str__`, and letting go of one runs
// its `drop` — the program's code, run for the debugger. One that fails is
// shown as its failure, neither stops at its own breakpoint or `debugger`
// statement, and the program goes on from where it is parked.
static void scenario_code_run_for_debugger() {
  std::string path = write_program(
      "culebra_dap_str.cul",
      "class Loud {\n"                       // 1
      "  __str__() {\n"                      // 2
      "    debugger\n"                       // 3  <- no stop, and no prompt
      "    throw 'boom'\n"                   // 4  <- breakpoint, never reached
      "  }\n"                                // 5
      "}\n"                                  // 6
      "class Odd { __str__() { 42 } }\n"     // 7
      "class Res {\n"                        // 8
      "  __drop__() { IO.inspect('gone') }\n"  // 9  <- breakpoint, never reached
      "}\n"                                  // 10
      "let loud = Loud()\n"                  // 11
      "let odd = Odd()\n"                    // 12
      "let n = 4242\n"                       // 13
      "IO.inspect(n + 1)\n");                // 14 <- breakpoint
  spawn_adapter();

  send("{\"type\":\"request\",\"command\":\"initialize\"}");
  read_until("\"event\":\"initialized\"");
  send("{\"type\":\"request\",\"command\":\"launch\",\"arguments\":{"
       "\"program\":" + S(path) + ",\"stopOnEntry\":false}}");
  send("{\"type\":\"request\",\"command\":\"setBreakpoints\","
       "\"arguments\":{\"source\":{\"path\":" + S(path) +
       "},\"breakpoints\":[{\"line\":4},{\"line\":9},{\"line\":14}]}}");
  send("{\"type\":\"request\",\"command\":\"configurationDone\"}");
  read_until("\"event\":\"stopped\"");

  send("{\"type\":\"request\",\"command\":\"variables\","
       "\"arguments\":{\"variablesReference\":1}}");
  read_until("\"command\":\"variables\"");
  must_contain("\"name\":\"loud\",\"value\":\"<uncaught: boom\\n  at ");
  must_contain("\"name\":\"odd\","
               "\"value\":\"<TypeError: __str__ must return a String>\"");
  must_contain("\"name\":\"n\",\"value\":\"4242\"");

  // The same at the console: the expression has its value, and that is how
  // the value shows.
  send("{\"type\":\"request\",\"command\":\"evaluate\","
       "\"arguments\":{\"expression\":\"loud\",\"frameId\":1,"
       "\"context\":\"repl\"}}");
  read_until("\"result\":\"<uncaught: boom\\n  at ");

  // The answer is shown and then let go of, which is where its `drop` runs.
  send("{\"type\":\"request\",\"command\":\"evaluate\","
       "\"arguments\":{\"expression\":\"Res()\",\"frameId\":1,"
       "\"context\":\"repl\"}}");
  read_until("\"result\":\"Res {}\"");

  send("{\"type\":\"request\",\"command\":\"continue\","
       "\"arguments\":{\"threadId\":1}}");
  read_until("\"event\":\"terminated\"");
  must_contain("gone");
  must_contain("4243");
  // One stop in all: the breakpoint the program itself reached.
  size_t first = acc.find("\"event\":\"stopped\"");
  if (acc.find("\"event\":\"stopped\"", first + 1) != std::string::npos)
    fail("the debugger's own code stopped at a breakpoint");
  disconnect_and_wait();
}

// Scenario 7: a variable set to a value of another type at a stop. The
// statement after it computes with the new value as the program would have:
// the compile proves nothing past a stop about what a slot holds (x + y,
// two Longs as written, would otherwise run as Long arithmetic).
static void scenario_set_variable_type() {
  std::string path = write_program(
      "culebra_dap_set_type.cul",
      "let mut x = 10\nlet y = 20\nlet total = x + y\nIO.inspect(total)\n");
  spawn_adapter();

  send("{\"type\":\"request\",\"command\":\"initialize\"}");
  read_until("\"event\":\"initialized\"");
  send("{\"type\":\"request\",\"command\":\"launch\",\"arguments\":{"
       "\"program\":" + S(path) + ",\"stopOnEntry\":false}}");
  send("{\"type\":\"request\",\"command\":\"setBreakpoints\","
       "\"arguments\":{\"source\":{\"path\":" + S(path) +
       "},\"breakpoints\":[{\"line\":3}]}}");
  send("{\"type\":\"request\",\"command\":\"configurationDone\"}");
  read_until("\"event\":\"stopped\"");

  send("{\"type\":\"request\",\"command\":\"setVariable\","
       "\"arguments\":{\"variablesReference\":1,\"name\":\"x\","
       "\"value\":\"1.5\"}}");
  read_until("\"command\":\"setVariable\"");
  must_contain("\"value\":\"1.5\"");

  send("{\"type\":\"request\",\"command\":\"continue\","
       "\"arguments\":{\"threadId\":1}}");
  read_until("\"event\":\"terminated\"");
  must_contain("21.5");
  disconnect_and_wait();
}

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: dap_test <culebra>\n");
    return 2;
  }
  g_culebra = argv[1];

  scenario_basic();
  scenario_call_stack();
  scenario_conditional_bp();
  scenario_collapsed_bodies();
  scenario_generator_frame();
  scenario_code_run_for_debugger();
  scenario_set_variable_type();
  std::printf("dap_test OK (%s)\n", g_engine);
  return 0;
}
