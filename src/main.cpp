#include <Arduino.h>
#include <esp_bt.h>
#include <Preferences.h>

#include "CloudGuard.h"
#include "common/MyGlobal.h"
#include "states/StateManager.h"
#include "states/StateAdvertise.h"
#include "states/StateIdle.h"
#include "states/StateLearning.h"

// ピン配置（ESP32-DEVKITC-VIE ストラッピングピン回避）
const uint16_t kRecvPin = 27;      // VS1838B OUT
const uint16_t kSendPin = 26;      // SGN119 (トランジスタ駆動)

StateManager stateManager; // CloudGuard からも参照する

/**
 * @brief BLEを止めてAWS IoT(TLS)接続用にメモリを空ける。
 * BLE+WiFi+TLSを同時に賄うだけのヒープが無いための排他運用。
 * 切り替えたことは NVS に保存し、次回起動時もクラウドモードで立ち上げる
 * (停電・再起動のたびに BLE で切り替え直さなくてよいように)。
 * BLE モードへ戻すには、起動後 BOOT_MODE_SELECT_MS 以内に BOOT ボタン(GPIO0)を押す。
 */
static const uint8_t kBootButtonPin = 0;          // DevKitC の BOOT ボタン
static const uint32_t BOOT_MODE_SELECT_MS = 3000; // 起動直後に BOOT を押せる時間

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

#ifdef GUARD_TEST
#include <WiFi.h>
static volatile bool g_testHang = false;
RTC_NOINIT_ATTR uint32_t g_testNoApMagic; // 再起動をまたいで「ルーター停止中」を続ける
#endif

/**
 * @brief 【FreeRTOS Task】AWS IoT Core(Device Shadow)接続の維持 (Priority 1)
 * WiFi接続後、常時MQTT接続を維持しshadow deltaを受信し続ける
 */
void awsIotTaskFunc(void *arg)
{
  while (1)
  {
    awsIotClient.loop();
#ifdef GUARD_TEST
    if (g_testHang)
      while (1) vTaskDelay(1000); // 接続担当が固まった状態を作る
#endif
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

#ifdef GUARD_TEST
// 故障を再現するための入力(テスト用ビルドだけ)。
// d: Wi-Fi を切り、自動再接続も止める / h: 接続担当を固まらせる / x: 存在しない AP へつなぐ(ルーター停止の代わり)
static void guardTestTask(void *)
{
  while (1)
  {
    int c = Serial.read();
    if (c == 'd') { Serial.println("TEST: drop Wi-Fi"); WiFi.setAutoReconnect(false); WiFi.disconnect(); }
    if (c == 'h') { Serial.println("TEST: hang AwsIotTask"); g_testHang = true; }
    if (c == 'x') { Serial.println("TEST: router down"); g_testNoApMagic = 0xA5A50000; WiFi.disconnect(); }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}
#endif

void setup()
{
  Serial.begin(115200);
  delay(500);
  Serial.println("Booting IR-Remote-ESP32");

  bool cloudBoot = loadCloudModeFlag();
  bool temporaryBle = false;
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
    else if (CloudGuard::takeTemporaryBle())
    {
      Serial.println("Starting in BLE mode temporarily (saved mode stays CLOUD)");
      temporaryBle = true;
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
    Serial.println("Starting in CLOUD mode (BLE disabled)");
  }
  else
  {
    ble->initialize();
  }
  irController.begin(kRecvPin, kSendPin);
  CloudGuard::begin(temporaryBle); // この後の初期化で固まっても復帰できるよう、通信より先に始める
  // 一時 BLE モードでは Wi-Fi を自動で始めない。BLE と同時に動かすと空きメモリが約 11KB しか残らず、
  // 実機では AP があっても 26 秒の間につながらなかった(BLE から接続コマンドを送れば従来どおりつなぐ)
  wifiManager.begin(!temporaryBle);
  awsIotClient.begin();

  stateManager.changeState(STATE_ADVERTISE);

  xTaskCreatePinnedToCore(irLearnTaskFunc, "IrLearnTask", 4096, NULL, 2, &hLearnTask, 1);
  // mbedTLSのTLSハンドシェイク(RSA)はスタック消費が大きく、8KBだと不足して
  // スタックオーバーフロー→隣接メモリ破損(間欠的なPKパースエラー等)を起こすことがあるため増量
  xTaskCreatePinnedToCore(awsIotTaskFunc, "AwsIotTask", 16384, NULL, 1, NULL, 1);
#ifdef GUARD_TEST
  xTaskCreatePinnedToCore(guardTestTask, "GuardTest", 4096, NULL, 2, NULL, 0);
#endif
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
