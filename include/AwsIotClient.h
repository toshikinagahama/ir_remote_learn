#ifndef AWSIOTCLIENT_H
#define AWSIOTCLIENT_H

#include <Arduino.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>

/**
 * @brief AWS IoT Core (Device Shadow) とのMQTT/TLS接続を担当
 * shadowのdeltaを受信→既存のenqueue()イベントバスへ変換して投入する薄いアダプタ。
 * BLEと同じ「外部入力→enqueue()→既存State」の経路を通すため、State側の新規ロジックは持たない。
 * 専用FreeRTOSタスク(main.cppのawsIotTaskFunc)から継続的にloop()が呼ばれる想定。
 */
class AwsIotClient {
public:
  void begin();
  void loop();  // 接続維持・メッセージ処理。専用タスクから毎回呼ばれる

  // 現在のエアコン状態をshadowのreportedへ反映する(AcApplyState後などに呼ぶ)
  void publishAcState();
  // ラベル付きスロット一覧をshadowのreportedへ反映する(Alexa Discoveryの元データ)
  void publishSlots();

  // MQTT 接続が今つながっているか
  bool isConnected() { return mqttClient_.connected(); }

  // 最後にAWSからメッセージを受け取った時刻(millis)。0ならまだ一度も無い。
  // 5秒おきのshadow/getに返事が来るので、これが古ければ見かけの接続状態に関わらず通信は死んでいる。
  // 別タスク(CloudGuard)から読む
  uint32_t lastRxMs() const { return lastRxMs_; }

private:
  WiFiClientSecure tlsClient_;
  PubSubClient mqttClient_{tlsClient_};
  bool subscribed_ = false;
  bool timeSynced_ = false;
  volatile uint32_t lastRxMs_ = 0;

  bool ensureTimeSynced();  // TLS証明書の有効期限検証にはNTP時刻同期が必須(RTC電池が無いため)
  void ensureConnected();
  void onMessage(char *topic, uint8_t *payload, unsigned int length);
  void processDelta(JsonObject state);
  static void onMessageTrampoline(char *topic, uint8_t *payload, unsigned int length);
};

extern AwsIotClient awsIotClient;

#endif // AWSIOTCLIENT_H
