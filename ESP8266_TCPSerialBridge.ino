#include <ESP8266WiFi.h>
#include <EEPROM.h>
#include <ESP8266WebServer.h>

// Replace with your SSID and password
char ssid[32] = "";
char password[32] = "";
char apName[32] = "BrultechAP";
char apPassword[32] = "brultech";

// EEPROM memory addresses
const int eepromSize = 512;
const int ssidAddress = 0;
const int passwordAddress = 33;
const int isFirstRunAddress = 66;
const int tcpPortAddress = 68;
const int tcpIPAddress = 75;
const int tcpServerPortAddress = 100;
const byte isFirstRunValue = 0xAA;

// Serial buffer
const int MAX_DATA_LENGTH = 512;  // Set the maximum length of the data
char buffer[MAX_DATA_LENGTH];     // Declare the array to store the data
int dataLength = 0;               // Declare a variable to keep track of the length of the data

WiFiClient client;
WiFiClient clientTwo;

ESP8266WebServer server(80);

String tcpIp = "";
int tcpPort = 0;

int tcpServerPort = 8000;
WiFiServer ecmServer(5555);

// Persistent inbound bridge connection. Held across loop() iterations so the
// bridge is non-blocking and the web server keeps getting serviced.
WiFiClient ecmClient;
unsigned long ecmLastActivity = 0;

// WiFi supervision state. WiFi.begin() alone never recovers from a mid-run
// drop, so loop() polls the link and drives reconnects / a reboot backstop.
bool staConfigured = false;
unsigned long lastWifiCheck = 0;
unsigned long wifiDownSince = 0;
unsigned long lastConnectAttempt = 0;

// Tunables (milliseconds)
const unsigned long WIFI_CHECK_INTERVAL = 5000;      // how often to poll the link
const unsigned long WIFI_REBOOT_AFTER = 180000;      // reboot if STA down this long (3 min)
const unsigned long ECM_IDLE_TIMEOUT = 120000;       // drop a silent/half-open inbound client (2 min)
const unsigned long OUTBOUND_RETRY_INTERVAL = 15000; // backoff between outbound connect attempts

// Forward declarations (explicit so ordering never depends on Arduino's
// auto-prototype generation, which can stumble on Stream& parameters).
void superviseWifi();
bool serviceInboundBridge();
void serviceOutboundBridge(bool inboundActive);
size_t pumpBytes(Stream &src, Stream &dst);

void setup() {
  // Start EEPROM
  EEPROM.begin(eepromSize);

  // Start serial port
  Serial.begin(19200);
  Serial.flush();
  Serial.setTimeout(500);

  // Check if this is the first run
  byte isFirstRun = EEPROM.read(isFirstRunAddress);
  if (isFirstRun != isFirstRunValue) {
    for (int i = 0; i < eepromSize; i++) {
      EEPROM.write(i, 0);
    }
    EEPROM.write(isFirstRunAddress, isFirstRunValue);
    EEPROM.commit();
  }

  // Read settings from EEPROM
  EEPROM.get(ssidAddress, ssid);
  EEPROM.get(passwordAddress, password);

  for (int i = 0; i < 4; i++) {
    // Read each byte of the IP address from EEPROM
    byte b = EEPROM.read(tcpIPAddress + i);
    // Add the byte to the IP string
    tcpIp += String(b);
    if (i < 3) {
      // Add the dot separator between bytes
      tcpIp += ".";
    }
  }

  EEPROM.get(tcpPortAddress, tcpPort);
  EEPROM.get(tcpServerPortAddress, tcpServerPort);

  // Run AP + STA together: the config AP ("BrultechAP") stays reachable for
  // recovery while the STA link is (re)established and supervised in loop().
  staConfigured = (strcmp(ssid, "") != 0 && strcmp(password, "") != 0);

  WiFi.persistent(false);        // don't wear the flash rewriting creds every boot
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(apName, apPassword);

  if (staConfigured) {
    WiFi.setAutoReconnect(true);
    WiFi.begin(ssid, password);

    // Brief, bounded wait so first-boot connects fast; loop() handles the rest.
    int x = 0;
    while (WiFi.status() != WL_CONNECTED && x < 20) {
      delay(1000);
      x++;
    }
  }

  // Bind every route unconditionally so the UI follows the link at runtime
  // instead of being frozen to whatever the WiFi state was at boot. Handlers
  // decide what to render based on the live connection status.
  server.on("/", handleRoot);
  server.on("/config", handleConfig);
  server.on("/serial-to-tcp", handleSerialToTcp);
  server.on("/serial-to-tcp-server", handleSerialToTcpServer);

  server.begin();
  ecmServer.stop();
  ecmServer.begin(tcpServerPort);
}

// Poll the STA link and drive recovery. WiFi.setAutoReconnect() handles most
// drops; this adds a nudge plus a reboot backstop for the hard wedge where the
// module stops trying entirely (the field-observed failure mode).
void superviseWifi() {
  if (!staConfigured) {
    return;
  }

  unsigned long now = millis();
  if (now - lastWifiCheck < WIFI_CHECK_INTERVAL) {
    return;
  }
  lastWifiCheck = now;

  if (WiFi.status() == WL_CONNECTED) {
    wifiDownSince = 0;
    return;
  }

  if (wifiDownSince == 0) {
    wifiDownSince = now;
  }

  // Backstop: if the link has been down too long, reboot to re-run setup() --
  // but never while someone is connected to the config AP (they may be mid-fix,
  // and a reboot would drop their session).
  if (now - wifiDownSince >= WIFI_REBOOT_AFTER && WiFi.softAPgetStationNum() == 0) {
    ESP.restart();
    return;
  }

  WiFi.reconnect();
}

void loop() {
  server.handleClient();
  superviseWifi();

  // Inbound bridge has precedence over the shared serial line, mirroring the
  // original behaviour where a connected inbound client monopolised serial.
  bool inboundActive = serviceInboundBridge();
  serviceOutboundBridge(inboundActive);

  delay(5);
}

// Move all currently-available bytes from src to dst without blocking. Reading
// only up to available() means readBytes() returns immediately instead of
// stalling for the serial timeout.
size_t pumpBytes(Stream &src, Stream &dst) {
  size_t n = src.available();
  if (n == 0) {
    return 0;
  }
  if (n > sizeof(buffer)) {
    n = sizeof(buffer);
  }
  size_t got = src.readBytes(buffer, n);
  if (got) {
    dst.write(buffer, got);
  }
  return got;
}

// Serve the inbound TCP server (consumers connecting in). Returns true while a
// connected client is held. The connection is kept across loop() iterations so
// the pump is non-blocking; an idle timeout kills half-open peers that would
// otherwise keep connected() true forever and wedge the firmware.
bool serviceInboundBridge() {
  if (!ecmClient || !ecmClient.connected()) {
    WiFiClient incoming = ecmServer.available();
    if (incoming) {
      if (ecmClient) {
        ecmClient.stop();
      }
      ecmClient = incoming;
      ecmClient.setTimeout(100);
      ecmLastActivity = millis();
    }
  }

  if (ecmClient && ecmClient.connected()) {
    size_t moved = pumpBytes(ecmClient, Serial);
    moved += pumpBytes(Serial, ecmClient);
    if (moved) {
      ecmLastActivity = millis();
    } else if (millis() - ecmLastActivity >= ECM_IDLE_TIMEOUT) {
      ecmClient.stop();
      return false;
    }
    return true;
  }

  return false;
}

// Serve the outbound TCP client (connect out to a collector). Skipped while the
// inbound bridge holds the serial line. Outbound connects are attempted on a
// backoff instead of every loop pass so a down collector can't starve serial.
void serviceOutboundBridge(bool inboundActive) {
  if (inboundActive) {
    return;
  }

  if (client.connected()) {
    pumpBytes(Serial, client);
    pumpBytes(client, Serial);
    return;
  }

  if (isValidIP(tcpIp) && tcpPort > 1024 && tcpPort < 65536) {
    unsigned long now = millis();
    if (now - lastConnectAttempt >= OUTBOUND_RETRY_INTERVAL) {
      lastConnectAttempt = now;
      client.setTimeout(100);
      client.connect(tcpIp.c_str(), tcpPort);
    }
  }
}

void handleRoot() {
  // When the STA link is up, show the station page (with the serial-to-TCP
  // controls); otherwise show the network-selection config page. Routes are
  // bound once, so this decision now tracks the live link instead of boot state.
  if (WiFi.status() == WL_CONNECTED) {
    handleStationMode();
    return;
  }

  // Root webpage
  String html = "<html><body>";
  html += "<h2>ESP8266 Configuration</h2>";
  html += "<form action='/config'>";
  html += "Select a network: <select name='ssid'>";
  int networksFound = WiFi.scanNetworks();
  for (int i = 0; i < networksFound; i++) {
    html += "<option value='" + String(WiFi.SSID(i)) + "'>" + String(WiFi.SSID(i)) + "</option>";
  }
  html += "</select><br>";
  html += "Or enter SSID: <input type='text' name='custom_ssid'><br>";
  html += "Password: <input type='password' name='password'><br>";
  html += "<input type='submit' value='Login'>";
  html += "</form>";
  html += "</body></html>";
  server.send(200, "text/html", html);
}

void handleConfig() {
  // Save settings to EEPROM
  String ssidValue;
  if (server.arg("custom_ssid") != "") {
    // Use custom SSID if provided
    ssidValue = server.arg("custom_ssid");
  } else {
    // Use selected network
    ssidValue = server.arg("ssid");
  }

  String passwordValue = server.arg("password");

  // Reject empty submits so a blank form can't wipe stored credentials and
  // strand the module in AP mode.
  if (ssidValue == "") {
    server.send(200, "text/html", "<html><body><h2>SSID cannot be empty.</h2></body></html>");
    return;
  }

  ssidValue.toCharArray(ssid, 32);
  passwordValue.toCharArray(password, 32);

  EEPROM.put(ssidAddress, ssid);
  EEPROM.put(passwordAddress, password);

  EEPROM.commit();
  server.send(200, "text/html", "Configuration saved, rebooting  module, please wait...");

  // Reboot module
  ESP.restart();
}

void handleStationMode() {
  // Station mode webpage
  String html = "<html><body>";
  html += "<h2>ESP8266 Station Mode</h2>";
  html += "<p>Connected to: " + String(WiFi.SSID()) + "</p>";
  html += "<form action='/config'>";
  html += "SSID: <input type='text' name='ssid' value='" + String(ssid) + "'><br>";
  html += "Password: <input type='password' name='password' value='" + String(password) + "'><br>";
  html += "<input type='submit' value='Connect'>";
  html += "</form>";
  html += "<br><h3>Serial to TCP Client</h3>";
  html += "<form action='/serial-to-tcp'>";
  html += "IP address: <input type='text' name='ip' value=''><br>";
  html += "Port: <input type='number' name='port' value=''><br>";
  html += "<input type='submit' value='Connect'>";
  html += "</form>";
  html += "<br><form action='/serial-to-tcp-server'>";
  html += "Port: <input type='number' name='port' value='" + String(tcpServerPort) + "'><br>";
  html += "<input type='submit' value='Save'>";
  html += "</form>";
  html += "</body></html>";
  server.send(200, "text/html", html);
}

void handleSerialToTcp() {
  // Serial to TCP client connection
  String ip = server.arg("ip");
  int port = server.arg("port").toInt();
  IPAddress ipStore;

  String html = "<html><body>";

  // Error test the client connection
  if (ipStore.fromString(ip) && port > 1024 && port < 65536) {

    // Store in EEPROM
    for (int i = 0; i < 4; i++) {
      EEPROM.write(tcpIPAddress + i, ipStore[i]);
    }

    EEPROM.put(tcpPortAddress, port);
    EEPROM.commit();

    tcpIp = ip;
    tcpPort = port;

    html += "<h2>IP: " + ip + " Port: " + port + " saved to EEPROM.  Starting server...</h2>";

    if (client.connected()) {
      client.stop();

      if (client.connect(tcpIp.c_str(), tcpPort)) {
        client.setTimeout(100);
        html += "<h5>Connected to TCP server</h5>";
      } else {
        html += "<h5>Connection failed</h5>";
      }
    }

  } else {
    html += "<h2>Invalid IP Address or Port</h2>";
  }

  html += "</body></html>";
  server.send(200, "text/html", html);
}

void handleSerialToTcpServer() {
  // Serial to TCP client connection
  int port = server.arg("port").toInt();

  String html = "<html><body>";

  // Error test the client connection
  if (port > 1024 && port < 65536) {

    EEPROM.put(tcpServerPortAddress, port);
    EEPROM.commit();

    tcpServerPort = port;

    html += "<h2>Port saved to EEPROM.  Starting server...</h2>";

    ecmServer.stop();
    ecmServer.begin(tcpServerPort);
  } else {
    html += "<h2>Port is out of range.</h2>";
  }

  html += "</body></html>";
  server.send(200, "text/html", html);
}

bool isValidIP(String str) {
  IPAddress ipCheck;
  return ipCheck.fromString(str);
}
