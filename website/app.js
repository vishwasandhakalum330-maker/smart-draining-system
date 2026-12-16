import { firebaseConfig } from "./firebase-config.js";
import { initializeApp } from "https://www.gstatic.com/firebasejs/13.4.0/firebase-app.js";
import {
  getAuth,
  onAuthStateChanged,
  signInWithEmailAndPassword,
  signOut
} from "https://www.gstatic.com/firebasejs/13.4.0/firebase-auth.js";
import {
  getDatabase,
  ref,
  onValue,
  set
} from "https://www.gstatic.com/firebasejs/13.4.0/firebase-database.js";

const $ = (id) => document.getElementById(id);
const devicePath = "drainage/device1";
let db;
let auth;
let deviceOnline = false;
let currentTelemetry = null;
let currentAlert = null;
let listenersStarted = false;
let alertWasActive = false;

const loginView = $("loginView");
const dashboardView = $("dashboardView");

function configIsReady() {
  return firebaseConfig.apiKey &&
    !firebaseConfig.apiKey.startsWith("PASTE_") &&
    firebaseConfig.databaseURL &&
    !firebaseConfig.databaseURL.startsWith("PASTE_") &&
    firebaseConfig.projectId &&
    !firebaseConfig.projectId.startsWith("PASTE_");
}

function setPill(element, text, kind = "neutral") {
  element.textContent = text;
  element.className = `pill ${kind}`;
}

function addEvent(message, kind = "info") {
  const row = document.createElement("div");
  row.className = "event-item";
  const dot = document.createElement("span");
  dot.className = `event-dot ${kind}`;
  const text = document.createElement("span");
  text.textContent = message;
  const time = document.createElement("time");
  time.textContent = new Date().toLocaleTimeString();
  row.append(dot, text, time);
  const list = $("eventList");
  if (list.querySelector(".muted")) list.innerHTML = "";
  list.prepend(row);
  while (list.children.length > 8) list.removeChild(list.lastChild);
}

function showLoginError(message) {
  $("loginError").textContent = message;
}

function renderTelemetry(data) {
  currentTelemetry = data || {};
  const t = currentTelemetry;

  const lower = t.lowerFloatActive === true;
  const upper = t.upperFloatActive === true;
  const rain = t.rainDetected === true;
  const manualRequired = t.manualCleaningRequired === true;
  if (manualRequired) {
    renderAlert({
      required: true,
      message: "Automatic cleaning failed after two attempts. Inspect and clean the drain manually.",
      attempts: Number(t.cleaningAttempts || 2)
    });
  }

  $("lowerValue").textContent = lower ? "ACTIVE" : "INACTIVE";
  setPill($("lowerBadge"), lower ? "Triggered" : "Normal", lower ? "warning" : "good");

  $("upperValue").textContent = upper ? "HIGH WATER" : "NORMAL";
  setPill($("upperBadge"), upper ? "High water" : "Normal", upper ? "danger" : "good");

  $("rainValue").textContent = rain ? "RAIN DETECTED" : "NO RAIN";
  setPill($("rainBadge"), rain ? "Wet" : "Dry", rain ? "info" : "good");

  const flow = Number(t.flowRateLpm || 0);
  const total = Number(t.totalWaterLitres || 0);
  $("flowValue").innerHTML = `${flow.toFixed(2)} <em>L/min</em>`;
  $("totalValue").innerHTML = `${total.toFixed(3)} <em>L</em>`;

  const blockage = t.blockageDetected === true;
  $("blockageValue").textContent = manualRequired ? "Manual cleaning" : (blockage ? "Detected" : "Not detected");
  setPill($("blockageBadge"), manualRequired ? "Manual action" : (blockage ? "High water" : "Monitoring"), manualRequired || blockage ? "danger" : "good");

  const auto = t.automaticMode === true;
  $("autoBadge").textContent = auto ? "Automatic ON" : "Automatic OFF";
  $("autoBadge").className = `pill ${auto ? "good" : "neutral"}`;
  $("autoToggle").setAttribute("aria-pressed", String(auto));
  $("autoToggle").classList.toggle("on", auto);
  $("autoToggle").querySelector("b").textContent = auto ? "ON" : "OFF";

  $("servoStatus").textContent = t.servoStatus || "Standby";
  $("motorStatus").textContent = t.boMotorRunning ? "Running" : "Stopped";
  $("cleaningStatus").textContent = t.cleaningStatus || "Idle";
  $("attemptCount").textContent = `${Number(t.cleaningAttempts || 0)} / 2`;

  const timestamp = Number(t.lastUpdated || 0);
  if (timestamp > 0) {
    $("lastUpdated").textContent = new Date(timestamp).toLocaleString();
    deviceOnline = Date.now() - timestamp < 15000;
  } else {
    $("lastUpdated").textContent = "No timestamp received";
    deviceOnline = false;
  }
  updateConnectionBadge();
  updateButtons();
}

function updateConnectionBadge() {
  setPill($("connectionBadge"), deviceOnline ? "Device online" : "Device offline", deviceOnline ? "good" : "danger");
}

function updateButtons() {
  const disabled = !deviceOnline;
  ["servoTestButton", "brushTestButton", "cleanNowButton", "autoToggle"].forEach((id) => {
    $(id).disabled = disabled;
  });
  if (!deviceOnline) {
    $("commandMessage").textContent = "The device is offline. Check its internet connection.";
  }
}

function renderAlert(alert) {
  currentAlert = alert || {};
  const active = currentAlert.required === true;
  $("manualAlert").classList.toggle("hidden", !active);
  if (active) {
    $("manualAlertMessage").textContent = currentAlert.message || "Automatic cleaning failed. Inspect and clean the drain manually.";
    $("manualAlertAttempts").textContent = `Automatic attempts: ${Number(currentAlert.attempts || 2)}`;
    if (!alertWasActive) addEvent("Manual cleaning required: automatic cleaning did not clear the high-water condition.", "danger");
  }
  alertWasActive = active;
}

function startDatabaseListeners() {
  if (listenersStarted) return;
  listenersStarted = true;

  onValue(ref(db, `${devicePath}/telemetry`), (snapshot) => {
    renderTelemetry(snapshot.val());
  }, (error) => addEvent(`Telemetry read error: ${error.message}`, "danger"));

  onValue(ref(db, `${devicePath}/alerts/manualCleaningRequired`), (snapshot) => {
    renderAlert(snapshot.val());
  }, (error) => addEvent(`Alert read error: ${error.message}`, "danger"));

  onValue(ref(db, `${devicePath}/commands/latest`), (snapshot) => {
    const command = snapshot.val();
    if (command?.status) {
      $("commandMessage").textContent = `Last command: ${command.action || "—"} · ${command.status}`;
    }
  });
}

async function sendCommand(action, extra = {}) {
  if (!deviceOnline) {
    $("commandMessage").textContent = "Cannot send command: the device is offline.";
    return;
  }
  const command = {
    commandId: (crypto.randomUUID ? crypto.randomUUID() : `${Date.now()}-${Math.random().toString(16).slice(2)}`),
    action,
    status: "PENDING",
    requestedAt: Date.now(),
    ...extra
  };
  try {
    await set(ref(db, `${devicePath}/commands/latest`), command);
    $("commandMessage").textContent = `Sent ${action}. Waiting for device acknowledgement…`;
    addEvent(`Command sent: ${action}`, "info");
  } catch (error) {
    $("commandMessage").textContent = `Command failed: ${error.message}`;
    addEvent(`Command failed: ${error.message}`, "danger");
  }
}

function bindControls() {
  $("servoTestButton").addEventListener("click", () => sendCommand("SERVO_TEST"));
  $("brushTestButton").addEventListener("click", () => sendCommand("BRUSH_TEST"));
  $("cleanNowButton").addEventListener("click", () => sendCommand("CLEAN_NOW"));
  $("autoToggle").addEventListener("click", () => {
    const currentlyOn = currentTelemetry?.automaticMode === true;
    sendCommand("SET_AUTO", { enabled: !currentlyOn });
  });
  $("ackAlertButton").addEventListener("click", () => {
    const confirmed = window.confirm("Confirm that a person has inspected the drain and completed or addressed the manual cleaning. The system will only clear the alert if the upper float is no longer active.");
    if (confirmed) sendCommand("ACK_MANUAL_CLEANED");
  });
}

async function initialize() {
  bindControls();
  if (!configIsReady()) {
    showLoginError("System configuration is incomplete. Please contact the administrator.");
    return;
  }

  const app = initializeApp(firebaseConfig);
  auth = getAuth(app);
  db = getDatabase(app);

  $("loginForm").addEventListener("submit", async (event) => {
    event.preventDefault();
    showLoginError("");
    const email = $("email").value.trim();
    const password = $("password").value;
    try {
      await signInWithEmailAndPassword(auth, email, password);
    } catch (error) {
      showLoginError(error.message);
    }
  });

  $("signOutButton").addEventListener("click", () => signOut(auth));

  onAuthStateChanged(auth, (user) => {
    if (user) {
      loginView.classList.add("hidden");
      dashboardView.classList.remove("hidden");
      startDatabaseListeners();
    } else {
      dashboardView.classList.add("hidden");
      loginView.classList.remove("hidden");
    }
  });
}

initialize().catch((error) => showLoginError(error.message));
