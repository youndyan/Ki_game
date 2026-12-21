/* PC keyboard injection. One module, three platforms:
 *   darwin : osascript "System Events" keystrokes
 *   linux  : xdotool
 *   win32  : PowerShell SendKeys
 *
 * Windows note: commands are executed with execFileSync(ARRAY) so the script
 * text reaches powershell.exe as a raw argv element — no cmd.exe quoting
 * layer. The previous execSync("powershell -Command \"...\"") string form
 * broke on nested quotes and on any recognized text containing quotes. */
const { execSync, execFileSync } = require("child_process");

function ps(args, timeoutMs) {
  return execFileSync(
    "powershell.exe",
    ["-NoProfile", "-NonInteractive", "-STA", "-Command", ...args],
    { timeout: timeoutMs || 3000, stdio: ["ignore", "ignore", "pipe"] }
  );
}

/* SendKeys sequences for every bridge action (win32). */
const SENDKEYS = {
  clear: "^a{BACKSPACE}",
  backspace: "{BACKSPACE}",
  enter: "{ENTER}",
  selectAll: "^a",
  undo: "^z",
  up: "{UP}",
  down: "{DOWN}",
  left: "{LEFT}",
  right: "{RIGHT}",
};

const ACTIONS = {
  darwin: {
    clear: [
      'osascript -e \'tell application "System Events" to keystroke "a" using command down\'',
      'osascript -e \'tell application "System Events" to key code 51\'',
    ],
    backspace: ['osascript -e \'tell application "System Events" to key code 51\''],
    enter: ['osascript -e \'tell application "System Events" to key code 36\''],
    selectAll: ['osascript -e \'tell application "System Events" to keystroke "a" using command down\''],
    undo: ['osascript -e \'tell application "System Events" to keystroke "z" using command down\''],
    up: ['osascript -e \'tell application "System Events" to key code 126\''],
    down: ['osascript -e \'tell application "System Events" to key code 125\''],
    left: ['osascript -e \'tell application "System Events" to key code 123\''],
    right: ['osascript -e \'tell application "System Events" to key code 124\''],
  },
  linux: {
    clear: ["xdotool key ctrl+a BackSpace"],
    backspace: ["xdotool key BackSpace"],
    enter: ["xdotool key Return"],
    selectAll: ["xdotool key ctrl+a"],
    undo: ["xdotool key ctrl+z"],
    up: ["xdotool key Up"],
    down: ["xdotool key Down"],
    left: ["xdotool key Left"],
    right: ["xdotool key Right"],
  },
};

function runAction(action) {
  const platform = process.platform;
  if (platform === "win32") {
    const seq = SENDKEYS[action];
    if (!seq) return;
    try {
      ps([
        "Add-Type -AssemblyName System.Windows.Forms",
        `[System.Windows.Forms.SendKeys]::SendWait('${seq}')`,
      ]);
    } catch {
      /* keyboard simulation is best-effort */
    }
    return;
  }
  const cmds = ACTIONS[platform] && ACTIONS[platform][action];
  if (!cmds) return;
  for (const cmd of cmds) {
    try {
      execSync(cmd, { timeout: 3000 });
    } catch {
      /* keyboard simulation is best-effort */
    }
  }
}

function pasteText(text) {
  const trimmed = String(text || "").trim();
  if (!trimmed) return;
  const platform = process.platform;
  try {
    if (platform === "darwin") {
      const b64 = Buffer.from(trimmed, "utf8").toString("base64");
      execSync(`printf '%s' '${b64}' | base64 -D | pbcopy`, { timeout: 3000 });
      execSync('osascript -e \'tell application "System Events" to keystroke "v" using command down\'', { timeout: 3000 });
    } else if (platform === "linux") {
      execSync(`xdotool type --clearmodifiers "${trimmed.replace(/"/g, '\\"')}"`, { timeout: 5000 });
    } else if (platform === "win32") {
      /* Clipboard text goes through argv directly (no cmd.exe quoting layer);
       * single quotes are the only PS string escape needed. */
      const safe = trimmed.replace(/'/g, "''");
      ps([
        "Add-Type -AssemblyName System.Windows.Forms",
        `[System.Windows.Forms.Clipboard]::SetText('${safe}')`,
        "[System.Windows.Forms.SendKeys]::SendWait('^v')",
      ], 5000);
    }
  } catch {
    /* keyboard simulation is best-effort */
  }
}

module.exports = { runAction, pasteText };
