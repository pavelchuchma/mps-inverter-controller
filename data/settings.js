// Settings page: reads inverter configuration on demand (QPIRI + QFLAG) and
// compares it against the target setup from the manual
// (doc/.../nastaveni_MPS-5500H_PowerSafe_48V.md). Some fields are editable and can
// be written back to the inverter via POST /inv_set. All parsing/mapping lives
// here so it can be tweaked by re-uploading web files without reflashing firmware.
//
// QPIRI token indices follow doc/ps_rs232_protocol_FULL_ai_ready.txt section 4.6.
// The exact order/count is model-dependent — confirm against the raw QPIRI dump
// shown in the "Raw payloads" box below before trusting the comparison.

// QPIRI field order (token index after the leading '(' is stripped by firmware):
//  0 grid rating V        1 grid rating A         2 AC out rating V
//  3 AC out rating Hz     4 AC out rating A        5 AC out rating VA
//  6 AC out rating W      7 batt rating V          8 batt re-charge V
//  9 batt under V        10 batt bulk V           11 batt float V
// 12 batt type           13 max AC charge A       14 current max charge A
// 15 input volt range    16 output src priority   17 charger src priority
// 18 parallel max num    19 machine type          20 topology
// 21 output mode         22 batt re-discharge V   23 PV OK cond     24 PV power balance

const BATT_TYPE = { "0": "AGM", "1": "Flooded", "2": "User (USE)" };
const OUT_PRIORITY = { "0": "Utility first", "1": "Solar first", "2": "SBU" };
const CHG_PRIORITY = { "0": "Utility first", "1": "Solar first (CSO)", "2": "Solar+Utility", "3": "Solar only" };
const IN_RANGE = { "0": "Appliance (APL)", "1": "UPS" };
const PV_BALANCE = { "0": "dle proudu", "1": "dle zátěž+nabíjení" };

// Row definitions for the settings actually present in the manual (placeholder
// "(neuvedeno v manuálu)" rows are removed). Each row mirrors the manual columns:
//   id, name, expected (manual value), note (manual note).
// Read mapping:
//   qpiri: token index + (num | enum) comparison
//   flag:  QFLAG letter + expected enabled/disabled
// Editable rows additionally carry `edit`:
//   { prefix, kind:'volt'|'curr', min, max, step }  -> writes "<prefix><value>".
//   { prefix, kind:'choice', values:[...], unit }    -> writes "<prefix><value>".
//   { kind:'flag', warnOn }  -> writes "PE<letter>" / "PD<letter>" for the row's
//     QFLAG letter, in lower case as QFLAG reports it (the inverter NAKs upper
//     case); warnOn is added to the confirmation when enabling.
const ROWS = [
  { id: "00", name: "Návrat z režimu nastavení", expected: "ESC", note: "Jen odchod z menu." },
  { id: "01", name: "Priorita zdroje (pro pokrytí zátěže)", expected: "SBU",
    note: "Ostrovní režim: Solar → Battery (síť nemáš).",
    qpiri: { idx: 16, type: "enum", map: OUT_PRIORITY, code: "2" } },
  { id: "02", name: "Maximální nabíjecí proud (Solar + síť)", expected: "20 A",
    note: "Celkový nabíjecí proud. Editovatelné — hodnoty z QMCHGCR. Nabíjecí boost (níže) tento parametr přepíná mezi 20 A a hodnotou boostu.",
    qpiri: { idx: 14, type: "num", value: 20, unit: "A" },
    edit: { prefix: "MCHGC", kind: "curr" } },
  { id: "03", name: "Rozsah AC napětí vstupu", expected: "Přístroje (APL)",
    note: "AC nemáš, ale bezpečné nastavení.",
    qpiri: { idx: 15, type: "enum", map: IN_RANGE, code: "0" } },
  { id: "04", name: "Režim úspory energie", expected: "Zapnuto (SEn)",
    note: "Bez zátěže a bez PV měnič uspí výstup: v noci 9 W z baterie místo 54 W. Přepínač je i na hlavní stránce.",
    flag: { letter: "J", enabled: true },
    edit: { kind: "flag",
      warnOn: "Měnič uspí výstup AC, dokud nezjistí zátěž; malé spotřebiče (desítky W) zůstanou bez proudu." } },
  { id: "05", name: "Typ baterie", expected: "USE (uživatelský)",
    note: "Nutné pro vlastní Bulk/Float/LVD.",
    qpiri: { idx: 12, type: "enum", map: BATT_TYPE, code: "2" } },
  { id: "06", name: "Auto restart při přetížení", expected: "Zapnuto",
    note: "Praktické pro ostrov.",
    flag: { letter: "U", enabled: true } },
  { id: "07", name: "Auto restart při přehřátí", expected: "Zapnuto",
    note: "Po ochlazení znovu najede.",
    flag: { letter: "V", enabled: true } },
  { id: "08", name: "Výstupní napětí", expected: "230 V", note: "Standard CZ/EU.",
    qpiri: { idx: 2, type: "num", value: 230, unit: "V" },
    // V<nnn> comes from the PI30MAX protocol (not in our PI30 doc), HV models 220/230/240.
    edit: { prefix: "V", kind: "choice", values: ["220", "230", "240"], unit: "V" } },
  { id: "09", name: "Výstupní frekvence", expected: "50 Hz", note: "Standard CZ/EU.",
    qpiri: { idx: 3, type: "num", value: 50, unit: "Hz" } },
  { id: "11", name: "Max nabíjecí proud ze sítě", expected: "2 A",
    note: "Nemáš AC → nastav minimum.",
    qpiri: { idx: 13, type: "num", value: 2, unit: "A" } },
  { id: "12", name: "Napětí pro návrat ke spotřebě ze sítě (SBU)", expected: "48 V",
    note: "Bez sítě se nepoužije, ale nastav konzervativně.",
    qpiri: { idx: 8, type: "num", value: 48, unit: "V" },
    edit: { prefix: "PBCV", kind: "volt", min: 44, max: 51, step: 0.1 } },
  { id: "13", name: "Napětí pro návrat ke spotřebě z baterie (SBU)", expected: "48 V",
    note: "Reconnect hranice, aby to necukalo.",
    qpiri: { idx: 22, type: "num", value: 48, unit: "V" },
    edit: { prefix: "PBDV", kind: "volt", min: 48, max: 58, step: 0.1 } },
  { id: "16", name: "Priorita zdroje nabíječe", expected: "Solar first (CSO)",
    note: "Nabíjení pouze z FV.",
    qpiri: { idx: 17, type: "enum", map: CHG_PRIORITY, code: "1" } },
  { id: "18", name: "Nastavení alarmu", expected: "Zapnutý",
    note: "Doporučeno pro diagnostiku. Pozn.: mapováno na QFLAG 'A' (buzzer) — semantiku ověřit dumpem.",
    flag: { letter: "A", enabled: true } },
  { id: "19", name: "Automatický návrat na výchozí stránku", expected: "Návrat na výchozí (ESP)",
    note: "Jen chování LCD.",
    flag: { letter: "K", enabled: true } },
  { id: "20", name: "Podsvícení", expected: "Zapnuto", note: "Jen LCD.",
    flag: { letter: "X", enabled: true } },
  { id: "22", name: "Pípnutí při výpadku primárního zdroje", expected: "Vypnuto",
    note: "V ostrovním režimu to pomůže hlídat stav.",
    flag: { letter: "Y", enabled: false } },
  { id: "23", name: "Bypass při přetížení", expected: "Bypass zakázán",
    note: "Bypass = síť, ale žádnou nemáš.",
    flag: { letter: "B", enabled: false } },
  { id: "25", name: "Log chyb", expected: "Povolen", note: "Pomůže při diagnostice.",
    flag: { letter: "Z", enabled: true } },
  { id: "26", name: "Nabíjecí napětí v „bulk“ fázi", expected: "52.8 V",
    note: "Rovno nabíjecímu napětí z BMS (CVL 52.8 V), aby pack došel na 100 % SoC.",
    qpiri: { idx: 10, type: "num", value: 52.8, unit: "V" },
    edit: { prefix: "PCVV", kind: "volt", min: 48.0, max: 58.4, step: 0.1 } },
  { id: "27", name: "Udržovací (Float) napětí baterie", expected: "51.5 V",
    note: "Odpovídá štítku PowerSafe (cca 54.5–55.0V dle teploty).",
    qpiri: { idx: 11, type: "num", value: 51.5, unit: "V" },
    edit: { prefix: "PBFT", kind: "volt", min: 48.0, max: 58.4, step: 0.1 } },
  { id: "29", name: "Nízké stejnosměrné přerušení (LVD)", expected: "46.0 V",
    note: "Šetrné minimum pro životnost baterií. SoC guard (níže) tento parametr přepíná 46.0 / 48.0 V.",
    qpiri: { idx: 9, type: "num", value: 46.0, unit: "V" },
    edit: { prefix: "PSDV", kind: "volt", min: 40.0, max: 48.0, step: 0.1 } },
  { id: "31", name: "Rovnováha solárního výkonu", expected: "Povoleno",
    note: "Omezí výkon dle: zátěž + nabíjení.",
    qpiri: { idx: 24, type: "enum", map: PV_BALANCE, code: "1" } },
];

// Parse a QFLAG payload like "EakxyzDbjuv" into { letter: bool } enabled map.
function parseFlags(qflag) {
  const map = {};
  let state = null;
  for (const ch of qflag) {
    if (ch === "E") state = true;
    else if (ch === "D") state = false;
    else if (state !== null && /[A-Za-z]/.test(ch)) map[ch.toUpperCase()] = state;
  }
  return map;
}

const FLOAT_EPS = 0.1;

// Evaluate one row against parsed QPIRI tokens and QFLAG map.
// Returns { read: <display string>, status: "ok"|"mismatch"|"na", raw: <token|null> }.
function evalRow(row, toks, flags) {
  if (row.qpiri) {
    const r = row.qpiri;
    if (!toks || toks.length <= r.idx || toks[r.idx] === undefined) {
      return { read: "—", status: "na", raw: null };
    }
    const raw = toks[r.idx];
    if (r.type === "num") {
      const v = parseFloat(raw);
      if (isNaN(v)) return { read: raw, status: "na", raw };
      const ok = Math.abs(v - r.value) <= FLOAT_EPS;
      return { read: `${raw}${r.unit ? " " + r.unit : ""}`, status: ok ? "ok" : "mismatch", raw };
    }
    if (r.type === "enum") {
      const label = r.map[raw] !== undefined ? r.map[raw] : "?";
      const ok = raw === r.code;
      return { read: `${label} (${raw})`, status: ok ? "ok" : "mismatch", raw };
    }
  }
  if (row.flag) {
    if (!flags || flags[row.flag.letter] === undefined) {
      return { read: "—", status: "na", raw: null };
    }
    const on = flags[row.flag.letter];
    const ok = on === row.flag.enabled;
    return { read: on ? "Zapnuto (E)" : "Vypnuto (D)", status: ok ? "ok" : "mismatch", raw: on ? "1" : "0" };
  }
  return { read: "—", status: "na", raw: null };
}

function esc(s) {
  return String(s).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
}

// Empty text hides the pill: a successful read has nothing to say, the table
// and the state section below speak for themselves.
function setStatus(text, cls) {
  const status = document.getElementById("status");
  status.textContent = text;
  status.className = "pill" + (cls ? " " + cls : "");
  status.style.display = text ? "" : "none";
}

// Selectable max-charging-current values from QMCHGCR (raw tokens, e.g. "010").
let MCHGCR = [];

// Build the editable input cell for a row, prefilled with the read raw value.
// Voltage fields use a plain text input (type=text, not number) so the value is
// never locale-formatted — we always keep/send a decimal dot.
function editCell(row, raw) {
  if (!row.edit) return "";
  const e = row.edit;
  if (raw === null || raw === undefined || raw === "") return "—";
  if (e.kind === "volt") {
    const v = parseFloat(raw);
    const val = isNaN(v) ? "" : v.toFixed(1);
    return `<input class="edit" type="text" inputmode="decimal" size="6"
      data-id="${esc(row.id)}" data-name="${esc(row.name)}" data-prefix="${e.prefix}"
      data-kind="volt" data-min="${e.min}" data-max="${e.max}"
      data-orig="${esc(val)}" value="${esc(val)}"> V`;
  }
  if (e.kind === "flag") {
    const opts = [["0", "Vypnuto"], ["1", "Zapnuto"]].map(([v, label]) =>
      `<option value="${v}"${v === raw ? " selected" : ""}>${label}</option>`).join("");
    return `<select class="edit"
      data-id="${esc(row.id)}" data-name="${esc(row.name)}" data-letter="${row.flag.letter}"
      data-kind="flag" data-orig="${esc(raw)}">${opts}</select>`;
  }
  if (e.kind === "choice") {
    // QPIRI reports "230.0", the command takes the integer "230".
    const cur = String(Math.round(parseFloat(raw)));
    let vals = e.values.slice();
    if (!vals.includes(cur)) vals = [cur, ...vals];
    const opts = vals.map(v => {
      const sel = v === cur ? " selected" : "";
      return `<option value="${esc(v)}"${sel}>${esc(v)} ${e.unit}</option>`;
    }).join("");
    return `<select class="edit"
      data-id="${esc(row.id)}" data-name="${esc(row.name)}" data-prefix="${e.prefix}"
      data-kind="choice" data-unit="${e.unit}" data-orig="${esc(cur)}">${opts}</select>`;
  }
  // current: select limited to the QMCHGCR-reported values (only valid choices).
  let toks = MCHGCR.slice();
  if (raw && !toks.includes(raw)) toks = [raw, ...toks];
  const opts = toks.map(tok => {
    const sel = tok === raw ? " selected" : "";
    return `<option value="${esc(tok)}"${sel}>${parseInt(tok, 10)} A</option>`;
  }).join("");
  return `<select class="edit"
    data-id="${esc(row.id)}" data-name="${esc(row.name)}" data-prefix="${e.prefix}"
    data-kind="curr" data-orig="${esc(raw)}">${opts}</select>`;
}

// QPIWS bit map (doc/ps_rs232_protocol_FULL_ai_ready.txt, 4.11). kind: "fault",
// "warn", or "a1" = fault when a1 (Inverter fault) is set, otherwise a warning.
const QPIWS_BITS = {
  1:  ["Inverter fault", "fault"],
  2:  ["Bus over", "fault"],
  3:  ["Bus under", "fault"],
  4:  ["Bus soft fail", "fault"],
  5:  ["LINE_FAIL (chybí síť)", "warn"],
  6:  ["OPV short (zkrat na výstupu)", "warn"],
  7:  ["Inverter voltage too low", "fault"],
  8:  ["Inverter voltage too high", "fault"],
  9:  ["Over temperature", "a1"],
  10: ["Fan locked", "a1"],
  11: ["Battery voltage high", "a1"],
  12: ["Battery low alarm", "warn"],
  14: ["Battery under shutdown", "warn"],
  16: ["Overload", "a1"],
  17: ["EEPROM fault", "warn"],
  18: ["Inverter over current", "fault"],
  19: ["Inverter soft fail", "fault"],
  20: ["Self test fail", "fault"],
  21: ["OP DC voltage over", "fault"],
  22: ["Battery open", "fault"],
  23: ["Current sensor fail", "fault"],
  24: ["Battery short", "fault"],
  25: ["Power limit", "warn"],
  26: ["PV voltage high", "warn"],
  27: ["MPPT overload fault", "warn"],
  28: ["MPPT overload", "warn"],
};

// QMOD work-mode letters.
const QMOD_NAMES = { P: "Power on", S: "Standby", L: "Line", B: "Battery", F: "Fault", H: "Power saving" };

function setPill(id, text, cls) {
  const el = document.getElementById(id);
  el.textContent = text;
  el.className = "pill" + (cls ? " " + cls : "");
}

// Render the inverter's own view of its state: work mode, whether it has the AC
// output switched on (QPIGS b4 and QPGS0 b1), the QPGS0 fault code and the set
// QPIWS bits. The ESP only relays the raw payloads, the decoding lives here.
function renderInverterState(data) {
  const mode = (data.qmod || "").trim();
  setPill("inv-mode", "Mód: " + (mode ? `${mode} (${QMOD_NAMES[mode] || "?"})` : "?"),
          mode === "F" ? "err" : (mode ? "ok" : ""));

  const qpigs = (data.qpigs || "").trim().split(/\s+/);
  const qpgs = (data.qpgs0 || "").trim().split(/\s+/);
  // QPIGS token 16 = device status bits b7..b0 as an 8-char string; b4 = load on.
  const dsb = qpigs.length > 16 ? qpigs[16] : "";
  const loadQpigs = dsb.length === 8 ? dsb[3] === "1" : null;
  // QPGS0 token 19 = inverter status bits b7..b0; b1 = load on. Token 3 = fault code.
  const isb = qpgs.length > 19 ? qpgs[19] : "";
  const loadQpgs = isb.length === 8 ? isb[6] === "1" : null;
  const fault = qpgs.length > 3 ? qpgs[3] : "";

  if (loadQpigs === null && loadQpgs === null) {
    setPill("inv-load", "Výstup: ?", "");
  } else {
    const on = loadQpigs !== false && loadQpgs !== false;
    const agree = loadQpigs === null || loadQpgs === null || loadQpigs === loadQpgs;
    setPill("inv-load", `Výstup: ${on ? "ZAPNUT" : "VYPNUT"}` + (agree ? "" : " (QPIGS/QPGS0 nesouhlasí)"),
            on && agree ? "ok" : "err");
  }
  setPill("inv-fault", "Kód poruchy: " + (fault || "?"),
          fault === "" ? "" : (fault === "00" ? "ok" : "err"));

  const bits = (data.qpiws || "").trim();
  const a1 = bits.length > 1 && bits[1] === "1";
  const rows = [];
  for (let i = 0; i < bits.length; i++) {
    if (bits[i] !== "1") continue;
    const def = QPIWS_BITS[i];
    const name = def ? def[0] : "(nedokumentovaný bit)";
    let kind = def ? def[1] : "warn";
    if (kind === "a1") kind = a1 ? "fault" : "warn";
    const normal = i === 5;  // off-grid: no grid is the expected state
    const cls = normal ? "match" : (kind === "fault" ? "mismatch" : "");
    const label = normal ? "očekávané (off-grid)" : (kind === "fault" ? "PORUCHA" : "varování");
    rows.push(`<tr class="${cls}"><td class="id">a${i}</td><td>${esc(name)}</td><td>${label}</td></tr>`);
  }
  if (!bits) rows.push(`<tr><td class="id">—</td><td>QPIWS neodpovědělo</td><td></td></tr>`);
  else if (!rows.length) rows.push(`<tr class="match"><td class="id">—</td><td>žádné varování</td><td>✓</td></tr>`);
  document.querySelector("#warn-tbl tbody").innerHTML = rows.join("");
}

function render(data) {
  renderInverterState(data);
  const toks = (data.qpiri || "").trim().split(/\s+/).filter(s => s.length);
  const flags = parseFlags(data.qflag || "");
  MCHGCR = (data.qmchgcr || "").trim().split(/\s+/).filter(s => s.length);

  if (!data.ok) {
    setStatus("Čtení selhalo nebo neúplné — měnič neodpověděl na QPIRI/QFLAG. Zkus Refresh.", "err");
  } else {
    setStatus("", "");
  }

  const rows = ROWS.map(row => {
    const r = evalRow(row, toks, flags);
    const cls = r.status === "mismatch" ? "mismatch" : (r.status === "ok" ? "match" : "");
    const badge = r.status === "mismatch" ? " ⚠" : (r.status === "ok" ? " ✓" : "");
    return `<tr class="${cls}">
      <td class="id">${esc(row.id)}</td>
      <td>${esc(row.name)}</td>
      <td>${esc(row.expected)}</td>
      <td>${esc(r.read)}${badge}</td>
      <td>${editCell(row, r.raw)}</td>
      <td class="note">${esc(row.note)}</td>
    </tr>`;
  }).join("");

  document.querySelector("#tbl tbody").innerHTML = rows;

  document.getElementById("raw").textContent =
    `QPIRI:   ${data.qpiri || "(prázdné)"}\n` +
    `QFLAG:   ${data.qflag || "(prázdné)"}\n` +
    `QMOD:    ${data.qmod || "(prázdné)"}\n` +
    `QMCHGCR: ${data.qmchgcr || "(prázdné)"}\n` +
    `QPIGS:   ${data.qpigs || "(prázdné)"}\n` +
    `QPIWS:   ${data.qpiws || "(prázdné)"}\n` +
    `QPGS0:   ${data.qpgs0 || "(prázdné)"}`;
}

// Collect changed editable fields and build write commands. Returns
// { changes:[{id,name,orig,now,cmd,warn?}], errors:[string] }.
function collectChanges() {
  const changes = [];
  const errors = [];
  document.querySelectorAll(".edit").forEach(inp => {
    const orig = (inp.dataset.orig || "").trim();
    const id = inp.dataset.id, name = inp.dataset.name, prefix = inp.dataset.prefix;
    if (inp.dataset.kind === "volt") {
      // Normalize a comma to a dot — we always send decimals with a dot.
      const raw = (inp.value || "").trim().replace(",", ".");
      if (raw === "" || raw === orig) return;
      const min = parseFloat(inp.dataset.min), max = parseFloat(inp.dataset.max);
      if (!/^\d+(\.\d+)?$/.test(raw)) { errors.push(`${id} ${name}: '${inp.value}' není platné číslo (použij tečku)`); return; }
      const v = parseFloat(raw);
      if (v < min || v > max) { errors.push(`${id} ${name}: ${v} mimo rozsah ${min}–${max} V`); return; }
      const now = v.toFixed(1);
      if (now === orig) return;
      changes.push({ id, name, orig: orig + " V", now: now + " V", cmd: prefix + now });
    } else if (inp.dataset.kind === "flag") {
      const val = inp.value;
      if (val === orig) return;
      const on = val === "1";
      const row = ROWS.find(r => r.id === id);
      changes.push({ id, name, orig: on ? "Vypnuto" : "Zapnuto", now: on ? "Zapnuto" : "Vypnuto",
                     cmd: (on ? "PE" : "PD") + inp.dataset.letter.toLowerCase(),
                     warn: on ? row.edit.warnOn : undefined });
    } else if (inp.dataset.kind === "choice") {
      const val = (inp.value || "").trim();
      if (val === "" || val === orig) return;
      const unit = inp.dataset.unit;
      changes.push({ id, name, orig: `${orig} ${unit}`, now: `${val} ${unit}`, cmd: prefix + val });
    } else { // curr (select)
      const tok = (inp.value || "").trim();
      if (tok === "" || tok === orig) return;
      changes.push({ id, name, orig: parseInt(orig, 10) + " A", now: parseInt(tok, 10) + " A", cmd: prefix + tok });
    }
  });
  return { changes, errors };
}

async function doUpdate() {
  const { changes, errors } = collectChanges();
  if (errors.length) {
    alert("Neplatné hodnoty — nic se neodeslalo:\n\n" + errors.join("\n"));
    return;
  }
  if (!changes.length) {
    setStatus("Žádné změny k uložení.", "");
    return;
  }
  const summary = changes.map(c => `${c.id} ${c.name}:  ${c.orig} → ${c.now}   [${c.cmd}]`).join("\n");
  const warns = changes.filter(c => c.warn).map(c => `\n\n${c.id} ${c.name}: ${c.warn}`).join("");
  if (!confirm("Opravdu zapsat do měniče následující změny?\n\n" + summary +
               "\n\nPozor: mění se parametry měniče (nabíjení baterie, výstup AC)." + warns)) {
    return;
  }
  setStatus("Zapisuji do měniče…", "");
  try {
    const resp = await fetch("/inv_set", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ cmds: changes.map(c => c.cmd) }),
    });
    if (!resp.ok) { setStatus("Zápis: HTTP chyba " + resp.status, "err"); return; }
    const j = await resp.json();
    const lines = (j.results || []).map(r => `${r.cmd}: ${r.ok ? "ACK ✓" : (r.resp + " ✗")}`);
    const allOk = (j.results || []).every(r => r.ok);
    alert("Výsledek zápisu:\n\n" + lines.join("\n"));
    setStatus(allOk ? "Zápis OK, načítám znovu…" : "Část zápisů selhala — viz dialog.", allOk ? "ok" : "err");
  } catch (e) {
    setStatus("Chyba zápisu: " + e, "err");
    return;
  }
  await load(); // read-back confirms the new values
}

async function load() {
  setStatus("Načítám z měniče… (může trvat několik sekund)", "");
  try {
    const resp = await fetch("/inv_config", { cache: "no-store" });
    if (!resp.ok) { setStatus("HTTP chyba: " + resp.status, "err"); return; }
    render(await resp.json());
  } catch (e) {
    setStatus("Chyba načítání: " + e, "err");
  }
}

// ---- SoC guard (doc/todo/007-soc-guard-cutoff.md) ----
// State comes from /status: sg (enabled), sga (armed), sgl (intended LVD V),
// sgok (last PSDV write ACKed; absent = never written), sgarm / sgdis
// (thresholds, so the text matches the firmware constants).
let sgEnabled = false;

function renderGuard(j) {
  sgEnabled = !!j.sg;
  const status = document.getElementById("sg-status");
  const btn = document.getElementById("sg-toggle");
  document.getElementById("sg-arm").textContent = j.sgarm !== undefined ? j.sgarm : "?";
  document.getElementById("sg-dis").textContent = j.sgdis !== undefined ? j.sgdis : "?";
  let text, cls;
  if (!sgEnabled) {
    text = "Vypnuto"; cls = "";
  } else if (j.sga) {
    text = `Zapnuto — AKTIVNÍ, LVD držen na ${Number(j.sgl).toFixed(1)} V`; cls = "err";
  } else {
    text = `Zapnuto — klid, LVD ${Number(j.sgl).toFixed(1)} V`; cls = "ok";
  }
  if (j.sgok === false) text += " (poslední zápis PSDV selhal, opakuje se po dalším čtení QPIRI)";
  status.textContent = text;
  status.className = "pill" + (cls ? " " + cls : "");
  btn.textContent = sgEnabled ? "Vypnout guard" : "Zapnout guard";
  btn.disabled = false;
  renderBoilerMode(j);
  renderBoilerMinSoc(j);
  renderChargeBoost(j);
}

// ---- Charge boost (doc/todo/010-ccl-charge-boost.md) ----
// From /status?full=1: chbm (mode 0 off / 1 shadow / 2 on), chba (boost A),
// chbr (rest A), chbp (phase 0 unknown / 1 rest / 2 boosted / 3 foreign value),
// chbf (fault latched), chbv (read-back pending), chbs (raise SoC), ewt / ewd
// (settings commands sent to the inverter: total / today), eef (EEPROM fault).
let chargeBoostMode = null;
let chargeBoostA = null;

function renderChargeBoost(j) {
  if (j.chbm === undefined) return;
  chargeBoostMode = Number(j.chbm);
  chargeBoostA = Number(j.chba);
  const phase = Number(j.chbp);
  const boosted = phase === 2;
  let text, cls;
  if (j.chbf) {
    text = "PORUCHA — měnič hodnotu nepřevzal, zkontroluj řádek 02 a zvol režim znovu"; cls = "err";
  } else if (chargeBoostMode === 0) {
    text = "Vypnuto"; cls = "";
  } else if (phase === 0) {
    text = "Čeká na první čtení měniče"; cls = "";
  } else if (phase === 3) {
    text = `Nezasahuje — měnič má jinou hodnotu než ${j.chbr} / ${chargeBoostA} A`; cls = "";
  } else if (boosted) {
    text = `BOOST — ${chargeBoostA} A` + (chargeBoostMode === 1 ? " (shadow, nezapsáno)" : ""); cls = "ok";
  } else {
    text = `Klid — ${j.chbr} A` + (chargeBoostMode === 1 ? " (shadow)" : ""); cls = "ok";
  }
  if (j.chbv) text += " (čeká na ověření zápisu)";
  const status = document.getElementById("cb-status");
  status.textContent = text;
  status.className = "pill" + (cls ? " " + cls : "");

  document.querySelectorAll(".cb-btn").forEach((b) => {
    // A latched fault shows no mode as selected: any click clears it.
    b.setAttribute("aria-pressed", String(!j.chbf && Number(b.dataset.m) === chargeBoostMode));
    b.disabled = false;
  });
  document.querySelectorAll(".ca-btn").forEach((b) => {
    b.setAttribute("aria-pressed", String(Number(b.dataset.a) === chargeBoostA));
    b.disabled = boosted || !!j.chbv;
  });
  document.getElementById("cb-note").textContent =
    `Při SoC ≤ ${j.chbs} %, CCL ≥ ${chargeBoostA} A a nabíjení 5 minut na limitu zvedne ESP ` +
    `nabíjecí proud (řádek 02) z ${j.chbr} na ${chargeBoostA} A. Vrátí ho, až CCL klesne pod ` +
    `${chargeBoostA} A (kolem 70 % SoC), při alarmu BMS nebo výpadku CAN. Nejvýš jedno zvednutí denně.`;
  document.getElementById("cb-writes").textContent =
    `Zápisy nastavení do měniče (EEPROM): dnes ${j.ewd}, celkem ${j.ewt}` +
    (j.eef === true ? " — MĚNIČ HLÁSÍ PORUCHU EEPROM" : "") + ".";
}

async function setChargeBoostMode(mode) {
  const msgs = [
    "Vypnout nabíjecí boost? Pokud právě běží, ESP vrátí nabíjecí proud na klidovou hodnotu.",
    "Přepnout boost do režimu shadow? Jen loguje, co by zapsal, do měniče nepíše.",
    "Zapnout nabíjecí boost? ESP bude při nízkém SoC zvedat nabíjecí proud měniče (zápis do jeho EEPROM).",
  ];
  if (!confirm(msgs[mode])) return;
  document.querySelectorAll(".cb-btn").forEach((b) => { b.disabled = true; });
  await postCmd("set_charge_boost_mode", mode);
  await loadGuard();
}

async function setChargeBoostA(amps) {
  if (amps === chargeBoostA) return;
  if (!confirm(`Změnit proud při boostu z ${chargeBoostA} na ${amps} A?`)) return;
  document.querySelectorAll(".ca-btn").forEach((b) => { b.disabled = true; });
  await postCmd("set_charge_boost_a", amps);
  await loadGuard();
}

// POST one /cmd command; an error reply is shown, never thrown.
async function postCmd(name, value) {
  try {
    const resp = await fetch("/cmd", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ type: "cmd", name, value }),
    });
    if (!resp.ok) { alert("HTTP chyba " + resp.status); return; }
    const j = await resp.json();
    if (j.ok === false) alert("Odmítnuto: " + (j.msg || j.code || "?"));
  } catch (e) {
    alert("Chyba: " + e);
  }
}

// ---- Boiler: mode toggle + power buttons ----
// bman in /status: true = Manual, false = Auto. The mode toggle is not gated on
// the thermostat: Manual + OFF must be selectable while it is open. The power
// buttons are live only in Manual (Auto overrides a click within a minute) and
// only while something can heat (no fault, physical input on, target not reached);
// otherwise they just show the level currently held.
let boilerManual = false;

function renderBoilerMode(j) {
  if (j.bman === undefined) return;
  boilerManual = !!j.bman;
  const status = document.getElementById("bm-status");
  const btn = document.getElementById("bm-toggle");
  status.textContent = boilerManual ? "Regulace vypnuta — ruční režim" : "Regulace zapnuta";
  status.className = "pill" + (boilerManual ? " err" : " ok");
  btn.textContent = boilerManual ? "Zapnout regulaci" : "Vypnout (ručně)";
  btn.disabled = false;

  const power = Number(j.bp);
  const canHeat = !j.bf && !!j.bo && !j.tr;
  document.querySelectorAll(".bp-btn").forEach((b) => {
    b.setAttribute("aria-pressed", String(Number(b.dataset.p) === power));
    b.disabled = !boilerManual || !canHeat;
  });
  const note = document.getElementById("bp-note");
  note.textContent = j.bf ? `porucha: ${j.bfr || ""}`
    : j.tr ? "cílová teplota dosažena"
    : !j.bo ? "fyzický termostat vypnul"
    : boilerManual ? "" : "výkon drží regulace";
}

// ---- Boiler: SoC floor for automatic heating ----
// bms in /status?full=1. Above bms + 5 points the discharge rule tolerates 7 A
// instead of 2 A (BOILER_DISCHARGE_HIGH_SOC_OFFSET in relay.cpp).
let boilerMinSoc = null;

function renderBoilerMinSoc(j) {
  if (j.bms === undefined) return;
  boilerMinSoc = Number(j.bms);
  document.querySelectorAll(".ms-btn").forEach((b) => {
    b.setAttribute("aria-pressed", String(Number(b.dataset.s) === boilerMinSoc));
    b.disabled = false;
  });
  document.getElementById("ms-note").textContent =
    `Regulace pod ${boilerMinSoc} % boiler vypne a od ${boilerMinSoc} % ho může zapnout. ` +
    `Nad ${boilerMinSoc + 5} % toleruje vybíjení baterie do 7 A, jinak do 2 A.`;
}

async function setBoilerMinSoc(pct) {
  if (pct === boilerMinSoc) return;
  const from = boilerMinSoc == null ? "" : ` z ${boilerMinSoc} %`;
  if (!confirm(`Změnit minimální SoC pro boiler${from} na ${pct} %?`)) return;
  document.querySelectorAll(".ms-btn").forEach((b) => { b.disabled = true; });
  try {
    const resp = await fetch("/cmd", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ type: "cmd", name: "set_boiler_min_soc", value: pct }),
    });
    if (!resp.ok) alert("HTTP chyba " + resp.status);
  } catch (e) {
    alert("Chyba: " + e);
  }
  await loadGuard();
}

async function setBoilerPower(level) {
  document.querySelectorAll(".bp-btn").forEach((b) => { b.disabled = true; });
  try {
    const resp = await fetch("/cmd", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ type: "cmd", name: "set_boiler", value: level }),
    });
    if (!resp.ok) alert("HTTP chyba " + resp.status);
  } catch (e) {
    alert("Chyba: " + e);
  }
  await loadGuard();
}

async function toggleBoilerManual() {
  const on = !boilerManual;
  if (on && !confirm("Přepnout boiler na ruční režim? Zvolený výkon se drží, dokud ho nezměníš, bez automatické regulace. Ukončí ho jen termostat, cílová teplota, prázdná baterie nebo zapnutí regulace.")) return;
  const btn = document.getElementById("bm-toggle");
  btn.disabled = true;
  try {
    const resp = await fetch("/cmd", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ type: "cmd", name: "set_boiler_manual", value: on ? 1 : 0 }),
    });
    if (!resp.ok) alert("HTTP chyba " + resp.status);
  } catch (e) {
    alert("Chyba: " + e);
  }
  await loadGuard();
}

async function loadGuard() {
  try {
    const resp = await fetch("/status?full=1", { cache: "no-store" });
    if (!resp.ok) return;
    renderGuard(await resp.json());
  } catch (e) {
    document.getElementById("sg-status").textContent = "Chyba čtení: " + e;
  }
}

async function toggleGuard() {
  const on = !sgEnabled;
  const msg = on
    ? "Zapnout SoC guard? Při nízkém SoC z BMS ESP zvedne LVD měniče na 48.0 V a výstup se vypne."
    : "Vypnout SoC guard? Pokud je právě aktivní, LVD zůstane na 48.0 V — vrať ho ručně řádkem 29.";
  if (!confirm(msg)) return;
  const btn = document.getElementById("sg-toggle");
  btn.disabled = true;
  try {
    const resp = await fetch("/cmd", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ type: "cmd", name: "set_soc_guard", value: on ? 1 : 0 }),
    });
    if (!resp.ok) alert("HTTP chyba " + resp.status);
  } catch (e) {
    alert("Chyba: " + e);
  }
  await loadGuard();
}

document.getElementById("refresh").addEventListener("click", () => { load(); loadGuard(); });
document.getElementById("update").addEventListener("click", doUpdate);
document.getElementById("sg-toggle").addEventListener("click", toggleGuard);
document.getElementById("bm-toggle").addEventListener("click", toggleBoilerManual);
document.querySelectorAll(".ms-btn").forEach((b) => {
  b.addEventListener("click", () => setBoilerMinSoc(Number(b.dataset.s)));
});
document.querySelectorAll(".bp-btn").forEach((b) => {
  b.addEventListener("click", () => setBoilerPower(Number(b.dataset.p)));
});
document.querySelectorAll(".cb-btn").forEach((b) => {
  b.addEventListener("click", () => setChargeBoostMode(Number(b.dataset.m)));
});
document.querySelectorAll(".ca-btn").forEach((b) => {
  b.addEventListener("click", () => setChargeBoostA(Number(b.dataset.a)));
});
window.addEventListener("DOMContentLoaded", () => { load(); loadGuard(); });
