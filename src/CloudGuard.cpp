#include "CloudGuard.h"

#include <Arduino.h>
#include <Preferences.h>

#include "common/MyGlobal.h"
#include "states/StateManager.h"

// 時間はテスト時にビルドフラグで短くできる
#ifndef GUARD_WIFI_RETRY_MS
#define GUARD_WIFI_RETRY_MS (30UL * 1000UL) // Wi-Fi が切れている間のつなぎ直しの間隔
#endif
#ifndef GUARD_SILENCE_MS
#define GUARD_SILENCE_MS (5UL * 60UL * 1000UL) // AWS から返事が無いまま、再起動するまで
#endif
#ifndef GUARD_FIRST_CONNECT_MS
#define GUARD_FIRST_CONNECT_MS (3UL * 60UL * 1000UL) // 起動後一度もつながらず、一時 BLE に移るまで
#endif
#ifndef GUARD_BLE_IDLE_MS
#define GUARD_BLE_IDLE_MS (3UL * 60UL * 1000UL) // 一時 BLE で誰も接続せず、クラウドへ戻るまで
#endif

extern StateManager stateManager;

static bool s_temporaryBle = false;

// since から ms を超えたか。since は now より後のこともある(「| 1」で1ms進む、別タスクが
// 後から更新する)ので、符号つきで比べる。符号なしだと負の差が巨大な値になり、即座に真になる
static bool elapsed(uint32_t now, uint32_t since, uint32_t ms)
{
  return (int32_t)(now - since) > (int32_t)ms;
}

static void restart(const char *reason)
{
  Serial.printf("CloudGuard: %s -> restart\n", reason);
  Serial.flush();
  delay(100);
  ESP.restart();
}

bool CloudGuard::takeTemporaryBle()
{
  Preferences prefs;
  prefs.begin("boot", false);
  bool once = prefs.getBool("bleOnce", false);
  if (once)
    prefs.remove("bleOnce"); // 次の起動ではクラウドに戻る
  prefs.end();
  return once;
}

static void restartIntoTemporaryBle()
{
  Preferences prefs;
  prefs.begin("boot", false);
  prefs.putBool("bleOnce", true);
  prefs.end();
  restart("no AWS connection since boot, trying BLE mode for a while");
}

static void watchCloud(uint32_t now, uint32_t cloudSince)
{
  static uint32_t wifiDownSince = 0;
  if (wifiManager.isConnected())
  {
    wifiDownSince = 0;
  }
  else if (wifiDownSince == 0)
  {
    wifiDownSince = now | 1; // 0 は「切れていない」の意味に使う
    Serial.println("CloudGuard: Wi-Fi is down");
  }
  else if (elapsed(now, wifiDownSince, GUARD_WIFI_RETRY_MS))
  {
    wifiDownSince = now | 1;
    Serial.println("CloudGuard: reconnecting Wi-Fi");
    wifiManager.reconnect();
  }

  uint32_t rx = awsIotClient.lastRxMs();
  if (rx == 0)
  {
    if (elapsed(now, cloudSince, GUARD_FIRST_CONNECT_MS))
      restartIntoTemporaryBle();
  }
  else if (elapsed(now, rx, GUARD_SILENCE_MS))
  {
    restart("AWS has been silent");
  }
}

static void watchTemporaryBle(uint32_t now)
{
  static uint32_t idleSince = 0;
  // BLE で操作中は邪魔しない
  if (stateManager.getCurrentStateID() != STATE_ADVERTISE)
  {
    idleSince = now;
    return;
  }
  if (elapsed(now, idleSince, GUARD_BLE_IDLE_MS))
    restart("BLE unused, leaving temporary BLE mode");
}

static void guardTask(void *)
{
  uint32_t cloudSince = 0;
  while (1)
  {
    uint32_t now = millis();
    if (g_cloudModeActive)
    {
      if (cloudSince == 0)
        cloudSince = now | 1;
      watchCloud(now, cloudSince);
    }
    else if (s_temporaryBle)
    {
      watchTemporaryBle(now);
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

void CloudGuard::begin(bool temporaryBle)
{
  s_temporaryBle = temporaryBle;
  // 接続担当(優先度1)が固まっていても動けるよう、優先度を上げる
  xTaskCreatePinnedToCore(guardTask, "CloudGuard", 4096, NULL, 3, NULL, 0);
}
