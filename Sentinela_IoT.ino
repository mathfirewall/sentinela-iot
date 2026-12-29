#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <EEPROM.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <mbedtls/sha1.h>
#include <time.h>
#include <PubSubClient.h>


#include <esp_system.h>

uint32_t esp32ChipId() {
  return (uint32_t)(ESP.getEfuseMac() & 0xFFFFFFULL);
}

const char* esp_reset_reason_name() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "POWERON";
    case ESP_RST_SW: return "SOFTWARE";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_WDT: return "WATCHDOG";
    default: return "OTHER";
  }
}

String sha1ESP32(const String& value) {
  unsigned char digest[20];
  mbedtls_sha1(reinterpret_cast<const unsigned char*>(value.c_str()), value.length(), digest);
  char hex[41];
  for (int i = 0; i < 20; ++i) snprintf(hex + i * 2, 3, "%02x", digest[i]);
  hex[40] = '\0';
  return String(hex);
}

// ======================================================
// CENTRAL DE PANICO ESP32
// Firmware V8.2 - agenda sincronizada com a central - ESP32 WROOM-32 + HTTPS em tarefa independente + fila de eventos
// ======================================================

// ======================================================
// PINOS
// ======================================================

#define RELAY_PIN   27  // ESP32: sirene
#define PANIC_PIN   32  // ESP32: botao de panico
#define DOOR_SENSOR_PIN 25  // ESP32: MC-38 ligado ao GND
// Polaridade confirmada no teste do sensor: LOW = aberta, HIGH = fechada
#define DOOR_SENSOR_OPEN LOW
#define DOOR_SENSOR_CLOSED HIGH
void queueEvent(const char *eventName);
const unsigned long DOOR_SENSOR_DEBOUNCE_MS = 100UL;
int doorSensorLastReading = HIGH;
int doorSensorStableState = HIGH;
unsigned long doorSensorLastChange = 0;
bool doorSensorInitialized = false;
bool doorSensorMqttPending = true;

const char* doorSensorStatus() {
  return doorSensorStableState == DOOR_SENSOR_OPEN ? "aberta" : "fechada";
}

void initDoorSensor() {
  pinMode(DOOR_SENSOR_PIN, INPUT_PULLUP);
  doorSensorLastReading = digitalRead(DOOR_SENSOR_PIN);
  doorSensorStableState = doorSensorLastReading;
  doorSensorLastChange = millis();
  doorSensorInitialized = true;
  doorSensorMqttPending = true;
  Serial.printf("[MC38] Estado inicial: %s\n", doorSensorStatus());
}

void monitorDoorSensor() {
  if (!doorSensorInitialized) return;
  int reading = digitalRead(DOOR_SENSOR_PIN);
  if (reading != doorSensorLastReading) {
    doorSensorLastReading = reading;
    doorSensorLastChange = millis();
  }
  if (reading != doorSensorStableState &&
      millis() - doorSensorLastChange >= DOOR_SENSOR_DEBOUNCE_MS) {
    doorSensorStableState = reading;
    doorSensorMqttPending = true;
    queueEvent(reading == DOOR_SENSOR_OPEN ? "door_open" : "door_closed");
    Serial.printf("[MC38] Porta %s\n", doorSensorStatus());
  }
}

#define CONFIG_PIN  33  // ESP32: botao de configuracao
#define DOOR_RELAY_PIN 26  // ESP32: rele da porta
#define WIFI_LED_PIN 2  // LED integrado comum no DevKit; confirmar no hardware
#define DOOR_RELEASE_MS 5000UL

// IMPORTANTE: conferir a polaridade real do circuito da porta.
// Os GPIOs podem ter transitorios durante a energizacao;
// para acionamento seguro, usar circuito externo com estado inativo garantido.
// A troca de firmware NAO elimina falhas eletricas de power-on.

#define RELAY_ON    HIGH  // 2N2222 NPN: nivel alto aciona
#define RELAY_OFF   LOW
#define DOOR_RELAY_ON LOW // transistor NPN; ajustar se modulo ativo LOW
#define DOOR_RELAY_OFF HIGH

// ======================================================
// CONFIGURAÇÕES
// ======================================================

#define EEPROM_SIZE 768

const uint32_t CONFIG_MAGIC = 0x50414E49;

const byte DNS_PORT = 53;

bool doorReleaseActive = false;
unsigned long doorReleaseAt = 0;
unsigned long ledChangedAt = 0;
bool ledBlinkOn = false;
bool previousWifiConnected = false;
DNSServer dnsServer;
WebServer server(80);

// ======================================================
// ESTRUTURA SALVA
// ======================================================

struct DeviceConfig {

  uint32_t magic;

  char deviceName[33];

  char wifiSSID[33];

  char wifiPassword[65];

  char adminUser[33];

  char adminPasswordHash[41];
};

// Extensao separada: preserva os dados da V2 na EEPROM.
struct NetworkConfig {
  uint32_t magic;
  char hostname[33];
  char apiUrl[161];
  char apiToken[65];
};
const uint32_t NETWORK_MAGIC = 0x4E455433;
const uint32_t SCHEDULE_MAGIC = 0x53434835;
struct DoorSchedule {
  uint32_t magic;
  uint8_t enabled;
  uint8_t openHour, openMinute, closeHour, closeMinute;
  int8_t utcOffset; // -12 a +14, horario fixo, sem horario de verao
};
// MQTT gravado em area propria da EEPROM, sem alterar os dados existentes.
struct MQTTConfig {
  uint32_t magic;
  char host[65];
  uint16_t port;
  char username[33];
  char password[65];
};
const uint32_t MQTT_CONFIG_MAGIC = 0x4D515436;
const int MQTT_EEPROM_OFFSET = sizeof(DeviceConfig) + sizeof(NetworkConfig) + sizeof(DoorSchedule);
MQTTConfig mqttConfig;
static_assert(MQTT_EEPROM_OFFSET + sizeof(MQTTConfig) <= EEPROM_SIZE, "EEPROM insuficiente para MQTT");

void loadMQTTConfig() {
  EEPROM.get(MQTT_EEPROM_OFFSET, mqttConfig);
  if (mqttConfig.magic != MQTT_CONFIG_MAGIC) {
    memset(&mqttConfig, 0, sizeof(mqttConfig));
    mqttConfig.magic = MQTT_CONFIG_MAGIC;
    mqttConfig.port = 1883;
  }
  mqttConfig.host[sizeof(mqttConfig.host)-1] = 0;
  mqttConfig.username[sizeof(mqttConfig.username)-1] = 0;
  mqttConfig.password[sizeof(mqttConfig.password)-1] = 0;
  if (mqttConfig.port == 0) mqttConfig.port = 1883;
}

DoorSchedule doorSchedule;
bool ntpInitialized = false;
bool doorOutputOn = false;
unsigned long lastDoorCheck = 0;
void applyDoorState(bool enabled) {
  if (doorOutputOn == enabled) return;
  doorOutputOn = enabled;
  digitalWrite(DOOR_RELAY_PIN, enabled ? DOOR_RELAY_ON : DOOR_RELAY_OFF);
  Serial.println(enabled ? "PORTA: liberacao acionada" : "PORTA: liberacao desligada");
}
void initClock() {
  if (WiFi.status() == WL_CONNECTED && !ntpInitialized) {
    configTime(0, 0, "pool.ntp.org", "time.google.com", "br.pool.ntp.org");
    ntpInitialized = true;
  }
}
bool clockValid() { return time(nullptr) >= 1700000000; }
int currentLocalMinutes() {
  time_t now = time(nullptr) + (long)doorSchedule.utcOffset * 3600L;
  struct tm *t = gmtime(&now);
  return t ? t->tm_hour * 60 + t->tm_min : -1;
}
bool withinOpenHours(int nowMinutes) {
  int start = doorSchedule.openHour * 60 + doorSchedule.openMinute;
  int end = doorSchedule.closeHour * 60 + doorSchedule.closeMinute;
  if (start == end) return false; // intervalo zero nao abre a porta
  return start < end ? (nowMinutes >= start && nowMinutes < end)
                     : (nowMinutes >= start || nowMinutes < end);
}
void updateDoorSchedule() {
  if (millis() - lastDoorCheck < 1000UL) return;
  lastDoorCheck = millis();
  initClock();
  bool scheduledOpen = doorSchedule.enabled && WiFi.status() == WL_CONNECTED &&
                       clockValid() && withinOpenHours(currentLocalMinutes());
  bool manualOpen = doorReleaseActive && (millis() - doorReleaseAt < DOOR_RELEASE_MS);
  if (doorReleaseActive && !manualOpen) doorReleaseActive = false;
  applyDoorState(scheduledOpen || manualOpen);
}

NetworkConfig networkConfig;
// Marca atividade HTTP local. Nao interrompe o processamento dos botoes fisicos.
unsigned long lastLocalActivity = 0;
unsigned long apiDeferredSince = 0;
const unsigned long API_LOCAL_IDLE_MS = 250UL; // teste: janela curta de prioridade local
const unsigned long API_MAX_DEFER_MS = 1000UL; // nao adiar comando por ate 10 s
const unsigned long API_POLL_MS = 3000UL; // TESTE: consultar a cada 1 segundo
unsigned long lastApiPoll = 0;
unsigned long lastApiEvent = 0;
String pendingEvent = "";
bool mdnsStarted = false;

DeviceConfig config;

// ======================================================
// ESTADOS
// ======================================================

bool configMode = false;
bool panicActive = false;

bool lastPanicButton = HIGH;

bool configButtonHolding = false;
bool resetAlreadyTriggered = false;

unsigned long configPressedAt = 0;

void relayOn();
void relayOff();
void releaseDoor();
void queueEvent(const char *eventName);
String escapeJSON(String value);
String getDeviceID();
bool clockValid();

// ======================================================
// MQTT configuravel pelo painel web. Conexao TCP local sem TLS.
// Nao exponha a porta 1883 diretamente a Internet.
// ======================================================
WiFiClient mqttTransport;
PubSubClient mqtt(mqttTransport);
unsigned long lastMqttAttempt = 0;
unsigned long lastMqttDiagnostic = 0;
String mqttCommandTopic;
String mqttAckTopic;
String mqttEventTopic;
String mqttDoorStatusTopic;
String mqttStatusTopic;
unsigned long lastMqttHeartbeat = 0;
const unsigned long MQTT_HEARTBEAT_MS = 15000UL;

void publishMqttHeartbeat() {
  if (!mqtt.connected()) return;
  String payload = "{\"event\":\"online\",\"device\":\"" + getDeviceID() + "\"}";
  if (mqtt.publish(mqttStatusTopic.c_str(), payload.c_str(), true)) {
    lastMqttHeartbeat = millis();
  }
}


void publishDoorSensorMQTT() {
  if (!mqtt.connected() || !doorSensorInitialized || !doorSensorMqttPending) return;
  String json = "{\"device\":\"" + escapeJSON(getDeviceID()) +
                "\",\"sensor\":\"mc38\",\"status\":\"" +
                String(doorSensorStatus()) + "\",\"gpio\":25}";
  if (mqtt.publish(mqttDoorStatusTopic.c_str(), json.c_str(), true)) {
    doorSensorMqttPending = false;
    Serial.printf("[MQTT] Porta: %s (retained)\n", doorSensorStatus());
  }
}


void mqttPublishAck(const String& command, const String& result) {
  if (!mqtt.connected()) return;
  String json = "{\"command\":\"" + escapeJSON(command) +
    "\",\"result\":\"" + escapeJSON(result) +
    "\",\"device\":\"" + getDeviceID() + "\"}";
  mqtt.publish(mqttAckTopic.c_str(), json.c_str(), false);
}

// Formatos aceitos: panic, disarm e door:<timestamp_UTC>.
// Porta exige horario NTP sincronizado e mensagem recente (ate 5 segundos).
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  if (String(topic) != mqttCommandTopic || length == 0 || length > 64) return;
  char buf[65];
  memcpy(buf, payload, length);
  buf[length] = '\0';
  String cmd(buf);
  cmd.trim();
  if (cmd == "panic") {
    relayOn();
    mqttPublishAck(cmd, "executed");
  } else if (cmd == "disarm") {
    relayOff();
    mqttPublishAck(cmd, "executed");
  } else if (cmd.startsWith("door:")) {
    String tsStr = cmd.substring(5);
    bool numeric = tsStr.length() >= 10 && tsStr.length() <= 11;
    for (unsigned i=0; i<tsStr.length(); i++) if (!isDigit(tsStr[i])) numeric=false;
    if (!numeric || !clockValid()) {
      mqttPublishAck("door", "rejected_clock");
      return;
    }
    long ts = tsStr.toInt();
    long now = (long)time(nullptr);
    if (ts > now + 2 || now - ts > 5) {
      mqttPublishAck("door", "rejected_expired");
      return;
    }
    if (doorReleaseActive && millis() - doorReleaseAt < DOOR_RELEASE_MS) {
      mqttPublishAck("door", "already_active");
    } else {
      releaseDoor();
      mqttPublishAck("door", "executed");
    }
  } else {
    mqttPublishAck(cmd, "rejected_unknown");
  }
}

void mqttLoop() {
  if (configMode || WiFi.status() != WL_CONNECTED || !mqttConfig.host[0]) return;
  if (!mqtt.connected()) {
    if (millis() - lastMqttAttempt < 5000UL && lastMqttAttempt != 0) return;
    lastMqttAttempt = millis();
    String clientId = "zarabyte-" + getDeviceID();
    Serial.printf("[MQTT] Conectando em %s:%u, heap=%u\n", mqttConfig.host, mqttConfig.port, ESP.getFreeHeap());
    String willPayload = "{\"event\":\"offline\",\"device\":\"" + getDeviceID() + "\"}";
    if (mqtt.connect(clientId.c_str(), mqttConfig.username, mqttConfig.password,
                     mqttStatusTopic.c_str(), 1, true, willPayload.c_str())) {
      bool ok = mqtt.subscribe(mqttCommandTopic.c_str(), 1);
      Serial.printf("[MQTT] Conectado; inscricao=%s\n", ok ? "OK" : "FALHOU");
      String event = "{\"event\":\"online\",\"device\":\"" + getDeviceID() + "\"}";
      mqtt.publish(mqttEventTopic.c_str(), event.c_str(), false);
      publishMqttHeartbeat();
      // Republica o estado atual apos cada reconexao.
      doorSensorMqttPending = true;
      publishDoorSensorMQTT();
    } else {
      Serial.printf("[MQTT] Falha, state=%d\n", mqtt.state());
    }
    return;
  }
  mqtt.loop();
  if (millis() - lastMqttHeartbeat >= MQTT_HEARTBEAT_MS) publishMqttHeartbeat();
  publishDoorSensorMQTT();
  if (pendingEvent.length()) {
    String event = pendingEvent;
    String json = "{\"event\":\"" + escapeJSON(event) + "\",\"device\":\"" +
      getDeviceID() + "\",\"panic\":" + (panicActive ? "true" : "false") + "}";
    if (mqtt.publish(mqttEventTopic.c_str(), json.c_str(), false)) pendingEvent = "";
  }
}


// ======================================================
// SESSÃO
// ======================================================

String sessionToken = "";

unsigned long sessionLastActivity = 0;

// 30 minutos
const unsigned long SESSION_TIMEOUT =
  30UL * 60UL * 1000UL;

// ======================================================
// DEVICE ID
// ======================================================

String getDeviceID() {

  uint32_t chip = esp32ChipId();

  char buffer[20];

  snprintf(
    buffer,
    sizeof(buffer),
    "PANICO-%06X",
    chip
  );

  return String(buffer);
}

// ======================================================
// ACCESS POINT
// ======================================================

String getAPName() {

  String id = getDeviceID();

  String suffix =
    id.substring(id.length() - 4);

  return "PANICO-SETUP-" + suffix;
}

// ======================================================
// HTML ESCAPE
// ======================================================

String escapeHTML(String value) {

  value.replace("&", "&amp;");
  value.replace("<", "&lt;");
  value.replace(">", "&gt;");
  value.replace("\"", "&quot;");
  value.replace("'", "&#39;");

  return value;
}

// ======================================================
// JSON ESCAPE
// ======================================================

String escapeJSON(String value) {

  value.replace("\\", "\\\\");
  value.replace("\"", "\\\"");
  value.replace("\n", "\\n");
  value.replace("\r", "\\r");
  value.replace("\t", "\\t");

  return value;
}

// ======================================================
// PASSWORD HASH
// ======================================================

String hashPassword(String password) {

  return sha1ESP32(password);
}

// ======================================================
// CONFIG
// ======================================================

bool loadConfig() {

  EEPROM.get(0, config);

  if (config.magic != CONFIG_MAGIC) {

    Serial.println(
      "Nenhuma configuracao encontrada."
    );

    return false;
  }

  // Garantir terminação

  config.deviceName[32] = '\0';

  config.wifiSSID[32] = '\0';

  config.wifiPassword[64] = '\0';

  config.adminUser[32] = '\0';

  config.adminPasswordHash[40] = '\0';

  EEPROM.get(sizeof(DeviceConfig), networkConfig);
  if (networkConfig.magic != NETWORK_MAGIC) {
    memset(&networkConfig, 0, sizeof(networkConfig));
    networkConfig.magic = NETWORK_MAGIC;
    snprintf(networkConfig.hostname, sizeof(networkConfig.hostname), "panico-%06x", esp32ChipId());
  }
  networkConfig.hostname[32] = 0;
  networkConfig.apiUrl[160] = 0;
  networkConfig.apiToken[64] = 0;
  EEPROM.get(sizeof(DeviceConfig) + sizeof(NetworkConfig), doorSchedule);
  if (doorSchedule.magic != SCHEDULE_MAGIC || doorSchedule.openHour > 23 ||
      doorSchedule.closeHour > 23 || doorSchedule.openMinute > 59 ||
      doorSchedule.closeMinute > 59 || doorSchedule.utcOffset < -12 || doorSchedule.utcOffset > 14) {
    doorSchedule = {SCHEDULE_MAGIC, 0, 7, 0, 23, 0, -3}; // desativada ate usuario habilitar
  }
  return true;
}

// ------------------------------------------------------

void saveConfig() {

  config.magic = CONFIG_MAGIC;

  EEPROM.put(0, config);
  networkConfig.magic = NETWORK_MAGIC;
  EEPROM.put(sizeof(DeviceConfig), networkConfig);
  doorSchedule.magic = SCHEDULE_MAGIC;
  EEPROM.put(sizeof(DeviceConfig) + sizeof(NetworkConfig), doorSchedule);

  EEPROM.commit();

  Serial.println(
    "Configuracao salva."
  );
}

// ------------------------------------------------------

void factoryReset() {

  Serial.println();
  Serial.println("==========================");
  Serial.println("     FACTORY RESET");
  Serial.println("==========================");

  memset(
    &config,
    0,
    sizeof(config)
  );

  EEPROM.put(
    0,
    config
  );

  EEPROM.put(sizeof(DeviceConfig), config); // apaga extensao tambem
  EEPROM.commit();

  delay(1000);

  ESP.restart();
}

// Hostname: apenas letras, numeros e hifens; sem .local.
bool validHostname(String h) {
  if (h.length() < 1 || h.length() > 32 || h[0]=='-' || h[h.length()-1]=='-') return false;
  for (unsigned i=0; i<h.length(); i++)
    if (!isAlphaNumeric(h[i]) && h[i]!='-') return false;
  return true;
}
bool validApiUrl(String u) {
  u.trim();
  if (!u.length()) return true;
  if (u.length()>160 || u.indexOf(' ')>=0 || u.indexOf('?')>=0 || u.indexOf('#')>=0) return false;
  return (u.startsWith("https://") && u.length()>8) || (u.startsWith("http://") && u.length()>7);
}
void beginMDNS() {
  if (WiFi.status()!=WL_CONNECTED) return;
  if (mdnsStarted) MDNS.end();
  mdnsStarted = MDNS.begin(networkConfig.hostname);
  if (mdnsStarted) {
    MDNS.addService("http", "tcp", 80);
    Serial.printf("mDNS: http://%s.local\n", networkConfig.hostname);
  }
}

// Ancora de confianca publica ISRG Root X1 (nao e chave privada).
static const char ISRG_ROOT_X1[] PROGMEM = R"EOF(
-----BEGIN CERTIFICATE-----
MIIFazCCA1OgAwIBAgIRAIIQz7DSQONZRGPgu2OCiwAwDQYJKoZIhvcNAQELBQAw
TzELMAkGA1UEBhMCVVMxKTAnBgNVBAoTIEludGVybmV0IFNlY3VyaXR5IFJlc2Vh
cmNoIEdyb3VwMRUwEwYDVQQDEwxJU1JHIFJvb3QgWDEwHhcNMTUwNjA0MTEwNDM4
WhcNMzUwNjA0MTEwNDM4WjBPMQswCQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJu
ZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBY
MTCCAiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoCggIBAK3oJHP0FDfzm54rVygc
h77ct984kIxuPOZXoHj3dcKi/vVqbvYATyjb3miGbESTtrFj/RQSa78f0uoxmyF+
0TM8ukj13Xnfs7j/EvEhmkvBioZxaUpmZmyPfjxwv60pIgbz5MDmgK7iS4+3mX6U
A5/TR5d8mUgjU+g4rk8Kb4Mu0UlXjIB0ttov0DiNewNwIRt18jA8+o+u3dpjq+sW
T8KOEUt+zwvo/7V3LvSye0rgTBIlDHCNAymg4VMk7BPZ7hm/ELNKjD+Jo2FR3qyH
B5T0Y3HsLuJvW5iB4YlcNHlsdu87kGJ55tukmi8mxdAQ4Q7e2RCOFvu396j3x+UC
B5iPNgiV5+I3lg02dZ77DnKxHZu8A/lJBdiB3QW0KtZB6awBdpUKD9jf1b0SHzUv
KBds0pjBqAlkd25HN7rOrFleaJ1/ctaJxQZBKT5ZPt0m9STJEadao0xAH0ahmbWn
OlFuhjuefXKnEgV4We0+UXgVCwOPjdAvBbI+e0ocS3MFEvzG6uBQE3xDk3SzynTn
jh8BCNAw1FtxNrQHusEwMFxIt4I7mKZ9YIqioymCzLq9gwQbooMDQaHWBfEbwrbw
qHyGO0aoSCqI3Haadr8faqU9GY/rOPNk3sgrDQoo//fb4hVC1CLQJ13hef4Y53CI
rU7m2Ys6xt0nUW7/vGT1M0NPAgMBAAGjQjBAMA4GA1UdDwEB/wQEAwIBBjAPBgNV
HRMBAf8EBTADAQH/MB0GA1UdDgQWBBR5tFnme7bl5AFzgAiIyBpY9umbbjANBgkq
hkiG9w0BAQsFAAOCAgEAVR9YqbyyqFDQDLHYGmkgJykIrGF1XIpu+ILlaS/V9lZL
ubhzEFnTIZd+50xx+7LSYK05qAvqFyFWhfFQDlnrzuBZ6brJFe+GnY+EgPbk6ZGQ
3BebYhtF8GaV0nxvwuo77x/Py9auJ/GpsMiu/X1+mvoiBOv/2X/qkSsisRcOj/KK
NFtY2PwByVS5uCbMiogziUwthDyC3+6WVwW6LLv3xLfHTjuCvjHIInNzktHCgKQ5
ORAzI4JMPJ+GslWYHb4phowim57iaztXOoJwTdwJx4nLCgdNbOhdjsnvzqvHu7Ur
TkXWStAmzOVyyghqpZXjFaH3pO3JLF+l+/+sKAIuvtd7u+Nxe5AW0wdeRlN8NwdC
jNPElpzVmbUq4JUagEiuTDkHzsxHpFKVK7q4+63SM1N95R1NbdWhscdCb+ZAJzVc
oyi3B43njTOQ5yOf+1CceWxG1bQVs5ZufpsMljq4Ui0/1lvh+wjChP4kqKOJ2qxq
4RgqsahDYVvTH9w7jXbyLeiNdd8XM2w9U/t7y0Ff/9yi0GE44Za4rF2LN9d11TPA
mRGunUHBcnWEvgJBQl9nJEiU0Zsnvgc/ubhPgXRR4Xq37Z0j4r7g1SgEEzwxA57d
emyPxgcYxn/eR44/KJ4EBs+lVDR3veyJm+kXQ99b21/+jh5Xos1AnX5iItreGCc=
-----END CERTIFICATE-----
)EOF";

// Protocolo: POST {url}/evento e GET {url}/comando.
// GET retorna texto simples: "panic", "disarm" ou "none".
// O token e enviado no cabecalho Authorization: Bearer.
// IMPORTANTE: para HTTPS de producao, configure validacao TLS com CA.
// Por seguranca, HTTPS sem CA configurada NAO e enviado.
int apiRequest(const String &method, const String &path, const String &body, String &response) {
  response = "";
  Serial.println("[API] ----------------------------------------");
  Serial.printf("[API] %s %s\n", method.c_str(), path.c_str());
  Serial.printf("[WIFI] status=%d, RSSI=%d dBm, IP=%s\n",
                (int)WiFi.status(), WiFi.RSSI(), WiFi.localIP().toString().c_str());
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[API] FALHA: Wi-Fi desconectado");
    return -1;
  }
  if (!strlen(networkConfig.apiUrl)) {
    Serial.println("[API] FALHA: URL nao configurada");
    return -1;
  }
  String url = String(networkConfig.apiUrl);
  while (url.endsWith("/")) url.remove(url.length()-1);
  url += path;
  Serial.printf("[API] Destino: %s\n", url.c_str());
  Serial.printf("[API] Token configurado: %s\n", strlen(networkConfig.apiToken) ? "SIM" : "NAO");
  if (!url.startsWith("https://")) {
    Serial.println("[API] FALHA: URL deve usar HTTPS");
    return -2;
  }
  initClock();
  if (!clockValid()) {
    Serial.println("[NTP] FALHA: relogio ainda nao sincronizado; aguardando");
    return -4;
  }
  Serial.printf("[NTP] OK: timestamp UTC=%lu\n", (unsigned long)time(nullptr));
  WiFiClientSecure client;
  client.setCACert(ISRG_ROOT_X1);
  client.setTimeout(4000);
  HTTPClient http;
  http.setTimeout(4000);
  Serial.printf("[MEM] Heap livre=%u | maior bloco=%u | fragmentacao=%u%%\n",
                ESP.getFreeHeap(), ESP.getMaxAllocHeap(), 0U);
  if (ESP.getMaxAllocHeap() < 11000) {
    Serial.println(F("[MEM] ALERTA: maior bloco baixo para handshake TLS"));
  }
  if (!http.begin(client, url)) {
    Serial.println("[HTTPS] FALHA: http.begin nao conseguiu preparar a conexao");
    return -3;
  }
  if (strlen(networkConfig.apiToken))
    http.addHeader("Authorization", "Bearer " + String(networkConfig.apiToken));
  int code;
  unsigned long started = millis();
  Serial.println("[HTTPS] Iniciando requisicao com certificado validado...");
  if (method == "POST") {
    http.addHeader("Content-Type", "application/json");
    code = http.POST(body);
  } else {
    code = http.GET();
  }
  Serial.printf("[API] HTTP=%d, duracao=%lu ms\n", code, millis()-started);
  if (millis()-started > 500UL) Serial.println(F("[PERF] HTTPS bloqueou temporariamente o painel local"));
  if (code < 0) {
    Serial.printf("[API] Erro HTTPClient: %s\n", http.errorToString(code).c_str());
    Serial.println("[HTTPS] Falha na conexao TLS; verificar CA, horario e hostname.");
  } else {
    // Respostas esperadas: "none", "panic", "disarm", "door" ou JSON pequeno.
    int len = http.getSize();
    Serial.printf("[API] Content-Length=%d\n", len);
    if (len >= 0 && len <= 256) response = http.getString();
    else if (len < 0) {
      // Transfer-Encoding chunked pode omitir Content-Length.
      String tmp = http.getString();
      if (tmp.length() <= 256) response = tmp;
    }
    String shown = response;
    if (shown.length() > 160) shown = shown.substring(0, 160) + "...";
    Serial.printf("[API] Resposta: %s\n", shown.c_str());
    if (code == 401 || code == 403) Serial.println("[API] ATENCAO: conferir API_TOKEN no .env");
    if (code == 404) Serial.println("[API] ATENCAO: conferir URL base e rewrite do .htaccess");
  }
  http.end();
  Serial.printf("[MEM] Apos HTTP (antes de liberar TLS): heap=%u | bloco=%u | frag=%u%%\n",
                ESP.getFreeHeap(), ESP.getMaxAllocHeap(), 0U);
  return code;
}

void relayOn();
void relayOff();
void releaseDoor() {
  doorReleaseActive = true;
  doorReleaseAt = millis();
  queueEvent("door_release");
  applyDoorState(true);
  Serial.println("Liberacao manual da porta por 5 segundos");
}
void updateDoor() { updateDoorSchedule(); }
void updateWifiLed() {
  bool connected = WiFi.status() == WL_CONNECTED;
  if (connected) {
    digitalWrite(WIFI_LED_PIN, LOW); // LED integrado ativo em LOW
  } else if (millis() - ledChangedAt >= 400UL) {
    ledChangedAt = millis();
    ledBlinkOn = !ledBlinkOn;
    digitalWrite(WIFI_LED_PIN, ledBlinkOn ? LOW : HIGH);
  }
  if (connected && !previousWifiConnected && !configMode) { beginMDNS(); initClock(); }
  previousWifiConnected = connected;
}

// V8: tarefas separadas. Apenas a tarefa principal controla os GPIOs.
// A tarefa HTTPS envia comandos por fila; a tarefa principal os executa.
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>

enum RemoteCommand : uint8_t { REMOTE_PANIC=1, REMOTE_DISARM=2, REMOTE_DOOR=3 };
struct ApiEvent { char name[24]; bool panic; };
QueueHandle_t apiEventQueue = nullptr;
QueueHandle_t remoteCommandQueue = nullptr;
TaskHandle_t apiTaskHandle = nullptr;

#include "DoorScheduleSync.h"

void queueEvent(const char *eventName) {
  // Chamado somente pela tarefa local (GPIO/web), sem bloquear a central.
  if (!apiEventQueue) return;
  ApiEvent ev = {};
  snprintf(ev.name, sizeof(ev.name), "%s", eventName);
  ev.panic = panicActive;
  if (xQueueSend(apiEventQueue, &ev, 0) != pdTRUE)
    Serial.println("[API] ALERTA: fila de eventos cheia; evento descartado");
}

void processRemoteCommands() {
  if (!remoteCommandQueue) return;
  RemoteCommand cmd;
  // Limite por ciclo para manter o servidor local responsivo.
  for (int n=0; n<4 && xQueueReceive(remoteCommandQueue, &cmd, 0)==pdTRUE; ++n) {
    if (cmd==REMOTE_PANIC) relayOn();
    else if (cmd==REMOTE_DISARM) relayOff();
    else if (cmd==REMOTE_DOOR && !doorReleaseActive) releaseDoor();
  }
}

void apiWorker(void *unused) {
  (void)unused;
  ApiEvent pending = {};
  bool hasPending = false;
  unsigned long lastPoll = 0, lastEventTry = 0, lastScheduleSync = 0;
  for (;;) {
    if (WiFi.status() != WL_CONNECTED || !networkConfig.apiUrl[0]) {
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    unsigned long now = millis();
    if (now - lastPoll >= API_POLL_MS) {
      lastPoll = now;
      String response;
      int code = apiRequest("GET", "/comando?id=" + getDeviceID(), "", response);
      if (code == 200) {
        response.trim(); response.toLowerCase();
        RemoteCommand cmd;
        bool valid = true;
        if (response=="panic") cmd=REMOTE_PANIC;
        else if (response=="disarm") cmd=REMOTE_DISARM;
        else if (response=="door" || response=="open" || response=="open_door") cmd=REMOTE_DOOR;
        else valid=false;
        if (valid && xQueueSend(remoteCommandQueue, &cmd, 0) != pdTRUE)
          Serial.println("[API] ALERTA: fila de comandos cheia");
      }
    }
    if (!hasPending && apiEventQueue && xQueueReceive(apiEventQueue, &pending, 0)==pdTRUE) {
      hasPending = true;
      lastEventTry = 0;
    }
    now = millis();
    if (hasPending && (lastEventTry==0 || now-lastEventTry >= 15000UL)) {
      lastEventTry = now;
      String body = "{\"id\":\"" + escapeJSON(getDeviceID()) +
        "\",\"hostname\":\"" + escapeJSON(String(networkConfig.hostname)) +
        "\",\"evento\":\"" + escapeJSON(String(pending.name)) +
        "\",\"panic\":" + String(pending.panic ? "true" : "false") + "}";
      String response;
      int code = apiRequest("POST", "/evento", body, response);
      if (code>=200 && code<300) {
        hasPending=false;
        Serial.println("[API] Evento confirmado");
      } else Serial.printf("[API] Evento pendente, HTTP=%d\n", code);
    }
    now = millis();
    if (lastScheduleSync == 0 || now - lastScheduleSync >= 15000UL) {
      lastScheduleSync = now;
      syncDoorSchedule();
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void startApiWorker() {
  if (!startDoorScheduleSync()) return;
  apiEventQueue = xQueueCreate(16, sizeof(ApiEvent));
  remoteCommandQueue = xQueueCreate(8, sizeof(RemoteCommand));
  if (!apiEventQueue || !remoteCommandQueue) {
    Serial.println("[API] ERRO: sem memoria para filas");
    return;
  }
  BaseType_t ok = xTaskCreatePinnedToCore(apiWorker, "API_HTTPS", 12288,
                                          nullptr, 1, &apiTaskHandle, 0);
  if (ok != pdPASS) Serial.println("[API] ERRO: nao foi possivel iniciar tarefa HTTPS");
  else Serial.println("[API] Tarefa HTTPS iniciada no core 0");
}

// apiLoop() antigo removido: GET/POST agora executados em apiWorker().

// ======================================================
// RELÉ
// ======================================================

void relayOn() {

  digitalWrite(
    RELAY_PIN,
    RELAY_ON
  );

  bool changed = !panicActive;
  panicActive = true;
  if (changed) queueEvent("panic");

  Serial.println(
    "PANICO ATIVADO"
  );
}

// ------------------------------------------------------

void relayOff() {

  digitalWrite(
    RELAY_PIN,
    RELAY_OFF
  );

  bool changed = panicActive;
  panicActive = false;
  if (changed) queueEvent("disarm");

  Serial.println(
    "PANICO DESARMADO"
  );
}

// ======================================================
// SESSÃO
// ======================================================

String generateSessionToken() {

  String source =
    String(esp32ChipId()) +
    String(micros()) +
    String(random(0x7FFFFFFF));

  return sha1ESP32(source);
}

// ------------------------------------------------------

bool isAuthenticated() {

  if (sessionToken.length() == 0) {

    return false;
  }

  // Timeout

  if (
    millis() - sessionLastActivity >
    SESSION_TIMEOUT
  ) {

    sessionToken = "";

    return false;
  }

  if (!server.hasHeader("Cookie")) {

    return false;
  }

  String cookie =
    server.header("Cookie");

  String expected =
    "PANICO_SESSION=" +
    sessionToken;

  if (
    cookie.indexOf(expected) == -1
  ) {

    return false;
  }

  sessionLastActivity = millis();

  return true;
}

// ======================================================
// HTML BASE
// ======================================================

String htmlHeader(String title) {

  String html = FPSTR(PSTR(R"rawliteral(
<!DOCTYPE html>

<html lang="pt-BR">

<head>

<meta charset="UTF-8">

<meta
name="viewport"
content="width=device-width,initial-scale=1">

<title>)rawliteral"));

  html += escapeHTML(title);

  html += FPSTR(PSTR(R"rawliteral(</title>

<style>

*{
 box-sizing:border-box;
}

body{

 margin:0;

 min-height:100vh;

 background:
 linear-gradient(
  135deg,
  #020617,
  #0f172a
 );

 color:#f8fafc;

 font-family:
 Arial,
 Helvetica,
 sans-serif;

 padding:20px;
}

.container{

 width:100%;

 max-width:520px;

 margin:30px auto;
}

.card{

 background:#1e293b;

 border:1px solid #334155;

 border-radius:22px;

 padding:25px;

 box-shadow:
 0 20px 50px
 rgba(0,0,0,.35);
}

h1{

 margin:0;

 text-align:center;

 font-size:26px;
}

h2{

 margin-top:25px;

 font-size:18px;
}

.logo{

 text-align:center;

 font-size:45px;

 margin-bottom:10px;
}

.subtitle{

 text-align:center;

 color:#94a3b8;

 margin:8px 0 25px;
}

input,
select{

 width:100%;

 background:#0f172a;

 color:white;

 border:1px solid #475569;

 border-radius:10px;

 padding:14px;

 margin:6px 0 15px;

 font-size:16px;
}

button{

 width:100%;

 border:0;

 border-radius:11px;

 padding:15px;

 margin-top:10px;

 font-size:15px;

 font-weight:bold;

 cursor:pointer;
}

button:disabled{

 opacity:.5;

 cursor:not-allowed;
}

.btn-primary{

 background:#2563eb;

 color:white;
}

.btn-danger{

 background:#dc2626;

 color:white;
}

.btn-success{

 background:#16a34a;

 color:white;
}

.btn-secondary{

 background:#334155;

 color:white;
}

.status{

 padding:18px;

 margin:20px 0;

 border-radius:12px;

 text-align:center;

 font-weight:bold;

 font-size:18px;
}

.status-normal{

 color:#4ade80;

 border:1px solid #22c55e;

 background:
 rgba(34,197,94,.12);
}

.status-panic{

 color:#f87171;

 border:1px solid #ef4444;

 background:
 rgba(239,68,68,.12);
}

.info{

 background:#0f172a;

 padding:16px;

 border-radius:12px;

 margin-top:20px;

 color:#cbd5e1;

 font-size:14px;

 line-height:1.9;
}

.menu{

 display:grid;

 grid-template-columns:1fr 1fr;

 gap:10px;

 margin-top:20px;
}

.menu a{

 text-decoration:none;

 text-align:center;

 padding:13px;

 border-radius:10px;

 background:#334155;

 color:white;
}

.wifi{

 display:block;

 background:#0f172a;

 border:1px solid #334155;

 border-radius:12px;

 padding:14px;

 margin:8px 0;

 cursor:pointer;
}

.wifi-row{

 display:flex;

 gap:10px;

 align-items:center;
}

.wifi-row input{

 width:auto;

 margin:0;
}

.wifi-info{

 flex:1;
}

.small{

 color:#94a3b8;

 font-size:12px;
}

.message{

 padding:13px;

 border-radius:10px;

 margin:15px 0;
}

.error{

 background:
 rgba(239,68,68,.15);

 color:#f87171;
}

.success{

 background:
 rgba(34,197,94,.15);

 color:#4ade80;
}

hr{

 border:0;

 border-top:
 1px solid #334155;

 margin:25px 0;
}

</style>

</head>

<body>

<div class="container">

<div class="card">

)rawliteral"));

  return html;
}

// ------------------------------------------------------

String htmlFooter() {

  return FPSTR(PSTR(R"rawliteral(

</div>

</div>

</body>

</html>
)rawliteral"));
}

// ======================================================
// LOGIN
// ======================================================

String loginPage(
  String message = ""
) {

  String html =
    htmlHeader(
      config.deviceName
    );

  html += FPSTR(PSTR(R"rawliteral(

<div class="logo">
🚨
</div>

<h1>)rawliteral"));

  html +=
    escapeHTML(
      String(config.deviceName)
    );

  html += FPSTR(PSTR(R"rawliteral(</h1>

<div class="subtitle">
Central de Pânico
</div>

)rawliteral"));

  if (message.length()) {

    html +=
      "<div class='message error'>" +
      escapeHTML(message) +
      "</div>";
  }

  html += FPSTR(PSTR(R"rawliteral(

<form
method="POST"
action="/login">

<label>
Usuário
</label>

<input
name="username"
required
autocomplete="username">

<label>
Senha
</label>

<input
type="password"
name="password"
required
autocomplete="current-password">

<button
type="submit"
class="btn-primary">

ENTRAR

</button>

</form>

<div class="info">

ID:
)rawliteral"));

  html += getDeviceID();

  html += "</div>";

  html += htmlFooter();

  return html;
}

// ======================================================
// DASHBOARD
// ======================================================

String dashboardPage() {

  String html =
    htmlHeader(
      config.deviceName
    );

  html += FPSTR(PSTR(R"rawliteral(

<div class="logo">
🚨
</div>

<h1 id="deviceName">
)rawliteral"));

  html +=
    escapeHTML(
      String(config.deviceName)
    );

  html += FPSTR(PSTR(R"rawliteral(
</h1>

<div class="subtitle">

Central de Pânico

</div>

<div
id="status"
class="status status-normal">

🟢 SISTEMA NORMAL

</div>

<div id="doorSensorStatus" class="status status-normal"
     style="margin-top:12px" aria-live="polite">
🚪 Verificando sensor da porta...
</div>

<!-- Botão único: acompanha o estado real da central, inclusive botão físico e MQTT. -->
<button
id="btnPanic"
class="btn-success"
type="button"
aria-pressed="false"
onclick="togglePanic()"
disabled>

⏳ CONSULTANDO ESTADO...

</button>

<button id="btnDoorRelease" class="btn-secondary" type="button"
onclick="releaseDoorFromPanel()">🔓 LIBERAR PORTA (5 s)</button>

<div class="info">

<strong>Dispositivo:</strong>
<span id="deviceID">--</span>

<br>

<strong>Wi-Fi:</strong>
<span id="wifi">--</span>

<br>

<strong>Sinal:</strong>
<span id="rssi">--</span> dBm

<br>

<strong>Endereço local:</strong> <span id="host">--</span><br>
<strong>IP:</strong>
<span id="ip">--</span>

<br>

<strong>Conexão:</strong>
<span id="connection">
🟡 Verificando
</span>

</div>

<div class="menu">

<a href="/settings">
⚙️ Configurações
</a>

<a href="/logout">
🚪 Sair
</a>

</div>


<script>

const DOOR_RELEASE_SECONDS = 5;
let doorRequestPending = false;
let doorCountdownUntil = 0;
let doorServerActive = false;

function renderDoorReleaseButton() {
  const button = document.getElementById('btnDoorRelease');
  if (!button) return;
  const remainingMs = Math.max(0, doorCountdownUntil - Date.now());
  const seconds = Math.ceil(remainingMs / 1000);
  const locked = doorRequestPending || remainingMs > 0 || doorServerActive;
  button.disabled = locked;
  button.style.opacity = locked ? '0.65' : '1';
  button.style.cursor = locked ? 'not-allowed' : 'pointer';
  button.textContent = doorRequestPending && remainingMs === 0
    ? '🔓 LIBERANDO PORTA...'
    : locked
      ? '🔓 PORTA LIBERADA (' + seconds + ' s)'
      : '🔓 LIBERAR PORTA (5 s)';
}

function syncDoorCountdown(data) {
  const remaining = Number(data.door_release_remaining_ms);
  if (!Number.isFinite(remaining)) return;
  doorServerActive = remaining > 0;
  if (doorServerActive) {
    doorCountdownUntil = Date.now() + remaining;
  } else if (!doorRequestPending) {
    doorCountdownUntil = 0;
  }
  renderDoorReleaseButton();
}

async function releaseDoorFromPanel() {
  if (doorRequestPending || doorServerActive || Date.now() < doorCountdownUntil) return;
  doorRequestPending = true;
  renderDoorReleaseButton();
  try {
    const response = await fetch('/api/door/release', {
      method: 'POST',
      credentials: 'same-origin'
    });
    if (response.status === 401) {
      location.href = '/login';
      return;
    }
    if (response.status === 409) {
      await updateStatus();
      return;
    }
    if (!response.ok) throw new Error('HTTP ' + response.status);
    doorCountdownUntil = Date.now() + DOOR_RELEASE_SECONDS * 1000;
    doorServerActive = true;
    await updateStatus();
  } catch (error) {
    console.error('[PORTA]', error);
    document.getElementById('connection').textContent = '🔴 Erro ao liberar porta';
  } finally {
    doorRequestPending = false;
    renderDoorReleaseButton();
  }
}

setInterval(renderDoorReleaseButton, 100);
renderDoorReleaseButton();

// Estado exibido vem exclusivamente da API, nunca de uma suposição local.
let currentPanicState = null;
let panicRequestPending = false;

function renderPanicButton(){
  const button = document.getElementById('btnPanic');
  if (!button) return;

  button.disabled = panicRequestPending || currentPanicState === null;
  button.setAttribute('aria-pressed', currentPanicState === true ? 'true' : 'false');

  if (panicRequestPending) {
    button.textContent = '⏳ AGUARDE...';
    return;
  }
  if (currentPanicState === true) {
    button.className = 'btn-danger';
    button.textContent = '✓ DESATIVAR PÂNICO';
  } else if (currentPanicState === false) {
    button.className = 'btn-success';
    button.textContent = '🚨 ATIVAR PÂNICO';
  } else {
    button.className = 'btn-secondary';
    button.textContent = '⚠️ ESTADO INDISPONÍVEL';
  }
}

async function togglePanic(){
  if (panicRequestPending || currentPanicState === null) return;
  panicRequestPending = true;
  renderPanicButton();

  // O servidor continua com endpoints separados para manter a integração.
  const endpoint = currentPanicState ? '/api/disarm' : '/api/panic';
  try {
    const response = await fetch(endpoint, {
      method: 'POST',
      credentials: 'same-origin',
      cache: 'no-store'
    });
    if (response.status === 401) {
      location.href = '/login';
      return;
    }
    if (!response.ok) throw new Error('HTTP ' + response.status);
    await updateStatus();
  } catch (error) {
    console.error('[PÂNICO]', error);
    document.getElementById('connection').textContent = '🔴 Erro ao enviar comando';
  } finally {
    panicRequestPending = false;
    renderPanicButton();
  }
}


async function updateStatus(){

 try{

  const response =
   await fetch(
    '/api/status',
    {
     cache:'no-store',
     credentials:'same-origin'
    }
   );

  if(response.status===401){

   location.href='/login';

   return;
  }

  if(!response.ok){

   throw new Error(
    'Status HTTP'
   );
  }

  const data =
   await response.json();

  // Sincroniza com o estado físico real da central a cada atualização.
  currentPanicState = data.panic === true;
  renderPanicButton();
  syncDoorCountdown(data);

  const status =
   document.getElementById(
    'status'
   );

  if(data.panic){

   status.className =
    'status status-panic';

   status.textContent =
    '🔴 PÂNICO ATIVO';

  }
  else{

   status.className =
    'status status-normal';

   status.textContent =
    '🟢 SISTEMA NORMAL';

  }

  const doorIndicator = document.getElementById('doorSensorStatus');
  if (doorIndicator) {
    if (data.door_sensor === 'aberta') {
      doorIndicator.className = 'status status-panic';
      doorIndicator.textContent = '🚪 PORTA ABERTA';
    } else if (data.door_sensor === 'fechada') {
      doorIndicator.className = 'status status-normal';
      doorIndicator.textContent = '🔒 PORTA FECHADA';
    } else {
      doorIndicator.textContent = '🚪 Sensor indisponível';
    }
  }

  document.getElementById(
   'deviceName'
  ).textContent =
   data.name;

  document.getElementById(
   'deviceID'
  ).textContent =
   data.id;

  document.getElementById(
   'wifi'
  ).textContent =
   data.ssid;

  document.getElementById(
   'rssi'
  ).textContent =
   data.rssi;

  document.getElementById(
   'ip'
  ).textContent =
   data.ip;

  document.getElementById(
   'connection'
  ).textContent =
   '🟢 Online';

 }
 catch(error){

  // Evita permitir acionamentos com estado desconhecido/desatualizado.
  currentPanicState = null;
  renderPanicButton();
  document.getElementById(
   'connection'
  ).textContent =
   '🔴 Offline';

 }
}

renderPanicButton();
updateStatus();

setInterval(
 updateStatus,
 3000
);

</script>

)rawliteral"));

  html += htmlFooter();

  return html;
}

// ======================================================
// WIFI SCANNER
// ======================================================

String scanNetworksHTML() {

  String html = "";

  int networks =
    WiFi.scanNetworks(
      false,
      true
    );

  if (networks <= 0) {
    WiFi.scanDelete();

    return
      "<div class='message error'>"
      "Nenhuma rede encontrada."
      "</div>";
  }

  String processed[12];

  int processedCount = 0;

  int limit =
    networks > 12
    ? 12
    : networks;

  for (
    int i = 0;
    i < limit;
    i++
  ) {

    String ssid =
      WiFi.SSID(i);

    if (!ssid.length()) {

      continue;
    }

    bool duplicate = false;

    for (
      int j = 0;
      j < processedCount;
      j++
    ) {

      if (
        processed[j] ==
        ssid
      ) {

        duplicate = true;

        break;
      }
    }

    if (duplicate) {

      continue;
    }

    processed[
      processedCount++
    ] = ssid;

    int rssi =
      WiFi.RSSI(i);

    bool secure =
      WiFi.encryptionType(i)
      != WIFI_AUTH_OPEN;

    String safe =
      escapeHTML(ssid);

    html +=
      "<label class='wifi'>";

    html +=
      "<div class='wifi-row'>";

    html +=
      "<input type='radio' "
      "name='ssid' value=\"" +
      safe +
      "\" required>";

    html +=
      "<div class='wifi-info'>";

    html += "<strong>";

    if (secure) {

      html += "🔒 ";
    }

    html += safe;

    html += "</strong>";

    html +=
      "<div class='small'>" +
      String(rssi) +
      " dBm</div>";

    html += "</div>";

    html += "</div>";

    html += "</label>";
  }

  WiFi.scanDelete();

  return html;
}

// ======================================================
// CONFIGURAÇÃO INICIAL
// ======================================================

String setupPage() {

  String html =
    htmlHeader(
      "Configuração Inicial"
    );

  html += FPSTR(PSTR(R"rawliteral(

<div class="logo">
🚨
</div>

<h1>Configuração Inicial</h1>

<div class="subtitle">

Configure seu dispositivo

</div>

<form
method="POST"
action="/setup-save">

<h2>Dispositivo</h2>

<label>
Nome
</label>

<input
name="deviceName"
maxlength="32"
placeholder="Ex: Sala 01"
required>

<label>Hostname (.local)</label>
<input name="hostname" maxlength="32" placeholder="cabine01" required pattern="[a-zA-Z0-9-]+">
<h2>Administrador</h2>

<label>
Usuário
</label>

<input
name="username"
maxlength="32"
value="admin"
required>

<label>
Senha
</label>

<input
type="password"
name="adminPassword"
minlength="8"
maxlength="40"
required>

<h2>Wi-Fi</h2>

)rawliteral"));

  html += scanNetworksHTML();

  html += FPSTR(PSTR(R"rawliteral(

<label>
Senha do Wi-Fi
</label>

<input
type="password"
name="wifiPassword"
maxlength="64">

<button
type="submit"
class="btn-primary">

SALVAR E CONECTAR

</button>

</form>

<form
method="GET"
action="/">

<button
class="btn-secondary">

🔄 BUSCAR REDES NOVAMENTE

</button>

</form>

)rawliteral"));

  html += htmlFooter();

  return html;
}

// ======================================================
// SETTINGS
// ======================================================

String settingsPage() {

  String html =
    htmlHeader(
      "Configurações"
    );

  html += FPSTR(PSTR(R"rawliteral(

<div class="logo">
⚙️
</div>

<h1>Configurações</h1>

<div class="subtitle">
)rawliteral"));

  html +=
    escapeHTML(
      String(config.deviceName)
    );

  html += FPSTR(PSTR(R"rawliteral(
</div>

<h2>Dispositivo</h2>

<form
method="POST"
action="/settings/device">

<label>
Nome
</label>

<input
name="deviceName"
maxlength="32"
value="
)rawliteral"));

  html +=
    escapeHTML(
      String(config.deviceName)
    );

  html += FPSTR(PSTR(R"rawliteral("
required>

<label>Hostname na rede (.local)</label>
<input name="hostname" maxlength="32" pattern="[a-zA-Z0-9-]+" required value=")rawliteral"));
  html += escapeHTML(String(networkConfig.hostname));
  html += FPSTR(PSTR(R"rawliteral(">
<h2>Comunicação com API HTTPS</h2>
<p class="small">Sem MQTT. O ESP32 consulta GET /comando?id=ID e envia eventos por POST /evento. Utilize HTTPS com certificado válido.</p>
<label>URL base da API (HTTPS)</label>
<input name="apiUrl" type="url" maxlength="160" placeholder="https://exemplo.com/api" value=")rawliteral"));
  html += escapeHTML(String(networkConfig.apiUrl));
  html += FPSTR(PSTR(R"rawliteral(" required>
<p class="small">Informe apenas a URL base, sem /evento ou /comando no final.</p>
<label>Token de autenticação (Bearer)</label>
<input id="apiToken" name="apiToken" type="password" maxlength="64" autocomplete="new-password" placeholder="Deixe vazio para manter o token salvo">
<button type="button" class="btn-secondary" onclick="var x=document.getElementById('apiToken');x.type=x.type==='password'?'text':'password'">Mostrar/ocultar token digitado</button>
<label><input type="checkbox" name="clearApiToken" value="1" style="width:auto"> Apagar token salvo</label>
<p class="small">Token da API: )rawliteral"));
  html += networkConfig.apiToken[0] ? "CONFIGURADO" : "NAO CONFIGURADO";
  html += FPSTR(PSTR(R"rawliteral(. Deixe em branco para manter o token existente.</p>
<button type="submit" class="btn-primary">SALVAR DISPOSITIVO E API</button>
</form>

<hr>

 )rawliteral"));
  html += FPSTR(PSTR(R"rawliteral(
<h2>Controle automatico da porta</h2>
<p class="small">O eletroima fica sem alimentacao no periodo de abertura. Fora do horario, a alimentacao e restabelecida pelo contato NC. Se o relogio nao estiver sincronizado, o horario automatico nao libera a porta.</p>
<form method="POST" action="/settings/door-schedule">
<label><input type="checkbox" name="enabled" value="1" style="width:auto" )rawliteral"));
  if (doorSchedule.enabled) html += "checked";
  html += FPSTR(PSTR(R"rawliteral(> Ativar agendamento diario</label><br><br>
<label>Abre as</label><input type="time" name="openTime" required value=")rawliteral"));
  char clockBuf[8];
  snprintf(clockBuf, sizeof(clockBuf), "%02u:%02u", doorSchedule.openHour, doorSchedule.openMinute);
  html += clockBuf;
  html += FPSTR(PSTR(R"rawliteral("><label>Fecha as</label><input type="time" name="closeTime" required value=")rawliteral"));
  snprintf(clockBuf, sizeof(clockBuf), "%02u:%02u", doorSchedule.closeHour, doorSchedule.closeMinute);
  html += clockBuf;
  html += FPSTR(PSTR(R"rawliteral("><label>Fuso horario (UTC, horas)</label><select name="utcOffset">
)rawliteral"));
  for (int h = -12; h <= 14; h++) {
    html += "<option value='" + String(h) + "'" + (doorSchedule.utcOffset == h ? " selected" : "") + ">UTC" + (h >= 0 ? "+" : "") + String(h) + "</option>";
  }
  html += FPSTR(PSTR(R"rawliteral(</select><button class="btn-primary" type="submit">SALVAR HORARIOS</button></form><hr>
)rawliteral"));
 html += FPSTR(PSTR(R"rawliteral(
<h2>Wi-Fi</h2>

<div class="info">

Rede atual:
<strong>
)rawliteral"));

  html +=
    escapeHTML(
      WiFi.SSID()
    );

  html += FPSTR(PSTR(R"rawliteral(
</strong>

<br>

Sinal:
)rawliteral"));

  html +=
    String(WiFi.RSSI());

  html += FPSTR(PSTR(R"rawliteral(
 dBm

</div>

<form
method="GET"
action="/wifi">

<button
class="btn-secondary">

📡 TROCAR REDE WI-FI

</button>

</form>

<hr>

<h2>Segurança</h2>

<form
method="POST"
action="/settings/security">

<label>
Usuário
</label>

<input
name="username"
maxlength="32"
value="
)rawliteral"));

  html +=
    escapeHTML(
      String(config.adminUser)
    );

  html += FPSTR(PSTR(R"rawliteral("
required>

<label>
Nova senha
</label>

<input
type="password"
name="password"
minlength="8"
maxlength="40"
placeholder="Deixe vazio para manter">

<button
class="btn-primary">

SALVAR SEGURANÇA

</button>

</form>

<hr>

<h2>Sistema</h2>

<form
method="POST"
action="/restart">

<button
class="btn-secondary">

🔄 REINICIAR ESP

</button>

</form>

<form
method="POST"
action="/factory-reset"
onsubmit="
return confirm(
'Apagar todas as configurações?'
);
">

<button
class="btn-danger">

⚠️ RESTAURAR PADRÃO

</button>

</form>

<br>

<a
href="/"
style="color:#60a5fa">

← Voltar

</a>

)rawliteral"));

  html += htmlFooter();

  return html;
}

// ======================================================
// WIFI PAGE
// ======================================================

String wifiPage() {

  String html =
    htmlHeader(
      "Trocar Wi-Fi"
    );

  html += FPSTR(PSTR(R"rawliteral(

<div class="logo">
📡
</div>

<h1>Trocar Wi-Fi</h1>

<div class="subtitle">

Selecione a nova rede

</div>

<form
method="POST"
action="/wifi/save">

)rawliteral"));

  html +=
    scanNetworksHTML();

  html += FPSTR(PSTR(R"rawliteral(

<label>
Senha
</label>

<input
type="password"
name="password"
maxlength="64">

<button
class="btn-primary">

CONECTAR

</button>

</form>

<form
method="GET"
action="/wifi">

<button
class="btn-secondary">

🔄 ATUALIZAR REDES

</button>

</form>

<br>

<a
href="/settings"
style="color:#60a5fa">

← Cancelar

</a>

)rawliteral"));

  html += htmlFooter();

  return html;
}

// ======================================================
// AUTH GUARD
// ======================================================

bool requireAuth() {

  if (!isAuthenticated()) {

    server.send(
      401,
      "application/json",
      "{\"error\":\"unauthorized\"}"
    );

    return false;
  }

  return true;
}

// ======================================================
// CONECTAR WIFI
// ======================================================

bool connectWiFi(
  const char* ssid,
  const char* password,
  unsigned long timeout = 20000
) {

  WiFi.mode(
    WIFI_STA
  );

  WiFi.begin(
    ssid,
    password
  );

  Serial.print(
    "Conectando em "
  );

  Serial.println(
    ssid
  );

  unsigned long start =
    millis();

  while (
    WiFi.status() != WL_CONNECTED &&
    millis() - start < timeout
  ) {

    delay(400);

    Serial.print(".");
  }

  Serial.println();

  if (
    WiFi.status() ==
    WL_CONNECTED
  ) {

    Serial.println(
      "Wi-Fi conectado."
    );

    Serial.print(
      "IP: "
    );

    Serial.println(
      WiFi.localIP()
    );

    return true;
  }

  Serial.println(
    "Falha no Wi-Fi."
  );

  return false;
}

// ======================================================
// PORTAL INICIAL
// ======================================================

void startSetupPortal() {

  configMode = true;

  WiFi.mode(
    WIFI_AP_STA
  );

  delay(100);

  IPAddress ip(
    192,
    168,
    4,
    1
  );

  IPAddress gateway(
    192,
    168,
    4,
    1
  );

  IPAddress subnet(
    255,
    255,
    255,
    0
  );

  WiFi.softAPConfig(
    ip,
    gateway,
    subnet
  );

  String apName =
    getAPName();

  WiFi.softAP(
    apName.c_str(),
    "Config1234"
  );

  dnsServer.start(
    DNS_PORT,
    "*",
    ip
  );

  Serial.println();
  Serial.println(
    "MODO CONFIGURACAO"
  );

  Serial.print(
    "Rede: "
  );

  Serial.println(
    apName
  );

  Serial.println(
    "Senha: Config1234"
  );

  Serial.println(
    "IP: 192.168.4.1"
  );

  server.on(
    "/",
    HTTP_GET,
    []() {
      lastLocalActivity = millis();

      server.send(
        200,
        "text/html",
        setupPage()
      );
    }
  );

  server.on(
    "/setup-save",
    HTTP_POST,
    []() {
      lastLocalActivity = millis();

      String name =
        server.arg(
          "deviceName"
        );

      String username =
        server.arg(
          "username"
        );

      String adminPassword =
        server.arg(
          "adminPassword"
        );

      String ssid =
        server.arg(
          "ssid"
        );

      String wifiPassword =
        server.arg(
          "wifiPassword"
        );

      name.trim();
      username.trim();
      ssid.trim();

      if (
        name.length() == 0 ||
        username.length() == 0 ||
        adminPassword.length() < 8 ||
        ssid.length() == 0
      ) {

        server.send(
          400,
          "text/plain",
          "Configuracao invalida."
        );

        return;
      }

      // Validar Wi-Fi antes de gravar EEPROM. Mantem AP de configuracao ativo.
      if (ssid.length() > 32 || wifiPassword.length() > 64) {
        server.send(400, "text/plain; charset=utf-8", "SSID ou senha muito longos.");
        return;
      }
      Serial.printf("[SETUP] Testando Wi-Fi: %s\n", ssid.c_str());
      WiFi.mode(WIFI_AP_STA);
      WiFi.begin(ssid.c_str(), wifiPassword.c_str());
      unsigned long wifiTestStart = millis();
      while (WiFi.status() != WL_CONNECTED && millis() - wifiTestStart < 20000UL) {
        delay(200);
        yield();
      }
      if (WiFi.status() != WL_CONNECTED) {
        Serial.printf("[SETUP] Conexao falhou. Status WiFi: %d\n", (int)WiFi.status());
        WiFi.disconnect(false);
        server.send(200, "text/html; charset=utf-8",
          "<meta name='viewport' content='width=device-width,initial-scale=1'>"
          "<div style='font:16px Arial;background:#0f172a;color:white;padding:25px'>"
          "<h2>Falha na conexao Wi-Fi</h2>"
          "<p>As configuracoes NAO foram salvas. Confira a senha, a rede 2.4 GHz e o sinal.</p>"
          "<a style='color:#60a5fa' href='/'>Voltar e tentar novamente</a></div>");
        return;
      }
      Serial.printf("[SETUP] Wi-Fi validado. IP: %s\n", WiFi.localIP().toString().c_str());

      memset(
        &config,
        0,
        sizeof(config)
      );

      name.toCharArray(
        config.deviceName,
        sizeof(config.deviceName)
      );

      username.toCharArray(
        config.adminUser,
        sizeof(config.adminUser)
      );

      ssid.toCharArray(
        config.wifiSSID,
        sizeof(config.wifiSSID)
      );

      wifiPassword.toCharArray(
        config.wifiPassword,
        sizeof(config.wifiPassword)
      );

      String hash =
        hashPassword(
          adminPassword
        );

      hash.toCharArray(
        config.adminPasswordHash,
        sizeof(
          config.adminPasswordHash
        )
      );

      String host = server.arg("hostname"); host.toLowerCase(); host.trim();
      if (!validHostname(host) || !validApiUrl(server.arg("apiUrl"))) {
        server.send(400, "text/plain", "Hostname ou URL invalida."); return;
      }
      memset(&networkConfig, 0, sizeof(networkConfig));
      host.toCharArray(networkConfig.hostname, sizeof(networkConfig.hostname));
      server.arg("apiUrl").toCharArray(networkConfig.apiUrl, sizeof(networkConfig.apiUrl));
      server.arg("apiToken").toCharArray(networkConfig.apiToken, sizeof(networkConfig.apiToken));

      saveConfig();

      server.send(
        200,
        "text/html",
        "<h2>Configuracao salva.</h2>"
        "<p>Reiniciando...</p>"
      );

      delay(1500);

      ESP.restart();
    }
  );

  // Captive portal

  server.onNotFound(
    []() {
      lastLocalActivity = millis();

      server.sendHeader(
        "Location",
        "http://192.168.4.1",
        true
      );

      server.send(
        302,
        "text/plain",
        ""
      );
    }
  );

  server.begin();
}

// ======================================================
// SERVIDOR NORMAL
// ======================================================

void startNormalServer() {

  configMode = false;

  // Captura o header Cookie para validar a sessão.
  // Coleta cookie de sessao no WebServer do ESP32.
  const char* headersToCollect[] = {"Cookie"};
  server.collectHeaders(headersToCollect, 1);

  // ====================================================
  // LOGIN PAGE
  // ====================================================

  server.on(
    "/login",
    HTTP_GET,
    []() {
      lastLocalActivity = millis();

      if (isAuthenticated()) {

        server.sendHeader(
          "Location",
          "/"
        );

        server.send(
          302,
          "text/plain",
          ""
        );

        return;
      }

      server.send(
        200,
        "text/html",
        loginPage()
      );
    }
  );

  // ====================================================
  // LOGIN
  // ====================================================

  server.on(
    "/login",
    HTTP_POST,
    []() {
      lastLocalActivity = millis();

      String username =
        server.arg(
          "username"
        );

      String password =
        server.arg(
          "password"
        );

      String passwordHash =
        hashPassword(
          password
        );

      if (
        username !=
        String(config.adminUser) ||

        passwordHash !=
        String(
          config.adminPasswordHash
        )
      ) {

        delay(500);

        server.send(
          401,
          "text/html",
          loginPage(
            "Usuário ou senha inválidos."
          )
        );

        return;
      }

      sessionToken =
        generateSessionToken();

      sessionLastActivity =
        millis();

      server.sendHeader(
        "Set-Cookie",
        "PANICO_SESSION=" +
        sessionToken +
        "; Path=/; HttpOnly; SameSite=Strict"
      );

      server.sendHeader(
        "Location",
        "/"
      );

      server.send(
        302,
        "text/plain",
        ""
      );
    }
  );

  // ====================================================
  // LOGOUT
  // ====================================================

  server.on(
    "/logout",
    HTTP_GET,
    []() {
      lastLocalActivity = millis();

      sessionToken = "";

      server.sendHeader(
        "Set-Cookie",
        "PANICO_SESSION=; "
        "Path=/; "
        "Max-Age=0"
      );

      server.sendHeader(
        "Location",
        "/login"
      );

      server.send(
        302,
        "text/plain",
        ""
      );
    }
  );

  // ====================================================
  // DASHBOARD
  // ====================================================

  server.on(
    "/",
    HTTP_GET,
    []() {
      lastLocalActivity = millis();

      if (!isAuthenticated()) {

        server.sendHeader(
          "Location",
          "/login"
        );

        server.send(
          302,
          "text/plain",
          ""
        );

        return;
      }

      server.send(
        200,
        "text/html",
        dashboardPage()
      );
    }
  );

  // ====================================================
  // PORTA: requer login administrativo; liberacao por 5 segundos.
  server.on("/api/door/release", HTTP_POST, []() {
      lastLocalActivity = millis();
    if (!requireAuth()) return;
    // Nao reinicia os 5 segundos se o comando for repetido.
    if (doorReleaseActive && millis() - doorReleaseAt < DOOR_RELEASE_MS) {
      server.send(409, "application/json", "{\"success\":false,\"error\":\"door_release_active\"}");
      return;
    }
    releaseDoor();
    server.send(200, "application/json", "{\"success\":true,\"door_release\":true}");
  });

  // API STATUS
  // ====================================================

  server.on(
    "/api/status",
    HTTP_GET,
    []() {
      lastLocalActivity = millis();

      if (!requireAuth()) {

        return;
      }

      String json = "{";

      json +=
        "\"id\":\"" +
        escapeJSON(
          getDeviceID()
        ) +
        "\",";

      json +=
        "\"name\":\"" +
        escapeJSON(
          String(
            config.deviceName
          )
        ) +
        "\",";

      json +=
        "\"panic\":" +
        String(
          panicActive
          ? "true"
          : "false"
        ) +
        ",";

      json +=
        "\"relay\":" +
        String(
          panicActive
          ? "true"
          : "false"
        ) +
        ",";

      json +=
        "\"ssid\":\"" +
        escapeJSON(
          WiFi.SSID()
        ) +
        "\",";

      json +=
        "\"rssi\":" +
        String(
          WiFi.RSSI()
        ) +
        ",";

      unsigned long doorRemainingMs = 0;
      if (doorReleaseActive) {
        unsigned long elapsed = millis() - doorReleaseAt;
        if (elapsed < DOOR_RELEASE_MS) {
          doorRemainingMs = DOOR_RELEASE_MS - elapsed;
        }
      }
      json += "\"door_release_remaining_ms\":" + String(doorRemainingMs) + ",";

      json +=
        "\"door_sensor\":\"" +
        String(doorSensorStatus()) +
        "\",";

      json +=
        "\"ip\":\"" +
        WiFi.localIP().toString() +
        "\"";

      json += "}";

      server.sendHeader(
        "Cache-Control",
        "no-store"
      );

      server.send(
        200,
        "application/json",
        json
      );
    }
  );

  // ====================================================
  // PÂNICO
  // ====================================================

  server.on(
    "/api/panic",
    HTTP_POST,
    []() {
      lastLocalActivity = millis();

      if (!requireAuth()) {

        return;
      }

      relayOn();

      server.send(
        200,
        "application/json",
        "{\"success\":true,\"panic\":true}"
      );
    }
  );

  // ====================================================
  // DESARMAR
  // ====================================================

  server.on(
    "/api/disarm",
    HTTP_POST,
    []() {
      lastLocalActivity = millis();

      if (!requireAuth()) {

        return;
      }

      relayOff();

      server.send(
        200,
        "application/json",
        "{\"success\":true,\"panic\":false}"
      );
    }
  );

  // ====================================================
  // SETTINGS
  // ====================================================

  server.on("/settings/door-schedule", HTTP_POST, []() {
      lastLocalActivity = millis();
    if (!requireAuth()) return;
    String op = server.arg("openTime"), cl = server.arg("closeTime");
    auto validTime = [](const String &v) -> bool {
      if (v.length() != 5 || v[2] != ':' || !isDigit(v[0]) || !isDigit(v[1]) ||
          !isDigit(v[3]) || !isDigit(v[4])) return false;
      return v.substring(0, 2).toInt() < 24 && v.substring(3, 5).toInt() < 60;
    };
    String tz = server.arg("utcOffset");
    int offset = tz.toInt();
    if (!validTime(op) || !validTime(cl) || op == cl || offset < -12 || offset > 14 ||
        tz != String(offset)) {
      server.send(400, "text/plain", "Horario ou fuso invalido."); return;
    }
    DoorSchedule nextSchedule = doorSchedule;
    nextSchedule.magic = SCHEDULE_MAGIC;
    nextSchedule.openHour = op.substring(0, 2).toInt();
    nextSchedule.openMinute = op.substring(3, 5).toInt();
    nextSchedule.closeHour = cl.substring(0, 2).toInt();
    nextSchedule.closeMinute = cl.substring(3, 5).toInt();
    nextSchedule.utcOffset = offset;
    nextSchedule.enabled = server.hasArg("enabled") ? 1 : 0;
    if (!persistDoorSchedule(nextSchedule)) {
      server.send(500, "text/plain", "Nao foi possivel salvar os horarios. Tente novamente.");
      return;
    }
    markLocalDoorScheduleChange();
    lastDoorCheck = millis() - 1000UL;
    updateDoorSchedule();
    server.sendHeader("Location", "/settings");
    server.send(303, "text/plain", "");
  });

  server.on(
    "/settings",
    HTTP_GET,
    []() {
      lastLocalActivity = millis();

      if (!isAuthenticated()) {

        server.sendHeader(
          "Location",
          "/login"
        );

        server.send(
          302,
          "text/plain",
          ""
        );

        return;
      }

      server.send(
        200,
        "text/html",
        settingsPage()
      );
    }
  );

  // ====================================================
  // ALTERAR NOME
  // ====================================================

  server.on(
    "/settings/device",
    HTTP_POST,
    []() {
      lastLocalActivity = millis();

      if (!isAuthenticated()) {

        server.send(
          401,
          "text/plain",
          "Unauthorized"
        );

        return;
      }

      String name =
        server.arg(
          "deviceName"
        );

      name.trim();

      if (
        name.length() == 0 ||
        name.length() > 32
      ) {

        server.send(
          400,
          "text/plain",
          "Nome invalido."
        );

        return;
      }

      memset(
        config.deviceName,
        0,
        sizeof(
          config.deviceName
        )
      );

      name.toCharArray(
        config.deviceName,
        sizeof(
          config.deviceName
        )
      );

      String host = server.arg("hostname"); host.toLowerCase(); host.trim();
      if (!validHostname(host)) {
        server.send(400, "text/plain", "Hostname invalido."); return;
      }
      bool hostChanged = host != String(networkConfig.hostname);
      String apiUrl = server.arg("apiUrl");
      apiUrl.trim();
      String newToken = server.arg("apiToken");
      if (!validApiUrl(apiUrl) || !apiUrl.startsWith("https://") || apiUrl.length() == 0 ||
          newToken.length() > 64) {
        server.send(400, "text/plain", "URL HTTPS ou token invalido.");
        return;
      }
      host.toCharArray(networkConfig.hostname, sizeof(networkConfig.hostname));
      apiUrl.toCharArray(networkConfig.apiUrl, sizeof(networkConfig.apiUrl));
      if (server.arg("clearApiToken") == "1") networkConfig.apiToken[0] = 0;
      else if (newToken.length()) newToken.toCharArray(networkConfig.apiToken, sizeof(networkConfig.apiToken));
      saveConfig();
      if (hostChanged) beginMDNS();

      server.sendHeader(
        "Location",
        "/settings"
      );

      server.send(
        303,
        "text/plain",
        ""
      );
      delay(500);
      ESP.restart(); // Reinicia a tarefa de API com a nova configuracao.
    }
  );

  // ====================================================
  // SEGURANÇA
  // ====================================================

  server.on(
    "/settings/security",
    HTTP_POST,
    []() {
      lastLocalActivity = millis();

      if (!isAuthenticated()) {

        server.send(
          401,
          "text/plain",
          "Unauthorized"
        );

        return;
      }

      String username =
        server.arg(
          "username"
        );

      String password =
        server.arg(
          "password"
        );

      username.trim();

      if (
        username.length() == 0 ||
        username.length() > 32
      ) {

        server.send(
          400,
          "text/plain",
          "Usuario invalido."
        );

        return;
      }

      memset(
        config.adminUser,
        0,
        sizeof(
          config.adminUser
        )
      );

      username.toCharArray(
        config.adminUser,
        sizeof(
          config.adminUser
        )
      );

      // Só altera senha se
      // tiver sido informada.

      if (
        password.length() > 0
      ) {

        if (
          password.length() < 8
        ) {

          server.send(
            400,
            "text/plain",
            "Senha deve possuir pelo menos 8 caracteres."
          );

          return;
        }

        String hash =
          hashPassword(
            password
          );

        memset(
          config.adminPasswordHash,
          0,
          sizeof(
            config.adminPasswordHash
          )
        );

        hash.toCharArray(
          config.adminPasswordHash,
          sizeof(
            config.adminPasswordHash
          )
        );
      }

      saveConfig();

      // Forçar novo login

      sessionToken = "";

      server.sendHeader(
        "Set-Cookie",
        "PANICO_SESSION=; Path=/; Max-Age=0"
      );

      server.sendHeader(
        "Location",
        "/login"
      );

      server.send(
        303,
        "text/plain",
        ""
      );
    }
  );

  // ====================================================
  // WIFI
  // ====================================================

  server.on(
    "/wifi",
    HTTP_GET,
    []() {
      lastLocalActivity = millis();

      if (!isAuthenticated()) {

        server.sendHeader(
          "Location",
          "/login"
        );

        server.send(
          302,
          "text/plain",
          ""
        );

        return;
      }

      server.send(
        200,
        "text/html",
        wifiPage()
      );
    }
  );

  // ====================================================
  // TROCAR WIFI
  // ====================================================

  server.on(
    "/wifi/save",
    HTTP_POST,
    []() {
      lastLocalActivity = millis();

      if (!isAuthenticated()) {

        server.send(
          401,
          "text/plain",
          "Unauthorized"
        );

        return;
      }

      String newSSID =
        server.arg(
          "ssid"
        );

      String newPassword =
        server.arg(
          "password"
        );

      newSSID.trim();

      if (
        newSSID.length() == 0 ||
        newSSID.length() > 32 ||
        newPassword.length() > 64
      ) {

        server.send(
          400,
          "text/plain",
          "Wi-Fi invalido."
        );

        return;
      }

      // ------------------------------------------------
      // Guardamos temporariamente.
      // NÃO alteramos EEPROM ainda.
      // ------------------------------------------------

      char oldSSID[33];

      char oldPassword[65];

      strcpy(
        oldSSID,
        config.wifiSSID
      );

      strcpy(
        oldPassword,
        config.wifiPassword
      );

      server.send(
        200,
        "text/html",
        "<h2>Testando nova rede...</h2>"
        "<p>O dispositivo tentara conectar.</p>"
      );

      delay(500);

      WiFi.disconnect();

      delay(500);

      bool connected =
        connectWiFi(
          newSSID.c_str(),
          newPassword.c_str(),
          15000
        );

      if (connected) {

        memset(
          config.wifiSSID,
          0,
          sizeof(
            config.wifiSSID
          )
        );

        memset(
          config.wifiPassword,
          0,
          sizeof(
            config.wifiPassword
          )
        );

        newSSID.toCharArray(
          config.wifiSSID,
          sizeof(
            config.wifiSSID
          )
        );

        newPassword.toCharArray(
          config.wifiPassword,
          sizeof(
            config.wifiPassword
          )
        );

        saveConfig();

        delay(1000);

        ESP.restart();
      }

      // Se falhou, volta para a rede antiga.

      Serial.println(
        "Nova rede falhou."
      );

      Serial.println(
        "Voltando para rede anterior."
      );

      WiFi.disconnect();

      delay(500);

      connectWiFi(
        oldSSID,
        oldPassword
      );
    }
  );

  // ====================================================
  // RESTART
  // ====================================================

  server.on(
    "/restart",
    HTTP_POST,
    []() {
      lastLocalActivity = millis();

      if (!isAuthenticated()) {

        server.send(
          401,
          "text/plain",
          "Unauthorized"
        );

        return;
      }

      server.send(
        200,
        "text/html",
        "<h2>Reiniciando...</h2>"
      );

      delay(1000);

      ESP.restart();
    }
  );

  // ====================================================
  // FACTORY RESET
  // ====================================================

  server.on(
    "/factory-reset",
    HTTP_POST,
    []() {
      lastLocalActivity = millis();

      if (!isAuthenticated()) {

        server.send(
          401,
          "text/plain",
          "Unauthorized"
        );

        return;
      }

      server.send(
        200,
        "text/html",
        "<h2>Restaurando configuracoes...</h2>"
      );

      delay(1000);

      factoryReset();
    }
  );

  // ====================================================
  // 404
  // ====================================================

  server.onNotFound(
    []() {
      lastLocalActivity = millis();

      server.send(
        404,
        "text/plain",
        "Not Found"
      );
    }
  );

  server.begin();

  Serial.println();
  Serial.println(
    "Servidor iniciado."
  );

  Serial.print(
    "Nome: "
  );

  Serial.println(
    config.deviceName
  );

  Serial.print(
    "ID: "
  );

  Serial.println(
    getDeviceID()
  );

  Serial.print(
    "Dashboard: http://"
  );

  Serial.println(
    WiFi.localIP()
  );
}

// ======================================================
// BOTÃO PÂNICO
// ======================================================

void checkPanicButton() {

  bool button =
    digitalRead(
      PANIC_PIN
    );

  if (
    button == LOW &&
    lastPanicButton == HIGH
  ) {

    delay(30);

    if (
      digitalRead(
        PANIC_PIN
      ) == LOW
    ) {

      relayOn();
    }
  }

  lastPanicButton =
    button;
}

// ======================================================
// BOTÃO CONFIG
// ======================================================

void checkConfigButton() {

  bool button =
    digitalRead(
      CONFIG_PIN
    );

  if (button == LOW) {

    if (
      !configButtonHolding
    ) {

      configButtonHolding =
        true;

      resetAlreadyTriggered =
        false;

      configPressedAt =
        millis();
    }

    unsigned long duration =
      millis() -
      configPressedAt;

    // 10 segundos:
    // reset completo

    if (
      duration >= 10000 &&
      !resetAlreadyTriggered
    ) {

      resetAlreadyTriggered =
        true;

      factoryReset();
    }
  }

  else {

    if (
      configButtonHolding
    ) {

      unsigned long duration =
        millis() -
        configPressedAt;

      // 3 até 10 segundos:
      // restart

      if (
        duration >= 3000 &&
        duration < 10000
      ) {

        delay(300);

        ESP.restart();
      }
    }

    configButtonHolding =
      false;

    resetAlreadyTriggered =
      false;
  }
}

// ======================================================
// SETUP
// ======================================================

void setup() {

  Serial.begin(
    115200
  );

  delay(700);

  Serial.println();
  Serial.println();
  Serial.println(
    "=============================="
  );

  Serial.println(F(" CENTRAL DE PANICO ESP32 V8.2 AGENDA / HTTPS / FreeRTOS "));
  Serial.printf("[BOOT] reset=%s | GPIO porta=%d | sirene=%d | sensor=%d\n",
                esp_reset_reason_name(), DOOR_RELAY_PIN, RELAY_PIN, DOOR_SENSOR_PIN);

  Serial.println(
    "=============================="
  );

  Serial.print(
    "Device ID: "
  );

  Serial.println(
    getDeviceID()
  );

  // ----------------------------------------------------
  // RELÉ
  // ----------------------------------------------------

  // Define o nivel de repouso ANTES de habilitar a saida.
  // Obs.: isto so vale depois que o firmware comeca a executar;
  // durante o boot o hardware deve manter o rele desligado.
  // Saidas em estado seguro ao iniciar.
  digitalWrite(DOOR_RELAY_PIN, DOOR_RELAY_OFF);
  pinMode(DOOR_RELAY_PIN, OUTPUT);
  doorOutputOn = false;
  pinMode(WIFI_LED_PIN, OUTPUT);
  digitalWrite(WIFI_LED_PIN, HIGH);

  pinMode(
    RELAY_PIN,
    OUTPUT
  );

  digitalWrite(
    RELAY_PIN,
    RELAY_OFF
  );

  panicActive = false;
  initDoorSensor();

  // ----------------------------------------------------
  // BOTÕES
  // ----------------------------------------------------

  pinMode(
    PANIC_PIN,
    INPUT_PULLUP
  );

  pinMode(
    CONFIG_PIN,
    INPUT_PULLUP
  );

  // ----------------------------------------------------
  // EEPROM
  // ----------------------------------------------------

  EEPROM.begin(
    EEPROM_SIZE
  );
  loadMQTTConfig();

  // ----------------------------------------------------
  // RANDOM
  // ----------------------------------------------------

  randomSeed(
    esp32ChipId() ^
    micros()
  );

  // ----------------------------------------------------
  // CONFIGURAÇÃO
  // ----------------------------------------------------

  if (!loadConfig()) {

    startSetupPortal();

    return;
  }

  Serial.print(
    "Dispositivo: "
  );

  Serial.println(
    config.deviceName
  );

  // ----------------------------------------------------
  // WIFI
  // ----------------------------------------------------

  bool connected =
    connectWiFi(
      config.wifiSSID,
      config.wifiPassword
    );

  if (!connected) {

    Serial.println(
      "Wi-Fi salvo indisponivel."
    );

    Serial.println(
      "Abrindo portal..."
    );

    startSetupPortal();

    return;
  }

  WiFi.setAutoReconnect(
    true
  );

  // ----------------------------------------------------
  // WEB SERVER
  // ----------------------------------------------------

  beginMDNS();
  previousWifiConnected = true;
  // MQTT desativado na V8: comunicacao exclusiva por HTTPS GET/POST.
  // Configuracoes MQTT antigas permanecem armazenadas para compatibilidade.
  startNormalServer();
  startApiWorker();
}

// ======================================================
// LOOP
// ======================================================

void loop() {

  if (configMode) {

    dnsServer.processNextRequest();
  }

  server.handleClient();

  checkPanicButton();
  monitorDoorSensor();

  checkConfigButton();
  // ESPmDNS no ESP32 funciona sem MDNS.update().
  updateDoor();
  updateWifiLed();
  processRemoteCommands(); // aplica comandos da API na tarefa local
  processDoorScheduleSync();

  // Atende requisicoes locais que chegaram durante o processamento.
  server.handleClient();
  yield();
}
