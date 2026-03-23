#include <Arduino.h>
#include <math.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <DNSServer.h>
#include <HTTPClient.h>

// --- Pin Definitions ---
#define TEMP_PIN_1 32          // Temperature sensor 1
#define TEMP_PIN_2 39          // Temperature sensor 2
#define PRESSURE_PIN 36        // Analog pin (pressure sensor)

// --- Temperature Constants (Steinhart-Hart) ---
#define COEFF_A 0.00168491856
#define COEFF_B 0.000147513174
#define COEFF_C 0.000000349429229
#define SERIES_RESISTOR 10000.0
#define V_REF 3.3
// Linear correction from two calibration points:
//   Display 3C = Actual 0C,  Display 84.1C = Actual 80C (boiling water)
#define CAL_SLOPE  1.0876
#define CAL_OFFSET -7.125
#define TEMP_SAMPLES 10

// --- Pressure Constants (1/8 NPT 150PSI Transducer) ---
const float supplyVoltage = 3.3;       // 3.3V supply (ratiometric sensor)
const float sensorMinVoltage = supplyVoltage * 0.10;  // 0 PSI (0.33V)
const float sensorMaxVoltage = supplyVoltage * 0.90;  // 150 PSI (2.97V)
const float pressureMax = 10.3421;     // Full scale pressure (bar) — 150 PSI = 10.3421 bar
const int pressureSamples = 100;
// No voltage divider needed — 3.3V supply keeps output within ESP32 ADC range
const float voltageDividerMultiplier = 1.0;

// --- WiFi / Web Server Globals ---
WebServer server(80);
DNSServer dnsServer;
Preferences preferences;

String savedSSID;
String savedPassword;
bool portalMode = false;
bool connectingAfterPortal = false;
unsigned long connectStartTime = 0;
const unsigned long WIFI_TIMEOUT = 300000;  // 5 minutes
const char* AP_SSID = "ESP32-PressureTemp";
const byte DNS_PORT = 53;

// --- Settings (persisted in NVS) ---
String webhookUrl;
String location;
String temp1Name, temp2Name, pressName;
float temp1Lo, temp1Hi, temp2Lo, temp2Hi, pressLo, pressHi;
int cooldownMin;
unsigned long lastAlertTime[3] = {0, 0, 0};

// --- Temperature Functions ---

float readAveragedMilliVolts(int pin, int samples) {
  long sum = 0;
  for (int i = 0; i < samples; ++i) {
    sum += analogReadMilliVolts(pin);
    delay(10);
  }
  return (float)sum / samples;
}

float readTemperatureC(int pin) {
  float mV = readAveragedMilliVolts(pin, TEMP_SAMPLES);
  float voltage = mV / 1000.0;

  if (voltage <= 0.01 || voltage >= V_REF - 0.01) {
    return NAN;
  }

  float resistance = (V_REF * SERIES_RESISTOR / voltage) - SERIES_RESISTOR;
  float lnR = log(resistance);
  float invT = COEFF_A + (COEFF_B * lnR) + (COEFF_C * pow(lnR, 3));
  float rawTempC = (1.0 / invT) - 273.15;
  return (CAL_SLOPE * rawTempC) + CAL_OFFSET;
}

// --- Pressure Functions ---

float readAveragedVoltage() {
  float mV = readAveragedMilliVolts(PRESSURE_PIN, pressureSamples);
  float pinVoltage = mV / 1000.0;                        // Calibrated voltage from ESP32
  return pinVoltage * voltageDividerMultiplier;           // Scale back to actual sensor voltage
}

float mapVoltageToPressure(float voltage) {
  // Linear: 0.5V = 0 PSI, 4.5V = 150 PSI
  return (voltage - sensorMinVoltage) / (sensorMaxVoltage - sensorMinVoltage) * pressureMax;
}

// --- WiFi Credential Functions ---

void loadCredentials() {
  savedSSID = preferences.getString("ssid", "");
  savedPassword = preferences.getString("password", "");
}

void saveCredentials(const String& ssid, const String& password) {
  preferences.putString("ssid", ssid);
  preferences.putString("password", password);
  savedSSID = ssid;
  savedPassword = password;
}

void loadSettings() {
  webhookUrl = preferences.getString("webhookUrl", "");
  location = preferences.getString("location", "");
  temp1Name = preferences.getString("temp1Name", "Temperature 1");
  temp2Name = preferences.getString("temp2Name", "Temperature 2");
  pressName = preferences.getString("pressName", "Pressure");
  temp1Lo = preferences.getFloat("temp1Lo", 0.0);
  temp1Hi = preferences.getFloat("temp1Hi", 0.0);
  temp2Lo = preferences.getFloat("temp2Lo", 0.0);
  temp2Hi = preferences.getFloat("temp2Hi", 0.0);
  pressLo = preferences.getFloat("pressLo", 0.0);
  pressHi = preferences.getFloat("pressHi", 0.0);
  cooldownMin = preferences.getInt("cooldownMin", 5);
}

void saveSettings() {
  preferences.putString("webhookUrl", webhookUrl);
  preferences.putString("location", location);
  preferences.putString("temp1Name", temp1Name);
  preferences.putString("temp2Name", temp2Name);
  preferences.putString("pressName", pressName);
  preferences.putFloat("temp1Lo", temp1Lo);
  preferences.putFloat("temp1Hi", temp1Hi);
  preferences.putFloat("temp2Lo", temp2Lo);
  preferences.putFloat("temp2Hi", temp2Hi);
  preferences.putFloat("pressLo", pressLo);
  preferences.putFloat("pressHi", pressHi);
  preferences.putInt("cooldownMin", cooldownMin);
}

bool tryConnect() {
  if (savedSSID.isEmpty()) return false;

  Serial.print("Connecting to WiFi: ");
  Serial.println(savedSSID);

  WiFi.mode(WIFI_STA);
  WiFi.begin(savedSSID.c_str(), savedPassword.c_str());

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Connected! IP: ");
    Serial.println(WiFi.localIP());
    return true;
  }

  Serial.println("Connection failed.");
  return false;
}

void startAP() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID);
  delay(100);

  dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());

  Serial.print("Starting AP: ");
  Serial.println(AP_SSID);
  Serial.print("Portal IP: ");
  Serial.println(WiFi.softAPIP());

  portalMode = true;
  connectingAfterPortal = false;
}

// --- HTML Page Builders ---

String buildPortalPage() {
  int n = WiFi.scanNetworks();
  String page = R"rawliteral(
<!DOCTYPE html><html><head>
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>ESP32 WiFi Setup</title>
<style>
  body { font-family: Arial, sans-serif; max-width: 420px; margin: 40px auto; padding: 0 20px; background: #f4f4f4; }
  h2 { color: #333; }
  select, input, button { width: 100%; padding: 12px; margin: 8px 0; box-sizing: border-box; font-size: 16px; border: 1px solid #ccc; border-radius: 4px; }
  button { background: #2196F3; color: white; border: none; cursor: pointer; }
  button:hover { background: #1976D2; }
  .signal { color: #888; font-size: 13px; }
</style>
</head><body>
<h2>WiFi Configuration</h2>
<form action="/save" method="POST">
<label>Network:</label>
<select name="ssid">
)rawliteral";

  if (n <= 0) {
    page += "<option value=''>No networks found</option>";
  } else {
    for (int i = 0; i < n; i++) {
      String ssid = WiFi.SSID(i);
      int rssi = WiFi.RSSI(i);
      String enc = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN) ? "" : " 🔒";
      page += "<option value='" + ssid + "'>" + ssid + " (" + String(rssi) + " dBm)" + enc + "</option>";
    }
  }

  page += R"rawliteral(
</select>
<label>Password:</label>
<input type="password" name="password" placeholder="Enter WiFi password">
<button type="submit">Connect</button>
</form>
</body></html>
)rawliteral";

  return page;
}

String buildStatusPage(bool success, const String& message) {
  String page = R"rawliteral(
<!DOCTYPE html><html><head>
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Connection Status</title>
<style>
  body { font-family: Arial, sans-serif; max-width: 420px; margin: 40px auto; padding: 0 20px; background: #f4f4f4; text-align: center; }
  .msg { padding: 20px; border-radius: 8px; margin: 20px 0; font-size: 18px; }
  .ok { background: #C8E6C9; color: #2E7D32; }
  .err { background: #FFCDD2; color: #C62828; }
  a { color: #2196F3; text-decoration: none; font-size: 16px; }
</style>
</head><body>
)rawliteral";

  if (success) {
    page += "<div class='msg ok'>" + message + "</div>";
  } else {
    page += "<div class='msg err'>" + message + "</div>";
    page += "<a href='/'>Try again</a>";
  }

  page += "</body></html>";
  return page;
}

String buildDashboardPage() {
  String page = R"rawliteral(
<!DOCTYPE html><html><head>
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>ESP32 Sensor Dashboard</title>
<style>
  body { font-family: Arial, sans-serif; max-width: 600px; margin: 0 auto; padding: 20px; background: #f4f4f4; }
  h1 { text-align: center; color: #333; margin-bottom: 30px; }
  .cards { display: flex; flex-wrap: wrap; gap: 16px; justify-content: center; }
  .card { background: white; border-radius: 12px; padding: 24px; min-width: 160px; flex: 1; text-align: center;
          box-shadow: 0 2px 8px rgba(0,0,0,0.1); border: 3px solid transparent; }
  .card .label { font-size: 14px; color: #888; text-transform: uppercase; letter-spacing: 1px; }
  .card .value { font-size: 42px; font-weight: bold; margin: 12px 0 4px; }
  .card .unit { font-size: 16px; color: #666; }
  .temp1 .value { color: #E53935; }
  .temp2 .value { color: #FB8C00; }
  .pressure .value { color: #1E88E5; }
  .voltage .value { color: #43A047; font-size: 28px; }
  .card.in-range { border-color: #4CAF50; }
  .card.out-of-range { border-color: #F44336; }
  .status { text-align: center; margin-top: 20px; font-size: 12px; color: #aaa; }
  .footer { text-align: center; margin-top: 16px; }
  .footer a { color: #2196F3; text-decoration: none; font-size: 14px; margin: 0 10px; }
</style>
</head><body>
<h1>Sensor Dashboard</h1>
<div class="cards">
  <div class="card temp1" id="card-t1">
    <div class="label" id="label-t1">)rawliteral";

  page += temp1Name;
  page += R"rawliteral(</div>
    <div class="value" id="t1">--</div>
    <div class="unit">&deg;C</div>
  </div>
  <div class="card temp2" id="card-t2">
    <div class="label" id="label-t2">)rawliteral";

  page += temp2Name;
  page += R"rawliteral(</div>
    <div class="value" id="t2">--</div>
    <div class="unit">&deg;C</div>
  </div>
  <div class="card pressure" id="card-p">
    <div class="label" id="label-p">)rawliteral";

  page += pressName;
  page += R"rawliteral(</div>
    <div class="value" id="p">--</div>
    <div class="unit">bar</div>
  </div>
  <div class="card voltage">
    <div class="label">Sensor Voltage</div>
    <div class="value" id="v">--</div>
    <div class="unit">V</div>
  </div>
</div>
<div class="status" id="status">Updating...</div>
<div class="footer"><a href="/settings">Settings</a> | <a href="/reset">Reset WiFi Settings</a></div>
<script>
function checkRange(cardId, value, lo, hi) {
  var card = document.getElementById(cardId);
  if (lo === 0 && hi === 0) { card.className = card.className.replace(/ in-range| out-of-range/g, ''); return; }
  if (value === null) { card.className = card.className.replace(/ in-range| out-of-range/g, ''); return; }
  if (value < lo || value > hi) {
    card.className = card.className.replace(/ in-range| out-of-range/g, '') + ' out-of-range';
  } else {
    card.className = card.className.replace(/ in-range| out-of-range/g, '') + ' in-range';
  }
}
function update() {
  fetch('/data').then(function(r){ return r.json(); }).then(function(d) {
    document.getElementById('t1').textContent = d.temp1 !== null ? d.temp1.toFixed(1) : '--';
    document.getElementById('t2').textContent = d.temp2 !== null ? d.temp2.toFixed(1) : '--';
    document.getElementById('p').textContent = d.pressure !== null ? d.pressure.toFixed(2) : '--';
    document.getElementById('v').textContent = d.voltage !== null ? d.voltage.toFixed(3) : '--';
    checkRange('card-t1', d.temp1, d.temp1Lo, d.temp1Hi);
    checkRange('card-t2', d.temp2, d.temp2Lo, d.temp2Hi);
    checkRange('card-p', d.pressure, d.pressLo, d.pressHi);
    document.getElementById('status').textContent = 'Last updated: ' + new Date().toLocaleTimeString();
  }).catch(function() {
    document.getElementById('status').textContent = 'Connection lost...';
  });
}
update();
setInterval(update, 2000);
</script>
</body></html>
)rawliteral";

  return page;
}

// --- HTTP Handlers ---
// All routes registered once; handlers dispatch based on portalMode.

void handleRoot() {
  if (portalMode) {
    server.send(200, "text/html", buildPortalPage());
  } else {
    server.send(200, "text/html", buildDashboardPage());
  }
}

void handleSave() {
  if (!portalMode) { server.send(404, "text/plain", "Not found"); return; }

  String ssid = server.arg("ssid");
  String password = server.arg("password");

  if (ssid.isEmpty()) {
    server.send(200, "text/html", buildStatusPage(false, "No SSID selected."));
    return;
  }

  saveCredentials(ssid, password);
  Serial.print("Saved credentials for: ");
  Serial.println(ssid);

  // Try connecting in background — portal stays up during attempt
  WiFi.mode(WIFI_AP_STA);
  WiFi.begin(ssid.c_str(), password.c_str());
  connectingAfterPortal = true;
  connectStartTime = millis();

  server.send(200, "text/html", buildStatusPage(true,
    "Connecting to <b>" + ssid + "</b>...<br>Check status at <a href='/status'>/status</a> in a few seconds."));
}

void handleStatus() {
  if (WiFi.status() == WL_CONNECTED) {
    String ip = WiFi.localIP().toString();
    server.send(200, "text/html", buildStatusPage(true,
      "Connected!<br>Dashboard: <b>http://" + ip + "</b>"));
  } else if (connectingAfterPortal) {
    server.send(200, "text/html", buildStatusPage(false,
      "Still connecting... <a href='/status'>Refresh</a>"));
  } else {
    server.send(200, "text/html", buildStatusPage(false,
      "Not connected. <a href='/'>Configure WiFi</a>"));
  }
}

void handleData() {
  if (portalMode) { server.send(404, "text/plain", "Not found"); return; }

  float temp1 = readTemperatureC(TEMP_PIN_1);
  float temp2 = readTemperatureC(TEMP_PIN_2);
  float voltage = readAveragedVoltage();
  float pressure = mapVoltageToPressure(voltage);

  bool validV = (voltage >= sensorMinVoltage - 0.05 && voltage <= sensorMaxVoltage);

  String json = "{";
  json += "\"temp1\":" + (isnan(temp1) ? String("null") : String(temp1, 1)) + ",";
  json += "\"temp2\":" + (isnan(temp2) ? String("null") : String(temp2, 1)) + ",";
  json += "\"pressure\":" + (validV ? String(pressure, 2) : String("null")) + ",";
  json += "\"voltage\":" + String(voltage, 3) + ",";
  json += "\"temp1Lo\":" + String(temp1Lo, 1) + ",";
  json += "\"temp1Hi\":" + String(temp1Hi, 1) + ",";
  json += "\"temp2Lo\":" + String(temp2Lo, 1) + ",";
  json += "\"temp2Hi\":" + String(temp2Hi, 1) + ",";
  json += "\"pressLo\":" + String(pressLo, 1) + ",";
  json += "\"pressHi\":" + String(pressHi, 1);
  json += "}";

  server.send(200, "application/json", json);
}

void handleReset() {
  preferences.remove("ssid");
  preferences.remove("password");
  savedSSID = "";
  savedPassword = "";

  server.send(200, "text/html",
    "<html><body style='font-family:Arial;text-align:center;padding:40px;'>"
    "<h2>WiFi settings cleared.</h2><p>Restarting in AP mode...</p></body></html>");

  delay(2000);
  ESP.restart();
}

void handleSettingsGet() {
  String page = R"rawliteral(
<!DOCTYPE html><html><head>
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Settings</title>
<style>
  body { font-family: Arial, sans-serif; max-width: 500px; margin: 40px auto; padding: 0 20px; background: #f4f4f4; }
  h2 { color: #333; }
  label { display: block; margin-top: 12px; font-weight: bold; font-size: 14px; color: #555; }
  input, select { width: 100%; padding: 10px; margin: 4px 0 8px; box-sizing: border-box; font-size: 15px; border: 1px solid #ccc; border-radius: 4px; }
  .row { display: flex; gap: 8px; }
  .row > div { flex: 1; }
  button { width: 100%; padding: 14px; margin-top: 16px; background: #2196F3; color: white; border: none; border-radius: 4px; font-size: 16px; cursor: pointer; }
  button:hover { background: #1976D2; }
  .back { text-align: center; margin-top: 12px; }
  .back a { color: #2196F3; text-decoration: none; font-size: 14px; }
  .success { background: #C8E6C9; color: #2E7D32; padding: 12px; border-radius: 6px; text-align: center; margin-bottom: 12px; }
  h3 { margin-top: 20px; margin-bottom: 4px; color: #333; font-size: 15px; border-bottom: 1px solid #ddd; padding-bottom: 4px; }
</style>
</head><body>
<h2>Settings</h2>
)rawliteral";

  if (server.hasArg("saved")) {
    page += "<div class='success'>Settings saved successfully.</div>";
  }

  page += "<form method='POST' action='/settings'>";
  page += "<label>Webhook URL</label>";
  page += "<input type='text' name='webhookUrl' placeholder='https://example.com/webhook' value='" + webhookUrl + "'>";
  page += "<label>Location</label>";
  page += "<input type='text' name='location' placeholder='Building A' value='" + location + "'>";

  page += "<label>Alert Cooldown</label>";
  page += "<select name='cooldownMin'>";
  int opts[] = {1, 5, 10, 15, 30, 60};
  for (int i = 0; i < 6; i++) {
    page += "<option value='" + String(opts[i]) + "'";
    if (cooldownMin == opts[i]) page += " selected";
    page += ">" + String(opts[i]) + " min</option>";
  }
  page += "</select>";

  page += "<h3>" + temp1Name + "</h3>";
  page += "<div class='row'><div><label>Name</label><input type='text' name='temp1Name' value='" + temp1Name + "'></div></div>";
  page += "<div class='row'><div><label>Low</label><input type='number' step='0.1' name='temp1Lo' value='" + String(temp1Lo, 1) + "'></div>";
  page += "<div><label>High</label><input type='number' step='0.1' name='temp1Hi' value='" + String(temp1Hi, 1) + "'></div></div>";

  page += "<h3>" + temp2Name + "</h3>";
  page += "<div class='row'><div><label>Name</label><input type='text' name='temp2Name' value='" + temp2Name + "'></div></div>";
  page += "<div class='row'><div><label>Low</label><input type='number' step='0.1' name='temp2Lo' value='" + String(temp2Lo, 1) + "'></div>";
  page += "<div><label>High</label><input type='number' step='0.1' name='temp2Hi' value='" + String(temp2Hi, 1) + "'></div></div>";

  page += "<h3>" + pressName + "</h3>";
  page += "<div class='row'><div><label>Name</label><input type='text' name='pressName' value='" + pressName + "'></div></div>";
  page += "<div class='row'><div><label>Low</label><input type='number' step='0.1' name='pressLo' value='" + String(pressLo, 1) + "'></div>";
  page += "<div><label>High</label><input type='number' step='0.1' name='pressHi' value='" + String(pressHi, 1) + "'></div></div>";

  page += "<button type='submit'>Save</button>";
  page += "</form>";
  page += "<div class='back'><a href='/'>Back to Dashboard</a></div>";
  page += "</body></html>";

  server.send(200, "text/html", page);
}

void handleSettingsPost() {
  webhookUrl = server.arg("webhookUrl");
  location = server.arg("location");
  cooldownMin = server.arg("cooldownMin").toInt();
  temp1Name = server.arg("temp1Name");
  temp2Name = server.arg("temp2Name");
  pressName = server.arg("pressName");
  temp1Lo = server.arg("temp1Lo").toFloat();
  temp1Hi = server.arg("temp1Hi").toFloat();
  temp2Lo = server.arg("temp2Lo").toFloat();
  temp2Hi = server.arg("temp2Hi").toFloat();
  pressLo = server.arg("pressLo").toFloat();
  pressHi = server.arg("pressHi").toFloat();

  if (temp1Name.isEmpty()) temp1Name = "Temperature 1";
  if (temp2Name.isEmpty()) temp2Name = "Temperature 2";
  if (pressName.isEmpty()) pressName = "Pressure";

  saveSettings();
  Serial.println("Settings saved.");

  server.sendHeader("Location", "/settings?saved=1");
  server.send(303);
}

void sendWebhookAlert(const String& sensorName, float value, const String& unit, float lo, float hi, const String& status) {
  if (webhookUrl.isEmpty()) return;

  HTTPClient http;
  http.begin(webhookUrl);
  http.setTimeout(5000);
  http.addHeader("Content-Type", "application/json");

  String body = "{";
  body += "\"location\":\"" + location + "\",";
  body += "\"sensor\":\"" + sensorName + "\",";
  body += "\"value\":" + String(value, 2) + ",";
  body += "\"unit\":\"" + unit + "\",";
  body += "\"min\":" + String(lo, 1) + ",";
  body += "\"max\":" + String(hi, 1) + ",";
  body += "\"status\":\"" + status + "\"";
  body += "}";

  int code = http.POST(body);
  if (code > 0) {
    Serial.print("Webhook sent (");
    Serial.print(code);
    Serial.println(")");
  } else {
    Serial.print("Webhook failed: ");
    Serial.println(http.errorToString(code));
  }
  http.end();
}

void checkAlerts() {
  if (webhookUrl.isEmpty()) return;

  float values[3];
  values[0] = readTemperatureC(TEMP_PIN_1);
  values[1] = readTemperatureC(TEMP_PIN_2);
  float voltage = readAveragedVoltage();
  bool validV = (voltage >= sensorMinVoltage - 0.05 && voltage <= sensorMaxVoltage);
  values[2] = validV ? mapVoltageToPressure(voltage) : NAN;

  float lo[] = {temp1Lo, temp2Lo, pressLo};
  float hi[] = {temp1Hi, temp2Hi, pressHi};
  String names[] = {temp1Name, temp2Name, pressName};
  String units[] = {"\u00B0C", "\u00B0C", "bar"};

  unsigned long now = millis();
  unsigned long cooldownMs = (unsigned long)cooldownMin * 60000UL;

  for (int i = 0; i < 3; i++) {
    if (isnan(values[i])) continue;
    if (lo[i] == 0.0 && hi[i] == 0.0) continue;

    String status = "";
    if (values[i] < lo[i]) status = "below_range";
    else if (values[i] > hi[i]) status = "above_range";
    else continue;

    if (now - lastAlertTime[i] >= cooldownMs) {
      sendWebhookAlert(names[i], values[i], units[i], lo[i], hi[i], status);
      lastAlertTime[i] = now;
    }
  }
}

// Captive portal: redirect all unknown requests to the config page
void handleNotFound() {
  if (portalMode) {
    server.sendHeader("Location", "http://" + WiFi.softAPIP().toString(), true);
    server.send(302, "text/plain", "");
  } else {
    server.send(404, "text/plain", "Not found");
  }
}

// --- Mode Switching ---

void setupRoutes() {
  server.on("/", handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/status", handleStatus);
  server.on("/data", handleData);
  server.on("/reset", handleReset);
  server.on("/settings", HTTP_GET, handleSettingsGet);
  server.on("/settings", HTTP_POST, handleSettingsPost);
  server.onNotFound(handleNotFound);
}

void startDashboardMode() {
  portalMode = false;
  connectingAfterPortal = false;
  dnsServer.stop();

  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);

  Serial.println("Dashboard mode started.");
  Serial.print("Open http://");
  Serial.println(WiFi.localIP());
}

void startPortalMode() {
  startAP();
  connectStartTime = millis();
  Serial.println("Portal mode started.");
}

// --- Setup & Loop ---

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("Starting temperature & pressure sensor...");

  preferences.begin("wifi", false);
  loadCredentials();
  loadSettings();

  setupRoutes();

  if (!savedSSID.isEmpty() && tryConnect()) {
    // Connected with saved credentials — start dashboard
    server.begin();
    Serial.println("Dashboard mode started.");
    Serial.print("Open http://");
    Serial.println(WiFi.localIP());
  } else {
    // No credentials or connection failed — start captive portal
    startPortalMode();
    server.begin();
  }
}

void loop() {
  if (portalMode) {
    dnsServer.processNextRequest();
    server.handleClient();

    // If user submitted creds and we're trying to connect
    if (connectingAfterPortal) {
      if (WiFi.status() == WL_CONNECTED) {
        Serial.println("Connected after portal!");
        Serial.print("IP: ");
        Serial.println(WiFi.localIP());
        startDashboardMode();
        return;
      }
      // Timeout on STA attempt after portal submission
      if (millis() - connectStartTime > WIFI_TIMEOUT) {
        Serial.println("Connection attempt timed out.");
        connectingAfterPortal = false;
        WiFi.mode(WIFI_AP);
        WiFi.softAP(AP_SSID);
      }
    }
  } else {
    // Dashboard mode
    server.handleClient();

    // Check for WiFi disconnection
    if (WiFi.status() != WL_CONNECTED) {
      Serial.println("WiFi lost! Attempting reconnect...");
      unsigned long reconnectStart = millis();
      WiFi.reconnect();

      while (WiFi.status() != WL_CONNECTED && millis() - reconnectStart < WIFI_TIMEOUT) {
        delay(1000);
        Serial.print(".");
      }
      Serial.println();

      if (WiFi.status() == WL_CONNECTED) {
        Serial.println("Reconnected!");
        Serial.print("IP: ");
        Serial.println(WiFi.localIP());
      } else {
        Serial.println("Reconnect failed. Reverting to AP mode.");
        startPortalMode();
      }
    }
  }

  // --- Serial Debug Output ---
  static unsigned long lastPrint = 0;
  if (millis() - lastPrint >= 2000) {
    lastPrint = millis();

    float temp1 = readTemperatureC(TEMP_PIN_1);
    float temp2 = readTemperatureC(TEMP_PIN_2);
    float voltage = readAveragedVoltage();

    if (!isnan(temp1)) {
      Serial.print("Temp 1: ");
      Serial.print(temp1, 1);
      Serial.print(" C");
    } else {
      Serial.print("Temp 1: Invalid");
    }

    Serial.print("  |  ");

    if (!isnan(temp2)) {
      Serial.print("Temp 2: ");
      Serial.print(temp2, 1);
      Serial.print(" C");
    } else {
      Serial.print("Temp 2: Invalid");
    }

    Serial.print("  |  ");

    if (voltage < sensorMinVoltage - 0.05 || voltage > sensorMaxVoltage) {
      Serial.print("Pressure: Invalid (");
      Serial.print(voltage, 3);
      Serial.println(" V)");
    } else {
      float pressure = mapVoltageToPressure(voltage);
      Serial.print("Pressure: ");
      Serial.print(pressure, 2);
      Serial.print(" bar (");
      Serial.print(voltage, 3);
      Serial.println(" V)");
    }

    if (!portalMode) {
      checkAlerts();
    }
  }
}
