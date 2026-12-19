import { buildAppConfigNvsBinary, NVS_PARTITION_OFFSET } from "./nvs.js";

const ESPTOOL_BUNDLE_URL = "https://unpkg.com/esptool-js@0.7.1/bundle.js";
const MAX_LOG_LINES = 5000;
const ANSI_ESCAPE_RE = /\x1b\[[0-9;]*[a-zA-Z]/g;
const ESP_LOG_RE = /^([EWIDV])\s+\(\d+\)\s+/;
const UNKNOWN_IEEE_RE = /Update 'ieee' in config with:\s*"([0-9a-fA-F]{16})"/;
const ANNOUNCED_IEEE_RE = /Device announced:\s*(0x[0-9a-fA-F]+)\s*\(IEEE:\s*([0-9a-fA-F]{16})\)/;

// Firmware targets selectable from the Install tab. `config` describes which runtime
// settings (stored in the NVS namespace "app_cfg" at 0x9000) the firmware understands;
// `null` means the firmware needs no Wi-Fi/URL configuration at all.
const TARGETS = {
  "c6-standalone": {
    label: "ESP32-C6 \u2014 Standalone",
    chip: "ESP32-C6",
    description:
      "Single-board setup: connects to Wi-Fi at boot, downloads config.json from your URL, then runs Zigbee only.",
    configLead:
      "Write Wi-Fi credentials and your config repository URL directly to NVS over USB. Zigbee pairings are preserved.",
    config: { url: true },
    defaultName: "ESP32-C6-ZIGBEE",
    resetsAppData: false,
  },
  "c6-companion": {
    label: "ESP32-C6 \u2014 Companion (UART)",
    chip: "ESP32-C6",
    description:
      "Zigbee-only coordinator driven by an ESP32-C3 Web Companion over UART. No Wi-Fi or URL configuration.",
    configLead: "No runtime NVS configuration is required for the ESP32-C6 Companion firmware.",
    config: null,
    defaultName: "",
    resetsAppData: false,
  },
  "c3-companion": {
    label: "ESP32-C3 \u2014 Web Companion",
    chip: "ESP32-C3",
    description:
      "Always-on Wi-Fi Web UI and REST API for the ESP32-C6 Companion. Needs Wi-Fi credentials and an optional device name.",
    configLead:
      "Write Wi-Fi credentials and optional device name directly to NVS over USB for the ESP32-C3 Web Companion.",
    config: { url: false },
    defaultName: "VALVE_WEB_C3",
    resetsAppData: true,
  },
};
const DEFAULT_TARGET_ID = "c6-standalone";
const TARGET_STORAGE_KEY = "fw-target";

// Conditional Popover API polyfill for older browsers
if (!Object.hasOwn(HTMLElement.prototype, "popover")) {
  import("https://unpkg.com/@oddbird/popover-polyfill@latest/dist/popover.min.js").catch(() => {});
}

// ── Theme Toggle (synced with <meta name="color-scheme">) ─────────────────
const themeMeta = document.querySelector('meta[name="color-scheme"]');
const themeToggleBtn = document.getElementById("theme-toggle");
const darkSchemeMq = window.matchMedia("(prefers-color-scheme: dark)");

function getRenderedScheme() {
  if (themeMeta.content === "dark" || themeMeta.content === "light") {
    return themeMeta.content;
  }
  return darkSchemeMq.matches ? "dark" : "light";
}

function applyStoredTheme(value) {
  themeMeta.content = value === "light" || value === "dark" ? value : "light dark";
}

themeToggleBtn.addEventListener("click", () => {
  const target = getRenderedScheme() === "dark" ? "light" : "dark";
  const systemScheme = darkSchemeMq.matches ? "dark" : "light";
  try {
    if (target === systemScheme) {
      localStorage.removeItem("color-scheme");
      applyStoredTheme(null);
    } else {
      localStorage.setItem("color-scheme", target);
      applyStoredTheme(target);
    }
  } catch {
    applyStoredTheme(target);
  }
});

window.addEventListener("storage", (event) => {
  if (event.key === "color-scheme") {
    applyStoredTheme(event.newValue);
  }
});

// ── Accessible Workspace Tabs ─────────────────────────────────────────────
const tabButtons = Array.from(document.querySelectorAll('[role="tab"]'));
const tabPanels = Array.from(document.querySelectorAll('[role="tabpanel"]'));

function selectTab(targetTab, { focus = false } = {}) {
  if (!targetTab) return;
  const panelId = targetTab.dataset.panel;

  for (const tab of tabButtons) {
    const isSelected = tab === targetTab;
    tab.setAttribute("aria-selected", String(isSelected));
    tab.tabIndex = isSelected ? 0 : -1;
  }

  for (const panel of tabPanels) {
    const isMatch = panel.id === panelId;
    panel.hidden = isMatch ? false : "until-found";
  }

  targetTab.scrollIntoView({ block: "nearest", inline: "nearest" });
  if (focus) {
    targetTab.focus();
  }
}

for (const tab of tabButtons) {
  tab.addEventListener("click", () => selectTab(tab));

  tab.addEventListener("keydown", (event) => {
    const idx = tabButtons.indexOf(tab);
    let nextIdx = -1;
    if (event.key === "ArrowRight") {
      nextIdx = (idx + 1) % tabButtons.length;
    } else if (event.key === "ArrowLeft") {
      nextIdx = (idx - 1 + tabButtons.length) % tabButtons.length;
    } else if (event.key === "Home") {
      nextIdx = 0;
    } else if (event.key === "End") {
      nextIdx = tabButtons.length - 1;
    }
    if (nextIdx !== -1) {
      event.preventDefault();
      selectTab(tabButtons[nextIdx], { focus: true });
    }
  });
}

for (const panel of tabPanels) {
  panel.addEventListener("beforematch", () => {
    const matchingTab = tabButtons.find((t) => t.dataset.panel === panel.id);
    if (matchingTab) {
      selectTab(matchingTab);
    }
  });
}

for (const btn of document.querySelectorAll("[data-goto-tab]")) {
  btn.addEventListener("click", () => {
    const tab = document.getElementById(btn.dataset.gotoTab);
    if (tab) {
      selectTab(tab, { focus: true });
      window.scrollTo({ top: 0, behavior: "smooth" });
    }
  });
}

// ── Web Serial Support Check ──────────────────────────────────────────────
const browserWarning = document.getElementById("browser-warning");
const browserWarningText = document.getElementById("browser-warning-text");
const serialSupported = "serial" in navigator && window.isSecureContext;

if (!serialSupported) {
  browserWarning.hidden = false;
  if (!window.isSecureContext) {
    browserWarningText.textContent =
      "Web Serial requires a secure context (HTTPS or http://localhost). Serve docs/ over localhost or deploy to GitHub Pages.";
  }
}

// ── Target, Firmware Version Selector & Hosted Manifest Loader ───────────
const targetSelect = document.getElementById("target-select");
const targetDescEl = document.getElementById("target-desc");
const nextConfigureBtn = document.getElementById("next-configure-btn");
const versionSelect = document.getElementById("version-select");
const versionChannelEl = document.getElementById("version-channel");
const versionMetaEl = document.getElementById("version-meta");
const versionDateEl = document.getElementById("version-date");
const versionNotesLink = document.getElementById("version-notes-link");
const hostedStatusEl = document.getElementById("hosted-build-status");
const hostedEmptyActions = document.getElementById("hosted-empty-actions");
const openLocalFlashBtn = document.getElementById("open-local-flash-btn");
const localFlashDetails = document.getElementById("local-flash-details");
const hostedInstallWrap = document.getElementById("hosted-install-wrap");
const espInstallBtn = document.getElementById("esp-install-btn");
const hostedDownloadLink = document.getElementById("hosted-download-link");

let availableVersions = [];
let versionsLoaded = false;
let visibleVersions = []; // [{ entry, build }] for the selected target
let currentTargetId = DEFAULT_TARGET_ID;

function getTarget() {
  return TARGETS[currentTargetId];
}

function normalizeRelativeUrl(path) {
  if (!path) return "";
  if (/^https?:\/\//i.test(path) || path.startsWith("./") || path.startsWith("/")) {
    return path;
  }
  return `./${path}`;
}

// Returns { manifest, binary } for the target, or null when the version does not ship it.
function targetBuildFor(entry, targetId) {
  if (entry.targets && typeof entry.targets === "object") {
    return entry.targets[targetId] || null;
  }
  // Legacy catalog entries (before multi-target support) only describe the ESP32-C6 Standalone build.
  if (targetId === "c6-standalone" && entry.manifest) {
    return { manifest: entry.manifest, binary: entry.binary };
  }
  return null;
}

function applySelectedVersion(index) {
  const selected = visibleVersions[index];
  if (!selected) return;
  const { entry, build } = selected;

  espInstallBtn.setAttribute("manifest", normalizeRelativeUrl(build.manifest));

  if (build.binary) {
    hostedDownloadLink.href = normalizeRelativeUrl(build.binary);
    hostedDownloadLink.hidden = false;
  } else {
    hostedDownloadLink.hidden = true;
  }

  if (entry.channel) {
    versionChannelEl.textContent = entry.channel === "release" ? "Release" : "Dev build";
    versionChannelEl.dataset.channel = entry.channel;
    versionChannelEl.hidden = false;
  } else {
    versionChannelEl.hidden = true;
  }

  const hasDate = Boolean(entry.date);
  const hasNotes = Boolean(entry.releaseUrl);
  versionDateEl.textContent = hasDate ? `Built ${entry.date}` : "";
  versionNotesLink.hidden = !hasNotes;
  if (hasNotes) {
    versionNotesLink.href = entry.releaseUrl;
  }
  versionMetaEl.hidden = !hasDate && !hasNotes;
}

versionSelect.addEventListener("change", () => {
  const idx = Number.parseInt(versionSelect.value, 10);
  if (!Number.isNaN(idx)) {
    applySelectedVersion(idx);
  }
});

openLocalFlashBtn.addEventListener("click", () => {
  localFlashDetails.open = true;
  localFlashDetails.scrollIntoView({ behavior: "smooth", block: "nearest" });
});

function renderVersions() {
  if (!versionsLoaded) return;
  const target = getTarget();

  visibleVersions = availableVersions
    .map((entry) => ({ entry, build: targetBuildFor(entry, currentTargetId) }))
    .filter((v) => v.build);

  if (visibleVersions.length > 0) {
    versionSelect.replaceChildren();
    visibleVersions.forEach(({ entry }, idx) => {
      const opt = document.createElement("option");
      opt.value = String(idx);
      opt.textContent = entry.label || entry.id;
      versionSelect.appendChild(opt);
    });
    versionSelect.disabled = false;
    hostedStatusEl.hidden = true;
    hostedEmptyActions.hidden = true;
    hostedInstallWrap.hidden = false;
    applySelectedVersion(0);
    return;
  }

  // No hosted binaries for this target (e.g. local docs/ preview or older releases)
  versionSelect.replaceChildren();
  const emptyOpt = document.createElement("option");
  emptyOpt.value = "";
  emptyOpt.textContent = "No hosted firmware builds found";
  versionSelect.appendChild(emptyOpt);
  versionSelect.disabled = true;
  versionChannelEl.hidden = true;
  versionMetaEl.hidden = true;
  hostedInstallWrap.hidden = true;
  hostedStatusEl.textContent =
    availableVersions.length > 0
      ? `No hosted build of ${target.label} is published yet. Pick another firmware, or flash a local build with the advanced local flasher below.`
      : "Hosted firmware binaries are published by GitHub Pages CI. To flash a local build now, open the advanced local flasher below.";
  hostedStatusEl.hidden = false;
  hostedEmptyActions.hidden = false;
}

async function loadHostedVersions() {
  // 1. Try multi-version catalog generated by GitHub Pages CI
  try {
    const res = await fetch("./versions.json", { cache: "no-store" });
    if (res.ok) {
      const data = await res.json();
      if (data && Array.isArray(data.versions) && data.versions.length > 0) {
        availableVersions = data.versions;
      }
    }
  } catch {
    // Fall through to manifest.json
  }

  // 2. Fallback: single manifest.json (ESP32-C6 Standalone, pre multi-target layout)
  if (availableVersions.length === 0) {
    try {
      const res = await fetch("./manifest.json", { cache: "no-store" });
      if (res.ok) {
        const manifest = await res.json();
        if (manifest && Array.isArray(manifest.builds) && manifest.builds.length > 0) {
          const firstPart = manifest.builds[0]?.parts?.[0]?.path || "";
          const ver = manifest.version || "latest";
          const isRelease = /^\d+\.\d+/.test(ver);
          availableVersions = [
            {
              id: ver,
              label: isRelease ? `v${ver}` : `CI Build (${ver})`,
              channel: isRelease ? "release" : "dev",
              date: "",
              manifest: "./manifest.json",
              binary: firstPart,
              releaseUrl: "",
            },
          ];
        }
      }
    } catch {
      // No hosted build available
    }
  }

  versionsLoaded = true;
  renderVersions();
}

function setCurrentTarget(targetId, { persist = true } = {}) {
  currentTargetId = TARGETS[targetId] ? targetId : DEFAULT_TARGET_ID;
  const target = getTarget();
  targetSelect.value = currentTargetId;
  targetDescEl.textContent = target.description;
  if (persist) {
    try {
      localStorage.setItem(TARGET_STORAGE_KEY, currentTargetId);
    } catch {
      // Storage unavailable; selection just isn't remembered
    }
  }
  renderVersions();
  updateConfigureUI();
}

targetSelect.addEventListener("change", () => setCurrentTarget(targetSelect.value));

// ── Serial Log Monitor ────────────────────────────────────────────────────
const serialConnectBtn = document.getElementById("serial-connect-btn");
const serialResetBtn = document.getElementById("serial-reset-btn");
const serialBaudSelect = document.getElementById("serial-baud");
const serialStatusPill = document.getElementById("serial-status-pill");
const tabSerialDot = document.getElementById("tab-serial-dot");
const logBaudSummary = document.getElementById("log-baud-summary");

const logSearchInput = document.getElementById("log-search");
const levelCheckboxes = Array.from(document.querySelectorAll('input[name="level"]'));
const autoScrollCheckbox = document.getElementById("log-autoscroll");
const timestampsCheckbox = document.getElementById("log-timestamps");
const logCopyBtn = document.getElementById("log-copy-btn");
const logDownloadBtn = document.getElementById("log-download-btn");
const logClearBtn = document.getElementById("log-clear-btn");

const logViewport = document.getElementById("log-viewport");
const logEmpty = document.getElementById("log-empty");
const logLinesContainer = document.getElementById("log-lines");
const logLineStats = document.getElementById("log-line-stats");

const ieeeHelper = document.getElementById("ieee-helper");
const ieeeChips = document.getElementById("ieee-chips");

const logState = {
  port: null,
  reader: null,
  readableClosed: null,
  isDisconnecting: false,
  entries: [],
  counts: { E: 0, W: 0, I: 0, D: 0, RAW: 0 },
  ieees: new Map(), // ieee -> { unknown: boolean, shortAddr?: string }
};

if (!serialSupported) {
  serialConnectBtn.disabled = true;
}

serialBaudSelect.addEventListener("change", () => {
  logBaudSummary.textContent = `${serialBaudSelect.value} 8N1`;
});

function setSerialStatus(state, text) {
  serialStatusPill.className = `status-pill status-${state}`;
  serialStatusPill.textContent = text;
  const isConnected = state === "connected";
  tabSerialDot.hidden = !isConnected;
  const sendBtn = document.getElementById("nvs-serial-send-btn");
  const getBtn = document.getElementById("nvs-serial-get-btn");
  if (sendBtn) sendBtn.disabled = !isConnected;
  if (getBtn) getBtn.disabled = !isConnected;
}

function formatClockTime(date) {
  const hh = String(date.getHours()).padStart(2, "0");
  const mm = String(date.getMinutes()).padStart(2, "0");
  const ss = String(date.getSeconds()).padStart(2, "0");
  const ms = String(date.getMilliseconds()).padStart(3, "0");
  return `${hh}:${mm}:${ss}.${ms}`;
}

function classifyLogLine(line) {
  const match = line.match(ESP_LOG_RE);
  if (!match) return "RAW";
  return match[1] === "V" ? "D" : match[1];
}

function getActiveLevels() {
  const set = new Set();
  for (const cb of levelCheckboxes) {
    if (cb.checked) set.add(cb.value);
  }
  return set;
}

function matchesFilters(entry, query, activeLevels) {
  if (!activeLevels.has(entry.level)) return false;
  if (query && !entry.text.toLowerCase().includes(query)) return false;
  return true;
}

function createLogLineElement(entry, showTimestamps) {
  const row = document.createElement("div");
  row.className = `log-line log-lvl-${entry.level}`;

  if (showTimestamps) {
    const ts = document.createElement("span");
    ts.className = "log-ts tabular";
    ts.textContent = entry.ts;
    row.appendChild(ts);
  }

  const msg = document.createElement("span");
  msg.textContent = entry.text;
  row.appendChild(msg);
  return row;
}

function updateLevelCounters() {
  for (const level of Object.keys(logState.counts)) {
    const el = document.getElementById(`count-${level}`);
    if (el) el.textContent = String(logState.counts[level]);
  }
}

function updateLineStats(shownCount) {
  const total = logState.entries.length;
  logLineStats.textContent =
    shownCount === total ? `${total} lines` : `${shownCount} of ${total} lines shown`;
}

function renderAllLogs() {
  const query = logSearchInput.value.trim().toLowerCase();
  const activeLevels = getActiveLevels();
  const showTimestamps = timestampsCheckbox.checked;

  logLinesContainer.replaceChildren();
  const fragment = document.createDocumentFragment();
  let shown = 0;

  for (const entry of logState.entries) {
    if (matchesFilters(entry, query, activeLevels)) {
      fragment.appendChild(createLogLineElement(entry, showTimestamps));
      shown++;
    }
  }

  logLinesContainer.appendChild(fragment);
  logEmpty.hidden = logState.entries.length > 0;
  updateLevelCounters();
  updateLineStats(shown);

  if (autoScrollCheckbox.checked) {
    logViewport.scrollTop = logViewport.scrollHeight;
  }
}

function recordIeeeIfPresent(line) {
  let changed = false;

  const unknownMatch = line.match(UNKNOWN_IEEE_RE);
  if (unknownMatch) {
    const ieee = unknownMatch[1].toLowerCase();
    const prev = logState.ieees.get(ieee) || {};
    if (!prev.unknown) {
      logState.ieees.set(ieee, { ...prev, unknown: true });
      changed = true;
    }
  }

  const announcedMatch = line.match(ANNOUNCED_IEEE_RE);
  if (announcedMatch) {
    const shortAddr = announcedMatch[1];
    const ieee = announcedMatch[2].toLowerCase();
    const prev = logState.ieees.get(ieee) || { unknown: false };
    if (prev.shortAddr !== shortAddr) {
      logState.ieees.set(ieee, { ...prev, shortAddr });
      changed = true;
    }
  }

  if (changed) {
    renderIeeeChips();
  }
}

function renderIeeeChips() {
  if (logState.ieees.size === 0) {
    ieeeHelper.hidden = true;
    ieeeChips.replaceChildren();
    return;
  }

  ieeeHelper.hidden = false;
  const fragment = document.createDocumentFragment();

  for (const [ieee, info] of logState.ieees.entries()) {
    const btn = document.createElement("button");
    btn.type = "button";
    btn.className = "ieee-copy-btn";
    const suffix = info.unknown ? " (not in config)" : info.shortAddr ? ` (${info.shortAddr})` : "";
    btn.textContent = `${ieee}${suffix}`;
    btn.title = `Copy "${ieee}"`;
    btn.addEventListener("click", async () => {
      try {
        await navigator.clipboard.writeText(ieee);
        const orig = btn.textContent;
        btn.textContent = `Copied ${ieee}`;
        setTimeout(() => {
          btn.textContent = orig;
        }, 1400);
      } catch {
        // Clipboard permission denied; ignore quietly
      }
    });
    fragment.appendChild(btn);
  }

  ieeeChips.replaceChildren(fragment);
}

function appendLogLine(rawLine) {
  const cleanLine = rawLine.replace(ANSI_ESCAPE_RE, "");
  if (!cleanLine.length) return;

  const level = classifyLogLine(cleanLine);
  const entry = {
    ts: formatClockTime(new Date()),
    level,
    text: cleanLine,
  };

  logState.entries.push(entry);
  logState.counts[level] += 1;
  recordIeeeIfPresent(cleanLine);

  if (logState.entries.length > MAX_LOG_LINES) {
    const removed = logState.entries.shift();
    logState.counts[removed.level] = Math.max(0, logState.counts[removed.level] - 1);
    renderAllLogs();
    return;
  }

  logEmpty.hidden = true;
  updateLevelCounters();

  const query = logSearchInput.value.trim().toLowerCase();
  const activeLevels = getActiveLevels();
  if (matchesFilters(entry, query, activeLevels)) {
    logLinesContainer.appendChild(createLogLineElement(entry, timestampsCheckbox.checked));
    updateLineStats(logLinesContainer.childElementCount);
    if (autoScrollCheckbox.checked) {
      logViewport.scrollTop = logViewport.scrollHeight;
    }
  } else {
    updateLineStats(logLinesContainer.childElementCount);
  }
}

async function disconnectSerial() {
  if (!logState.port || logState.isDisconnecting) return;
  logState.isDisconnecting = true;
  serialConnectBtn.disabled = true;
  serialResetBtn.disabled = true;
  setSerialStatus("busy", "Disconnecting…");

  try {
    if (logState.reader) {
      await logState.reader.cancel().catch(() => {});
      logState.reader = null;
    }
    if (logState.readableClosed) {
      await logState.readableClosed.catch(() => {});
      logState.readableClosed = null;
    }
    await logState.port.close().catch(() => {});
  } finally {
    logState.port = null;
    logState.isDisconnecting = false;
    serialConnectBtn.textContent = "Connect";
    serialConnectBtn.disabled = !serialSupported;
    serialBaudSelect.disabled = false;
    setSerialStatus("disconnected", "Disconnected");
  }
}

async function connectSerial() {
  if (!serialSupported || logState.port) return;

  try {
    const port = await navigator.serial.requestPort();
    const baudRate = Number(serialBaudSelect.value) || 115200;

    setSerialStatus("busy", "Connecting…");
    serialConnectBtn.disabled = true;

    await port.open({ baudRate });
    logState.port = port;
    serialConnectBtn.textContent = "Disconnect";
    serialConnectBtn.disabled = false;
    serialResetBtn.disabled = false;
    serialBaudSelect.disabled = true;
    logBaudSummary.textContent = `${baudRate} 8N1`;
    setSerialStatus("connected", "Connected");

    const decoder = new TextDecoderStream();
    logState.readableClosed = port.readable.pipeTo(decoder.writable);
    const reader = decoder.readable.getReader();
    logState.reader = reader;

    let buffer = "";
    while (true) {
      const { value, done } = await reader.read();
      if (done) break;
      if (value) {
        buffer += value;
        const lines = buffer.split(/\r\n|\n|\r/);
        buffer = lines.pop() ?? "";
        for (const line of lines) {
          appendLogLine(line);
        }
      }
    }

    if (buffer.trim()) {
      appendLogLine(buffer);
    }
  } catch (err) {
    if (err && err.name !== "NotFoundError") {
      appendLogLine(`E (WEB_SERIAL) ${err.message || String(err)}`);
    }
  } finally {
    if (logState.port && !logState.isDisconnecting) {
      await disconnectSerial();
    } else if (!logState.port) {
      serialConnectBtn.disabled = !serialSupported;
      serialConnectBtn.textContent = "Connect";
      setSerialStatus("disconnected", "Disconnected");
    }
  }
}

serialConnectBtn.addEventListener("click", () => {
  if (logState.port) {
    disconnectSerial();
  } else {
    connectSerial();
  }
});

serialResetBtn.addEventListener("click", async () => {
  if (!logState.port) return;
  try {
    await logState.port.setSignals({ dataTerminalReady: false, requestToSend: true });
    await new Promise((resolve) => setTimeout(resolve, 120));
    await logState.port.setSignals({ dataTerminalReady: false, requestToSend: false });
  } catch (err) {
    appendLogLine(`W (WEB_SERIAL) Reset signal failed: ${err.message || String(err)}`);
  }
});

if (serialSupported) {
  navigator.serial.addEventListener("disconnect", (event) => {
    if (logState.port && event.target === logState.port) {
      appendLogLine("W (WEB_SERIAL) Serial device disconnected.");
      disconnectSerial();
    }
  });
}

logSearchInput.addEventListener("input", renderAllLogs);
for (const cb of levelCheckboxes) {
  cb.addEventListener("change", renderAllLogs);
}
timestampsCheckbox.addEventListener("change", renderAllLogs);
autoScrollCheckbox.addEventListener("change", () => {
  if (autoScrollCheckbox.checked) {
    logViewport.scrollTop = logViewport.scrollHeight;
  }
});

function getVisibleLogText() {
  const query = logSearchInput.value.trim().toLowerCase();
  const activeLevels = getActiveLevels();
  const showTimestamps = timestampsCheckbox.checked;

  return logState.entries
    .filter((entry) => matchesFilters(entry, query, activeLevels))
    .map((entry) => (showTimestamps ? `${entry.ts} ${entry.text}` : entry.text))
    .join("\n");
}

logCopyBtn.addEventListener("click", async () => {
  const text = getVisibleLogText();
  if (!text) return;
  try {
    await navigator.clipboard.writeText(text);
    const orig = logCopyBtn.textContent;
    logCopyBtn.textContent = "Copied";
    setTimeout(() => {
      logCopyBtn.textContent = orig;
    }, 1200);
  } catch {
    // Ignore clipboard rejection
  }
});

logDownloadBtn.addEventListener("click", () => {
  const text = getVisibleLogText();
  if (!text) return;
  const blob = new Blob([text + "\n"], { type: "text/plain;charset=utf-8" });
  const url = URL.createObjectURL(blob);
  const link = document.createElement("a");
  const stamp = new Date().toISOString().replace(/[:.]/g, "-");
  link.href = url;
  link.download = `esp32-zigbee-${stamp}.log`;
  link.click();
  URL.revokeObjectURL(url);
});

logClearBtn.addEventListener("click", () => {
  logState.entries = [];
  logState.counts = { E: 0, W: 0, I: 0, D: 0, RAW: 0 };
  logState.ieees.clear();
  renderIeeeChips();
  renderAllLogs();
});

// ── Local .bin Flasher (esptool-js) ───────────────────────────────────────
const flashForm = document.getElementById("local-flash-form");
const modeRadios = Array.from(document.querySelectorAll('input[name="flash_mode"]'));
const singleFields = document.getElementById("single-file-fields");
const partsFields = document.getElementById("parts-file-fields");

const fileSingleInput = document.getElementById("file-single");
const offsetPresetSelect = document.getElementById("single-offset-preset");
const customOffsetWrap = document.getElementById("custom-offset-wrap");
const customOffsetInput = document.getElementById("custom-offset");

const fileBootloaderInput = document.getElementById("file-bootloader");
const filePartitionsInput = document.getElementById("file-partitions");
const fileAppInput = document.getElementById("file-app");

const flashBaudSelect = document.getElementById("flash-baud");
const eraseAllCheckbox = document.getElementById("erase-all");
const flashErrorEl = document.getElementById("flash-error");
const flashSubmitBtn = document.getElementById("flash-submit-btn");

const flashProgressBlock = document.getElementById("flash-progress-block");
const flashStatusText = document.getElementById("flash-status-text");
const flashPercentEl = document.getElementById("flash-percent");
const flashProgressEl = document.getElementById("flash-progress");
const flashConsoleDetails = document.getElementById("flash-console-details");
const flashConsoleEl = document.getElementById("flash-console");

if (!serialSupported) {
  flashSubmitBtn.disabled = true;
}

function getSelectedFlashMode() {
  const checked = modeRadios.find((r) => r.checked);
  return checked ? checked.value : "single";
}

function syncFlashModeUI() {
  const mode = getSelectedFlashMode();
  singleFields.hidden = mode !== "single";
  partsFields.hidden = mode !== "parts";
}

for (const radio of modeRadios) {
  radio.addEventListener("change", () => {
    clearFlashError();
    syncFlashModeUI();
  });
}

offsetPresetSelect.addEventListener("change", () => {
  customOffsetWrap.hidden = offsetPresetSelect.value !== "custom";
});

function showFlashError(msg) {
  flashErrorEl.textContent = msg;
  flashErrorEl.hidden = false;
}

function clearFlashError() {
  flashErrorEl.textContent = "";
  flashErrorEl.hidden = true;
}

function appendFlashConsole(text) {
  flashConsoleEl.textContent += text;
  flashConsoleEl.scrollTop = flashConsoleEl.scrollHeight;
}

function parseHexOffset(raw) {
  const trimmed = raw.trim();
  if (!/^0[xX][0-9a-fA-F]+$/.test(trimmed)) {
    return null;
  }
  return Number.parseInt(trimmed, 16);
}

async function readFileAsUint8Array(file) {
  const buf = await file.arrayBuffer();
  return new Uint8Array(buf);
}

async function collectFlashParts() {
  const mode = getSelectedFlashMode();

  if (mode === "single") {
    const file = fileSingleInput.files?.[0];
    if (!file) {
      throw new Error("Select a firmware .bin file to flash.");
    }
    const rawOffset =
      offsetPresetSelect.value === "custom" ? customOffsetInput.value : offsetPresetSelect.value;
    const address = parseHexOffset(rawOffset);
    if (address === null) {
      throw new Error("Enter a valid hexadecimal flash offset (for example 0x10000 or 0x0).");
    }
    return [{ address, data: await readFileAsUint8Array(file), name: file.name }];
  }

  const parts = [];
  const bootFile = fileBootloaderInput.files?.[0];
  const partFile = filePartitionsInput.files?.[0];
  const appFile = fileAppInput.files?.[0];

  if (!appFile) {
    throw new Error("Select at least the application .bin file (0x10000).");
  }
  if (bootFile) {
    parts.push({ address: 0x0, data: await readFileAsUint8Array(bootFile), name: bootFile.name });
  }
  if (partFile) {
    parts.push({ address: 0x8000, data: await readFileAsUint8Array(partFile), name: partFile.name });
  }
  parts.push({ address: 0x10000, data: await readFileAsUint8Array(appFile), name: appFile.name });
  return parts;
}

async function flashImagesWithEsptool({
  parts,
  baudrate,
  eraseAll = false,
  expectedChip = null,
  onStatus,
  onProgress,
  onConsole,
}) {
  if (logState.port) {
    await disconnectSerial();
  }

  onStatus?.("Loading esptool-js…");
  const { Transport, ESPLoader } = await import(ESPTOOL_BUNDLE_URL);
  onStatus?.("Select serial port…");

  const device = await navigator.serial.requestPort();
  const transport = new Transport(device, false);

  try {
    const esploader = new ESPLoader({
      transport,
      baudrate,
      romBaudrate: 115200,
      terminal: {
        clean() {},
        writeLine(data) {
          onConsole?.(`${data}\n`);
        },
        write(data) {
          onConsole?.(data);
        },
      },
    });

    onStatus?.("Connecting to bootloader…");
    const chip = await esploader.main();
    onConsole?.(`\nDetected chip: ${chip}\n`);
    if (expectedChip && !String(chip).toUpperCase().includes(expectedChip)) {
      throw new Error(
        `Connected chip "${chip}" does not match the selected firmware (${expectedChip}). Select the right firmware in the Install tab.`,
      );
    }

    const totalBytes = parts.reduce((sum, p) => sum + p.data.length, 0);
    const completedBefore = new Array(parts.length).fill(0);
    for (let i = 1; i < parts.length; i++) {
      completedBefore[i] = completedBefore[i - 1] + parts[i - 1].data.length;
    }

    onStatus?.(`Flashing ${parts.length} image(s)…`);
    await esploader.writeFlash({
      fileArray: parts.map((p) => ({ address: p.address, data: p.data })),
      flashSize: "keep",
      flashMode: "keep",
      flashFreq: "keep",
      eraseAll,
      compress: true,
      reportProgress: (fileIndex, written, total) => {
        const currentWritten = (completedBefore[fileIndex] ?? 0) + written;
        const pct =
          totalBytes > 0 ? Math.min(100, Math.round((currentWritten / totalBytes) * 100)) : 100;
        onProgress?.(pct, parts[fileIndex]?.name ?? "image", written, total);
      },
    });

    onProgress?.(100, "done", totalBytes, totalBytes);
    onStatus?.("Resetting device…");
    await esploader.after("hard_reset");
  } finally {
    await transport.disconnect().catch(() => {});
  }
}

flashForm.addEventListener("submit", async (event) => {
  event.preventDefault();
  clearFlashError();

  if (!serialSupported) {
    showFlashError("Web Serial is not supported in this browser or context.");
    return;
  }

  let parts;
  try {
    parts = await collectFlashParts();
  } catch (err) {
    showFlashError(err.message);
    return;
  }

  flashSubmitBtn.disabled = true;
  flashProgressBlock.hidden = false;
  flashConsoleDetails.open = true;
  flashConsoleEl.textContent = "";
  flashProgressEl.value = 0;
  flashPercentEl.textContent = "0%";

  try {
    await flashImagesWithEsptool({
      parts,
      baudrate: Number(flashBaudSelect.value) || 460800,
      eraseAll: eraseAllCheckbox.checked,
      onStatus: (text) => {
        flashStatusText.textContent = text;
      },
      onProgress: (pct, name, written, total) => {
        flashProgressEl.value = pct;
        flashPercentEl.textContent = `${pct}%`;
        if (name !== "done") {
          flashStatusText.textContent = `Flashing ${name} (${written}/${total} B)`;
        }
      },
      onConsole: appendFlashConsole,
    });

    flashStatusText.textContent = "Flash complete. Open Serial Logs or Configure to continue.";
    appendFlashConsole("\nDone! Hard reset triggered.\n");
  } catch (err) {
    if (err && err.name === "NotFoundError") {
      flashStatusText.textContent = "Port selection cancelled.";
    } else {
      const msg = err?.message || String(err);
      showFlashError(`Flash failed: ${msg}`);
      flashStatusText.textContent = "Flash failed.";
      appendFlashConsole(`\nError: ${msg}\n`);
    }
  } finally {
    flashSubmitBtn.disabled = !serialSupported;
  }
});

// ── Device Configuration (NVS + Serial Console) ───────────────────────────
const nvsForm = document.getElementById("nvs-config-form");
const cfgPanelLead = document.getElementById("cfg-panel-lead");
const cfgTargetLine = document.getElementById("cfg-target-line");
const cfgNoneNote = document.getElementById("cfg-none-note");
const cfgUrlField = document.getElementById("cfg-url-field");
const nvsC3Warning = document.getElementById("nvs-c3-warning");
const cfgSsidInput = document.getElementById("cfg-ssid");
const cfgPassInput = document.getElementById("cfg-pass");
const cfgPassToggle = document.getElementById("cfg-pass-toggle");
const cfgUrlInput = document.getElementById("cfg-url");
const cfgNameInput = document.getElementById("cfg-name");
const nvsErrorEl = document.getElementById("nvs-error");
const nvsStatusEl = document.getElementById("nvs-status");
const nvsFlashBtn = document.getElementById("nvs-flash-btn");
const nvsSerialSendBtn = document.getElementById("nvs-serial-send-btn");
const nvsSerialGetBtn = document.getElementById("nvs-serial-get-btn");
const nvsDownloadBtn = document.getElementById("nvs-download-btn");

if (!serialSupported) {
  nvsFlashBtn.disabled = true;
}

// Adapts the Configure tab (fields, hints) to the selected firmware.
function updateConfigureUI() {
  const target = getTarget();
  const hasForm = Boolean(target.config);

  cfgPanelLead.textContent = target.configLead;
  cfgTargetLine.textContent = `Selected firmware: ${target.label}. Change it in the Install tab.`;
  cfgNoneNote.hidden = hasForm;
  nvsForm.hidden = !hasForm;
  nextConfigureBtn.hidden = !hasForm;
  clearNvsError();
  setNvsStatus("");

  if (!hasForm) return;

  const needsUrl = Boolean(target.config.url);
  cfgUrlField.hidden = !needsUrl;
  cfgUrlInput.disabled = !needsUrl;
  cfgUrlInput.required = needsUrl;
  cfgNameInput.placeholder = target.defaultName;
  nvsC3Warning.hidden = !target.resetsAppData;
}

cfgPassToggle.addEventListener("click", () => {
  const show = cfgPassInput.type === "password";
  cfgPassInput.type = show ? "text" : "password";
  cfgPassToggle.setAttribute("aria-pressed", String(show));
  cfgPassToggle.setAttribute("aria-label", show ? "Hide password" : "Show password");
  cfgPassToggle.textContent = show ? "Hide" : "Show";
});

function showNvsError(msg) {
  nvsErrorEl.textContent = msg;
  nvsErrorEl.hidden = false;
}

function clearNvsError() {
  nvsErrorEl.textContent = "";
  nvsErrorEl.hidden = true;
}

function setNvsStatus(msg) {
  nvsStatusEl.textContent = msg;
  nvsStatusEl.hidden = !msg;
}

function collectAndValidateAppConfig() {
  const target = getTarget();
  if (!target.config) {
    throw new Error(`${target.label} does not need any NVS configuration.`);
  }

  const utf8 = new TextEncoder();
  const wifiSsid = cfgSsidInput.value.trim();
  const wifiPass = cfgPassInput.value;
  const needsUrl = Boolean(target.config.url);
  const baseUrl = needsUrl ? cfgUrlInput.value.trim().replace(/\/+$/, "") : "";
  const deviceName = cfgNameInput.value.trim() || target.defaultName;

  if (!wifiSsid) {
    cfgSsidInput.focus();
    throw new Error("Wi-Fi SSID is required.");
  }
  if (utf8.encode(wifiSsid).length > 32) {
    cfgSsidInput.focus();
    throw new Error("Wi-Fi SSID must be 32 bytes or fewer.");
  }
  if (utf8.encode(wifiPass).length > 64) {
    cfgPassInput.focus();
    throw new Error("Wi-Fi password must be 64 bytes or fewer.");
  }
  if (needsUrl) {
    if (!baseUrl || !/^https?:\/\/.+/i.test(baseUrl)) {
      cfgUrlInput.focus();
      throw new Error("Enter a valid Base URL starting with http:// or https://.");
    }
    if (utf8.encode(baseUrl).length > 191) {
      cfgUrlInput.focus();
      throw new Error("Base URL must be 191 bytes or fewer.");
    }
  }
  if (utf8.encode(deviceName).length > 31) {
    cfgNameInput.focus();
    throw new Error("Device Name must be 31 bytes or fewer.");
  }

  return { wifiSsid, wifiPass, baseUrl, deviceName };
}

nvsForm.addEventListener("submit", async (event) => {
  event.preventDefault();
  clearNvsError();
  setNvsStatus("");

  if (!serialSupported) {
    showNvsError("Web Serial is not supported in this browser or context.");
    return;
  }

  const target = getTarget();
  let cfg;
  try {
    cfg = collectAndValidateAppConfig();
  } catch (err) {
    showNvsError(err.message);
    return;
  }

  const nvsBin = buildAppConfigNvsBinary(cfg);
  nvsFlashBtn.disabled = true;

  try {
    await flashImagesWithEsptool({
      parts: [{ address: NVS_PARTITION_OFFSET, data: nvsBin, name: "nvs.bin" }],
      baudrate: 460800,
      eraseAll: false,
      expectedChip: target.chip,
      onStatus: setNvsStatus,
      onProgress: (pct, name) => {
        if (name !== "done") {
          setNvsStatus(`Writing NVS config (0x9000): ${pct}%`);
        }
      },
    });
    setNvsStatus(`Config saved to NVS (0x9000) and ${target.chip} reset. Open Serial Logs to verify.`);
  } catch (err) {
    if (err && err.name === "NotFoundError") {
      setNvsStatus("Port selection cancelled.");
    } else {
      showNvsError(`NVS write failed: ${err?.message || String(err)}`);
      setNvsStatus("");
    }
  } finally {
    nvsFlashBtn.disabled = !serialSupported;
  }
});

async function writeSerialLines(lines) {
  if (!logState.port?.writable) {
    throw new Error("Serial Monitor is not connected.");
  }
  const writer = logState.port.writable.getWriter();
  const encoder = new TextEncoder();
  try {
    for (const line of lines) {
      await writer.write(encoder.encode(`${line}\n`));
      await new Promise((resolve) => setTimeout(resolve, 40));
    }
  } finally {
    writer.releaseLock();
  }
}

nvsSerialSendBtn.addEventListener("click", async () => {
  clearNvsError();
  setNvsStatus("");

  const target = getTarget();
  let cfg;
  try {
    cfg = collectAndValidateAppConfig();
  } catch (err) {
    showNvsError(err.message);
    return;
  }

  const unsafe = /[\r\n]/;
  if (
    unsafe.test(cfg.wifiPass) ||
    unsafe.test(cfg.wifiSsid) ||
    unsafe.test(cfg.deviceName) ||
    unsafe.test(cfg.baseUrl)
  ) {
    showNvsError("Values cannot contain newline characters for serial transfer.");
    return;
  }

  const lines = [`CFG SET ssid=${cfg.wifiSsid}`, `CFG SET pass=${cfg.wifiPass}`];
  if (target.config.url) {
    lines.push(`CFG SET url=${cfg.baseUrl}`);
  }
  lines.push(`CFG SET name=${cfg.deviceName}`, "CFG REBOOT");

  try {
    await writeSerialLines(lines);
    setNvsStatus(`Sent CFG SET commands and rebooted ${target.chip}. Check Serial Logs.`);
  } catch (err) {
    showNvsError(err?.message || String(err));
  }
});

nvsSerialGetBtn.addEventListener("click", async () => {
  clearNvsError();
  try {
    await writeSerialLines(["CFG GET"]);
    setNvsStatus("Requested active config (CFG GET). Check Serial Logs.");
  } catch (err) {
    showNvsError(err?.message || String(err));
  }
});

nvsDownloadBtn.addEventListener("click", () => {
  clearNvsError();
  setNvsStatus("");
  let cfg;
  try {
    cfg = collectAndValidateAppConfig();
  } catch (err) {
    showNvsError(err.message);
    return;
  }

  const nvsBin = buildAppConfigNvsBinary(cfg);
  const blob = new Blob([nvsBin], { type: "application/octet-stream" });
  const url = URL.createObjectURL(blob);
  const link = document.createElement("a");
  link.href = url;
  link.download = "nvs-app_cfg.bin";
  link.click();
  URL.revokeObjectURL(url);
  setNvsStatus("Downloaded 24 KB NVS partition image (flash at offset 0x9000).");
});

// ── Initial target (remembered selection, falls back to ESP32-C6 Standalone) ──
let initialTargetId = DEFAULT_TARGET_ID;
try {
  const saved = localStorage.getItem(TARGET_STORAGE_KEY);
  if (saved && TARGETS[saved]) initialTargetId = saved;
} catch {
  // Storage unavailable
}
setCurrentTarget(initialTargetId, { persist: false });
loadHostedVersions();
