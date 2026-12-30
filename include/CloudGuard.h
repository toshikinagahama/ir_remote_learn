#ifndef CLOUDGUARD_H
#define CLOUDGUARD_H

/**
 * @brief クラウド接続の見張り(専用タスク)
 *
 * ルーターの再起動のあと、Wi-Fi や MQTT が復帰せず電源の入れ直しが必要になることがあった。
 * 接続を担当する AwsIotTask 自体が TLS の処理で固まる場合もあるため、独立したタスクから見張る。
 *   - Wi-Fi が切れている間は、定期的につなぎ直す
 *   - AWS からの返事が一定時間なければ、本体を再起動する
 *   - 起動後しばらく一度もつながらなければ、BLE モードで「一時的に」起動し直す
 *     (Wi-Fi の設定を BLE で直せるようにするため)。BLE が使われないまま時間がたてば
 *     クラウドモードへ戻る。停電後にルーターの起動が遅いだけなら、これを繰り返して自動で復帰する
 */
namespace CloudGuard {
// 保存済みモードがクラウドのとき、起動直後に1回だけ呼ぶ。今回だけ BLE で起動すべきなら true
bool takeTemporaryBle();
// 見張りを始める。temporaryBle は takeTemporaryBle() の結果
void begin(bool temporaryBle);
}

#endif // CLOUDGUARD_H
