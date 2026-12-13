#include <ArduinoOTA.h>
#include <WiFi.h>
#include <esp_task_wdt.h>
#include <esp_system.h>
#include <sys/socket.h>
#include <errno.h>
#include <WebServer.h>
#include "M5UnitENV.h"
#include "secrets.h"

SHT3X sht3x;
QMP6988 qmp;
WebServer server(80);

float temperature = NAN, humidity = NAN, pressure = NAN, altitude = NAN;
float tempMin = NAN, tempMax = NAN;
float humMin = NAN, humMax = NAN;
float pressMin = NAN, pressMax = NAN;
float altMin = NAN, altMax = NAN;

const uint32_t SENSOR_INTERVAL = 10UL * 1000UL;
const uint32_t HISTORY_INTERVAL = 60UL * 1000UL;
const uint32_t STATS_INTERVAL = 24UL * 60UL * 60UL * 1000UL;
const uint32_t WIFI_RETRY_INTERVAL = 60UL * 1000UL;          // nudge reconnect if auto-reconnect stalls
const uint32_t WIFI_RESTART_TIMEOUT = 10UL * 60UL * 1000UL;  // reboot if offline this long
const uint32_t WATCHDOG_TIMEOUT_MS = 30UL * 1000UL;          // reset if loop() is stuck this long
const uint32_t HISTORY_RESPONSE_TIMEOUT = 5000;
const uint8_t SENSOR_FAILURE_LIMIT = 3;
const uint8_t SENSOR_RECOVERY_LIMIT = 3;
const uint32_t DIAGNOSTIC_INTERVAL = 5UL * 60UL * 1000UL;

uint32_t lastSensorUpdate = 0;
uint32_t lastHistoryUpdate = 0;
uint32_t lastWiFiRetry = 0;
uint32_t wifiLostAt = 0;          // 0 = connected
volatile bool wifiGotIP = false;  // set by the Wi-Fi event task, handled in loop()
uint32_t lastDiagnostic = 0;
uint32_t statsStart = 0;
uint8_t shtFailures = 0, qmpFailures = 0;
uint8_t shtRecoveries = 0, qmpRecoveries = 0;

// One sample per minute for 24 hours. The four arrays use about 23 KB total.
const int HISTORY_SIZE = 1440;
float tempHistory[HISTORY_SIZE];
float humHistory[HISTORY_SIZE];
float pressHistory[HISTORY_SIZE];  // hPa
float altHistory[HISTORY_SIZE];
int historyIndex = 0;
int historyCount = 0;

void resetStats() {
  tempMin = tempMax = NAN;
  humMin = humMax = NAN;
  pressMin = pressMax = NAN;
  altMin = altMax = NAN;
  statsStart = millis();
}

void updateRange(float value, float& minimum, float& maximum) {
  if (isnan(value)) return;
  if (isnan(minimum) || value < minimum) minimum = value;
  if (isnan(maximum) || value > maximum) maximum = value;
}

void updateStats() {
  updateRange(temperature, tempMin, tempMax);
  updateRange(humidity, humMin, humMax);
  updateRange(pressure, pressMin, pressMax);
  updateRange(altitude, altMin, altMax);
}

void storeHistory() {
  if (isnan(temperature) || isnan(humidity) || isnan(pressure) || isnan(altitude)) return;
  tempHistory[historyIndex] = temperature;
  humHistory[historyIndex] = humidity;
  pressHistory[historyIndex] = pressure / 100.0f;
  altHistory[historyIndex] = altitude;
  historyIndex = (historyIndex + 1) % HISTORY_SIZE;
  if (historyCount < HISTORY_SIZE) historyCount++;
}

void numberToText(float value, char* buffer, size_t bufferSize) {
  if (!isfinite(value)) {
    snprintf(buffer, bufferSize, "null");
  } else {
    snprintf(buffer, bufferSize, "%.2f", value);
  }
}

// Sends about 1 KB per write instead of one write for every number and comma.
// This retains low RAM use while making /api/history much faster.
class JsonChunkWriter {
 public:
  JsonChunkWriter() : used(0), started(millis()), client(server.client()), failed(false) {}

  void append(const char* text) {
    append(text, strlen(text));
  }

  void append(char character) {
    if (used == sizeof(buffer)) flush();
    if (!failed) buffer[used++] = character;
  }

  void appendNumber(float value) {
    char number[24];
    numberToText(value, number, sizeof(number));
    append(number);
  }

  void writeHistoryArray(const float* values) {
    for (int i = 0; i < historyCount && !failed; ++i) {
      const int index = (historyIndex - historyCount + i + HISTORY_SIZE) % HISTORY_SIZE;
      if (i) append(',');
      appendNumber(values[index]);
    }
  }

  void flush() {
    if (used == 0) return;
    size_t sent = 0;
    // NetworkClient::write can retry beyond its socket timeout. Use nonblocking
    // sends here so the deadline covers the entire response, not each chunk.
    while (sent < used && !failed) {
      if (millis() - started >= HISTORY_RESPONSE_TIMEOUT || !client.connected()) {
        failed = true;
        break;
      }
      int n = ::send(client.fd(), buffer + sent, used - sent, MSG_DONTWAIT);
      if (n > 0) sent += n;
      else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) delay(1);
      else failed = true;
    }
    used = 0;
    if (failed) client.stop();
    // No watchdog feeding here: the whole handler has a five-second budget.
  }

 private:
  char buffer[1024];
  size_t used;
  uint32_t started;
  WiFiClient client;
  bool failed;

  void append(const char* text, size_t length) {
    while (length > 0 && !failed) {
      const size_t available = sizeof(buffer) - used;
      const size_t copyLength = length < available ? length : available;
      memcpy(buffer + used, text, copyLength);
      used += copyLength;
      text += copyLength;
      length -= copyLength;
      if (used == sizeof(buffer)) flush();
    }
  }
};

void handleHistory() {
  JsonChunkWriter writer;
  // Close-delimited HTTP avoids WebServer's potentially blocking chunk writes.
  writer.append("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                "Connection: close\r\nCache-Control: no-store\r\n\r\n");
  writer.append("{\"temperature\":[");
  writer.writeHistoryArray(tempHistory);
  writer.append("],\"humidity\":[");
  writer.writeHistoryArray(humHistory);
  writer.append("],\"pressure\":[");
  writer.writeHistoryArray(pressHistory);
  writer.append("],\"altitude\":[");
  writer.writeHistoryArray(altHistory);
  writer.append("]}");
  writer.flush();
  server.client().stop();  // EOF terminates the close-delimited response.
}

void handleReadings() {
  char json[512];
  char t[16], h[16], p[16], a[16], tmin[16], tmax[16], hmin[16], hmax[16];
  char pmin[16], pmax[16], amin[16], amax[16];
  numberToText(temperature, t, sizeof(t)); numberToText(humidity, h, sizeof(h));
  numberToText(pressure / 100.0f, p, sizeof(p)); numberToText(altitude, a, sizeof(a));
  numberToText(tempMin, tmin, sizeof(tmin)); numberToText(tempMax, tmax, sizeof(tmax));
  numberToText(humMin, hmin, sizeof(hmin)); numberToText(humMax, hmax, sizeof(hmax));
  numberToText(pressMin / 100.0f, pmin, sizeof(pmin)); numberToText(pressMax / 100.0f, pmax, sizeof(pmax));
  numberToText(altMin, amin, sizeof(amin)); numberToText(altMax, amax, sizeof(amax));
  snprintf(json, sizeof(json),
    "{\"temperature_c\":%s,\"humidity_rh\":%s,\"pressure_hpa\":%s,\"altitude_m\":%s,"
    "\"temperature_min\":%s,\"temperature_max\":%s,\"humidity_min\":%s,\"humidity_max\":%s,"
    "\"pressure_min\":%s,\"pressure_max\":%s,\"altitude_min\":%s,\"altitude_max\":%s}",
    t, h, p, a, tmin, tmax, hmin, hmax, pmin, pmax, amin, amax);
  server.send(200, "application/json", json);
}

const char PAGE[] PROGMEM = R"HTML(
<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>ENV III</title><style>
body{font-family:sans-serif;margin:2rem;color:#222}table{border-collapse:collapse;width:100%;max-width:700px}th,td{padding:.65rem 1rem;border-bottom:1px solid #ddd;text-align:right}th:first-child,td:first-child{text-align:left}.graph{width:100%;max-width:800px;margin-top:2rem}canvas{width:100%;height:220px;border:1px solid #ddd;display:block}
</style></head><body><h1>ENV III</h1><table><tr><th></th><th>Current</th><th>24h Min</th><th>24h Max</th></tr>
<tr><td>Temperature</td><td id="temp"></td><td id="tempMin"></td><td id="tempMax"></td></tr>
<tr><td>Humidity</td><td id="hum"></td><td id="humMin"></td><td id="humMax"></td></tr>
<tr><td>Pressure</td><td id="press"></td><td id="pressMin"></td><td id="pressMax"></td></tr>
<tr><td>Altitude</td><td id="alt"></td><td id="altMin"></td><td id="altMax"></td></tr></table>
<div class="graph"><h2>Temperature — up to 24h</h2><canvas id="temperatureGraph"></canvas></div>
<div class="graph"><h2>Humidity — up to 24h</h2><canvas id="humidityGraph"></canvas></div>
<div class="graph"><h2>Pressure — up to 24h</h2><canvas id="pressureGraph"></canvas></div>
<div class="graph"><h2>Altitude — up to 24h</h2><canvas id="altitudeGraph"></canvas></div>
<script>
const put=(id,v,u)=>document.getElementById(id).textContent=Number.isFinite(v)?v.toFixed(2)+' '+u:'--';
async function load(){try{const r=await fetch('/api/readings');const d=await r.json();put('temp',d.temperature_c,'°C');put('tempMin',d.temperature_min,'°C');put('tempMax',d.temperature_max,'°C');put('hum',d.humidity_rh,'%');put('humMin',d.humidity_min,'%');put('humMax',d.humidity_max,'%');put('press',d.pressure_hpa,'hPa');put('pressMin',d.pressure_min,'hPa');put('pressMax',d.pressure_max,'hPa');put('alt',d.altitude_m,'m');put('altMin',d.altitude_min,'m');put('altMax',d.altitude_max,'m');const h=await (await fetch('/api/history')).json();draw('temperatureGraph',h.temperature,'°C');draw('humidityGraph',h.humidity,'%');draw('pressureGraph',h.pressure,'hPa');draw('altitudeGraph',h.altitude,'m')}catch(e){console.log(e)}}
function draw(id,v,unit){const c=document.getElementById(id),x=c.getContext('2d'),r=c.getBoundingClientRect(),d=devicePixelRatio||1,w=r.width,h=r.height;c.width=w*d;c.height=h*d;x.setTransform(d,0,0,d,0,0);x.clearRect(0,0,w,h);if(!v.length){x.fillText('Waiting for data…',w/2,h/2);return}let lo=Math.min(...v),hi=Math.max(...v);if(lo===hi){lo--;hi++}const p=(hi-lo)*.08;lo-=p;hi+=p;const L=55,R=15,T=20,B=30,gw=w-L-R,gh=h-T-B;x.font='11px sans-serif';for(let i=0;i<=4;i++){const y=T+gh*i/4,val=hi-(hi-lo)*i/4;x.strokeStyle='#ddd';x.beginPath();x.moveTo(L,y);x.lineTo(w-R,y);x.stroke();x.fillStyle='#666';x.textAlign='right';x.fillText(val.toFixed(1),L-7,y+4)}x.textAlign='center';const spanMinutes=Math.max(0,v.length-1),ageLabel=m=>m===0?'latest':m<60?'-'+m+'m':'-'+Math.floor(m/60)+'h'+(m%60?' '+m%60+'m':'');x.fillText(ageLabel(spanMinutes),L,h-8);x.fillText(ageLabel(Math.round(spanMinutes/2)),L+gw/2,h-8);x.fillText('latest',w-R,h-8);x.strokeStyle='#333';x.lineWidth=1.5;x.beginPath();v.forEach((n,i)=>{const px=L+gw*i/Math.max(1,v.length-1),py=T+(hi-n)/(hi-lo)*gh;i?x.lineTo(px,py):x.moveTo(px,py)});x.stroke()}
load();setInterval(load,60000);
</script></body></html>
)HTML";

void handleRoot() {
  server.send_P(200, "text/html", PAGE);
}

void onWiFiEvent(arduino_event_id_t event) {
  // Runs in the Wi-Fi event task: only set a flag, do the work in loop().
  if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) wifiGotIP = true;
}

void restartNetworkServices() {
  // mDNS (env3.local) often stops answering after a reconnect.
  // Restarting ArduinoOTA also restarts mDNS.
  ArduinoOTA.end();
  ArduinoOTA.begin();
  Serial.printf("Wi-Fi connected, IP=%s\n", WiFi.localIP().toString().c_str());
}

void keepWiFiAlive() {
  if (wifiGotIP) {
    wifiGotIP = false;
    restartNetworkServices();
  }

  const uint32_t now = millis();
  if (WiFi.status() == WL_CONNECTED) {
    wifiLostAt = 0;
    return;
  }

  // Let the core's auto-reconnect work; don't disconnect()/begin() over it.
  if (wifiLostAt == 0) {
    wifiLostAt = now;
    lastWiFiRetry = now;
    Serial.println("Wi-Fi lost; waiting for auto-reconnect");
    return;
  }
  if (now - wifiLostAt >= WIFI_RESTART_TIMEOUT) {
    Serial.println("Wi-Fi offline too long; restarting");
    Serial.flush();
    ESP.restart();
  }
  if (now - lastWiFiRetry >= WIFI_RETRY_INTERVAL) {
    lastWiFiRetry = now;
    Serial.println("Wi-Fi still offline; calling reconnect");
    WiFi.reconnect();
  }
}

void startWatchdog() {
  esp_task_wdt_config_t config = {};
  config.timeout_ms = WATCHDOG_TIMEOUT_MS;
  config.idle_core_mask = 0;
  config.trigger_panic = true;
  // The core may already have started the task watchdog; reconfigure it, else start it.
  if (esp_task_wdt_reconfigure(&config) != ESP_OK) esp_task_wdt_init(&config);
  esp_task_wdt_add(NULL);  // watch the loop() task
}

void restartAfterSensorFailure(const char* message) {
  Serial.println(message);
  Serial.println("Restarting in 10 s");
  Serial.flush();
  delay(10000);
  ESP.restart();
}

// Require an ACK and the complete register payload; the installed ENV library
// accepts partial reads and QMP6988::update() always returns true.
bool readQmpRegisters(uint8_t reg, uint8_t* data, uint8_t count) {
  Wire.beginTransmission(QMP6988_SLAVE_ADDRESS_L);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)QMP6988_SLAVE_ADDRESS_L, count) != count) {
    while (Wire.available()) Wire.read();
    return false;
  }
  for (uint8_t i = 0; i < count; ++i) data[i] = Wire.read();
  return true;
}

bool qmpCommunicationOK() {
  uint8_t id, raw[6];
  return readQmpRegisters(QMP6988_CHIP_ID_REG, &id, 1) && id == QMP6988_CHIP_ID &&
         readQmpRegisters(QMP6988_PRESSURE_MSB_REG, raw, sizeof(raw));
}

void updateSensors() {
  bool shtOK = sht3x.update() && isfinite(sht3x.cTemp) && isfinite(sht3x.humidity) &&
               sht3x.cTemp >= -40 && sht3x.cTemp <= 125 &&
               sht3x.humidity >= 0 && sht3x.humidity <= 100;
  bool qmpOK = qmpCommunicationOK() && qmp.update() && qmpCommunicationOK() &&
               isfinite(qmp.pressure) && qmp.pressure >= 30000 && qmp.pressure <= 110000 &&
               isfinite(qmp.cTemp) && qmp.cTemp >= -40 && qmp.cTemp <= 85 &&
               isfinite(qmp.altitude);
  // Invalidate immediately: never publish the last good value as a new sample.
  temperature = shtOK ? sht3x.cTemp : NAN;
  humidity = shtOK ? sht3x.humidity : NAN;
  pressure = qmpOK ? qmp.pressure : NAN;
  altitude = qmpOK ? qmp.altitude : NAN;
  if (shtOK) { shtFailures = 0; shtRecoveries = 0; }
  else ++shtFailures;
  if (qmpOK) { qmpFailures = 0; qmpRecoveries = 0; }
  else ++qmpFailures;

  if (shtFailures < SENSOR_FAILURE_LIMIT && qmpFailures < SENSOR_FAILURE_LIMIT) return;
  if ((shtFailures >= SENSOR_FAILURE_LIMIT && shtRecoveries >= SENSOR_RECOVERY_LIMIT) ||
      (qmpFailures >= SENSOR_FAILURE_LIMIT && qmpRecoveries >= SENSOR_RECOVERY_LIMIT)) {
    restartAfterSensorFailure("Sensor recovery exhausted");
    return;
  }
  // Each begin() restarts the shared Wire bus. Only reset the failing sensor;
  // a successful begin alone does not clear its recovery count.
  if (shtFailures >= SENSOR_FAILURE_LIMIT) {
    ++shtRecoveries;
    shtFailures = 0;
    Serial.printf("SHT3X recovery attempt %u\n", shtRecoveries);
    sht3x.begin(&Wire, SHT3X_I2C_ADDR, 2, 1, 400000U);
    Wire.setTimeOut(50);
  }
  if (qmpFailures >= SENSOR_FAILURE_LIMIT) {
    ++qmpRecoveries;
    qmpFailures = 0;
    Serial.printf("QMP6988 recovery attempt %u\n", qmpRecoveries);
    qmp.begin(&Wire, QMP6988_SLAVE_ADDRESS_L, 2, 1, 400000U);
    Wire.setTimeOut(50);
  }
}

void setup() {
  Serial.begin(115200);
  Serial.printf("Boot, reset reason=%d\n", (int)esp_reset_reason());
  Wire.begin(2, 1);

  if (!qmp.begin(&Wire, QMP6988_SLAVE_ADDRESS_L, 2, 1, 400000U)) {
    restartAfterSensorFailure("Couldn't find QMP6988");
  }
  if (!sht3x.begin(&Wire, SHT3X_I2C_ADDR, 2, 1, 400000U)) {
    restartAfterSensorFailure("Couldn't find SHT3X");
  }
  Wire.setTimeOut(50);  // ms; keep a stuck I2C read from hanging loop()

  WiFi.onEvent(onWiFiEvent);
  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  // OTA and mDNS are started by keepWiFiAlive() each time Wi-Fi gets an IP.
  ArduinoOTA.setHostname("env3");
  // An OTA upload blocks loop(), so stop watching it during the upload.
  ArduinoOTA.onStart([]() { esp_task_wdt_delete(NULL); });
  ArduinoOTA.onError([](ota_error_t) { esp_task_wdt_add(NULL); });

  server.on("/", handleRoot);
  server.on("/api/readings", handleReadings);
  server.on("/api/history", handleHistory);
  server.begin();

  resetStats();
  lastHistoryUpdate = millis();
  startWatchdog();
  Serial.println("Webserver ready!!!");
}

void loop() {
  esp_task_wdt_reset();
  keepWiFiAlive();
  server.handleClient();
  ArduinoOTA.handle();

  const uint32_t now = millis();
  if (now - lastSensorUpdate >= SENSOR_INTERVAL) {
    lastSensorUpdate = now;
    updateSensors();
    updateStats();
  }
  if (now - lastHistoryUpdate >= HISTORY_INTERVAL) {
    lastHistoryUpdate = now;
    storeHistory();
  }
  if (now - statsStart >= STATS_INTERVAL) resetStats();
  if (now - lastDiagnostic >= DIAGNOSTIC_INTERVAL) {
    lastDiagnostic = now;
    Serial.printf("WiFi=%d heap=%u minHeap=%u samples=%d\n", WiFi.status(), ESP.getFreeHeap(), ESP.getMinFreeHeap(), historyCount);
  }
}
