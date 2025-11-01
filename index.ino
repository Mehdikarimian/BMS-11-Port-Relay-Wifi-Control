#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <PubSubClient.h>

// ---------------------- تنظیمات شبکه و MQTT ----------------------
const char* ssid = "TP-Link_06CC";
const char* password = "Mehdi@7276193";

const long STM32_BAUD_RATE = 9600;
const int MAX_RELAYS = 11; // رله‌های 0 تا 10

const char* mqtt_server = "192.168.0.138";
const int mqtt_port = 1883;
const char* mqtt_client_id = "ESP_Relay_Controller";
const char* mqtt_username = "mqttuser";
const char* mqtt_password = "100200300Aa.";

// تاپیک فرمان سراسری (روشن/خاموش همه لایت‌ها)
const char* mqtt_global_command_topic = "homeassistant/light/all_relays/command";

// ---------------------- رله ویژه (چراغ سه حالته) ----------------------
const int SPECIAL_RELAY_ID = 4;

// برای رله ۴ ما مود داخلی رو نگه می‌داریم فقط برای خودمون
// 0 = WHITE
// 1 = YELLOW
// 2 = NATURAL
int specialRelayMode = 0;

// وضعیت گزارش‌شده هر رله برای HA (0=OFF, 1=ON)
int relayStates[MAX_RELAYS] = {0};

ESP8266WebServer server(80);
WiFiClient espClient;
PubSubClient mqttClient(espClient);

// ---------------------- CRC و ارسال فرمان سریال به STM32 ----------------------
uint16_t calculateCRC(const uint8_t *data, size_t length) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < length; i++) {
    crc ^= data[i];
    for (int j = 0; j < 8; j++) {
      if (crc & 0x0001) {
        crc >>= 1;
        crc ^= 0xA001;
      } else {
        crc >>= 1;
      }
    }
  }
  return crc;
}

// ارسال فرمان خام به باس (هر رله رو ON یا OFF کن)
void sendCommandRaw(int relayId, int targetState) {
  uint8_t commandBody[9] = {
    0x01, 0x10,
    0x00, 0x00,
    0x00, 0x01,
    0x09,
    0x00,
    0x00
  };

  uint8_t fullCommand[11];

  // آدرس رجیستر/کانال = شماره رله
  commandBody[3] = (uint8_t)relayId;

  // وضعیت 1=روشن 0=خاموش
  commandBody[8] = (targetState == 1) ? 0x01 : 0x00;

  memcpy(fullCommand, commandBody, 9);

  uint16_t crc = calculateCRC(commandBody, 9);
  fullCommand[9]  = (uint8_t)(crc);       // CRC Low
  fullCommand[10] = (uint8_t)(crc >> 8);  // CRC High

  Serial.write(fullCommand, 11);
}

// یک پالس خیلی سریع برای رله
// این مخصوص چراغ سه‌حالته‌ست: با هر پالس حالتش عوض می‌شه
void pulseRelay(int relayId) {
  sendCommandRaw(relayId, 1);
  sendCommandRaw(relayId, 0);
}

// ---------------------- MQTT پابلیش وضعیت ----------------------
void publishRelayStateToMqtt(int relayId) {
  String stateTopic = String("homeassistant/light/relay_") + String(relayId) + "/state";
  String payload = (relayStates[relayId] == 1) ? "ON" : "OFF";
  mqttClient.publish(stateTopic.c_str(), payload.c_str(), true);
}

// ---------------------- کنترل رله‌های معمولی (به جز رله ۴) ----------------------
void setRelayStateNormal(int relayId, int targetState) {
  if (relayId == SPECIAL_RELAY_ID) {
    // رله ۴ منطق خودش رو داره
    return;
  }

  if (relayStates[relayId] != targetState) {
    sendCommandRaw(relayId, targetState);
    relayStates[relayId] = targetState;
  }

  publishRelayStateToMqtt(relayId);
}

// ---------------------- کنترل رله ۴ (سه حالته) ----------------------

// خاموش کامل: برق رو قطع کن و به HA بگو OFF
void specialRelayOff() {
  sendCommandRaw(SPECIAL_RELAY_ID, 0);  // قطع پاور
  relayStates[SPECIAL_RELAY_ID] = 0;
  publishRelayStateToMqtt(SPECIAL_RELAY_ID);
  // specialRelayMode حفظ می‌شه برای بعدا، فقط لامپ خاموشه
}

// روشن کردن از دید کاربر:
// چون توی HA فقط ON/OFF داری و افکت جدا نداری، ما معنی ON رو می‌کنیم «برو مود بعدی».
// یعنی هر بار کاربر ON می‌زنه، چراغ می‌ره حالت بعدی (white → yellow → natural → white...)
void specialRelayOnCycleToNextMode() {
  pulseRelay(SPECIAL_RELAY_ID);
  specialRelayMode = (specialRelayMode + 1) % 3;

  relayStates[SPECIAL_RELAY_ID] = 1;
  publishRelayStateToMqtt(SPECIAL_RELAY_ID);
}

// اگر نمی‌خوای هر ON مود رو عوض کنه و فقط می‌خوای "روشن بمونه همون حالت قبلیش"،
// می‌تونی به جای specialRelayOnCycleToNextMode از این یکی استفاده کنی:
//
// void specialRelayOnKeepSameMode() {
//   sendCommandRaw(SPECIAL_RELAY_ID, 1);  // فقط روشن کن
//   relayStates[SPECIAL_RELAY_ID] = 1;
//   publishRelayStateToMqtt(SPECIAL_RELAY_ID);
// }

// ---------------------- Home Assistant Discovery ----------------------
// برای هر رله یک light ساده تعریف می‌کنیم (فقط ON/OFF)
// بدون effect_list و بدون select
void sendDiscoveryForRelay(int relayId) {
  String deviceName  = String("Relay ") + String(relayId);
  String uniqueId    = String(mqtt_client_id) + "_" + String(relayId);

  String configTopic  = String("homeassistant/light/relay_") + String(relayId) + "/config";
  String stateTopic   = String("homeassistant/light/relay_") + String(relayId) + "/state";
  String commandTopic = String("homeassistant/light/relay_") + String(relayId) + "/command";

  String payload = "{";
  payload += "\"name\":\"" + deviceName + "\",";
  payload += "\"unique_id\":\"" + uniqueId + "\",";
  payload += "\"state_topic\":\"" + stateTopic + "\",";
  payload += "\"command_topic\":\"" + commandTopic + "\",";
  payload += "\"payload_on\":\"ON\",";
  payload += "\"payload_off\":\"OFF\"";
  payload += "}";

  mqttClient.publish(configTopic.c_str(), payload.c_str(), true);
}

// ---------------------- MQTT Callback ----------------------
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String topicStr = String(topic);
  String payloadStr = "";
  for (unsigned int i = 0; i < length; i++) {
    payloadStr += (char)payload[i];
  }
  payloadStr.toUpperCase(); // "on" → "ON", "off" → "OFF"

  // 1. فرمان گلوبال (همه ON یا همه OFF)
  if (topicStr == mqtt_global_command_topic) {
    int targetState = (payloadStr == "ON") ? 1 : 0;

    for (int i = 0; i < MAX_RELAYS; i++) {
      if (i == SPECIAL_RELAY_ID) {
        if (targetState == 1) {
          specialRelayOnCycleToNextMode();
        } else {
          specialRelayOff();
        }
      } else {
        setRelayStateNormal(i, targetState);
      }
    }
    return;
  }

  // 2. فرمان تکی از HA
  // الگو: homeassistant/light/relay_X/command
  int relayId = -1;
  {
    int lastSlash = topicStr.lastIndexOf('/');
    int secondLastSlash = topicStr.lastIndexOf('/', lastSlash - 1);
    String idStr = topicStr.substring(secondLastSlash + 1, lastSlash); // "relay_7"
    if (idStr.startsWith("relay_")) {
      relayId = idStr.substring(6).toInt();
    }
  }

  if (relayId < 0 || relayId >= MAX_RELAYS) {
    return;
  }

  if (relayId == SPECIAL_RELAY_ID) {
    if (payloadStr == "OFF") {
      specialRelayOff();
    } else {
      // برای این رله، ON = برو مود بعدی
      specialRelayOnCycleToNextMode();
    }
    return;
  }

  // بقیه رله‌ها
  int targetState = (payloadStr == "ON") ? 1 : 0;
  setRelayStateNormal(relayId, targetState);
}

// ---------------------- MQTT اتصال مجدد ----------------------
void reconnectMqtt() {
  while (!mqttClient.connected()) {
    if (mqttClient.connect(mqtt_client_id, mqtt_username, mqtt_password)) {

      // Subscribe فرمان تکی هر رله
      for (int i = 0; i < MAX_RELAYS; i++) {
        String cmdTopic = String("homeassistant/light/relay_") + String(i) + "/command";
        mqttClient.subscribe(cmdTopic.c_str());
      }

      // Subscribe فرمان گلوبال
      mqttClient.subscribe(mqtt_global_command_topic);

      // Discovery برای همه رله‌ها
      for (int i = 0; i < MAX_RELAYS; i++) {
        sendDiscoveryForRelay(i);
      }

      // پابلیش وضعیت فعلی (retain)
      for (int i = 0; i < MAX_RELAYS; i++) {
        publishRelayStateToMqtt(i);
      }

    } else {
      delay(2000);
    }
  }
}

// ---------------------- وب سرور محلی برای تست دستی ----------------------
void handleCommand() {
  // POST /command
  // پارامترها:
  // action = set_on / set_off
  // value = شماره رله (0..10)
  if (server.method() != HTTP_POST || !server.hasArg("action") || !server.hasArg("value")) {
    server.send(400, "text/plain", "Invalid request or missing parameters.");
    return;
  }

  String action = server.arg("action");
  int relayId = server.arg("value").toInt();

  if (relayId < 0 || relayId >= MAX_RELAYS) {
    server.send(400, "text/plain", "Invalid relay ID (0-10).");
    return;
  }

  if (relayId == SPECIAL_RELAY_ID) {
    if (action == "set_off") {
      specialRelayOff();
      server.send(200, "text/plain", "Relay 4 OFF");
    } else {
      specialRelayOnCycleToNextMode();
      server.send(200, "text/plain", "Relay 4 -> next mode (cycled ON)");
    }
    return;
  }

  if (action == "set_on") {
    setRelayStateNormal(relayId, 1);
    server.send(200, "text/plain", "Relay " + String(relayId) + " ON");
  } else if (action == "set_off") {
    setRelayStateNormal(relayId, 0);
    server.send(200, "text/plain", "Relay " + String(relayId) + " OFF");
  } else {
    server.send(400, "text/plain", "Unknown action. Use set_on/set_off.");
  }
}

void handleNotFound() {
  server.send(404, "text/plain", "Not Found");
}

// ---------------------- setup / loop ----------------------
void setup() {
  Serial.begin(STM32_BAUD_RATE);

  WiFi.begin(ssid, password);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
  }

  mqttClient.setServer(mqtt_server, mqtt_port);
  mqttClient.setCallback(mqttCallback);

  server.on("/command", HTTP_POST, handleCommand);
  server.onNotFound(handleNotFound);
  server.begin();
}

void loop() {
  if (!mqttClient.connected()) {
    reconnectMqtt();
  }
  mqttClient.loop();
  server.handleClient();
}
