# 画面の消灯・点灯に合わせた顔認証の再開

## 症状と原因（2026-12-27）

PCがスリープせず（S0）画面だけ長時間消えた後、点灯しても顔認証が始まりませんでした。

- 画面が消えている間に自動ロックされると、Credentialの選択と同時に15秒の走査が始まり、
  誰もいないため「登録された顔と一致しません」で終了していました。
- 走査を再開する契機はスリープ復帰の検出（時計の差）だけでした。S0では二つの時計が同じように
  進むため差が生じません。LogonUIも同じCredentialを保持し続け、選択の通知を再送しません。

12月24～27日の実ログで、消灯中に時間切れとなり、後で手動の再試行が必要になった例は4件です。
手動の再試行ではいずれもカメラが正常に開いており、長時間の消灯によるカメラの故障ではありません。

## 修正

- `src/common/display_state.h` が `PowerSettingRegisterNotification` のコールバックで
  `GUID_SESSION_DISPLAY_STATUS` を購読します。コールバックは状態を記録してメッセージを送るだけで、
  Credentialの処理はすべてLogonUIのスレッドで行います。500msのタイマーでも状態を照合します。
- 消灯中は走査を始めず、走査中に消灯した場合はHostを止めてカメラを解放します。
- 点灯時、直前5秒以内に入力があれば直ちに、なければ点灯が2秒続いた時点で走査を始めます。
  無人での一瞬の点灯では、カメラを起動しません。
- 状態を取得できない場合は従来どおり走査します。入力から2秒経っても「消灯」のままなら、
  その通知を信用せず一度だけ走査します。手動の再試行とPINは画面状態に関係なく使えます。
- 選択されていないタイル、顔一致後、資格情報の送信中には再開しません。
- スリープ復帰の処理は変更していません。復帰と点灯が重なっても、起動するHostは一つです。
- `FaceLogonHost.log` に上限がなかったため、2MBを超えたら `.1` へ1世代だけ退避します。

## APIの選択

以前の候補で通知が届かなかったのは、スリープ用のウィンドウ通知
（`RegisterSuspendResumeNotification`）です。今回は別のAPIで、Windows 11（26300）の
LogonUIが使う `LogonController.dll` に、同じAPI・同じGUID・同じコールバック方式の呼び出しがあることを
逆アセンブルで確認しました。標準の `FaceCredentialProvider.dll` も同じGUIDを購読しています。

通常のデスクトップでの実測では、登録は1ms未満で戻り、現在の状態は別スレッドへ非同期に届きました。
登録解除は実行中のコールバックの完了を待ちます。このため、コールバックが必要とするロックを
保持したまま解除してはいけません。

LogonUI内での消灯・点灯通知の受信は、導入後の `FaceLogon.log` に出る `Display state: on/off` で確認します。

## 検証

`tests/credential_regression.cpp` に7グループを追加しました（消灯後の点灯、消灯中のロック、状態不明、
瞬間的な点灯、スリープとの重複、選択解除・一致・送信中・解放、解放と通知の競合と実APIの購読）。
修正の要所を一つずつ無効にすると、対応するテストが失敗することも確認しています。

- [PowerSettingRegisterNotification](https://learn.microsoft.com/en-us/windows/win32/api/powersetting/nf-powersetting-powersettingregisternotification)
- [Power Setting GUIDs](https://learn.microsoft.com/en-us/windows/win32/power/power-setting-guids)
