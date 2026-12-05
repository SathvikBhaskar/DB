"use strict";

const engineSource = "https://github.com/SathvikBhaskar/DB/blob/main/";
const lessons = {
  empty: ["Empty store", "Start", ["manifest"],
    "An empty manifest names no active disk tables. There is no in-memory state or log to replay.",
    [["Engine", "storage/engine.cpp"], ["Manifest", "storage/manifest.cpp"]]],
  write: ["A write lands in the log first", "Write", ["wal", "mem"],
    "The engine waits for the checksummed log batch to sync, then inserts each key into its sorted in-memory table. No sorted disk table is needed yet.",
    [["Write path", "storage/engine.cpp"], ["Log writer", "wal/wal.cpp"]]],
  flush: ["Flush builds a sorted disk table", "Flush", ["wal", "sst", "manifest"],
    "Ignis writes and syncs an immutable SSTable, then publishes it through the manifest before clearing the memtable and truncating the log. Notice that the physical rows are sorted by key, not by write number.",
    [["Flush implementation", "storage/engine.cpp"], ["Table builder", "storage/sstable_builder.cpp"]]],
  overwrite: ["A new value shadows an older row", "Overwrite", ["wal", "mem", "sst"],
    "A GET checks memory first. The old value is still visible in the disk table below, but the live read already returns the newer value.",
    [["Read and write paths", "storage/engine.cpp"]]],
  "second-flush": ["Two sorted tables can disagree", "Second flush", ["sst", "manifest"],
    "A second flush leaves both immutable tables intact. A GET checks newer tables first, so the latest value wins without an in-place update.",
    [["Table lookup", "storage/sstable.cpp"]]],
  delete: ["A tombstone stops the read", "Delete", ["wal", "mem", "sst"],
    "Deleting a key records a tombstone. The old disk row still exists, but the read stops at the deletion marker instead of falling back to that older row.",
    [["Delete and lookup", "storage/engine.cpp"]]],
  "before-compaction": ["The deletion marker reaches disk", "Before merge", ["sst", "manifest"],
    "The third flush stores the tombstone in another sorted table. Older versions, the deletion marker, and current values coexist until compaction.",
    [["Table encoding", "storage/sstable_builder.cpp"]]],
  compaction: ["Compaction keeps only the winners", "Compact", ["sst", "manifest"],
    "A heap merges the full set of sorted tables. It takes the highest sequence for each key, drops shadowed rows and resolved tombstones, and publishes the new manifest before deleting the old files. This step explicitly requests compaction to make the small example deterministic.",
    [["Compaction implementation", "storage/engine.cpp"], ["Manifest replacement", "storage/manifest.cpp"]]],
  reopen: ["Reopen preserves the next sequence", "Reopen", ["sst", "manifest"],
    "Opening a fresh engine instance loads the manifest's active files. The surviving rows need not contain the highest write sequence: the compacted table's header carries that watermark so the next write can't reuse an old number.",
    [["Sequence watermark", "storage/sstable.h"], ["Startup", "storage/engine.cpp"]]],
  crash: ["Recover after an abrupt process exit", "Process exit", ["wal", "mem"],
    "This is a different scratch database. A child process makes one acknowledged synchronous write and exits without running C++ destructors. A new engine opens the directory and rebuilds the value from the log alone. This tests process-exit recovery, not a power cut.",
    [["Log validation and replay", "wal/wal.cpp"], ["Inspector scenario", "cli/inspect.cpp"]]],
};

const inspector = document.querySelector("#start-inspector");
const tour = document.querySelector("#start-tour");
const quickSteps = new Set(["write", "compaction", "crash"]);
const traceStatus = document.querySelector("#inspector-status");
const traceArea = document.querySelector("#trace");
const stageList = document.querySelector("#stage-list");
const prevStage = document.querySelector("#previous-stage");
const nextStage = document.querySelector("#next-stage");
const q = selector => document.querySelector(selector);
let allFrames = [];
let frames = [];
let frame = 0;

function element(tag, text, className) {
  const node = document.createElement(tag);
  if (text !== undefined) node.textContent = text;
  if (className) node.className = className;
  return node;
}

function verdict(current, prior) {
  switch (current.id) {
    case "write": return `${current.walBytes} log bytes, ${current.memtableEntries} memory entries, and no disk tables.`;
    case "flush": return `Log: ${prior.walBytes} → ${current.walBytes} bytes. Active tables: ${prior.tables.length} → ${current.tables.length}.`;
    case "overwrite": return `GET planet returns ${current.reads.planet}, even with the old row still present below.`;
    case "delete": return `GET moon changes from ${prior.reads.moon} to not found. Look for the older disk row below.`;
    case "compaction": {
      const rows = tables => tables.reduce((total, table) => total + table.rows.length, 0);
      const bytes = tables => tables.reduce((total, table) => total + table.bytes, 0);
      return `${prior.tables.length} → ${current.tables.length} tables · ${rows(prior.tables)} → ${rows(current.tables)} rows · ${bytes(prior.tables)} → ${bytes(current.tables)} table bytes in this sample.`;
    }
    case "reopen": return `Next LSN stays ${current.nextLsn}; GET planet returns ${current.reads.planet} and moon is still absent.`;
    case "crash": return `Recovered ticket = ${current.reads.ticket} with ${current.walBytes} log bytes and ${current.tables.length} disk tables.`;
    default: return "";
  }
}

function metric(label, value) {
  const node = element("div", undefined, "metric");
  node.append(element("small", label), element("strong", String(value)));
  return node;
}

function diskCard(sst) {
  const card = element("section", undefined, "disk-card");
  const head = element("div", undefined, "disk-head");
  head.append(element("h5", sst.name), element("span", `${sst.bytes} B · watermark LSN ${sst.watermark}`));
  const table = element("table", undefined, "disk-rows");
  table.setAttribute("aria-label", `Rows of ${sst.name}`);
  const header = element("tr");
  for (const label of ["Key", "Stored state", "LSN"]) {
    const th = element("th", label);
    th.scope = "col";
    header.append(th);
  }
  const thead = element("thead");
  thead.append(header);
  table.append(thead);
  const body = element("tbody");
  for (const row of sst.rows) {
    const tr = element("tr");
    tr.append(element("td", row.key), element("td", row.tombstone ? "Tombstone" : row.value, row.tombstone ? "tombstone" : ""), element("td", String(row.lsn)));
    body.append(tr);
  }
  table.append(body);
  const filter = sst.absentProbeMaybe ? "possibly present; the index still needs checking" : "definitely absent; skip its index lookup";
  card.append(head, table, element("p", `Bloom probe “never_written”: ${filter}.`, "small bloom"));
  return card;
}

function selectFrame(index, focusStage = false) {
  if (index < 0 || index >= frames.length) return;
  frame = index;
  const now = frames[index];
  const [title, , layers, detail, links] = lessons[now.id];
  q("#stage-count").textContent = `STEP ${index + 1} OF ${frames.length}`;
  q("#stage-title").textContent = title;
  q("#stage-explanation").textContent = detail;
  const proof = q("#stage-proof");
  const fullIndex = allFrames.indexOf(now);
  proof.textContent = verdict(now, allFrames[fullIndex - 1]);
  proof.hidden = !proof.textContent;
  for (const node of traceArea.querySelectorAll("[data-layer]")) node.classList.toggle("active", layers.includes(node.dataset.layer));
  for (const [i, button] of [...stageList.children].entries()) {
    if (i === index) button.setAttribute("aria-current", "step");
    else button.removeAttribute("aria-current");
  }
  q("#metrics").replaceChildren(
    metric("WAL on disk", `${now.walBytes} B`),
    metric("Memtable entries", now.memtableEntries),
    metric("Active SSTables", now.tables.length),
    metric("Next write LSN", now.nextLsn),
    metric("Manifest on disk", `${now.manifestBytes} B`),
  );
  const reads = Object.entries(now.reads).map(([key, value]) => {
    const node = element("div", undefined, "read-item");
    node.append(element("code", key), element("strong", value === null ? "Not found" : value, value === null ? "missing" : ""));
    return node;
  });
  q("#trace-reads").replaceChildren(...reads);
  q("#trace-tables").replaceChildren(...(now.tables.length ? now.tables.map(diskCard) : [element("p", "No active disk tables at this step.", "empty-tables")]));
  q("#stage-links").replaceChildren(...links.map(([label, path]) => {
    const a = element("a", label + " ↗");
    a.href = engineSource + path;
    return a;
  }));
  prevStage.disabled = index === 0;
  nextStage.disabled = index === frames.length - 1;
  if (focusStage) q("#trace-stage").focus();
}

function showTrace(mode) {
  const short = mode === "tour";
  frames = short ? allFrames.filter(step => quickSteps.has(step.id)) : allFrames;
  stageList.replaceChildren(...frames.map((step, index) => {
    const button = element("button", `${String(index + 1).padStart(2, "0")}  ${lessons[step.id][1]}`);
    button.type = "button";
    button.addEventListener("click", () => selectFrame(index));
    return button;
  }));
  traceArea.hidden = false;
  selectFrame(0);
  traceStatus.textContent = short
    ? "Quick tour: three views from the live trace. Switch to the full trace to see the steps in between."
    : `${frames.length} snapshots recorded. Choose a step or press Next.`;
}

function openTrace(mode) {
  if (allFrames.length) {
    showTrace(mode);
    return;
  }
  withControls(traceStatus, async () => {
    traceStatus.textContent = "Running the native sample database…";
    await start();
    const report = await request("/api/inspect", {});
    if (report.schema !== 1 || report.stages?.length !== Object.keys(lessons).length
        || report.stages.some(step => !Object.hasOwn(lessons, step.id))) {
      throw Error("This engine trace has an unsupported format.");
    }
    remaining(report.remaining);
    allFrames = report.stages;
    showTrace(mode);
  });
}

inspector.addEventListener("click", () => openTrace("full"));
tour.addEventListener("click", () => openTrace("tour"));
q("#hero-tour").addEventListener("click", event => {
  if (!event.ctrlKey && !event.metaKey && !event.shiftKey && !event.altKey) openTrace("tour");
});
q("#copy-tour").addEventListener("click", async () => {
  const url = new URL(location.pathname, location.origin);
  url.hash = "tour";
  const status = q("#share-status");
  try {
    await navigator.clipboard.writeText(url.href);
    status.textContent = "Tour link copied.";
  } catch {
    const link = element("a", url.href);
    link.href = url.href;
    status.replaceChildren("Tour link: ", link);
  }
});

prevStage.addEventListener("click", () => selectFrame(frame - 1, true));
nextStage.addEventListener("click", () => selectFrame(frame + 1, true));
