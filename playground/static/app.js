"use strict";

const form = document.querySelector("#commands");
const output = document.querySelector("#console-output");
const info = document.querySelector("#session-info");
const recovery = document.querySelector("#recovery-status");
const steps = document.querySelector("#recovery-steps");
const reset = document.querySelector("#reset");
const run = document.querySelector("#run-recovery");
const controls = [...form.querySelectorAll("button"), run, reset,
  document.querySelector("#start-inspector"), document.querySelector("#start-tour")];
let token = "";
let pending = false;

async function request(path, data) {
  const headers = {"Content-Type": "application/json"};
  if (token && path !== "/api/session") headers.Authorization = "Bearer " + token;
  const response = await fetch(path, {method: "POST", headers, body: JSON.stringify(data)});
  let result;
  try {
    result = await response.json();
  } catch {
    throw Error("The demo couldn't respond. Please try again in a moment.");
  }
  if (!response.ok) {
    if (response.status === 410) token = "";
    throw Error(result.error || "The demo couldn't respond. Please try again.");
  }
  return result;
}

async function start() {
  if (!token) token = (await request("/api/session", {})).session;
}

async function withControls(region, work) {
  if (pending) return;
  pending = true;
  controls.forEach(button => { button.disabled = true; });
  try {
    await work();
  } catch (error) {
    region.textContent = error.message;
    if (!token) info.textContent = "Your next command starts a fresh temporary session.";
  } finally {
    pending = false;
    controls.forEach(button => { button.disabled = false; });
  }
}

function remaining(count) {
  info.textContent = count + " commands left · data expires 15 minutes after first use.";
}

form.addEventListener("submit", event => {
  event.preventDefault();
  const operation = event.submitter?.value || "put";
  const key = form.elements.key.value;
  const value = form.elements.value.value;
  withControls(output, async () => {
    output.textContent = "Running…";
    await start();
    const result = await request("/api/command", {operation, key, value});
    remaining(result.remaining);
    const display = {
      put: () => "Stored " + JSON.stringify(key) + ".",
      get: () => result.found ? "Found: " + result.value : "Key not found.",
      delete: () => "Recorded deletion for " + JSON.stringify(key) + ".",
      flush: () => "Flushed the in-memory table.",
    };
    output.textContent = display[operation]();
  });
});

run.addEventListener("click", () => withControls(recovery, async () => {
  steps.replaceChildren();
  recovery.textContent = "Running the write, flush, and delete checks…";
  await start();
  const result = await request("/api/recovery", {});
  remaining(result.remaining);
  for (const step of result.steps) {
    const line = document.createElement("li");
    line.textContent = step.step + ": " + (step.found ? step.value : "key not found");
    steps.append(line);
  }
  const passed = result.steps.length === 3 && result.steps[0].found && result.steps[0].value === "Saturn"
    && result.steps[1].found && result.steps[1].value === "Jupiter" && !result.steps[2].found;
  recovery.textContent = passed ? "Passed: all three reopen checks matched." : "Unexpected result: see the checks below.";
}));

reset.addEventListener("click", () => withControls(output, async () => {
  if (token) {
    try {
      await request("/api/end", {});
    } catch (error) {
      if (token) throw error;
    }
  }
  token = "";
  steps.replaceChildren();
  recovery.textContent = "";
  output.textContent = "Session ended. The next command starts a fresh database.";
  info.textContent = "Sessions are temporary and expire after 15 minutes.";
}));
