/*
 * Copyright Marc Ketel
 * SPDX-License-Identifier: Apache-2.0
 */

#include <Arduino.h>

#include <ESP8266WiFi.h>
#include <ESP8266mDNS.h>
#include <Ticker.h>

#include "AppConfig.h"
#include "DisplayManager.h"
#include "SerialCliCommands.h"
#include <AsyncMqttClient.h>
#include <ESPAsyncWebServer.h>
#include <ESPAsyncWiFiManager.h>

#include <NTPClient.h>


#define ESP8266_DRD_USE_RTC       true
#define DOUBLERESETDETECTOR_DEBUG true
#define DRD_TIMEOUT               2
#define DRD_ADDRESS               0

#define OFFSET_FROM_UTC 1
#include <ESP_DoubleResetDetector.h>
DoubleResetDetector *drd;

static cli::SerialCli serialCli([](const char *data, size_t len) {
    Serial.write(data, len);
},
                                "n-teller - Serial Commands");

DisplayManager display(13, 14, 15);

AsyncWebServer server(80);
DNSServer dns;

String name;

const char *ntp_server = "nl.pool.ntp.org";
AsyncMqttClient mqttClient;
Ticker mqttReconnectTimer;

WiFiEventHandler wifiConnectHandler;
WiFiEventHandler wifiDisconnectHandler;

WiFiUDP ntpUDP;

// By default 'pool.ntp.org' is used with 60 seconds update interval and
// no offset
// Here we specify to use pool.ntp.org, but also set the time offset
// as one hour ahead and set to check and update each hour

NTPClient timeClient(ntpUDP, ntp_server, 3600*OFFSET_FROM_UTC, 600000);


void connectToMqtt() {
    Serial.println("Connecting to MQTT server");
    mqttClient.connect();
}

static AsyncWiFiManager *portalManager = nullptr;
static bool portalActive = false;
static int16_t checkedin = 0;
static uint8_t state = 0;

bool isConfigPortalActive() {
    return portalActive;
}

bool startConfigPortal() {
    if (portalActive) {
        return true;
    }

    Serial.println("Starting wifimanager.");
    portalActive = true;
    display.showText("_AP_");

    if (portalManager == nullptr) {
        portalManager = new AsyncWiFiManager(&server, &dns);
        portalManager->setTimeout(300);
        portalManager->setSaveConfigCallback([]() {
            if (portalManager == nullptr) {
                return;
            }
            const String ssid = portalManager->getConfiguredSTASSID();
            const String password = portalManager->getConfiguredSTAPassword();
            if (ssid.length() > 0) {
                appConfig.saveWifi(ssid.c_str(), password.c_str());
            }
        });
    }
    portalManager->startConfigPortalModeless(name.c_str(), nullptr);
    return true;
}

void stopConfigPortal() {
    if (!portalActive) {
        return;
    }
    server.reset();
    dns.stop();
    portalActive = false;
    WiFi.mode(WIFI_STA);
    display.displayNumber(checkedin, state);
}

void onWifiConnect(const WiFiEventStationModeGotIP &event) {
    if (!portalActive) {
        display.showText("viFi");
    }
    Serial.println("WiFi connected.");
    connectToMqtt();
}

void onWifiDisconnect(const WiFiEventStationModeDisconnected &event) {
    Serial.println("WiFi has disconnected.");
    mqttReconnectTimer.detach();
}

void onMqttSubscribe(uint16_t packetId, uint8_t qos) {
    Serial.println("Subscription to topic acknowledged.");
}

void onMqttConnect(bool sessionPresent) {
    if (!portalActive) {
        display.showText("MQtt");
    }
    Serial.println("Connected to MQTT server.");
    Serial.println("Subscribing topics.");
    mqttClient.subscribe(appConfig.checkedInTopic(), 0);
    mqttClient.subscribe(appConfig.stateTopic(), 0);
    mqttClient.subscribe("revspace/sensors/knmi/6215/temperature-10cm", 0);
}

void onMqttDisconnect(AsyncMqttClientDisconnectReason reason) {
    Serial.println("I seem to be disconnected from the MQTT server.");
    if (WiFi.isConnected()) {
        Serial.println("Lets reconnect to MQTT server.");
        mqttReconnectTimer.once(2, connectToMqtt);
    }
}

void onMqttMessage(char *topic, char *payload, AsyncMqttClientMessageProperties properties, size_t len, size_t index, size_t total) {
    String topicString = topic;

    Serial.print("A MQTT message has arrived on topic: ");
    Serial.println(topicString);

    // Do nothing if unexpected length is being published.
    if (len > 32) {
        Serial.println("Ignoring payload.");
        return;
    }

    Serial.print("MQTT payload: ");

    char payloadChars[len + 1];
    for (uint8_t i = 0; i < len; i++) {
        payloadChars[i] = payload[i];
    }
    payloadChars[len] = '\0';

    String payloadString = payloadChars;

    Serial.println(payloadString);

    if (topicString == appConfig.checkedInTopic()) {
        checkedin = payloadString.toInt();
    }

    if (topicString == appConfig.stateTopic()) {
        state = (payloadString == "open");
    }

    if (topicString == "revspace/sensors/knmi/6215/temperature-10cm") {
        uint16_t milligradeT;
        milligradeT = round(payloadString.toFloat()*10.0);
        Serial.printf("milligradeT = %d\n", milligradeT);
        display.displayTemp(payloadString.toFloat()*10.0);
    }

    if (!portalActive) {
        display.displayNumber(checkedin, state);
    }
}

void setup() {
    drd = new DoubleResetDetector(DRD_TIMEOUT, DRD_ADDRESS);

    Serial.begin(115200);

    Serial.println("setup() starting.");

    if (!appConfig.begin()) {
        Serial.println("ConfigStore initialization failed.");
    }
    registerSerialCliCommands(serialCli);
    name = appConfig.hostname();

    Serial.print("Hello there! My hostname is ");
    Serial.println(name);

    Serial.println("Configuring MAX7219.");
    display.initialize();

    Serial.println("Starting WiFi.");
    WiFi.hostname(name.c_str());
    WiFi.setSleepMode(WIFI_NONE_SLEEP);

    if (drd->detectDoubleReset()) {
        Serial.println("Double reset detected. Starting wifimanager.");
        if (!startConfigPortal()) {
            ESP.restart();
        }
    } else if (appConfig.wifiNetworkCount() > 0) {
        const config::WifiNetwork &network = appConfig.wifiNetwork(0);
        WiFi.begin(network.ssid, network.pass);
    } else if (!startConfigPortal()) {
        ESP.restart();
    }

    wifiConnectHandler = WiFi.onStationModeGotIP(onWifiConnect);
    wifiDisconnectHandler = WiFi.onStationModeDisconnected(onWifiDisconnect);

    mqttClient.onConnect(onMqttConnect);
    mqttClient.onDisconnect(onMqttDisconnect);
    mqttClient.onSubscribe(onMqttSubscribe);
    mqttClient.onMessage(onMqttMessage);
    mqttClient.setClientId(name.c_str());
    mqttClient.setServer(appConfig.mqttBroker(), appConfig.mqttPort());

    if (!MDNS.begin(name.c_str())) {
        Serial.println("Error starting mDNS.");
    } else {
        Serial.println("mDNS started.");
    }

    Serial.println("Configuring async webserver.");
    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
        request->send(200, "text/plain", name);
    });

    timeClient.begin();

    timeClient.setUpdateInterval(720000);
 
    Serial.println("setup() done.");

}

void loop() {
    while (Serial.available()) {
        serialCli.feed(static_cast<char>(Serial.read()));
    }
    if (portalActive && portalManager != nullptr) {
        portalManager->loop();
    }
    MDNS.update();
    drd->loop();
    
    // Get time from NTPclient
    timeClient.update();

    //display.displayTemp( (timeClient.getSeconds() -30 ) * 5 );
    int seconds = timeClient.getSeconds();
    switch ( (seconds/10) % 3 ) {
        case 0:
            display.displayTime(timeClient.getHours(), timeClient.getMinutes());
            break;
        default:
        case 1:
            display.toggleDisplay(DisplayManager::nteller);
            break;
        case 2:
            display.toggleDisplay(DisplayManager::thermometer);
            break;
    }
 
}