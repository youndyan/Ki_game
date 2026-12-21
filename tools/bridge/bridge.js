#!/usr/bin/env node
/**
 * ki-game bridge: receive STT text from the board (USB serial or BLE) and
 * paste it into the currently focused input field.
 *
 * Wire protocol (one line per message):
 *   T:<utf8 text>\n   device -> PC, ASR result; pasted into focused input
 *   R:1\n             device -> PC, recording started (info only)
 *   R:0\n             device -> PC, recording stopped (info only)
 *   S:<state>\n       device -> PC, optional status text (info only)
 *
 * Usage:
 *   node bridge.js                  auto: serial, fall back to BLE;
 *                                   unplug USB -> switch to BLE automatically,
 *                                   replug USB -> switch back automatically.
 *   node bridge.js --transport=serial --port=/dev/cu.usbmodemXXXX
 *   node bridge.js --transport=ble   stay on BLE
 */
const { spawn, spawnSync } = require("child_process");
const net = require("net");
const fs = require("fs");
const path = require("path");
const { pasteText, runAction } = require("./lib/keyboard");

const args = process.argv.slice(2);
const arg = (name, def) => {
  const hit = args.find((a) => a.startsWith(`--${name}=`));
  return hit ? hit.slice(name.length + 3) : def;
};
const has = (name) => args.includes(`--${name}`);

const HTTP_PORT = parseInt(arg("http-port", "23341"), 10);
const SERIAL_BAUD = parseInt(arg("baud", "115200"), 10);
let transportMode = arg("transport", "auto"); // auto | serial | ble
/* Display verbosity ONLY. Default shows connection changes, recognised text
 * and errors; --verbose restores the full diagnostic stream. No functional
 * behaviour (paste / keyboard / transport switching) depends on this flag. */
const VERBOSE = has("verbose") || process.env.KG_BRIDGE_VERBOSE === "1";

function log(msg) {
  console.log(`[ki-bridge] ${msg}`);
}
function vlog(msg) {
  if (VERBOSE) log(msg);
}

/* ---------------------------------------------------------- line dispatch */
const recent = new Map();
function handleLine(raw, source) {
  const line = String(raw).replace(/\r$/, "").trim();
  if (!line) return;

  /* K: keyboard commands must NEVER be deduped: repeated arrow presses send
   * identical lines and all must reach the OS. Handle them first. */
  if (line.startsWith("K:")) {
    const action = line.slice(2).trim();
    const allowed = ["enter", "backspace", "selectAll", "undo", "clear", "up", "down", "left", "right"];
    if (allowed.includes(action)) {
      vlog(`key action: ${action} (${source})`);
      runAction(action);
    } else {
      log(`unknown key action: ${action}`);
    }
    return;
  }

  const now = Date.now();
  const dedupe = line.startsWith("T:") ? 5000 : 120;
  if (recent.has(line) && now - recent.get(line) < dedupe) return;
  recent.set(line, now);
  if (recent.size > 64) {
    for (const [k, t] of recent) if (now - t > 5000) recent.delete(k);
  }

  if (line.startsWith("T:")) {
    const text = line.slice(2);
    if (!text) return;
    /* The recognised text is the one thing worth showing by default. */
    log(`识别: ${text}`);
    pasteText(text);
  } else if (line.startsWith("R:")) {
    vlog(`recording ${line.slice(2) === "1" ? "started" : "stopped"} (${source})`);
  } else if (line.startsWith("S:")) {
    vlog(`status (${source}): ${line.slice(2)}`);
  } else if (line.startsWith("I:")) {
    vlog(`identity (${source}): ${line.slice(2)}`);
  } else if (line.includes("kg voice") || line.includes("kg prov")) {
    /* Device-side init/diagnostic logs -> verbose only. */
    vlog(`dev: ${line.slice(0, 160)}`);
  }
}

function feedChunk(buf, source) {
  /* One line buffer per source so bytes from different ports never interleave. */
  if (!state.bufs[source]) state.bufs[source] = "";
  /* First-byte diagnostic (verbose only): which port actually carries data. */
  if (!state.seenSource[source]) {
    state.seenSource[source] = true;
    vlog(`DATA from ${source}: ${JSON.stringify(buf.toString("utf8").slice(0, 80))}`);
  }
  state.bufs[source] += buf.toString("utf8");
  let idx;
  while ((idx = state.bufs[source].indexOf("\n")) >= 0) {
    const line = state.bufs[source].slice(0, idx);
    state.bufs[source] = state.bufs[source].slice(idx + 1);
    handleLine(line, source);
  }
}

const state = {
  bufs: {},              // source -> partial line buffer
  seenSource: {},        // source -> true once first bytes arrive (diagnostic)
  serialPorts: [],       // all candidate serial ports (multi-port listen)
  bleChild: null,
  bleLinked: false,
  active: null,          // "serial" | "ble" (actual transport in use)
};
let switching = false;   // guards against overlapping serial<->BLE switches
let bleFailures = 0;     // consecutive quick BLE exits -> exponential backoff

/* ------------------------------------------------------------ serial link */
async function listSerialCandidates() {
  let spMod;
  try {
    spMod = require("serialport");
  } catch {
    log("serialport module missing; run: npm install serialport");
    return [];
  }
  const SerialPort = spMod.SerialPort;
  /* serialport v12 removed the top-level `list` export; use the static method.
   * Keep a fallback for older v10/v11 where `list()` was exported directly. */
  const listFn = typeof SerialPort.list === "function" ? SerialPort.list : spMod.list;
  const ports = typeof listFn === "function" ? await listFn() : [];
  const wanted = arg("port", "");
  /* Windows exposes the CH342 pair as plain COMx ports and macOS as
   * /dev/cu.wchusbserialXXX. Match the known names OR the WCH vendor id
   * (0x1a86) so the board is found on any OS; --port=COM3 overrides. */
  let candidates = ports.filter(
    (p) =>
      p.path &&
      (wanted
        ? p.path === wanted ||
          (process.platform === "win32" &&
            new RegExp(`^${wanted.replace(/[.*+?^${}()|[\]\\]/g, "\\$&")}$`, "i").test(p.path))
        : /usbmodem|usbserial|wchusbserial|cu\.SLAB|tty\.ACM|com\d+/i.test(p.path) ||
          (p.vendorId && String(p.vendorId).toLowerCase() === "1a86") ||
          (p.friendlyName && /ch34|wch/i.test(p.friendlyName)))
  );
  /* T5AI-Core / CH342 exposes TWO wchusbserial ports. The agent UART0 bridge
   * is the LOWEST-numbered port (cf. tuya_t5_pixel_ble pickAgentUart0); the
   * other is the log UART. Sort by trailing number so index 0 is UART0. */
  const portNum = (p) => {
    const m = /(\d{3,5})$/.exec(p.path);
    return m ? parseInt(m[1], 10) : 999999;
  };
  return candidates.sort((a, b) => portNum(a) - portNum(b));
}

function onSerialGone(devPath) {
  vlog(`serial closed: ${devPath}`);
  forgetSerialPortByPath(devPath);
  /* USB unplugged while serial was the active transport -> go wireless.
   * Explicit --transport=ble is excluded (we never open serial there). */
  if (state.active === "serial" && state.serialPorts.length === 0 &&
      transportMode !== "ble") {
    log("USB serial unplugged -> switching to BLE");
    setTransport("ble", "serial unplugged");
  }
}

function forgetSerialPortByPath(devPath) {
  for (let i = state.serialPorts.length - 1; i >= 0; i--) {
    if (state.serialPorts[i].path === devPath) state.serialPorts.splice(i, 1);
  }
}

function stopSerial() {
  const ports = state.serialPorts.splice(0);
  for (const sp of ports) {
    /* Drop listeners first so the intentional close does not trigger
     * onSerialGone() and start a second transport switch. */
    sp.removeAllListeners("close");
    sp.removeAllListeners("error");
    sp.removeAllListeners("data");
    try { sp.close(); } catch { /* already closed */ }
  }
}

async function startSerial() {
  const candidates = await listSerialCandidates();
  if (!candidates.length) {
    vlog("no candidate serial port found");
    return false;
  }
  let spMod;
  try {
    spMod = require("serialport");
  } catch {
    return false;
  }
  const SerialPort = spMod.SerialPort;
  vlog(`WCH ports: ${candidates.map((p) => p.path).join(", ")}`);
  /* Open ALL candidates so whichever port carries T: is heard. Dedupe in
   * handleLine prevents double-paste; per-port buffers prevent interleaving. */
  const openPromises = candidates.map((dev) => new Promise((resolve) => {
    const sp = new SerialPort({ path: dev.path, baudRate: SERIAL_BAUD });
    state.serialPorts.push(sp);
    sp.on("open", () => {
      vlog(`serial open: ${dev.path} @ ${SERIAL_BAUD}`);
      resolve(true);
    });
    sp.on("data", (chunk) => feedChunk(chunk, "serial:" + dev.path));
    sp.on("error", (err) => {
      log(`serial error ${dev.path}: ${err.message}`);
      forgetSerialPortByPath(dev.path);
      resolve(false);
    });
    sp.on("close", () => onSerialGone(dev.path));
  }));
  const results = await Promise.all(openPromises);
  return results.some(Boolean);
}

/* ----------------------------------------------------- Python discovery */
/* Do NOT rely on a bare "python3": on this machine /opt/homebrew/bin/python3
 * is a shim exec'ing a deleted TuyaOpen venv (exit 126). Probe every python
 * on PATH plus known system fallbacks and use the first one that can import
 * bleak. Override with --python=/path/to/python3 or BLE_PYTHON env var.
 * Windows: the interpreter is usually "python" or the "py" launcher; the
 * Microsoft Store "python3" stub fails the bleak import check and is skipped
 * automatically. */
let s_python = null;
function candidatePythons() {
  const out = [];
  const add = (p) => { if (p && !out.includes(p)) out.push(p); };
  add(arg("python", ""));
  add(process.env.BLE_PYTHON);
  if (process.platform === "win32") {
    add("python");
    add("py");
    add("python3");
    try {
      const r = spawnSync("where", ["python"], { encoding: "utf8", timeout: 3000 });
      if (r.status === 0 && r.stdout) {
        r.stdout.trim().split(/\r?\n/).forEach(add);
      }
    } catch { /* no where on this platform */ }
  } else {
    add("python3");
    try {
      const r = spawnSync("which", ["-a", "python3"], { encoding: "utf8", timeout: 3000 });
      if (r.status === 0 && r.stdout) {
        r.stdout.trim().split("\n").forEach(add);
      }
    } catch { /* no which on this platform */ }
    add("/usr/bin/python3");
    add("/opt/homebrew/bin/python3");
  }
  return out;
}

function pythonWithBleak() {
  if (s_python) return s_python;
  for (const p of candidatePythons()) {
    let r;
    try {
      r = spawnSync(p, ["-c", "import bleak; from bleak import BleakClient, BleakScanner"], {
        timeout: 5000,
        stdio: "ignore",
      });
    } catch {
      continue;
    }
    if (r.status === 0) {
      s_python = p;
      vlog(`BLE python: ${p}`);
      return p;
    }
  }
  return null;
}

/* --------------------------------------------------------------- BLE link */
function startBle() {
  const py = path.join(__dirname, "ble_bridge.py");
  if (!fs.existsSync(py)) {
    log("ble_bridge.py missing; BLE transport unavailable");
    return false;
  }
  const pyBin = pythonWithBleak();
  if (!pyBin) {
    log("BLE unavailable: no python with bleak found. " +
        "Install with '<python3> -m pip install --user bleak' " +
        "or pass --python=/path/to/python3");
    return false;
  }
  const child = spawn(pyBin, [py], { stdio: ["pipe", "pipe", "pipe"] });
  /* A child that stays alive 10 s is considered healthy; reset backoff. */
  const aliveTimer = setTimeout(() => { bleFailures = 0; }, 10000);
  aliveTimer.unref();
  state.bleChild = child;
  child.stdout.on("data", (chunk) => feedChunk(chunk, "ble"));
  /* ble_bridge.py prints dozens of scan/GATT/probe lines to stderr. Data
   * lines go to stdout, so filtering stderr is display-only and safe.
   * Default: only connection/error lines. --verbose: everything. */
  child.stderr.on("data", (chunk) => {
    const text = String(chunk);
    if (VERBOSE) {
      process.stderr.write(`[ble] ${text}`);
      return;
    }
    for (const raw of text.split("\n")) {
      const line = raw.trim();
      if (!line) continue;
      if (/LINK:|ERROR|WARN|fail|timeout|unreachable|no python|not found|No device|multiple pixel/i.test(line)) {
        process.stderr.write(`[ble] ${line}\n`);
      }
    }
  });
  child.on("close", (code) => {
    clearTimeout(aliveTimer);
    log(`ble bridge exited: ${code}`);
    if (state.bleChild !== child) return; /* stopped on purpose */
    state.bleChild = null;
    state.bleLinked = false;
    if (state.active === "ble" && transportMode !== "ble") {
      /* Keep BLE alive once chosen: BLE may drop when the board reboots or
       * the Tuya app steals the link. Back off on repeated quick failures. */
      const delay = Math.min(30000, 5000 * Math.pow(2, Math.min(bleFailures, 3)));
      bleFailures++;
      log(`retrying BLE in ${Math.round(delay / 1000)}s...`);
      setTimeout(() => {
        if (state.active === "ble" && !state.bleChild) {
          startBle();
        }
      }, delay).unref();
    }
  });
  // announce link so device may use BLE as preferred transport
  child.stdin.write("L:1\n");
  state.bleLinked = true;
  vlog("BLE bridge started");
  return true;
}

function stopBle() {
  const child = state.bleChild;
  state.bleChild = null;
  state.bleLinked = false;
  if (child) {
    child.removeAllListeners("close");
    try { child.kill(); } catch { /* already exited */ }
  }
}

/* ------------------------------------------------------ transport switching */
async function setTransport(mode, reason) {
  if (switching) return;
  if (mode === state.active &&
      ((mode === "ble" && state.bleChild) ||
       (mode === "serial" && state.serialPorts.length > 0))) {
    return;
  }
  switching = true;
  try {
    if (mode === "ble") {
      stopSerial();
      if (!state.bleChild && !startBle()) return;
      state.active = "ble";
      log(`transport -> BLE (${reason})`);
    } else {
      stopBle();
      const ok = await startSerial();
      if (ok) {
        state.active = "serial";
        log(`transport -> serial (${reason})`);
      } else if (startBle()) {
        state.active = "ble";
        log(`transport -> BLE (no serial: ${reason})`);
      }
    }
  } finally {
    switching = false;
  }
}

/* Serial pieces do not disappear from the OS list on their own: poll so that
 * replugging the USB cable switches back from BLE to wired without restart. */
setInterval(async () => {
  if (switching) return;
  if (state.active === "serial" && state.serialPorts.length === 0 &&
      transportMode !== "ble") {
    /* Some serialport versions emit only "error" (not "close") on unplug. */
    log("serial link lost -> switching to BLE");
    setTransport("ble", "serial link lost");
    return;
  }
  if (state.active !== "ble" || transportMode === "ble") return;
  const candidates = await listSerialCandidates();
  if (candidates.length) {
    log("USB serial detected -> switching back to serial");
    setTransport("serial", "serial replugged");
  }
}, 5000).unref();

/* ------------------------------------------------------------- HTTP inject */
function startHttp() {
  const server = net.createServer((sock) => {
    let buf = "";
    sock.on("data", (chunk) => {
      buf += chunk.toString("utf8");
      let idx;
      while ((idx = buf.indexOf("\n")) >= 0) {
        const line = buf.slice(0, idx);
        buf = buf.slice(idx + 1);
        handleLine(line, "http");
      }
    });
  });
  server.listen(HTTP_PORT, "127.0.0.1", () =>
    vlog(`TCP inject endpoint listening on 127.0.0.1:${HTTP_PORT}`)
  );
}

/* ------------------------------------------------- one-shot helper commands */
/* Cross-platform front-ends for the BLE helper so `npm run scan` /
 * `npm run bind:ble` work on Windows too (no hardcoded /usr/bin/python3):
 *   node bridge.js --scan                  list nearby TYBLE boards
 *   node bridge.js --resolve-bind=<addr>   bind a board by address
 *                                          (macOS: CoreBluetooth UUID,
 *                                           Windows/Linux: MAC address)
 * The python interpreter is found with the same probe as the BLE transport. */
if (has("scan") || arg("resolve-bind", "")) {
  /* Accept both `--resolve-bind=ADDR` and `npm run bind:ble -- ADDR` (the
   * address arrives as a standalone argv item after the flag). */
  const bindFlagAt = args.indexOf("--resolve-bind");
  const bindAddr =
    arg("resolve-bind", "") ||
    (bindFlagAt >= 0 && args[bindFlagAt + 1] && !args[bindFlagAt + 1].startsWith("--")
      ? args[bindFlagAt + 1]
      : "");
  const pyBin = pythonWithBleak();
  if (!pyBin) {
    log("BLE unavailable: no python with bleak found.");
    log("Install with 'python -m pip install --user bleak' " +
        "or pass --python=/path/to/python3");
    process.exit(2);
  }
  const py = path.join(__dirname, "ble_bridge.py");
  const pyArgs = has("scan") ? ["--scan"] : ["--resolve-bind", bindAddr];
  const r = spawnSync(pyBin, [py, ...pyArgs], { stdio: "inherit" });
  process.exit(r.status === null ? 1 : r.status);
}

/* ------------------------------------------------------------------- start */
(async () => {
  log(`ki-bridge 已启动${VERBOSE ? " (详细模式)" : " — 用 --verbose 看详细日志"}`);
  startHttp();
  /* Both "auto" and "serial" prefer wired, fall back to BLE when no cable,
   * and auto-switch on unplug/replug. Only "ble" stays wireless. */
  if (transportMode === "ble") {
    await setTransport("ble", "requested");
  } else {
    await setTransport("serial", "startup");
  }
  log(`transport: ${state.active || "none"}`);
})();
