/**
 * Accu-Vis NPC/NPA Stepper Rail Controller (ESP8266 + A4988 + NEMA17)
 *
 * Wiring and hardware constants: see include/rail_config.h
 *
 * Modes (include/rail_config.h): STANDALONE_MODE (no network), RAIL_MODE_CLOUD (the hosted
 * website controls the rail through the server; see cloud_client.cpp), or neither (legacy
 * local access point + HTTPS API on 192.168.4.1). The comment below describes the legacy API.
 *
 * Position convention: RAIL_HOME_CM (40.0) is the parked position farthest
 * from the patient; the carriage moves IN as the reported distance goes
 * DOWN, matching dotState.railDistanceCm in the web app (ui/app.js). There
 * is no limit switch yet, so this is open-loop: call /calibrate once after
 * manually placing the carriage at the true 40cm mark, before trusting any
 * distance reading or absolute move.
 *
 * Served over HTTPS (self-signed cert, see include/ssl_cert.h) on port 443
 * so that browser pages loaded over HTTPS -- like the deployed Vercel web
 * app -- can call this device's API without being blocked by "mixed
 * content" rules. Connect to the AccuVis-Rail WiFi network first, then
 * visit https://192.168.4.1/ once to accept the one-time certificate
 * warning before the Vercel app's calls will work.
 *
 * Endpoints (all JSON, CORS-open, local network only):
 *   GET  /status              -> board + rail state
 *   POST /calibrate           -> mark the CURRENT physical position as 40.0cm home
 *   POST /home                -> move back to 40.0cm
 *   POST /move?distance_cm=N[&speed_cm_s=S] -> move to an absolute distance (RAIL_MIN_CM-40cm);
 *                                 speed is clamped to the ceiling and echoed back
 *   POST /jog?delta_cm=N[&speed_cm_s=S] -> move N cm closer (+) or farther (-) from current position
 *   POST /stop                -> stop immediately, hold position
 *   POST /test                -> jog 1cm out and back; use this first to confirm
 *                                 wiring/direction before anything else
 */

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <AccelStepper.h>
#include "secrets.h"
#include "rail_config.h"
#include "rail_core.h"
#if !STANDALONE_MODE
#include <DNSServer.h>
#include <ESP8266WebServer.h>
#include <ESP8266WebServerSecure.h>
#include <ESP8266mDNS.h>
#include "ssl_cert.h"
#include "wifi_store.h"
#endif

#ifndef LED_BUILTIN
#define LED_BUILTIN 2
#endif

#ifndef AP_SSID
#define AP_SSID "AccuVis-Rail"
#endif
#ifndef AP_PASSWORD
#define AP_PASSWORD "railcontrol123"
#endif
#ifndef STA_SSID
#define STA_SSID ""
#endif
#ifndef STA_PASSWORD
#define STA_PASSWORD ""
#endif
#ifndef RAIL_ID
#define RAIL_ID "rail-1"
#endif
#ifndef RAIL_SECRET
#define RAIL_SECRET ""
#endif

#if !STANDALONE_MODE
// Allocated ONLY when running in Local / Fallback AP mode so Cloud mode keeps
// all available heap for BearSSL TLS.
BearSSL::ESP8266WebServerSecure *httpsServer = nullptr;
BearSSL::ServerSessions *httpsSessions = nullptr;
ESP8266WebServer *httpServer = nullptr;
DNSServer *dnsServer = nullptr;

ActiveNetConfig activeNetCfg;
bool cloudModeActive = false;
bool localApModeActive = false;
bool mdnsActive = false;
unsigned long pendingRebootAt = 0;
#endif
AccelStepper stepper(AccelStepper::DRIVER, STEP_PIN, DIR_PIN);

bool calibrated = false;

// ---------------------------------------------------------------------
// Position <-> distance conversion
// ---------------------------------------------------------------------

long cmToMicrosteps(float distanceCm) {
  distanceCm = constrain(distanceCm, (float)RAIL_MIN_CM, (float)RAIL_MAX_CM); // never past the rail ends
  float travelledCm = RAIL_HOME_CM - distanceCm; // 0 at home, grows as it nears the patient
  return (long)lroundf(travelledCm * MICROSTEPS_PER_CM);
}

float microstepsToCm(long microsteps) {
  return RAIL_HOME_CM - ((float)microsteps / MICROSTEPS_PER_CM);
}

// Apply a requested approach speed (cm/s), clamped to the hardware ceiling.
// Returns the speed actually applied. <=0 or missing -> the ceiling.
float applySpeedCmPerSec(float requestedCmPerSec) {
  float maxCmPerSec = STEPPER_MAX_SPEED / MICROSTEPS_PER_CM;
  float cmPerSec = (requestedCmPerSec > 0.0f) ? min(requestedCmPerSec, maxCmPerSec) : maxCmPerSec;
  stepper.setMaxSpeed(cmPerSec * MICROSTEPS_PER_CM);
  return cmPerSec;
}

#if !STANDALONE_MODE   // Local / Fallback AP mode: AccuVis-Rail AP + WiFi Setup (HTTP 80) + Direct HTTPS API (443)

// ---------------------------------------------------------------------
// HTTP / JSON helpers
// ---------------------------------------------------------------------

String jsonEscape(const String &in) {
  String out;
  out.reserve(in.length() + 4);
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == '\\') out += "\\\\";
    else if (c == '"') out += "\\\"";
    else if ((uint8_t)c >= 0x20) out += c;
  }
  return out;
}

template <typename S>
void sendJsonTo(S &srv, int code, const String &body) {
  srv.sendHeader("Access-Control-Allow-Origin", "*");
  srv.sendHeader("Access-Control-Allow-Private-Network", "true");
  srv.send(code, "application/json", body);
}

void sendJson(int code, const String &body) {
  if (httpsServer) sendJsonTo(*httpsServer, code, body);
}

void sendOk(const String &extraFields = "") {
  sendJson(200, "{\"ok\":true" + (extraFields.length() ? "," + extraFields : "") + "}");
}

void sendError(int code, const String &message) {
  sendJson(code, "{\"ok\":false,\"error\":\"" + jsonEscape(message) + "\"}");
}

// AccelStepper::runToPosition() spins in a tight loop without yield(), which
// can trigger the ESP8266 software watchdog during a blocking test move.
void runToPositionYielding() {
  while (stepper.distanceToGo() != 0) {
    stepper.run();
    yield();
  }
}

// ---------------------------------------------------------------------
// WiFi Setup Portal (PROGMEM HTML -- zero RAM footprint)
// ---------------------------------------------------------------------

static const char WIFI_SETUP_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Accu-Vis Rail WiFi Setup</title>
<style>
*{box-sizing:border-box}
body{font-family:system-ui,-apple-system,sans-serif;max-width:440px;margin:0 auto;padding:16px;background:#111;color:#eee;line-height:1.4}
h1{font-size:1.25em;margin:0 0 4px}
.sub{color:#aaa;font-size:.88em;margin:0 0 14px}
.card{background:#1b1b1b;border:1px solid #2e2e2e;border-radius:10px;padding:14px;margin:12px 0}
.card h2{font-size:1em;margin:0 0 8px}
label{display:block;font-size:.85em;color:#ccc;margin:10px 0 4px}
input{width:100%;padding:10px;font-size:1em;border-radius:8px;border:1px solid #3a3a3a;background:#111;color:#fff}
button,a.btn{display:block;width:100%;padding:12px;margin:10px 0 0;font-size:1em;font-weight:600;border:none;border-radius:8px;background:#2d6cdf;color:#fff;text-align:center;text-decoration:none;cursor:pointer}
button.sec,a.btn.sec{background:#2d2d2d;color:#eee;border:1px solid #444}
button.warn{background:#7f2323}
button:disabled{opacity:.55}
#msg{min-height:1.2em;margin:8px 0 0;font-size:.9em}
.net{display:flex;justify-content:space-between;align-items:center;padding:8px 10px;margin:6px 0;background:#121212;border:1px solid #333;border-radius:8px;cursor:pointer;font-size:.92em}
.net:hover{border-color:#2d6cdf}
.meta{font-size:.82em;color:#aaa}
details{margin-top:10px}
summary{cursor:pointer;font-size:.88em;color:#9ec1ff}
</style></head>
<body>
<h1>Accu-Vis Stepper Rail</h1>
<p class="sub">WiFi Setup &amp; Offline Direct Mode</p>

<div class="card">
  <h2>Current Status</h2>
  <div id="info" class="meta">Loading...</div>
</div>

<div class="card">
  <h2>1. Connect Rail to 2.4 GHz WiFi (Cloud Mode)</h2>
  <button type="button" class="sec" id="scanBtn" onclick="scanWifi()">Scan Nearby 2.4 GHz WiFi</button>
  <div id="nets"></div>
  <form id="wifiForm" onsubmit="saveWifi(event)">
    <label for="ssid">WiFi Name (2.4 GHz SSID)</label>
    <input id="ssid" name="ssid" maxlength="32" required placeholder="e.g. ClinicWiFi_2.4G">
    <label for="pass">WiFi Password</label>
    <input id="pass" name="password" type="password" maxlength="64" placeholder="Leave blank to keep saved password">
    <details>
      <summary>Advanced: Rail ID &amp; Secret (optional)</summary>
      <label for="rid">Rail ID</label>
      <input id="rid" name="rail_id" maxlength="64" placeholder="Leave blank to keep current">
      <label for="rsec">Rail Secret</label>
      <input id="rsec" name="rail_secret" type="password" maxlength="64" placeholder="Leave blank to keep current">
    </details>
    <button type="submit" id="saveBtn">Save &amp; Connect to WiFi</button>
  </form>
  <div id="msg"></div>
  <button type="button" class="warn" onclick="resetWifi()">Reset Saved WiFi to Default</button>
</div>

<div class="card">
  <h2>2. No WiFi? Use Offline Direct Mode</h2>
  <p class="meta" style="margin:0 0 8px">Stay connected to <b>AccuVis-Rail</b> WiFi and control the rail directly over HTTPS (accept the one-time self-signed certificate warning), or choose <b>Direct (rail's own WiFi)</b> in the Accu-Vis app.</p>
  <a class="btn sec" href="https://192.168.4.1/">Open Offline Rail Control (https://192.168.4.1)</a>
</div>

<script>
const msg=document.getElementById('msg');
function show(t,ok){msg.style.color=ok?'#6f6':'#f77';msg.textContent=t;}
async function loadInfo(){
  try{
    const r=await fetch('/wifi/info');
    const j=await r.json();
    document.getElementById('info').innerHTML=
      'Mode: <b>Offline AP / Setup</b> (192.168.4.1)<br>'+
      'Configured WiFi: <b>'+(j.ssid||'(none)')+'</b>'+(j.ssid_from_store?' (saved)':' (default)')+'<br>'+
      'Rail ID: <b>'+j.rail_id+'</b> &bull; Cloud: '+j.cloud_host;
    if(j.ssid&&!document.getElementById('ssid').value)document.getElementById('ssid').value=j.ssid;
    if(j.rail_id&&!document.getElementById('rid').value)document.getElementById('rid').value=j.rail_id;
  }catch(e){document.getElementById('info').textContent='Status unavailable';}
}
async function scanWifi(){
  const btn=document.getElementById('scanBtn');
  const nets=document.getElementById('nets');
  btn.disabled=true;btn.textContent='Scanning 2.4 GHz WiFi...';nets.innerHTML='';
  try{
    const r=await fetch('/wifi/scan');
    const j=await r.json();
    if(!j.ok){show(j.error||'Scan failed',false);return;}
    if(!j.networks.length){nets.innerHTML='<p class="meta">No 2.4 GHz networks found.</p>';return;}
    j.networks.forEach(n=>{
      const d=document.createElement('div');
      d.className='net';
      d.innerHTML='<span></span><span class="meta">'+(n.secure?'WPA':'Open')+' &bull; '+n.rssi+' dBm</span>';
      d.firstChild.textContent=n.ssid;
      d.onclick=()=>{document.getElementById('ssid').value=n.ssid;document.getElementById('pass').focus();};
      nets.appendChild(d);
    });
  }catch(e){show('Scan failed: '+e.message,false);}
  finally{btn.disabled=false;btn.textContent='Scan Nearby 2.4 GHz WiFi';}
}
async function saveWifi(ev){
  ev.preventDefault();
  const btn=document.getElementById('saveBtn');
  btn.disabled=true;show('Saving...',true);
  const body=new URLSearchParams(new FormData(ev.target)).toString();
  try{
    const r=await fetch('/wifi',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});
    const j=await r.json();
    if(j.ok)show(j.message||'Saved! Rebooting...',true);
    else{show(j.error||'Save failed',false);btn.disabled=false;}
  }catch(e){show('Request failed: '+e.message,false);btn.disabled=false;}
}
async function resetWifi(){
  if(!confirm('Clear saved WiFi settings and reboot?'))return;
  try{
    const r=await fetch('/wifi/reset',{method:'POST'});
    const j=await r.json();
    show(j.message||'Cleared! Rebooting...',!!j.ok);
  }catch(e){show('Reset failed: '+e.message,false);}
}
loadInfo();
</script>
</body></html>)HTML";

static const char RAIL_CONTROL_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Accu-Vis Rail Control</title>
<style>
body{font-family:sans-serif;max-width:420px;margin:0 auto;padding:16px;background:#111;color:#eee}
h1{font-size:1.2em}
button,a.btn{display:block;width:100%;padding:14px;margin:8px 0;font-size:1em;border:none;border-radius:8px;background:#2d6cdf;color:#fff;text-align:center;text-decoration:none;box-sizing:border-box}
button:active{background:#1d4fa8}
button.danger{background:#c0392b}
a.btn.sec{background:#2d2d2d;border:1px solid #444}
#status{background:#222;padding:12px;border-radius:8px;font-size:0.9em;white-space:pre-wrap;margin-bottom:12px}
#lastResult{min-height:1.2em;margin:-4px 0 12px;font-size:0.9em}
input{width:80px;padding:8px;font-size:1em}
.row{display:flex;gap:8px;align-items:center}
.row button{flex:1}
</style></head>
<body>
<h1>Accu-Vis NPC/NPA Rail (Offline Direct)</h1>
<div id="status">loading...</div>
<div id="lastResult"></div>
<button onclick="post('/test')">Test Motor (1cm out/back)</button>
<button onclick="post('/calibrate')">Calibrate: Mark Here as 40cm Home</button>
<button onclick="post('/home')">Go Home (40cm)</button>
<div class="row">
<button onclick="post('/jog?delta_cm=1')">Closer 1cm</button>
<button onclick="post('/jog?delta_cm=-1')">Farther 1cm</button>
</div>
<div class="row">
<input type="number" id="dist" placeholder="cm" value="20">
<button onclick="moveTo()">Move To</button>
</div>
<button class="danger" onclick="post('/stop')">STOP</button>
<a class="btn sec" href="/wifi">WiFi Setup (Connect to Clinic/Home WiFi)</a>
<script>
async function refresh(){
  try{
    const r=await fetch('/status');
    const j=await r.json();
    document.getElementById('status').textContent=JSON.stringify(j,null,1);
  }catch(e){document.getElementById('status').textContent='(status unavailable)';}
}
async function post(path){
  const el=document.getElementById('lastResult');
  try{
    const r=await fetch(path,{method:'POST'});
    const j=await r.json();
    if(j.ok){el.style.color='#6f6';el.textContent=j.message||'OK';}
    else{el.style.color='#f66';el.textContent='Error: '+j.error;}
  }catch(e){el.style.color='#f66';el.textContent='Request failed: '+e.message;}
  refresh();
}
function moveTo(){
  const v=document.getElementById('dist').value;
  post('/move?distance_cm='+encodeURIComponent(v));
}
refresh();
setInterval(refresh,2000);
</script>
</body></html>)HTML";

// ---------------------------------------------------------------------
// Shared WiFi setup route handlers (used on HTTP 80 and HTTPS 443)
// ---------------------------------------------------------------------

template <typename S>
void handleWifiPage(S &srv) {
  srv.send_P(200, "text/html", WIFI_SETUP_HTML);
}

template <typename S>
void handleWifiInfo(S &srv) {
  String json = "{";
  json += "\"ok\":true,";
  json += "\"ssid\":\"" + jsonEscape(String(activeNetCfg.ssid)) + "\",";
  json += "\"ssid_from_store\":" + String(activeNetCfg.ssidFromStore ? "true" : "false") + ",";
  json += "\"rail_id\":\"" + jsonEscape(String(activeNetCfg.railId)) + "\",";
  json += "\"cloud_host\":\"" + jsonEscape(String(CLOUD_HOST)) + "\",";
  json += "\"ap_ip\":\"" + WiFi.softAPIP().toString() + "\"";
  json += "}";
  sendJsonTo(srv, 200, json);
}

template <typename S>
void handleWifiScan(S &srv) {
  if (stepper.isRunning()) {
    sendJsonTo(srv, 409, "{\"ok\":false,\"error\":\"Rail is moving -- stop first before scanning WiFi\"}");
    return;
  }
  int n = WiFi.scanNetworks(false, false);
  if (n < 0) n = 0;

  // Sort indices by strongest RSSI first and deduplicate SSIDs.
  int order[32];
  int count = min(n, 32);
  for (int i = 0; i < count; i++) order[i] = i;
  for (int i = 0; i < count; i++) {
    for (int j = i + 1; j < count; j++) {
      if (WiFi.RSSI(order[j]) > WiFi.RSSI(order[i])) {
        int tmp = order[i]; order[i] = order[j]; order[j] = tmp;
      }
    }
  }

  String json = "{\"ok\":true,\"networks\":[";
  int emitted = 0;
  for (int i = 0; i < count && emitted < 15; i++) {
    String s = WiFi.SSID(order[i]);
    if (!s.length()) continue;
    bool dup = false;
    for (int k = 0; k < i; k++) {
      if (WiFi.SSID(order[k]) == s) { dup = true; break; }
    }
    if (dup) continue;
    if (emitted > 0) json += ",";
    json += "{\"ssid\":\"" + jsonEscape(s) + "\",";
    json += "\"rssi\":" + String(WiFi.RSSI(order[i])) + ",";
    json += "\"secure\":" + String(WiFi.encryptionType(order[i]) != ENC_TYPE_NONE ? "true" : "false") + "}";
    emitted++;
  }
  json += "]}";
  WiFi.scanDelete();
  sendJsonTo(srv, 200, json);
}

template <typename S>
void handleWifiSave(S &srv) {
  if (stepper.isRunning()) {
    sendJsonTo(srv, 409, "{\"ok\":false,\"error\":\"Stop the rail before saving WiFi settings\"}");
    return;
  }
  String ssid = srv.arg("ssid");
  ssid.trim();
  if (!ssid.length() || ssid.length() > 32) {
    sendJsonTo(srv, 400, "{\"ok\":false,\"error\":\"WiFi SSID must be 1 to 32 characters\"}");
    return;
  }
  String pass = srv.arg("password");
  if (pass.length() > 64) {
    sendJsonTo(srv, 400, "{\"ok\":false,\"error\":\"WiFi password is too long\"}");
    return;
  }
  String railId = srv.arg("rail_id");
  railId.trim();
  String railSecret = srv.arg("rail_secret");
  railSecret.trim();

  StoredWifiConfig cfg;
  if (!wifiStoreLoad(cfg)) memset(&cfg, 0, sizeof(cfg));

  bool sameSsid = (ssid == String(activeNetCfg.ssid));
  wifiStoreCopyStr(cfg.ssid, sizeof(cfg.ssid), ssid.c_str());
  if (pass.length() > 0) {
    wifiStoreCopyStr(cfg.password, sizeof(cfg.password), pass.c_str());
  } else if (sameSsid) {
    wifiStoreCopyStr(cfg.password, sizeof(cfg.password), activeNetCfg.password);
  } else {
    cfg.password[0] = '\0'; // open network when switching to a new SSID with blank password
  }

  if (railId.length() > 0) {
    wifiStoreCopyStr(cfg.railId, sizeof(cfg.railId), railId.c_str());
  }
  if (railSecret.length() > 0) {
    wifiStoreCopyStr(cfg.railSecret, sizeof(cfg.railSecret), railSecret.c_str());
  }
  cfg.forceApOnce = 0;

  if (!wifiStoreSave(cfg)) {
    sendJsonTo(srv, 500, "{\"ok\":false,\"error\":\"Failed to write WiFi settings to flash\"}");
    return;
  }

  Serial.printf("Saved WiFi SSID '%s' to EEPROM. Rebooting to connect...\n", cfg.ssid);
  sendJsonTo(srv, 200, "{\"ok\":true,\"message\":\"Saved! Rebooting to connect to " + jsonEscape(ssid) + "...\"}");
  pendingRebootAt = millis() + 1200;
}

template <typename S>
void handleWifiReset(S &srv) {
  if (stepper.isRunning()) {
    sendJsonTo(srv, 409, "{\"ok\":false,\"error\":\"Stop the rail before resetting WiFi\"}");
    return;
  }
  wifiStoreClear();
  Serial.println("Cleared saved WiFi settings in EEPROM. Rebooting...");
  sendJsonTo(srv, 200, "{\"ok\":true,\"message\":\"Cleared saved WiFi settings. Rebooting...\"}");
  pendingRebootAt = millis() + 1200;
}

// ---------------------------------------------------------------------
// Direct HTTPS Rail API route handlers (port 443)
// ---------------------------------------------------------------------

void handleStatus() {
  float distanceCm = microstepsToCm(stepper.currentPosition());
  String json = "{";
  json += "\"ok\":true,";
  json += "\"uptime_ms\":" + String(millis()) + ",";
  json += "\"ip\":\"" + WiFi.softAPIP().toString() + "\",";
  json += "\"sta_connected\":" + String(WiFi.status() == WL_CONNECTED ? "true" : "false") + ",";
  json += "\"sta_ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"connected_devices\":" + String(WiFi.softAPgetStationNum()) + ",";
  json += "\"min_cm\":" + String(RAIL_MIN_CM, 2) + ",\"max_cm\":" + String(RAIL_MAX_CM, 2) + ",";
  json += "\"calibrated\":" + String(calibrated ? "true" : "false") + ",";
  json += "\"fw\":\"" FW_VERSION "\",";
  json += "\"distance_cm\":" + String(distanceCm, 2) + ",";
  json += "\"profile_state\":\"" + String(profileStateName()) + "\",";
  json += "\"moving\":" + String(stepper.isRunning() ? "true" : "false");
  json += "}";
  sendJson(200, json);
}

void handleCalibrate() {
  stepper.setCurrentPosition(0);
  calibrated = true;
  sendOk("\"message\":\"Current position marked as " + String(RAIL_HOME_CM, 1) + "cm home\"");
}

void handleHome() {
  if (!calibrated) { sendError(409, "Not calibrated yet -- call /calibrate first"); return; }
  profileAbort();
  applySpeedCmPerSec(0);
  stepper.moveTo(0);
  sendOk("\"target_cm\":" + String(RAIL_HOME_CM, 2));
}

void handleMove() {
  if (!httpsServer) return;
  if (!calibrated) { sendError(409, "Not calibrated yet -- call /calibrate first"); return; }
  if (!httpsServer->hasArg("distance_cm")) { sendError(400, "distance_cm query parameter is required"); return; }
  float target = constrain(httpsServer->arg("distance_cm").toFloat(), RAIL_MIN_CM, RAIL_MAX_CM);
  float speed = applySpeedCmPerSec(httpsServer->hasArg("speed_cm_s") ? httpsServer->arg("speed_cm_s").toFloat() : 0);
  stepper.moveTo(cmToMicrosteps(target));
  sendOk("\"target_cm\":" + String(target, 2) + ",\"speed_cm_s\":" + String(speed, 2));
}

void handleJog() {
  if (!httpsServer) return;
  if (!calibrated) { sendError(409, "Not calibrated yet -- call /calibrate first"); return; }
  if (!httpsServer->hasArg("delta_cm")) { sendError(400, "delta_cm query parameter is required"); return; }
  float delta = httpsServer->arg("delta_cm").toFloat();
  float current = microstepsToCm(stepper.targetPosition());
  float target = constrain(current - delta, RAIL_MIN_CM, RAIL_MAX_CM);
  float speed = applySpeedCmPerSec(httpsServer->hasArg("speed_cm_s") ? httpsServer->arg("speed_cm_s").toFloat() : 0);
  stepper.moveTo(cmToMicrosteps(target));
  sendOk("\"target_cm\":" + String(target, 2) + ",\"speed_cm_s\":" + String(speed, 2));
}

void handleStop() {
  railHardStop("operator stop");
  sendOk();
}

void handleSweep() {
  if (!httpsServer) return;
  if (!calibrated) { sendError(409, "Not calibrated yet -- call /calibrate first"); return; }
  if (profileActive() || stepper.isRunning()) { sendError(409, "Rail is moving -- /stop first"); return; }
  if (!httpsServer->hasArg("near_cm") || !httpsServer->hasArg("far_cm") || !httpsServer->hasArg("speed_cm_s")) {
    sendError(400, "near_cm, far_cm, and speed_cm_s are required");
    return;
  }
  Profile p;
  p.targetCm = httpsServer->arg("near_cm").toFloat();
  p.fastEndCm = httpsServer->arg("far_cm").toFloat();
  p.stepCm = 0.5f;
  p.fastCmS = httpsServer->arg("speed_cm_s").toFloat();
  p.slowCmS = p.fastCmS;
  p.dwellMs = 2000;
  p.continuousSweep = true;
  if (!profileStart(p)) { sendError(400, "Sweep limits or speed are invalid"); return; }
  sendOk("\"near_cm\":" + String(p.targetCm, 1) + ",\"far_cm\":" + String(p.fastEndCm, 1) +
         ",\"speed_cm_s\":" + String(applySpeedCmPerSec(p.fastCmS), 2));
}

void handleTest() {
  // Small blocking back-and-forth so you can watch/listen to the motor
  // without needing calibration or the web app -- just confirms wiring.
  if (stepper.isRunning()) { sendError(409, "Rail is moving -- /stop first"); return; }
  long start = stepper.currentPosition();
  long testDelta = (long)lroundf(1.0 * MICROSTEPS_PER_CM); // 1cm out and back
  stepper.moveTo(start + testDelta);
  runToPositionYielding();
  delay(250);
  yield();
  stepper.moveTo(start);
  runToPositionYielding();
  sendOk("\"message\":\"Moved 1cm out and back. Should be smooth and quiet in both directions -- if it just buzzes/vibrates without turning, swap the two wires of one motor coil pair.\"");
}

void handleRoot() {
  if (httpsServer) httpsServer->send_P(200, "text/html", RAIL_CONTROL_HTML);
}

void handleHttpsNotFound() {
  if (!httpsServer) return;
  if (httpsServer->method() == HTTP_OPTIONS) {
    // CORS preflight + Chrome Private Network Access for public site -> local IP.
    httpsServer->sendHeader("Access-Control-Allow-Origin", "*");
    httpsServer->sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpsServer->sendHeader("Access-Control-Allow-Headers", "Content-Type");
    httpsServer->sendHeader("Access-Control-Allow-Private-Network", "true");
    httpsServer->send(204);
    return;
  }
  sendError(404, "not found");
}

void handleHttpCaptiveRedirect() {
  if (!httpServer) return;
  httpServer->sendHeader("Location", "http://192.168.4.1/", true);
  httpServer->send(302, "text/plain", "");
}

// ---------------------------------------------------------------------
// Local / Fallback Access Point startup (HTTP 80 WiFi setup + HTTPS 443 Direct API)
// ---------------------------------------------------------------------

void startLocalApMode(bool alsoJoinRouter) {
  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);
  if (!alsoJoinRouter) {
    // Keep STA idle (no background reconnect disrupting the AP channel), while
    // leaving WIFI_AP_STA enabled so on-demand WiFi.scanNetworks() works.
    WiFi.disconnect(true);
  }
  WiFi.softAP(AP_SSID, AP_PASSWORD);

  if (alsoJoinRouter && activeNetCfg.ssid[0] != '\0' && strcmp(activeNetCfg.ssid, "YourRouterName") != 0) {
    WiFi.begin(activeNetCfg.ssid, activeNetCfg.password);
    Serial.printf("Joining WiFi '%s'", activeNetCfg.ssid);
    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_JOIN_TIMEOUT_MS) {
      delay(250);
      yield();
      Serial.print(".");
    }
    Serial.println();
    if (WiFi.status() == WL_CONNECTED) {
      Serial.print("Joined. Rail address on that network: https://");
      Serial.println(WiFi.localIP());
      if (MDNS.begin("accuvis-rail")) {
        mdnsActive = true;
        Serial.println("Also reachable as https://accuvis-rail.local");
      }
    } else {
      Serial.println("Could not join that WiFi; fallback AP only.");
      WiFi.disconnect(true);
    }
  }

  dnsServer = new DNSServer();
  dnsServer->start(53, "*", WiFi.softAPIP());

  httpServer = new ESP8266WebServer(80);
  httpServer->on("/", HTTP_GET, []() { handleWifiPage(*httpServer); });
  httpServer->on("/wifi", HTTP_GET, []() { handleWifiPage(*httpServer); });
  httpServer->on("/wifi/info", HTTP_GET, []() { handleWifiInfo(*httpServer); });
  httpServer->on("/wifi/scan", HTTP_GET, []() { handleWifiScan(*httpServer); });
  httpServer->on("/wifi", HTTP_POST, []() { handleWifiSave(*httpServer); });
  httpServer->on("/wifi/reset", HTTP_POST, []() { handleWifiReset(*httpServer); });
  httpServer->onNotFound(handleHttpCaptiveRedirect);
  httpServer->begin();

  httpsServer = new BearSSL::ESP8266WebServerSecure(443);
  httpsSessions = new BearSSL::ServerSessions(5);
  httpsServer->getServer().setRSACert(new BearSSL::X509List(SSL_CERT), new BearSSL::PrivateKey(SSL_KEY));
  httpsServer->getServer().setCache(httpsSessions);
  httpsServer->getServer().setBufferSizes(2048, 2048);

  httpsServer->on("/", HTTP_GET, handleRoot);
  httpsServer->on("/wifi", HTTP_GET, []() { handleWifiPage(*httpsServer); });
  httpsServer->on("/wifi/info", HTTP_GET, []() { handleWifiInfo(*httpsServer); });
  httpsServer->on("/wifi/scan", HTTP_GET, []() { handleWifiScan(*httpsServer); });
  httpsServer->on("/wifi", HTTP_POST, []() { handleWifiSave(*httpsServer); });
  httpsServer->on("/wifi/reset", HTTP_POST, []() { handleWifiReset(*httpsServer); });
  httpsServer->on("/status", HTTP_GET, handleStatus);
  httpsServer->on("/calibrate", HTTP_POST, handleCalibrate);
  httpsServer->on("/home", HTTP_POST, handleHome);
  httpsServer->on("/move", HTTP_POST, handleMove);
  httpsServer->on("/sweep", HTTP_POST, handleSweep);
  httpsServer->on("/jog", HTTP_POST, handleJog);
  httpsServer->on("/stop", HTTP_POST, handleStop);
  httpsServer->on("/test", HTTP_POST, handleTest);
  httpsServer->onNotFound(handleHttpsNotFound);
  httpsServer->begin();

  localApModeActive = true;
  Serial.println("===================================================");
  Serial.println("Access Point / Setup + Offline Direct Mode started.");
  Serial.print("WiFi SSID:     "); Serial.println(AP_SSID);
  Serial.print("WiFi Password: "); Serial.println(AP_PASSWORD);
  Serial.print("WiFi Setup:    http://");  Serial.println(WiFi.softAPIP());
  Serial.print("Offline Rail:  https://"); Serial.println(WiFi.softAPIP());
  Serial.printf("Free heap:     %u bytes\n", (unsigned)ESP.getFreeHeap());
  Serial.println("===================================================");
}

void setupButtonTick() {
  static unsigned long pressedSince = 0;
  if (digitalRead(WIFI_SETUP_BTN_PIN) == LOW) {
    if (pressedSince == 0) pressedSince = millis();
    else if (millis() - pressedSince >= WIFI_SETUP_HOLD_MS) {
      Serial.println("FLASH button held 3s -- rebooting into AccuVis-Rail AP / WiFi Setup mode...");
      railHardStop("wifi setup button");
      wifiStoreSetForceApOnce(true);
      delay(200);
      ESP.restart();
    }
  } else {
    pressedSince = 0;
  }
}

#endif  // !STANDALONE_MODE

// ---------------------------------------------------------------------
// Hybrid approach profile (shared by standalone mode and the cloud relay)
// ---------------------------------------------------------------------
// Fast continuous sweep from home to fastEnd, then small slow steps with a dwell at
// each stop (the phone tracks the eye while the carriage stands still), then back
// home. Non-blocking: profileTick() runs from loop().

enum ProfileState : uint8_t { PS_IDLE, PS_FAST, PS_STEP, PS_DWELL, PS_RETURN, PS_SWEEP, PS_HELD };

static Profile prof;
static ProfileState profState = PS_IDLE;
static ProfileState heldFrom = PS_IDLE;     // the leg that was running when the hold began
static unsigned long heldAt = 0;
static unsigned long profSince = 0;
static float profCm = RAIL_HOME_CM;
static bool profDone = false;
static bool sweepTowardNear = true;
static char stopReasonBuf[28] = "";
static bool stopping = false;

const char *profileStateName() {
  switch (profState) {
    case PS_FAST:   return "FAST";
    case PS_STEP:   return "STEP";
    case PS_DWELL:  return "DWELL";
    case PS_RETURN: return "RETURN";
    case PS_SWEEP:  return "SWEEP";
    case PS_HELD:   return "HELD";
    default:        return "IDLE";
  }
}

bool profileActive() { return profState != PS_IDLE && profState != PS_HELD; }
bool profileHeld() { return profState == PS_HELD; }
unsigned long profileHeldMs() { return profState == PS_HELD ? millis() - heldAt : 0; }

bool profileFinished() {
  bool d = profDone;
  profDone = false;
  return d;
}

bool profileStart(const Profile &p) {
  // Last line of defence: the server and the website validate too. NaN fails every comparison.
  if (!(p.targetCm >= RAIL_MIN_CM && p.targetCm <= p.fastEndCm && p.fastEndCm <= RAIL_MAX_CM)) return false;
  if (!(p.stepCm >= 0.1f && p.stepCm <= 5.0f)) return false;
  if (!(p.fastCmS > 0.0f && p.slowCmS > 0.0f)) return false;
  if (p.dwellMs < 200 || p.dwellMs > 10000) return false;
  if (p.continuousSweep && p.fastEndCm - p.targetCm < 0.5f) return false;

  prof = p;
  profDone = false;
  if (p.continuousSweep) {
    sweepTowardNear = microstepsToCm(stepper.currentPosition()) > p.targetCm;
    const float firstTarget = sweepTowardNear ? p.targetCm : p.fastEndCm;
    const float sweepSpeed = applySpeedCmPerSec(p.fastCmS);
    stepper.moveTo(cmToMicrosteps(firstTarget));
    profState = PS_SWEEP;
    profSince = millis();
    Serial.printf("Continuous sweep between %.1f and %.1f cm at %.2f cm/s\n",
                  p.targetCm, p.fastEndCm, sweepSpeed);
    return true;
  }

  profCm = p.fastEndCm;
  float speed = applySpeedCmPerSec(p.fastCmS);
  stepper.moveTo(cmToMicrosteps(p.fastEndCm));
  profState = PS_FAST;
  profSince = millis();
  Serial.printf("Profile: fast sweep to %.1f cm at %.2f cm/s, then %.1f cm steps to %.1f cm, %lu ms dwell\n",
                p.fastEndCm, speed, p.stepCm, p.targetCm, (unsigned long)p.dwellMs);
  return true;
}

void profileAbort() { profState = PS_IDLE; }

void railHardStop(const char *reason) {
  profileAbort();
  if (stopping && stepper.isRunning()) return;     // already decelerating: don't repeat
  stepper.stop();                                  // decelerates to a halt and holds there
  stopping = true;
  strncpy(stopReasonBuf, reason, sizeof(stopReasonBuf) - 1);
  stopReasonBuf[sizeof(stopReasonBuf) - 1] = '\0';
  Serial.printf("STOP: %s\n", reason);
}

bool profilePause(const char *reason) {
  if (!profileActive()) return false;         // nothing running, or already held
  heldFrom = profState;
  heldAt = millis();
  profState = PS_HELD;                        // set first: profileTick must not read the halt as "leg finished"
  stepper.stop();                             // decelerates to a halt and holds there
  stopping = true;
  strncpy(stopReasonBuf, reason, sizeof(stopReasonBuf) - 1);
  stopReasonBuf[sizeof(stopReasonBuf) - 1] = '\0';
  Serial.printf("HOLD: %s (profile kept, leg %d)\n", reason, (int)heldFrom);
  return true;
}

bool profileResume() {
  if (profState != PS_HELD) return false;
  switch (heldFrom) {
    case PS_FAST:
      applySpeedCmPerSec(prof.fastCmS);
      stepper.moveTo(cmToMicrosteps(prof.fastEndCm));
      break;
    case PS_STEP:
      applySpeedCmPerSec(prof.slowCmS);
      stepper.moveTo(cmToMicrosteps(profCm));
      break;
    case PS_DWELL:
      profSince += millis() - heldAt;         // the time spent held does not count as dwell
      break;
    case PS_RETURN:
      applySpeedCmPerSec(0);
      stepper.moveTo(0);
      break;
    case PS_SWEEP:
      applySpeedCmPerSec(prof.fastCmS);
      stepper.moveTo(cmToMicrosteps(sweepTowardNear ? prof.targetCm : prof.fastEndCm));
      break;
    default:
      profState = PS_IDLE;
      return false;
  }
  profState = heldFrom;
  stopping = false;
  stopReasonBuf[0] = '\0';
  Serial.printf("RESUME: continuing leg %d at %.2f cm\n", (int)heldFrom, microstepsToCm(stepper.currentPosition()));
  return true;
}

const char *railStopReason() { return stopReasonBuf; }
void railClearStopReason() { stopReasonBuf[0] = '\0'; }

void profileTick() {
  if (stopping && !stepper.isRunning()) stopping = false;

  switch (profState) {
    case PS_IDLE:
    case PS_HELD:
      return;
    case PS_FAST:
    case PS_STEP:
      if (!stepper.isRunning()) {
        profState = PS_DWELL;
        profSince = millis();
      }
      break;
    case PS_DWELL:
      if (millis() - profSince >= prof.dwellMs) {
        if (profCm > prof.targetCm + 0.01f) {
          applySpeedCmPerSec(prof.slowCmS);
          profCm = max(profCm - prof.stepCm, prof.targetCm);
          stepper.moveTo(cmToMicrosteps(profCm));
          profState = PS_STEP;
          Serial.printf("Step to %.1f cm\n", profCm);
        } else {
          applySpeedCmPerSec(0);
          stepper.moveTo(0);
          profState = PS_RETURN;
          Serial.println("Target reached, returning home...");
        }
        profSince = millis();
      }
      break;
    case PS_RETURN:
      if (!stepper.isRunning()) {
        profState = PS_IDLE;
        profDone = true;
        Serial.println("Profile done.");
      }
      break;
    case PS_SWEEP:
      if (!stepper.isRunning()) {
        sweepTowardNear = !sweepTowardNear;
        stepper.moveTo(cmToMicrosteps(sweepTowardNear ? prof.targetCm : prof.fastEndCm));
      }
      break;
  }
}

#if STANDALONE_MODE
// Standalone: no network at all. After a start delay, run one profile from the config.
static bool saStarted = false;
static unsigned long saBootMs = 0;

void standaloneTick() {
  if (!saStarted && millis() - saBootMs >= STANDALONE_START_DELAY_MS) {
    Profile p = {(float)STANDALONE_SLOW_ZONE_START_CM, (float)STANDALONE_TARGET_CM, (float)STANDALONE_SLOW_STEP_CM,
                 (float)STANDALONE_FAST_CM_S, (float)STANDALONE_SLOW_CM_S, (uint32_t)STANDALONE_DWELL_MS};
    p.continuousSweep = false;
    if (!profileStart(p)) Serial.println("Standalone profile rejected: check the values in rail_config.h");
    saStarted = true;
  }
}

const char *standaloneTag() { return profileActive() ? profileStateName() : (saStarted ? "DONE" : "WAIT"); }
#endif

// ---------------------------------------------------------------------
// Serial telemetry: one line every SERIAL_TELEMETRY_MS while moving, plus a
// line when the carriage stops. Skipped if the TX buffer lacks room so it
// can never block (a blocked loop() would stall the stepper).
// ---------------------------------------------------------------------

#if SERIAL_TELEMETRY_MS > 0
void printTelemetry(const char *tag) {
  char line[120];
  long pos = stepper.currentPosition();
  long tgt = stepper.targetPosition();
  int n = snprintf(line, sizeof(line),
                   "[%7.1fs] %-7s pos=%6.2fcm (%ld st)  tgt=%6.2fcm  v=%+5.0f st/s (%4.2f cm/s)  %s\n",
                   millis() / 1000.0, tag,
                   microstepsToCm(pos), pos, microstepsToCm(tgt),
                   stepper.speed(), fabsf(stepper.speed()) / MICROSTEPS_PER_CM,
                   tgt > pos ? "IN " : (tgt < pos ? "OUT" : "---"));
  if (n > 0 && Serial.availableForWrite() >= n) Serial.write((const uint8_t *)line, n);
}

void telemetryTick(const char *tag) {
  static unsigned long lastMs = 0;
  static unsigned long lastIdleMs = 0;
  static bool wasMoving = false;
  bool moving = stepper.isRunning();
  unsigned long now = millis();
  if (moving && now - lastMs >= SERIAL_TELEMETRY_MS) {
    lastMs = now;
    printTelemetry(tag);
  } else if (!moving && wasMoving) {
    printTelemetry("STOPPED");
    lastIdleMs = now;
  } else if (!moving && now - lastIdleMs >= 2000) {
    // Idle heartbeat: a monitor attached late still sees the current state.
    lastIdleMs = now;
    printTelemetry(tag);
  }
  wasMoving = moving;
}
#else
void telemetryTick(const char *) {}
#endif

// ---------------------------------------------------------------------
// Setup / loop
// ---------------------------------------------------------------------

void setup() {
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, HIGH); // off
  pinMode(WIFI_SETUP_BTN_PIN, INPUT_PULLUP);

  Serial.begin(115200);
  delay(200);
  Serial.println("\nAccu-Vis Stepper Rail Controller booting...");

  // Microstep select: MS1=MS2=MS3=HIGH -> 1/16 microstepping
  pinMode(MS1_PIN, OUTPUT);
  pinMode(MS2_PIN, OUTPUT);
  pinMode(MS3_PIN, OUTPUT);
  digitalWrite(MS1_PIN, HIGH);
  digitalWrite(MS2_PIN, HIGH);
  digitalWrite(MS3_PIN, HIGH);

  stepper.setEnablePin(ENABLE_PIN);
  stepper.setPinsInverted(DIR_INVERT, false, true); // ENABLE is active-LOW
  stepper.enableOutputs();
  stepper.setMaxSpeed(STEPPER_MAX_SPEED);
  stepper.setAcceleration(STEPPER_ACCEL);

#if STANDALONE_MODE
  // Treat the power-up position as the 40cm home; no WiFi / server at all.
  stepper.setCurrentPosition(0);
  calibrated = true;
  saBootMs = millis();
  Serial.print("STANDALONE mode: assuming carriage is at ");
  Serial.print(RAIL_HOME_CM, 1);
  Serial.println("cm home. Starting in 5 seconds...");
#else
  wifiStoreResolve(activeNetCfg, STA_SSID, STA_PASSWORD, RAIL_ID, RAIL_SECRET);
  bool forceAp = activeNetCfg.forceApOnce || (digitalRead(WIFI_SETUP_BTN_PIN) == LOW);
  if (activeNetCfg.forceApOnce) {
    wifiStoreSetForceApOnce(false); // one-shot: next reboot tries WiFi again
  }

#if RAIL_MODE_CLOUD
  if (forceAp) {
    Serial.println("Setup/AP mode requested -- starting AccuVis-Rail AP + WiFi Setup.");
    startLocalApMode(false);
  } else {
    cloudModeActive = cloudBegin(activeNetCfg.ssid, activeNetCfg.password,
                                 activeNetCfg.railId, activeNetCfg.railSecret);
    if (!cloudModeActive) {
      startLocalApMode(false);
    }
  }
#else
  (void)forceAp;
  startLocalApMode(true);
#endif
#endif
}

void loop() {
#if STANDALONE_MODE
  standaloneTick();
#else
  if (cloudModeActive) {
    cloudTick();
    setupButtonTick();
  } else if (localApModeActive) {
    if (dnsServer) dnsServer->processNextRequest();
    if (httpServer) httpServer->handleClient();
    if (httpsServer) httpsServer->handleClient();
    if (mdnsActive) MDNS.update();
    // Slow blink (1s on / 1s off) indicates AccuVis-Rail AP / Setup / Offline mode.
    digitalWrite(LED_BUILTIN, ((millis() / 1000) % 2 == 0) ? LOW : HIGH);
    if (pendingRebootAt != 0 && (long)(millis() - pendingRebootAt) >= 0) {
      ESP.restart();
    }
  }
#endif
  profileTick();
  stepper.run(); // must be called as often as possible for smooth, non-blocking motion
#if STANDALONE_MODE
  telemetryTick(standaloneTag());
#else
  telemetryTick(profileActive() ? profileStateName() : (localApModeActive ? "AP" : "MOVE"));
#endif
}
