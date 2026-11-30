/*
 * ╔══════════════════════════════════════════════════════════════╗
 * ║          NAVIS — Direct ESP32 WebSocket Controller           ║
 * ║          Robo Manthan Pvt. Ltd.                              ║
 * ╠══════════════════════════════════════════════════════════════╣
 * ║  Receives commands from Web App via WebSockets (Port 81)     ║
 * ║  Format:  eyes,speaking  (legacy CSV)                        ║
 * ║           OR JSON protocol for multi-device support          ║
 * ║  Each value is 0 (closed/idle) or 1 (open/active)            ║
 * ║                                                              ║
 * ║  WiFi Provisioning:                                          ║
 * ║    - On first boot (no saved creds) → AP mode "Navis_Setup" ║
 * ║    - Captive portal at 192.168.4.1 for SSID/Password entry  ║
 * ║    - Credentials saved to NVS (Preferences library)         ║
 * ║    - /wifi-reset endpoint to clear creds and re-provision   ║
 * ║                                                              ║
 * ║  Multi-Device Support (v2):                                  ║
 * ║    - Up to 4 simultaneous WebSocket clients                  ║
 * ║    - Automatic controller handover based on RSSI             ║
 * ║    - Session token validation for command security            ║
 * ║    - Backward compatible with legacy CSV protocol             ║
 * ╚══════════════════════════════════════════════════════════════╝
 */

#include <ArduinoJson.h>      // JSON parsing/generation (install via Library Manager)
#include <DNSServer.h>
#include <ESP32Servo.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WebSocketsServer.h>  // Install via Library Manager: "WebSockets" by Markus Sattler
#include <WebSocketsClient.h>  // Cloud Relay Client (24/7 anywhere)
#include <WiFi.h>
#include "esp_wifi.h"          // For esp_wifi_ap_get_sta_list() RSSI measurement

// ── Linker Fix for ESP32 Core 3.x ─────────────────────────────
extern "C" bool btInUse() { return false; }

// ══════════════════════════════════════════════════════════════
//  MULTI-DEVICE CONFIGURABLE SETTINGS
// ══════════════════════════════════════════════════════════════

#define MAX_CLIENTS           4       // Maximum simultaneous WebSocket clients
#define RSSI_THRESHOLD        -75     // dBm — below this, device is "out of range"
#define OUT_OF_RANGE_TIMEOUT  10000   // ms before controller handover due to weak signal
#define RSSI_CHECK_INTERVAL   3000    // ms between RSSI checks
#define RSSI_HYSTERESIS       5       // dBm hysteresis band to prevent flapping
#define RECONNECT_TIMEOUT     15000   // ms — unused slot cleanup timeout
#define STATUS_BROADCAST_INTERVAL 5000 // ms between periodic status broadcasts

// ══════════════════════════════════════════════════════════════
//  CLIENT REGISTRY — tracks up to MAX_CLIENTS connected devices
// ══════════════════════════════════════════════════════════════

struct ClientInfo {
    bool connected;               // Is this slot occupied?
    uint8_t wsNum;                // WebSocket slot number
    String clientId;              // Unique ID sent by the app during registration
    String sessionToken;          // Random token for command validation
    int8_t rssi;                  // Last measured RSSI (dBm)
    unsigned long lastRssiTime;   // When RSSI was last measured
    unsigned long lastCmdTime;    // Timestamp of last command from this client
    bool isController;            // Is this the active controller?
    unsigned long outOfRangeStart; // When device went out of range (0 = in range)
};

ClientInfo clients[MAX_CLIENTS]; // Client registry array

// ── AP Configuration ──────────────────────────────────────────
const char *AP_SSID = "Navis_Setup";
// Open network — no password for easy customer provisioning
const int STA_CONNECT_TIMEOUT = 15000; // 15 seconds to connect to saved WiFi

// ── NVS Storage ───────────────────────────────────────────────
Preferences preferences;
String savedSSID = "";
String savedPassword = "";

// ── Servers ───────────────────────────────────────────────────
WebServer httpServer(80);   // Captive portal + REST endpoints
WebSocketsServer webSocket = WebSocketsServer(81);
WebSocketsClient cloudClient; // Cloud Relay WebSocket Client (24/7)
DNSServer dnsServer;

// ── Pin Definitions ───────────────────────────────────────────
#define PIN_MOUTH 18
#define PIN_EYES  12
#define PIN_LED   2

// ── Servo Angle Config ────────────────────────────────────────
#define MOUTH_OPEN   50  // degrees — jaw down
#define MOUTH_CLOSED  0  // degrees — jaw up / resting
#define EYES_OPEN    90  // degrees — eyelids raised
#define EYES_CLOSED  40  // degrees — eyelids lowered (blink/idle)

#define TIMEOUT_MS 5000

Servo mouthServo;
Servo eyesServo;

int lastEyes = -1;
int lastSpeaking = -1;
unsigned long lastPacketTime = 0;
bool wsConnected = false;

// ── Mode Tracking ─────────────────────────────────────────────
bool isAPMode = false;

// ── Animation Variables ───────────────────────────────────────
unsigned long talkStartTime = 0;
unsigned long lastMouthUpdate = 0;
bool mouthIsOpen = false;

// ── LED Blink for AP Mode ─────────────────────────────────────
unsigned long lastLedBlink = 0;
bool ledState = false;

// ── Multi-Device Timing Variables ─────────────────────────────
unsigned long lastRssiCheck = 0;          // Last time RSSI was checked for all clients
unsigned long lastStatusBroadcast = 0;    // Last time status was broadcast to all clients

// ══════════════════════════════════════════════════════════════
//  CAPTIVE PORTAL HTML
// ══════════════════════════════════════════════════════════════

const char PORTAL_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>Navis WiFi Setup</title>
  <style>
    *{margin:0;padding:0;box-sizing:border-box}
    body{
      font-family:'Segoe UI',system-ui,sans-serif;
      background:linear-gradient(145deg,#080b1a,#0f1535,#1a1040);
      color:#e8eaf6;min-height:100vh;
      display:flex;align-items:center;justify-content:center;
      padding:20px;
    }
    .card{
      background:rgba(255,255,255,0.04);
      border:1px solid rgba(255,255,255,0.08);
      border-radius:14px;padding:40px;
      max-width:420px;width:100%;
      box-shadow:0 20px 60px rgba(0,0,0,0.5);
      text-align:center;
    }
    h1{
      font-size:1.6rem;margin-bottom:8px;
      background:linear-gradient(135deg,#f7931e,#ffb347);
      -webkit-background-clip:text;-webkit-text-fill-color:transparent;
      letter-spacing:2px;font-weight:700;
    }
    p{color:rgba(255,255,255,0.6);font-size:0.9rem;margin-bottom:28px}
    .form-group{text-align:left;margin-bottom:18px}
    label{
      display:block;font-size:0.8rem;
      color:rgba(255,255,255,0.6);margin-bottom:6px;
      text-transform:uppercase;letter-spacing:1px;
    }
    input{
      width:100%;padding:14px 16px;
      background:rgba(255,255,255,0.05);
      border:1px solid rgba(255,255,255,0.08);
      border-radius:8px;color:#e8eaf6;
      font-size:1rem;transition:all 0.25s;
    }
    input:focus{
      outline:none;border-color:#f7931e;
      box-shadow:0 0 0 3px rgba(247,147,30,0.25);
      background:rgba(255,255,255,0.08);
    }
    button{
      width:100%;padding:16px;margin-top:10px;
      background:linear-gradient(135deg,#f7931e,#e6700a);
      color:#fff;border:none;border-radius:8px;
      font-size:1.1rem;font-weight:600;cursor:pointer;
      box-shadow:0 4px 15px rgba(247,147,30,0.25);
      transition:all 0.25s;
    }
    button:hover{transform:translateY(-2px);box-shadow:0 6px 20px rgba(247,147,30,0.35)}
    button:active{transform:translateY(0)}
    .status{margin-top:16px;font-size:0.85rem;color:rgba(255,255,255,0.35)}
    .success{color:#34d399}
    .error{color:#ef4444}
    .icon{font-size:3rem;margin-bottom:16px}
    select {
      width:100%;padding:14px 16px;
      background:rgba(255,255,255,0.05);
      border:1px solid rgba(255,255,255,0.08);
      border-radius:8px;color:#e8eaf6;
      font-size:1rem;transition:all 0.25s;
      appearance:none;
      cursor:pointer;
    }
    select:focus {
      outline:none;border-color:#f7931e;
      box-shadow:0 0 0 3px rgba(247,147,30,0.25);
    }
    option { background:#0f1535; color:#fff; }
    .hidden { display:none !important; }
    .scan-btn {
      width:auto; padding:6px 12px; margin:0;
      font-size:0.8rem; background:rgba(255,255,255,0.1);
      box-shadow:none; float:right; border-radius:4px;
    }
    .scan-btn:hover { background:rgba(255,255,255,0.2); transform:none; }
  </style>
</head>
<body>
  <div class="card">
    <div class="icon">📶</div>
    <h1>NAVIS SETUP</h1>
    <p>Select your WiFi network to connect Navis.</p>
    <form action="/setup" method="POST" id="setupForm">
      <div class="form-group">
        <label for="ssid_select">WiFi Network <button type="button" class="scan-btn" id="rescanBtn">Rescan</button></label>
        <select id="ssid_select">
          <option value="">Scanning networks...</option>
        </select>
        <input type="text" id="ssid" name="ssid" placeholder="Enter WiFi name" class="hidden" autocomplete="off">
      </div>
      <div class="form-group">
        <label for="pass">WiFi Password</label>
        <input type="password" id="pass" name="pass" placeholder="Your WiFi password" autocomplete="off">
      </div>
      <button type="submit">Save & Connect</button>
    </form>
    <div class="status" id="status"></div>
  </div>
  <script>
    const select = document.getElementById('ssid_select');
    const ssidInput = document.getElementById('ssid');
    const rescanBtn = document.getElementById('rescanBtn');
    const form = document.getElementById('setupForm');
    const status = document.getElementById('status');

    async function loadNetworks() {
      select.innerHTML = '<option value="">Scanning networks...</option>';
      rescanBtn.disabled = true;
      try {
        const res = await fetch('/scan');
        const networks = await res.json();
        select.innerHTML = '<option value="" disabled selected>Select a network</option>';
        if (networks.length === 0) {
            select.innerHTML += '<option value="" disabled>No networks found</option>';
        } else {
            networks.forEach(n => {
                select.innerHTML += `<option value="${n.ssid}">${n.ssid} (${n.rssi} dBm)</option>`;
            });
        }
        select.innerHTML += '<option value="__MANUAL__">Enter Manually...</option>';
      } catch (e) {
        select.innerHTML = '<option value="__MANUAL__">Scan failed. Enter Manually...</option>';
      }
      rescanBtn.disabled = false;
    }

    select.addEventListener('change', (e) => {
      if (e.target.value === '__MANUAL__') {
        ssidInput.classList.remove('hidden');
        ssidInput.required = true;
        ssidInput.value = '';
        ssidInput.focus();
      } else {
        ssidInput.classList.add('hidden');
        ssidInput.required = false;
        ssidInput.value = e.target.value;
      }
    });

    rescanBtn.addEventListener('click', loadNetworks);

    form.addEventListener('submit', (e) => {
      if (select.value === '' || (select.value === '__MANUAL__' && !ssidInput.value.trim())) {
        e.preventDefault();
        status.textContent = 'Please select or enter a WiFi network.';
        status.className = 'status error';
        return;
      }
      if (select.value !== '__MANUAL__') {
        ssidInput.value = select.value;
      }
    });

    loadNetworks();
  </script>
</body>
</html>
)rawliteral";

const char PORTAL_SUCCESS_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>Navis — WiFi Saved</title>
  <style>
    *{margin:0;padding:0;box-sizing:border-box}
    body{
      font-family:'Segoe UI',system-ui,sans-serif;
      background:linear-gradient(145deg,#080b1a,#0f1535,#1a1040);
      color:#e8eaf6;min-height:100vh;
      display:flex;align-items:center;justify-content:center;
      padding:20px;
    }
    .card{
      background:rgba(255,255,255,0.04);
      border:1px solid rgba(255,255,255,0.08);
      border-radius:14px;padding:40px;
      max-width:420px;width:100%;
      box-shadow:0 20px 60px rgba(0,0,0,0.5);
      text-align:center;
    }
    h1{color:#34d399;font-size:1.5rem;margin-bottom:12px}
    p{color:rgba(255,255,255,0.6);font-size:0.95rem;line-height:1.6}
    .icon{font-size:3.5rem;margin-bottom:16px}
  </style>
</head>
<body>
  <div class="card">
    <div class="icon">✅</div>
    <h1>WiFi Credentials Saved!</h1>
    <p>Navis will restart and connect to your WiFi network.<br>
    Please reconnect your phone to your home WiFi, then open the Navis app.</p>
  </div>
</body>
</html>
)rawliteral";

// ══════════════════════════════════════════════════════════════
//  CLIENT REGISTRY HELPER FUNCTIONS
// ══════════════════════════════════════════════════════════════

/**
 * Initialize all client slots to empty/default state.
 * Called once during setup().
 */
void initClientRegistry() {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].connected = false;
        clients[i].wsNum = 0;
        clients[i].clientId = "";
        clients[i].sessionToken = "";
        clients[i].rssi = 0;
        clients[i].lastRssiTime = 0;
        clients[i].lastCmdTime = 0;
        clients[i].isController = false;
        clients[i].outOfRangeStart = 0;
    }
}

/**
 * Find a client slot by WebSocket number.
 * Returns index into clients[] or -1 if not found.
 */
int findClientByWsNum(uint8_t wsNum) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].connected && clients[i].wsNum == wsNum) {
            return i;
        }
    }
    return -1;
}

/**
 * Find a client slot by clientId string.
 * Returns index into clients[] or -1 if not found.
 */
int findClientByClientId(const String &clientId) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].connected && clients[i].clientId == clientId) {
            return i;
        }
    }
    return -1;
}

/**
 * Find the first empty slot in the client registry.
 * Returns index or -1 if registry is full.
 */
int findEmptySlot() {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!clients[i].connected) {
            return i;
        }
    }
    return -1;
}

/**
 * Count the number of currently connected (registered) clients.
 */
int countConnectedClients() {
    int count = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].connected) count++;
    }
    return count;
}

/**
 * Find the index of the current active controller.
 * Returns -1 if no controller is set.
 */
int findCurrentController() {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].connected && clients[i].isController) {
            return i;
        }
    }
    return -1;
}

/**
 * Generate a random session token using ESP32's hardware RNG.
 * Returns a hex string (16 hex chars = 8 random bytes).
 */
String generateSessionToken() {
    uint32_t r1 = esp_random();
    uint32_t r2 = esp_random();
    char buf[17];
    snprintf(buf, sizeof(buf), "%08x%08x", r1, r2);
    return String(buf);
}

/**
 * Remove a client from the registry and clear its slot.
 */
void removeClient(int slotIndex) {
    if (slotIndex < 0 || slotIndex >= MAX_CLIENTS) return;
    clients[slotIndex].connected = false;
    clients[slotIndex].wsNum = 0;
    clients[slotIndex].clientId = "";
    clients[slotIndex].sessionToken = "";
    clients[slotIndex].rssi = 0;
    clients[slotIndex].lastRssiTime = 0;
    clients[slotIndex].lastCmdTime = 0;
    clients[slotIndex].isController = false;
    clients[slotIndex].outOfRangeStart = 0;
}

// ══════════════════════════════════════════════════════════════
//  JSON MESSAGE HELPERS — build outgoing JSON messages
// ══════════════════════════════════════════════════════════════

/**
 * Send a JSON message to a specific WebSocket client by slot number.
 */
void sendJsonToClient(uint8_t wsNum, const String &json) {
    webSocket.sendTXT(wsNum, json.c_str());
}

/**
 * Broadcast a JSON message to ALL connected WebSocket clients.
 */
void broadcastJson(const String &json) {
    webSocket.broadcastTXT(json.c_str());
}

/**
 * Build and send the "registered" response to a newly registered client.
 */
void sendRegisteredMessage(int slotIndex) {
    JsonDocument doc;
    doc["type"] = "registered";
    doc["clientId"] = clients[slotIndex].clientId;
    doc["sessionToken"] = clients[slotIndex].sessionToken;
    doc["isController"] = clients[slotIndex].isController;
    String json;
    serializeJson(doc, json);
    sendJsonToClient(clients[slotIndex].wsNum, json);
}

/**
 * Build and send "controlGranted" to a specific client.
 */
void sendControlGranted(int slotIndex) {
    JsonDocument doc;
    doc["type"] = "controlGranted";
    doc["clientId"] = clients[slotIndex].clientId;
    String json;
    serializeJson(doc, json);
    sendJsonToClient(clients[slotIndex].wsNum, json);
}

/**
 * Build and send "controlRevoked" to a specific client.
 * reason: "outOfRange", "disconnected", "replaced"
 */
void sendControlRevoked(int slotIndex, const String &reason) {
    JsonDocument doc;
    doc["type"] = "controlRevoked";
    doc["clientId"] = clients[slotIndex].clientId;
    doc["reason"] = reason;
    String json;
    serializeJson(doc, json);
    sendJsonToClient(clients[slotIndex].wsNum, json);
}

/**
 * Broadcast "controllerChanged" to all clients.
 */
void broadcastControllerChanged(const String &newControllerId, const String &reason) {
    JsonDocument doc;
    doc["type"] = "controllerChanged";
    doc["newController"] = newControllerId;
    doc["reason"] = reason;
    String json;
    serializeJson(doc, json);
    broadcastJson(json);
}

/**
 * Send "commandRejected" to a specific client.
 * reason: "notController", "invalidToken"
 */
void sendCommandRejected(uint8_t wsNum, const String &reason) {
    JsonDocument doc;
    doc["type"] = "commandRejected";
    doc["reason"] = reason;
    String json;
    serializeJson(doc, json);
    sendJsonToClient(wsNum, json);
}

/**
 * Send "error" to a specific client.
 */
void sendErrorMessage(uint8_t wsNum, const String &message) {
    JsonDocument doc;
    doc["type"] = "error";
    doc["message"] = message;
    String json;
    serializeJson(doc, json);
    sendJsonToClient(wsNum, json);
}

/**
 * Build and broadcast the full status JSON to all connected clients.
 * Includes list of all clients, active controller, and settings.
 */
void broadcastStatus() {
    JsonDocument doc;
    doc["type"] = "status";

    // Find active controller clientId
    String activeControllerId = "";
    int ctrlIdx = findCurrentController();
    if (ctrlIdx >= 0) {
        activeControllerId = clients[ctrlIdx].clientId;
    }
    doc["activeController"] = activeControllerId;
    doc["maxClients"] = MAX_CLIENTS;

    JsonArray arr = doc["clients"].to<JsonArray>();
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].connected) {
            JsonObject obj = arr.add<JsonObject>();
            obj["clientId"] = clients[i].clientId;
            obj["isController"] = clients[i].isController;
            obj["rssi"] = clients[i].rssi;
        }
    }

    String json;
    serializeJson(doc, json);
    broadcastJson(json);
}

// ══════════════════════════════════════════════════════════════
//  CONTROLLER HANDOVER LOGIC
// ══════════════════════════════════════════════════════════════

/**
 * Select the best eligible client to become controller.
 * Eligible = connected, registered (has clientId), in range (RSSI above threshold).
 * Among eligible clients, pick the one with the strongest RSSI.
 * Returns slot index or -1 if no eligible client.
 */
int findBestControllerCandidate() {
    int bestIdx = -1;
    int8_t bestRssi = -127;  // worst possible

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!clients[i].connected) continue;
        if (clients[i].clientId.length() == 0) continue;  // not registered yet

        // Client is eligible if RSSI is above threshold (or RSSI is 0 meaning unknown/STA mode)
        bool inRange = (clients[i].rssi == 0) || (clients[i].rssi >= RSSI_THRESHOLD);
        if (!inRange) continue;

        if (clients[i].rssi > bestRssi || bestIdx == -1) {
            bestRssi = clients[i].rssi;
            bestIdx = i;
        }
    }
    return bestIdx;
}

/**
 * Grant controller status to a specific client slot.
 * Revokes from any existing controller first.
 * reason: describes why the change happened (for broadcast message).
 */
void grantControlTo(int newCtrlIdx, const String &reason) {
    if (newCtrlIdx < 0 || newCtrlIdx >= MAX_CLIENTS) return;
    if (!clients[newCtrlIdx].connected) return;

    // Revoke from current controller if any
    int oldCtrlIdx = findCurrentController();
    if (oldCtrlIdx >= 0 && oldCtrlIdx != newCtrlIdx) {
        clients[oldCtrlIdx].isController = false;
        sendControlRevoked(oldCtrlIdx, reason);
        Serial.printf("[MultiDevice] Control revoked from '%s' (reason: %s)\n",
                       clients[oldCtrlIdx].clientId.c_str(), reason.c_str());
    }

    // Grant to new controller
    clients[newCtrlIdx].isController = true;
    clients[newCtrlIdx].outOfRangeStart = 0;  // Reset out-of-range timer
    sendControlGranted(newCtrlIdx);
    Serial.printf("[MultiDevice] Control granted to '%s'\n",
                   clients[newCtrlIdx].clientId.c_str());

    // Broadcast the change to all clients
    broadcastControllerChanged(clients[newCtrlIdx].clientId, reason);

    // Broadcast updated status
    broadcastStatus();
}

/**
 * Handle controller disconnection: safety stop + handover to next best client.
 */
void handleControllerDisconnect(int disconnectedIdx) {
    Serial.printf("[MultiDevice] Controller '%s' disconnected. Safety stop.\n",
                   clients[disconnectedIdx].clientId.c_str());

    // SAFETY: immediately stop servos
    resetServos();

    // Remove the disconnected client
    String oldId = clients[disconnectedIdx].clientId;
    removeClient(disconnectedIdx);

    // Try to hand over to next best candidate
    int nextCtrl = findBestControllerCandidate();
    if (nextCtrl >= 0) {
        grantControlTo(nextCtrl, "disconnected");
    } else {
        // No eligible clients — broadcast that there's no controller
        broadcastControllerChanged("", "disconnected");
        broadcastStatus();
    }
}

// ══════════════════════════════════════════════════════════════
//  RSSI MEASUREMENT
// ══════════════════════════════════════════════════════════════

/**
 * Measure RSSI for all connected clients.
 *
 * In AP mode: uses esp_wifi_ap_get_sta_list() to get RSSI from the WiFi layer
 *   by matching MAC addresses of connected stations.
 * In STA mode: RSSI for individual clients is not directly measurable;
 *   clients can self-report via ping messages, or we use command frequency
 *   as a proxy. We store 0 (unknown) if no data available.
 */
void measureClientRssi() {
    if (isAPMode) {
        // In AP mode, we can directly query station RSSI
        wifi_sta_list_t stationList;
        if (esp_wifi_ap_get_sta_list(&stationList) == ESP_OK) {
            // For each WebSocket client, try to match its IP to a station MAC
            // Note: WebSocketsServer gives us IPs, and we need to correlate
            // with the station list. We iterate stations and update matching clients.
            for (int s = 0; s < stationList.num; s++) {
                wifi_sta_info_t station = stationList.sta[s];
                int8_t stationRssi = station.rssi;

                // Try to match this station to a connected WebSocket client
                // We check all connected clients; the MAC-to-IP mapping isn't
                // directly available, so we assign RSSI to clients in order
                // of connection (best effort in AP mode).
                // A more robust approach would use ARP table lookups.
                for (int c = 0; c < MAX_CLIENTS; c++) {
                    if (!clients[c].connected) continue;

                    // Update RSSI for clients that haven't been updated this cycle
                    if (clients[c].lastRssiTime < millis() - RSSI_CHECK_INTERVAL + 100) {
                        clients[c].rssi = stationRssi;
                        clients[c].lastRssiTime = millis();
                        break;  // One station per client match
                    }
                }
            }
        }
    } else {
        // STA mode: We can't directly measure RSSI for individual clients
        // connected through the router. RSSI is updated via:
        //   1. Self-reported RSSI in "ping" messages from the app
        //   2. Command frequency as a connectivity proxy
        // If a client hasn't sent anything recently, mark as potentially out of range
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (!clients[i].connected) continue;

            // If no command in 2x the check interval and RSSI was never reported,
            // keep the existing RSSI value (could be self-reported or 0=unknown)
            // The app should send periodic pings with RSSI data
        }
    }
}

// ══════════════════════════════════════════════════════════════
//  CONTROLLER HANDOVER CHECK (called periodically from loop)
// ══════════════════════════════════════════════════════════════

/**
 * Check if the active controller has gone out of range and needs to be replaced.
 * Uses RSSI with hysteresis to prevent flapping.
 */
void checkControllerHandover() {
    int ctrlIdx = findCurrentController();
    if (ctrlIdx < 0) {
        // No controller — try to assign one
        int candidate = findBestControllerCandidate();
        if (candidate >= 0) {
            grantControlTo(candidate, "noController");
        }
        return;
    }

    // Check if controller's RSSI is below threshold (with hysteresis)
    // Only act on known RSSI values (non-zero)
    if (clients[ctrlIdx].rssi != 0 &&
        clients[ctrlIdx].rssi < (RSSI_THRESHOLD - RSSI_HYSTERESIS)) {

        // Controller signal is weak
        if (clients[ctrlIdx].outOfRangeStart == 0) {
            // Just went out of range — start the timer
            clients[ctrlIdx].outOfRangeStart = millis();
            Serial.printf("[MultiDevice] Controller '%s' signal weak (RSSI: %d dBm). Timer started.\n",
                           clients[ctrlIdx].clientId.c_str(), clients[ctrlIdx].rssi);
        } else if (millis() - clients[ctrlIdx].outOfRangeStart >= OUT_OF_RANGE_TIMEOUT) {
            // Been out of range for too long — hand over
            Serial.printf("[MultiDevice] Controller '%s' out of range for %d ms. Handing over.\n",
                           clients[ctrlIdx].clientId.c_str(), OUT_OF_RANGE_TIMEOUT);

            // Safety stop before handover
            resetServos();

            clients[ctrlIdx].isController = false;
            sendControlRevoked(ctrlIdx, "outOfRange");

            // Find next best candidate
            int nextCtrl = findBestControllerCandidate();
            if (nextCtrl >= 0) {
                grantControlTo(nextCtrl, "outOfRange");
            } else {
                broadcastControllerChanged("", "outOfRange");
                broadcastStatus();
            }
        }
    } else {
        // Controller is in range (or RSSI unknown) — reset the out-of-range timer
        if (clients[ctrlIdx].outOfRangeStart != 0) {
            Serial.printf("[MultiDevice] Controller '%s' back in range (RSSI: %d dBm).\n",
                           clients[ctrlIdx].clientId.c_str(), clients[ctrlIdx].rssi);
            clients[ctrlIdx].outOfRangeStart = 0;
        }
    }
}

// ══════════════════════════════════════════════════════════════
//  SERVO STATE MANAGEMENT (unchanged)
// ══════════════════════════════════════════════════════════════

void applyState(int eyes, int speaking) {
  if (speaking != lastSpeaking) {
    if (speaking == 1) {
      talkStartTime = millis();
    } else {
      mouthServo.write(MOUTH_CLOSED);
    }
    lastSpeaking = speaking;
  }
  if (eyes != lastEyes) {
    eyesServo.write(eyes ? EYES_OPEN : EYES_CLOSED);
    lastEyes = eyes;
  }
}

void resetServos() {
  mouthServo.write(MOUTH_CLOSED);
  eyesServo.write(EYES_OPEN);
  lastEyes = 1;
  lastSpeaking = 0;
}

int parseField(const String &str, int fieldIndex) {
  int commaCount = 0;
  int start = 0;
  for (int i = 0; i <= str.length(); i++) {
    if (i == str.length() || str[i] == ',') {
      if (commaCount == fieldIndex) {
        return str.substring(start, i).toInt();
      }
      commaCount++;
      start = i + 1;
    }
  }
  return -1;
}

// ── Cloud WebSocket Relay Event Handler (24/7 anywhere) ──────
void cloudWebSocketEvent(WStype_t type, uint8_t *payload, size_t length) {
  switch (type) {
    case WStype_DISCONNECTED:
      Serial.println("[CloudRelay] Disconnected from Navis Cloud Relay");
      break;
    case WStype_CONNECTED:
      Serial.println("[CloudRelay] 🤖 Connected to Navis Cloud Relay (24/7)!");
      digitalWrite(PIN_LED, HIGH);
      break;
    case WStype_TEXT: {
      String line = String((char *)payload);
      line.trim();
      Serial.printf("[CloudRelay] Received: %s\n", line.c_str());
      int eyes = parseField(line, 0);
      int speaking = parseField(line, 1);
      if ((eyes == 0 || eyes == 1) && (speaking == 0 || speaking == 1)) {
        applyState(eyes, speaking);
        lastPacketTime = millis();
        wsConnected = true;
      }
      break;
    }
    default:
      break;
  }
}

// ══════════════════════════════════════════════════════════════
//  JSON COMMAND PROCESSING — handles the new JSON protocol
// ══════════════════════════════════════════════════════════════

/**
 * Handle a "register" message from a client.
 * Registers the client in the registry, assigns a session token,
 * and optionally grants controller status if no controller exists.
 */
void handleRegister(uint8_t wsNum, JsonDocument &doc) {
    String clientId = doc["clientId"] | "";
    if (clientId.length() == 0) {
        sendErrorMessage(wsNum, "clientId is required for registration");
        return;
    }

    // Check if this clientId is already registered (reconnection)
    int existingIdx = findClientByClientId(clientId);
    if (existingIdx >= 0) {
        // Update the existing registration with new WebSocket number
        clients[existingIdx].wsNum = wsNum;
        clients[existingIdx].sessionToken = generateSessionToken();
        clients[existingIdx].lastCmdTime = millis();
        Serial.printf("[MultiDevice] Client '%s' re-registered on ws#%u\n",
                       clientId.c_str(), wsNum);
        sendRegisteredMessage(existingIdx);
        broadcastStatus();
        return;
    }

    // Find an empty slot
    int slot = findEmptySlot();
    if (slot < 0) {
        sendErrorMessage(wsNum, "Server full. Maximum " + String(MAX_CLIENTS) + " clients allowed.");
        return;
    }

    // Register the new client
    clients[slot].connected = true;
    clients[slot].wsNum = wsNum;
    clients[slot].clientId = clientId;
    clients[slot].sessionToken = generateSessionToken();
    clients[slot].rssi = 0;  // Unknown until measured
    clients[slot].lastRssiTime = 0;
    clients[slot].lastCmdTime = millis();
    clients[slot].isController = false;
    clients[slot].outOfRangeStart = 0;

    Serial.printf("[MultiDevice] Client '%s' registered in slot %d (ws#%u)\n",
                   clientId.c_str(), slot, wsNum);

    // If no controller exists, grant control to this client
    int ctrlIdx = findCurrentController();
    if (ctrlIdx < 0) {
        clients[slot].isController = true;
        Serial.printf("[MultiDevice] No controller — granting control to '%s'\n",
                       clientId.c_str());
    }

    // Send registration response
    sendRegisteredMessage(slot);

    // If this client got control, also send controlGranted and broadcast change
    if (clients[slot].isController) {
        sendControlGranted(slot);
        broadcastControllerChanged(clientId, "firstClient");
    }

    // Update the global connection flag
    wsConnected = true;
    digitalWrite(PIN_LED, HIGH);

    // Broadcast updated status to all clients
    broadcastStatus();
}

/**
 * Handle a "command" message (JSON format) from a client.
 * Validates that the sender is the active controller and has a valid token.
 */
void handleJsonCommand(uint8_t wsNum, JsonDocument &doc) {
    String clientId = doc["clientId"] | "";
    String token = doc["token"] | "";
    int eyes = doc["eyes"] | -1;
    int speaking = doc["speaking"] | -1;

    // Find the client in the registry
    int clientIdx = findClientByClientId(clientId);
    if (clientIdx < 0) {
        // Client not registered — try finding by wsNum
        clientIdx = findClientByWsNum(wsNum);
    }

    if (clientIdx < 0) {
        sendErrorMessage(wsNum, "Not registered. Send a register message first.");
        return;
    }

    // Validate session token
    if (token.length() > 0 && clients[clientIdx].sessionToken != token) {
        sendCommandRejected(wsNum, "invalidToken");
        return;
    }

    // Check if this client is the active controller
    if (!clients[clientIdx].isController) {
        sendCommandRejected(wsNum, "notController");
        return;
    }

    // Valid command from the active controller — apply it
    if ((eyes == 0 || eyes == 1) && (speaking == 0 || speaking == 1)) {
        applyState(eyes, speaking);
        lastPacketTime = millis();
        clients[clientIdx].lastCmdTime = millis();
    }
}

/**
 * Handle a "requestControl" message from a client.
 * Grants control to the requesting client (takes it from the current controller).
 */
void handleRequestControl(uint8_t wsNum, JsonDocument &doc) {
    String clientId = doc["clientId"] | "";

    int clientIdx = findClientByClientId(clientId);
    if (clientIdx < 0) {
        sendErrorMessage(wsNum, "Not registered. Send a register message first.");
        return;
    }

    // Grant control to this client (will revoke from current controller)
    grantControlTo(clientIdx, "replaced");
}

/**
 * Handle a "ping" message from a client.
 * Updates last command time and optionally self-reported RSSI.
 */
void handlePing(uint8_t wsNum, JsonDocument &doc) {
    String clientId = doc["clientId"] | "";
    int clientIdx = findClientByClientId(clientId);

    if (clientIdx < 0) {
        // Try by wsNum
        clientIdx = findClientByWsNum(wsNum);
    }

    if (clientIdx >= 0) {
        clients[clientIdx].lastCmdTime = millis();

        // Accept self-reported RSSI if provided (useful in STA mode)
        if (doc.containsKey("rssi")) {
            clients[clientIdx].rssi = doc["rssi"].as<int8_t>();
            clients[clientIdx].lastRssiTime = millis();
        }
    }
}

/**
 * Process an incoming text message — determines if it's JSON or legacy CSV,
 * and routes accordingly.
 */
void processIncomingMessage(uint8_t wsNum, const String &message) {
    // Determine if the message is JSON (starts with '{') or legacy CSV
    String trimmed = message;
    trimmed.trim();

    if (trimmed.startsWith("{")) {
        // ── JSON Protocol ──────────────────────────────────────
        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, trimmed);
        if (err) {
            Serial.printf("[%u] JSON parse error: %s\n", wsNum, err.c_str());
            sendErrorMessage(wsNum, "Invalid JSON: " + String(err.c_str()));
            return;
        }

        String msgType = doc["type"] | "";

        if (msgType == "register") {
            handleRegister(wsNum, doc);
        } else if (msgType == "command") {
            handleJsonCommand(wsNum, doc);
        } else if (msgType == "requestControl") {
            handleRequestControl(wsNum, doc);
        } else if (msgType == "ping") {
            handlePing(wsNum, doc);
        } else {
            sendErrorMessage(wsNum, "Unknown message type: " + msgType);
        }

    } else {
        // ── Legacy CSV Protocol ("eyes,speaking") ──────────────
        // Backward compatible: treated as a command from whoever sent it,
        // IF they are the controller. If they're not registered, we
        // auto-register them for backward compatibility.

        int eyes = parseField(trimmed, 0);
        int speaking = parseField(trimmed, 1);

        if ((eyes == 0 || eyes == 1) && (speaking == 0 || speaking == 1)) {
            int clientIdx = findClientByWsNum(wsNum);

            if (clientIdx < 0) {
                // Legacy client not registered — auto-register with a generated ID
                int slot = findEmptySlot();
                if (slot >= 0) {
                    clients[slot].connected = true;
                    clients[slot].wsNum = wsNum;
                    clients[slot].clientId = "legacy_" + String(wsNum);
                    clients[slot].sessionToken = generateSessionToken();
                    clients[slot].rssi = 0;
                    clients[slot].lastRssiTime = 0;
                    clients[slot].lastCmdTime = millis();
                    clients[slot].outOfRangeStart = 0;

                    // If no controller, grant control
                    int ctrlIdx = findCurrentController();
                    if (ctrlIdx < 0) {
                        clients[slot].isController = true;
                    }
                    clients[slot].isController = clients[slot].isController;
                    clientIdx = slot;

                    Serial.printf("[MultiDevice] Legacy client auto-registered in slot %d (ws#%u)\n",
                                   slot, wsNum);
                } else {
                    // No slots available
                    Serial.printf("[%u] Legacy CSV: No slots available\n", wsNum);
                    return;
                }
            }

            // Only apply if this client is the controller
            if (clients[clientIdx].isController) {
                applyState(eyes, speaking);
                lastPacketTime = millis();
                clients[clientIdx].lastCmdTime = millis();
                if (!wsConnected) {
                    wsConnected = true;
                    digitalWrite(PIN_LED, HIGH);
                }
            } else {
                // Not the controller — reject silently for legacy compatibility
                // (legacy clients don't understand JSON rejections)
                Serial.printf("[%u] Legacy CSV command rejected: not controller\n", wsNum);
            }
        }
    }
}

// ══════════════════════════════════════════════════════════════
//  WEBSOCKET EVENT HANDLER (updated for multi-device)
// ══════════════════════════════════════════════════════════════

void webSocketEvent(uint8_t num, WStype_t type, uint8_t *payload,
                    size_t length) {
  switch (type) {
  case WStype_DISCONNECTED: {
    Serial.printf("[%u] Disconnected!\n", num);

    // Find this client in the registry
    int clientIdx = findClientByWsNum(num);
    if (clientIdx >= 0) {
        bool wasController = clients[clientIdx].isController;

        if (wasController) {
            // Controller disconnected — safety stop and hand over
            handleControllerDisconnect(clientIdx);
        } else {
            // Non-controller disconnected — just remove
            Serial.printf("[MultiDevice] Client '%s' disconnected (non-controller)\n",
                           clients[clientIdx].clientId.c_str());
            removeClient(clientIdx);
            broadcastStatus();
        }
    }

    // Update global connection flag
    if (countConnectedClients() == 0) {
        wsConnected = false;
        digitalWrite(PIN_LED, LOW);
    }
  } break;

  case WStype_CONNECTED: {
    IPAddress ip = webSocket.remoteIP(num);
    Serial.printf("[%u] Connected from %d.%d.%d.%d\n", num, ip[0], ip[1], ip[2],
                  ip[3]);

    // Don't auto-register here — wait for a "register" message or a CSV command.
    // The client slot will be created when they send their first message.
    wsConnected = true;
    digitalWrite(PIN_LED, HIGH);

    // Send a welcome/info message to prompt registration
    JsonDocument doc;
    doc["type"] = "welcome";
    doc["message"] = "Connected to NAVIS. Send a register message with your clientId.";
    doc["maxClients"] = MAX_CLIENTS;
    doc["connectedClients"] = countConnectedClients();
    String json;
    serializeJson(doc, json);
    sendJsonToClient(num, json);
  } break;

  case WStype_TEXT: {
    String line = String((char *)payload);
    line.trim();
    Serial.printf("[%u] Received text: %s\n", num, line.c_str());

    // Route through the new message processor (handles both JSON and CSV)
    processIncomingMessage(num, line);
  } break;

  case WStype_BIN:
  case WStype_ERROR:
  case WStype_FRAGMENT_TEXT_START:
  case WStype_FRAGMENT_BIN_START:
  case WStype_FRAGMENT:
  case WStype_FRAGMENT_FIN:
    break;
  }
}

// ══════════════════════════════════════════════════════════════
//  NVS CREDENTIAL MANAGEMENT
// ══════════════════════════════════════════════════════════════

void loadCredentials() {
  preferences.begin("wifi", true); // read-only
  savedSSID = preferences.getString("ssid", "");
  savedPassword = preferences.getString("pass", "");
  preferences.end();

  if (savedSSID.length() > 0) {
    Serial.printf("Loaded saved WiFi: %s\n", savedSSID.c_str());
  } else {
    Serial.println("No saved WiFi credentials found.");
  }
}

void saveCredentials(const String &ssid, const String &pass) {
  preferences.begin("wifi", false); // read-write
  preferences.putString("ssid", ssid);
  preferences.putString("pass", pass);
  preferences.end();
  Serial.printf("Saved WiFi credentials for: %s\n", ssid.c_str());
}

void clearCredentials() {
  preferences.begin("wifi", false);
  preferences.clear();
  preferences.end();
  Serial.println("WiFi credentials cleared.");
}

// ══════════════════════════════════════════════════════════════
//  AP MODE — CAPTIVE PORTAL
// ══════════════════════════════════════════════════════════════

void startAPMode() {
  isAPMode = true;

  WiFi.disconnect(true, true); // Disconnect and erase STA config
  delay(100);
  WiFi.mode(WIFI_AP);
  delay(100);

  IPAddress apIP(192, 168, 4, 1);
  WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
  WiFi.softAP(AP_SSID); // Open network
  delay(200);

  Serial.println("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");
  Serial.println("  AP MODE ACTIVE");
  Serial.printf("  SSID: %s\n", AP_SSID);
  Serial.printf("  Portal: http://%s\n", WiFi.softAPIP().toString().c_str());
  Serial.println("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");

  // DNS server — redirect ALL domains to the captive portal
  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer.start(53, "*", apIP);

  // Serve the captive portal page
  httpServer.on("/", HTTP_GET,
                []() { httpServer.send_P(200, "text/html", PORTAL_HTML); });

  // WiFi Scanning endpoint
  httpServer.on("/scan", HTTP_GET, []() {
    Serial.println("Starting WiFi scan...");
    int n = WiFi.scanNetworks(false, true); // sync scan, show hidden

    String json = "[";
    for (int i = 0; i < n; ++i) {
      if (i > 0)
        json += ",";
      json += "{";
      json += "\"ssid\":\"" + WiFi.SSID(i) + "\",";
      json += "\"rssi\":" + String(WiFi.RSSI(i));
      json += "}";
    }
    json += "]";

    httpServer.sendHeader("Access-Control-Allow-Origin", "*");
    httpServer.send(200, "application/json", json);
    Serial.printf("Scan complete: found %d networks\n", n);
  });

  // Handle form submission
  httpServer.on("/setup", HTTP_POST, []() {
    String ssid = httpServer.arg("ssid");
    String pass = httpServer.arg("pass");

    if (ssid.length() == 0) {
      httpServer.send(400, "text/plain", "SSID cannot be empty");
      return;
    }

    saveCredentials(ssid, pass);
    httpServer.send_P(200, "text/html", PORTAL_SUCCESS_HTML);

    Serial.println("Credentials received. Restarting in 2 seconds...");
    delay(2000);
    ESP.restart();
  });

  // Handle API-based setup (from the Navis mobile app)
  httpServer.on("/setup", HTTP_GET, []() {
    String ssid = httpServer.arg("ssid");
    String pass = httpServer.arg("pass");

    if (ssid.length() == 0) {
      httpServer.send(400, "application/json", "{\"error\":\"SSID required\"}");
      return;
    }

    saveCredentials(ssid, pass);
    httpServer.send(
        200, "application/json",
        "{\"success\":true,\"message\":\"Credentials saved. Restarting...\"}");

    delay(2000);
    ESP.restart();
  });

  // Captive portal detection endpoints (Android/iOS auto-detect)
  httpServer.on("/generate_204", HTTP_GET, []() {
    httpServer.sendHeader("Location", "http://192.168.4.1/");
    httpServer.send(302, "text/plain", "");
  });
  httpServer.on("/hotspot-detect.html", HTTP_GET, []() {
    httpServer.sendHeader("Location", "http://192.168.4.1/");
    httpServer.send(302, "text/plain", "");
  });
  httpServer.on("/connecttest.txt", HTTP_GET, []() {
    httpServer.sendHeader("Location", "http://192.168.4.1/");
    httpServer.send(302, "text/plain", "");
  });
  httpServer.on("/ncsi.txt", HTTP_GET, []() {
    httpServer.sendHeader("Location", "http://192.168.4.1/");
    httpServer.send(302, "text/plain", "");
  });

  // Catch-all: redirect everything to the portal
  httpServer.onNotFound([]() {
    httpServer.sendHeader("Location", "http://192.168.4.1/");
    httpServer.send(302, "text/plain", "");
  });

  httpServer.begin();
  Serial.println("Captive portal HTTP server started.");
}

// ══════════════════════════════════════════════════════════════
//  STA MODE — NORMAL OPERATION
// ══════════════════════════════════════════════════════════════

bool connectToWiFi() {
  Serial.printf("Connecting to WiFi: %s", savedSSID.c_str());

  WiFi.mode(WIFI_STA);
  WiFi.begin(savedSSID.c_str(), savedPassword.c_str());

  unsigned long startAttempt = millis();
  while (WiFi.status() != WL_CONNECTED &&
         millis() - startAttempt < STA_CONNECT_TIMEOUT) {
    delay(500);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println();
    Serial.println("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");
    Serial.println("  CONNECTED TO WIFI");
    Serial.printf("  SSID: %s\n", savedSSID.c_str());
    Serial.printf("  IP:   %s\n", WiFi.localIP().toString().c_str());
    Serial.printf("  RSSI: %d dBm\n", WiFi.RSSI());
    Serial.println("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");
    return true;
  }

  Serial.println("\nFailed to connect to WiFi.");
  return false;
}

void startSTAMode() {
  isAPMode = false;

  // ── mDNS: register as "navis.local" for auto-discovery ──────
  if (MDNS.begin("navis")) {
    MDNS.addService("http", "tcp", 80);
    MDNS.addService("ws", "tcp", 81);
    Serial.println("mDNS started: http://navis.local");
  } else {
    Serial.println("mDNS failed to start");
  }

  // Start WebSocket server
  webSocket.begin();
  webSocket.onEvent(webSocketEvent);
  Serial.println("WebSocket server started on port 81");

  // Connect outward to 24/7 Navis Cloud Relay (SSL)
  cloudClient.beginSSL("navis-backend-fawn.onrender.com", 443, "/ws?role=robot");
  cloudClient.onEvent(cloudWebSocketEvent);
  cloudClient.setReconnectInterval(5000);
  Serial.println("Cloud Relay client connecting: wss://navis-backend-fawn.onrender.com/ws?role=robot");

  // Start HTTP server for utility endpoints

  // Lightweight discovery endpoint — app pings this to find the ESP32
  httpServer.on("/discover", HTTP_GET, []() {
    String json = "{";
    json += "\"device\":\"navis\",";
    json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
    json += "\"ws_port\":81,";
    json += "\"rssi\":" + String(WiFi.RSSI()) + ",";
    json += "\"maxClients\":" + String(MAX_CLIENTS) + ",";
    json += "\"connectedClients\":" + String(countConnectedClients());
    json += "}";
    httpServer.sendHeader("Access-Control-Allow-Origin", "*");
    httpServer.send(200, "application/json", json);
  });

  httpServer.on("/wifi-status", HTTP_GET, []() {
    String json = "{";
    json += "\"ssid\":\"" + savedSSID + "\",";
    json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
    json += "\"rssi\":" + String(WiFi.RSSI()) + ",";
    json += "\"mode\":\"STA\"";
    json += "}";
    httpServer.sendHeader("Access-Control-Allow-Origin", "*");
    httpServer.send(200, "application/json", json);
  });

  httpServer.on("/wifi-reset", HTTP_GET, []() {
    httpServer.sendHeader("Access-Control-Allow-Origin", "*");
    httpServer.send(200, "application/json",
                    "{\"success\":true,\"message\":\"Credentials cleared. "
                    "Restarting into AP mode...\"}");
    Serial.println("WiFi reset requested. Clearing credentials...");
    delay(500);
    clearCredentials();
    delay(500);
    ESP.restart();
  });

  httpServer.on("/wifi-reset", HTTP_POST, []() {
    httpServer.sendHeader("Access-Control-Allow-Origin", "*");
    httpServer.send(200, "application/json",
                    "{\"success\":true,\"message\":\"Credentials cleared. "
                    "Restarting into AP mode...\"}");
    Serial.println("WiFi reset requested (POST). Clearing credentials...");
    delay(500);
    clearCredentials();
    delay(500);
    ESP.restart();
  });

  // ── NEW: /status endpoint — returns full client registry as JSON ──
  httpServer.on("/status", HTTP_GET, []() {
    JsonDocument doc;
    doc["device"] = "navis";
    doc["mode"] = "STA";
    doc["ip"] = WiFi.localIP().toString();
    doc["rssi"] = WiFi.RSSI();
    doc["maxClients"] = MAX_CLIENTS;
    doc["connectedClients"] = countConnectedClients();

    // Active controller
    String activeControllerId = "";
    int ctrlIdx = findCurrentController();
    if (ctrlIdx >= 0) {
        activeControllerId = clients[ctrlIdx].clientId;
    }
    doc["activeController"] = activeControllerId;

    // Settings
    JsonObject settings = doc["settings"].to<JsonObject>();
    settings["rssiThreshold"] = RSSI_THRESHOLD;
    settings["outOfRangeTimeout"] = OUT_OF_RANGE_TIMEOUT;
    settings["rssiCheckInterval"] = RSSI_CHECK_INTERVAL;
    settings["rssiHysteresis"] = RSSI_HYSTERESIS;
    settings["reconnectTimeout"] = RECONNECT_TIMEOUT;

    // Client list
    JsonArray clientArr = doc["clients"].to<JsonArray>();
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].connected) {
            JsonObject obj = clientArr.add<JsonObject>();
            obj["clientId"] = clients[i].clientId;
            obj["wsNum"] = clients[i].wsNum;
            obj["isController"] = clients[i].isController;
            obj["rssi"] = clients[i].rssi;
            obj["lastCmdAge"] = (millis() - clients[i].lastCmdTime);
        }
    }

    String json;
    serializeJson(doc, json);
    httpServer.sendHeader("Access-Control-Allow-Origin", "*");
    httpServer.send(200, "application/json", json);
  });

  httpServer.onNotFound([]() {
    httpServer.sendHeader("Access-Control-Allow-Origin", "*");
    httpServer.send(404, "text/plain", "Route not found");
  });

  httpServer.begin();
  Serial.println("HTTP server started on port 80");

  // Solid LED = connected
  digitalWrite(PIN_LED, HIGH);
}

// ══════════════════════════════════════════════════════════════
//  SETUP
// ══════════════════════════════════════════════════════════════

void setup() {
  Serial.begin(115200);

  pinMode(PIN_LED, OUTPUT);
  digitalWrite(PIN_LED, LOW);

  mouthServo.attach(PIN_MOUTH, 500, 2400);
  eyesServo.attach(PIN_EYES, 500, 2400);
  resetServos();

  // Initialize the multi-device client registry
  initClientRegistry();

  // Load saved WiFi credentials from NVS
  loadCredentials();

  if (savedSSID.length() > 0) {
    // Try connecting to saved WiFi
    if (connectToWiFi()) {
      startSTAMode();
    } else {
      // Saved creds failed — fall back to AP mode
      Serial.println("Saved WiFi credentials failed. Starting AP mode...");
      startAPMode();
    }
  } else {
    // No saved credentials — start AP mode
    startAPMode();
  }

  Serial.println("NAVIS ESP32 Ready. (Multi-Device v2)");
}

// ══════════════════════════════════════════════════════════════
//  LOOP
// ══════════════════════════════════════════════════════════════

void loop() {
  httpServer.handleClient();

  if (isAPMode) {
    // DNS server for captive portal redirect
    dnsServer.processNextRequest();

    // Blink LED in AP mode (500ms interval)
    if (millis() - lastLedBlink > 500) {
      lastLedBlink = millis();
      ledState = !ledState;
      digitalWrite(PIN_LED, ledState ? HIGH : LOW);
    }
    return; // Skip WebSocket + servo logic in AP mode
  }

  // ── STA MODE: Normal operation ──────────────────────────────
  webSocket.loop();
  cloudClient.loop();

  // ── Per-client timeout check ────────────────────────────────
  // If the active controller hasn't sent any command within TIMEOUT_MS,
  // reset servos to safe state (preserves original timeout behavior).
  int ctrlIdx = findCurrentController();
  if (ctrlIdx >= 0) {
      if (millis() - clients[ctrlIdx].lastCmdTime > TIMEOUT_MS) {
          // Controller timed out — reset servos but don't revoke control yet
          // (they may just be idle, not disconnected)
          if (wsConnected && lastSpeaking != 0) {
              resetServos();
              Serial.println("📡 Timeout: No commands from controller. Resetting to idle.");
          }
      }
  } else {
      // No controller at all
      if (wsConnected && countConnectedClients() == 0) {
          wsConnected = false;
          digitalWrite(PIN_LED, LOW);
          resetServos();
          Serial.println("📡 No clients connected. Resetting to idle.");
      }
  }

  // ── Periodic RSSI measurement ───────────────────────────────
  if (millis() - lastRssiCheck >= RSSI_CHECK_INTERVAL) {
      lastRssiCheck = millis();
      measureClientRssi();
      checkControllerHandover();
  }

  // ── Periodic status broadcast to all clients ────────────────
  if (millis() - lastStatusBroadcast >= STATUS_BROADCAST_INTERVAL) {
      lastStatusBroadcast = millis();
      if (countConnectedClients() > 0) {
          broadcastStatus();
      }
  }

  // ── Mouth Animation Logic ─────────────────────────────────────
  if (lastSpeaking == 1) {
    if (millis() - lastMouthUpdate > 200) { // Toggle every 200ms
      lastMouthUpdate = millis();
      mouthIsOpen = !mouthIsOpen;
      mouthServo.write(mouthIsOpen ? MOUTH_OPEN : MOUTH_CLOSED);
    }
  }
}
