#include <Arduino.h>
#include <esp_bt.h>
#include <Preferences.h>

#include "common/MyGlobal.h"
#include "states/StateManager.h"
#include "states/StateAdvertise.h"
#include "states/StateIdle.h"
#include "states/StateLearning.h"

// ピン配置（ESP32-DEVKITC-VIE ストラッピングピン回避）
const uint16_t kRecvPin = 27;      // VS1838B OUT
const uint16_t kSendPin = 26;      // SGN119 (トランジスタ駆動)

static StateManager stateManager;

/**
 * @brief BLEを止めてAWS IoT(TLS)接続用にメモリを空ける。
 * BLE+WiFi+TLSを同時に賄うだけのヒープが無いための排他運用。
 * 切り替えたことは NVS に保存し、次回起動時もクラウドモードで立ち上げる
 * (停電・再起動のたびに BLE で切り替え直さなくてよいように)。
 * BLE モードへ戻すには、起動後 BOOT_MODE_SELECT_MS 以内に BOOT ボタン(GPIO0)を押す。
 */
static const uint8_t kBootButtonPin = 0;          // DevKitC の BOOT ボタン
static const uint32_t BOOT_MODE_SELECT_MS = 3000; // 起動直後に BOOT を押せる時間
// 保存済みクラウドモードで起動したのに、この時間内に一度も AWS IoT に繋がらなければ
// BLE モードへ戻す(WiFi パスワード変更等で、BLE で設定し直せず詰むのを防ぐ)
static const uint32_t CLOUD_BOOT_CONNECT_TIMEOUT_MS = 3UL * 60UL * 1000UL;
static bool s_cloudBootPending = false; // 保存フラグで起動し、まだ一度も繋がっていない

static bool loadCloudModeFlag()
{
  Preferences prefs;
  prefs.begin("boot", true);
  bool cloud = prefs.getBool("cloud", false);
  prefs.end();
  return cloud;
}

static void saveCloudModeFlag(bool cloud)
{
  Preferences prefs;
  prefs.begin("boot", false);
  prefs.putBool("cloud", cloud);
  prefs.end();
}

// 起動直後の数秒間 BOOT ボタンを見張る。押されたら true
// (GPIO0 は電源投入時に押していると書き込みモードになるので、起動後に押してもらう)
static bool bootButtonPressedWithin(uint32_t ms)
{
  pinMode(kBootButtonPin, INPUT_PULLUP);
  uint32_t start = millis();
  while (millis() - start < ms)
  {
    if (digitalRead(kBootButtonPin) == LOW)
      return true;
    delay(10);
  }
  return false;
}

void enterCloudMode()
{
  Serial.println("Switching to CLOUD mode: stopping BLE to free memory for AWS IoT TLS");
  ble->notify("mode,cloud_switching");
  delay(300);  // notifyが実際に送信されるまでの猶予

  ble->advertiseStop();
  BLEDevice::deinit(true);

  g_cloudModeActive = true;
  saveCloudModeFlag(true);
  Serial.println("BLE stopped. AWS IoT connection will proceed via awsIotTaskFunc.");
}

/**
 * @brief 【FreeRTOS Task】AWS IoT Core(Device Shadow)接続の維持 (Priority 1)
 * WiFi接続後、常時MQTT接続を維持しshadow deltaを受信し続ける
 */
void awsIotTaskFunc(void *arg)
{
  while (1)
  {
    awsIotClient.loop();

    if (s_cloudBootPending)
    {
      if (awsIotClient.isConnected())
      {
        s_cloudBootPending = false; // 一度繋がれば以後の切断では戻さない(一時障害は再接続を待つ)
        Serial.println("Cloud boot: AWS IoT connected, keeping CLOUD mode");
      }
      else if (millis() > CLOUD_BOOT_CONNECT_TIMEOUT_MS)
      {
        Serial.println("Cloud boot: no AWS IoT connection since boot -> fallback to BLE mode");
        saveCloudModeFlag(false);
        delay(100);
        ESP.restart();
      }
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

/**
 * @brief 【FreeRTOS Task】STATE_LEARNING中のみ動作するIR受信ポーリングタスク (Priority 2)
 * StateLearning::onEnter() の xTaskNotifyGive() で起床する
 */
void irLearnTaskFunc(void *arg)
{
  while (1)
  {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    irController.resumeReceiver();
    uint32_t start = millis();
    bool done = false;

    while (!done && stateManager.getCurrentStateID() == STATE_LEARNING)
    {
      if (irController.pollDecode())
      {
        if (irController.storeLastDecodeToSlot(g_learnTargetSlot))
        {
          enqueue(EVT_IR_LEARN_SUCCESS);
        }
        else
        {
          enqueue(EVT_IR_LEARN_UNKNOWN);
        }
        done = true;
      }
      else if (millis() - start > kLearnTimeoutMs)
      {
        enqueue(EVT_IR_LEARN_TIMEOUT);
        done = true;
      }
      else
      {
        vTaskDelay(pdMS_TO_TICKS(10));
      }
    }
  }
}

void setup()
{
  Serial.begin(115200);
  delay(500);
  Serial.println("Booting IR-Remote-ESP32");

  bool cloudBoot = loadCloudModeFlag();
  if (cloudBoot)
  {
    Serial.printf("Saved mode: CLOUD. Press BOOT within %lu ms to start in BLE mode\n",
                  (unsigned long)BOOT_MODE_SELECT_MS);
    if (bootButtonPressedWithin(BOOT_MODE_SELECT_MS))
    {
      Serial.println("BOOT pressed -> BLE mode (saved flag cleared)");
      saveCloudModeFlag(false);
      cloudBoot = false;
    }
  }

  // BLEのみ使用しClassic Bluetoothは不要なため、esp_bt_controller_init()より前に
  // Classic BT用メモリを解放しておく(WiFi+TLS(mbedTLS)がヒープ不足で
  // "SSL - Memory allocation failed"になるのを防ぐ、数十KB単位で空く)
  esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);

  init_event_queue();

  static StateAdvertise sAdvertise;
  static StateIdle      sIdle;
  static StateLearning  sLearning;
  stateManager.registerState(&sAdvertise);
  stateManager.registerState(&sIdle);
  stateManager.registerState(&sLearning);

  if (cloudBoot)
  {
    // BLE は一切起動せず、BLE 用メモリもすべて解放して AWS IoT(TLS) に回す
    esp_bt_controller_mem_release(ESP_BT_MODE_BTDM);
    g_cloudModeActive = true;
    s_cloudBootPending = true;
    Serial.println("Starting in CLOUD mode (BLE disabled)");
  }
  else
  {
    ble->initialize();
  }
  irController.begin(kRecvPin, kSendPin);
  wifiManager.begin();
  awsIotClient.begin();

  stateManager.changeState(STATE_ADVERTISE);

  xTaskCreatePinnedToCore(irLearnTaskFunc, "IrLearnTask", 4096, NULL, 2, &hLearnTask, 1);
  // mbedTLSのTLSハンドシェイク(RSA)はスタック消費が大きく、8KBだと不足して
  // スタックオーバーフロー→隣接メモリ破損(間欠的なPKパースエラー等)を起こすことがあるため増量
  xTaskCreatePinnedToCore(awsIotTaskFunc, "AwsIotTask", 16384, NULL, 1, NULL, 1);
}

/**
 * @brief 【Main Task / loop()】イベントディスパッチ
 */
void loop()
{
  MyEvent event = dequeue(portMAX_DELAY);
  if (event.id == EVT_CMD_ENABLE_CLOUD_MODE)
  {
    enterCloudMode();
    return;
  }
  if (event.id != EVT_NOP)
  {
    stateManager.handleEvent(&event);
  }
}
