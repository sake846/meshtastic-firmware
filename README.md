<div align="center">

<img src=".github/meshtastic_logo.png" alt="Meshtastic logo" width="80"/>

<h1>Meshtastic Firmware · QZSS / T-LoRa Pager</h1>

<p>みちびきの災危通報と T-LoRa Pager の操作マニュアル</p>

<p>
  <a href="https://meshtastic.org/">Meshtastic 公式サイト</a> ·
  <a href="https://meshtastic.org/docs/">公式ドキュメント</a> ·
  <a href="https://sake846.github.io/meshtastic/">Web Flasher</a> ·
  <a href="https://github.com/meshtastic/firmware">フォーク元</a>
</p>

</div>

Meshtastic は、携帯回線やインターネットを使わず、LoRa 無線でメッセージや位置情報などをやり取りするファームウェアです。このフォークでは、みちびきの災害・危機管理通報を受信する機能と、MUI 対応機種向けの操作改善を提供します。公開リリース 2.8.3.a698405 は 7 機種向けで、LoRa 送信を無効にしたビルドです。

- [QZSS（みちびき）の災危通報](#qzssみちびきの災危通報) · [受信設定](#衛星から受信する) · [機種別の切り替え](#機種別の-dcr-受信と転送の切り替え) · [受信表示](#受信状態を確認する) · [LoRa 転送](#lora-で近くの端末に届ける) · [M10 の再検出](#m10-を検出できないとき)
- [T-LoRa Pager の操作](#t-lora-pager-の操作) · [左右ペインの移動](#左右ペインを移動する) · [チャット](#チャットの閲覧と送信) · [地図](#地図を操作する)
- [ビルドと書き込み](#ビルドと書き込み)

## QZSS（みちびき）の災危通報

みちびきは L1S 信号で、地震や津波、避難情報などの災害・危機管理通報を配信しています。このファームウェアは災危通報（DCR / MT43）とその拡張メッセージ（DCX / MT44）を受信し、通報の種類に応じて対象地域や発表時刻などを日本語で表示します。 [内閣府「災害・危機管理通報サービス」](https://qzss.go.jp/overview/services/sv08_dc-report.html)

### 衛星から受信する

衛星からの受信には、対応する L1S GNSS 受信機が必要です。実装は u-blox M10、CASIC AT6668、Airoha AG3335 に対応しています。Pager と T-Impulse Plus は M10 を内蔵しています。外付け受信機を使う場合は、機種に対応する接続と電源を用意してください。 [LILYGO の Pager 仕様](https://wiki.lilygo.cc/products/t-lora-series/t-lora-pager/)

1. 端末の位置情報設定で GPS モードを `Enabled` にします。MUI のホーム画面では、GPS モジュールなしの設定になっている端末の GPS アイコンを長押しすると、GPS を有効にして再起動できます。 [Meshtastic の位置情報設定](https://meshtastic.org/docs/configuration/radio/position/)
2. [機種別の操作](#機種別の-dcr-受信と転送の切り替え)に従って QZSS 設定を開き、**L1S 受信をオンにします。** 本体とアプリで読むだけの場合は、LoRa 転送をオフにできます。
3. 空が開けた場所で受信を待ちます。Pager の MUI ではホーム画面の `M10` が水色になっていることも確認できます。GPS モードと L1S 受信が有効な間は、位置情報の更新間隔が空いても L1S の受信を続けます。
4. **通報を読みます。** Pager では左メニューのグループ画面から `QZSS-DCR` を開きます。接続した Meshtastic アプリでも同名のチャットを確認できます。

### 警報・注意報を地図で見る

T-Deck Plus と T-LoRa Pager の MUI 版では、QZSS-DCR チャットで末尾に [地図] が付いたメッセージを選ぶと対象区域の地図を開けます。地図データを内蔵しているため、地図タイルやインターネット接続がなくても表示できます。

<p align="center">
  <img src=".github/qzss-alert-map-tdeck-plus.jpg" alt="T-Deck Plus の実機で表示した QZSS 警報・注意報地図" width="640"/>
</p>

同じ発表時刻の通報は直近 100 件の範囲でまとめて表示します。対象区域は枠線と薄い塗りで示し、発表時刻を表示します。現在地を取得できている場合は、現在地が画面内に収まる縮尺で表示します。市町村境界は表示しません。海洋情報では海岸線だけを表示し、日本以外の境界線は表示しません。

地図画面には前後の対象と閉じるボタンがあります。T-Deck Plus では縦に並んだボタンを使います。Pager ではロータリーでボタンを選び、押し込みで実行します。Backspace または Fn を押しながらロータリーを押すと閉じます。直近 100 件より古いメッセージを開いた場合は、地図を集約していないことを「単独メッセージ」と表示します。

### 機種別の DCR 受信と転送の切り替え

新規設定の初期値は L1S 受信、LoRa 転送ともにオンです。設定は端末に保存され、再起動後も維持されます。受信をオフにすると衛星からの通報の処理と転送が停止します。転送だけをオフにすると、衛星から受信した通報を端末と接続アプリで読めます。

| 機種・画面                                                      | 操作                                                                                                                                                                                                                 |
| --------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| T-LoRa Pager（MUI、`tlora-pager-tft`）                          | ホームで右ペインに移動し、GPS アイコンを選んでロータリーを短押しします。または `Settings` の `QZSS:` を選びます。`L1S Reception` と `LoRa Forwarding` をそれぞれ選んでオン・オフし、`Back` で閉じます。              |
| T-Deck Plus（MUI、`t-deck-tft`）                                | ホームの GPS アイコン、または `Settings` の `QZSS:` から設定を開き、`L1S Reception` と `LoRa Forwarding` をそれぞれ切り替えます。`Back` で閉じます。                                                                 |
| T-Impulse Plus（`t-impulse-plus`）                              | GPS 画面でタッチボタンを長押しして `GPS Action` を開き、`QZSS` を選びます。`DCR: On/Off` と `FWD: On/Off` をそれぞれ選ぶと切り替わります。`Back` で戻ります。                                                        |
| Cardputer Advanced（`m5stack-cardputer-adv`）など従来画面の端末 | 対応 GNSS を接続し、GPS 画面で選択操作を行って `GPS Action` → `QZSS` を開きます。`DCR: On/Off` と `FWD: On/Off` をそれぞれ選んで切り替えます。                                                                       |
| Unit C6L（`m5stack-unitc6l`）など                               | 対応 GNSS と、従来画面のメニューを操作できるディスプレイ・入力装置が必要です。使用できる場合は GPS 画面の `GPS Action` → `QZSS` で切り替えます。画面や入力装置がない構成には、この設定を切り替える操作はありません。 |
| SenseCAP T1000-E（`tracker-t1000-e`）                           | このビルドでは DCR の受信機能を利用できず、LoRa 転送も無効化されています。切り替え操作はありません。                                                                                                                 |

MUI の `QZSS: On/Off` は左が受信、右が転送の状態です。従来画面の `QZSS` メニューは対応受信機を検出した場合に操作できます。設定の保存に失敗した場合は元の状態に戻ります。

衛星から直接受信した通報の送信元は、通常 `Michibiki`（短縮名 `QZSS`）です。長い通報は `(1/3)`、`(2/3)` のように分割して表示するので、番号順に読んでください。同じ通報の繰り返し受信による再表示や再通知は抑制されます。

`QZSS-DCR` は、空き枠があれば自動で作られます。チャンネルが見当たらず、すべての枠を使用中の場合は、必要な設定を控えて空き枠を用意し、端末を再起動して確認します。

Pager で音や振動でも通報を確認したい場合は、歯車の `Settings` タブで `Message Alert Buzzer` を開きます。音を使うときは `Message Alert` をオンにして `Ringtone` を選び、振動を使うときは `Vibration` をオンにします。`OK` で設定を保存します。音が鳴らない場合は、本体がミュート中か、ブザー設定がダイレクトメッセージ専用になっていないかを確認します。

### 受信状態を確認する

Pager ではホーム画面の GPS 情報の下に、受信機、衛星数、直近の L1S 受信状態が並びます。

| 表示例              | 意味                                                                                                                                      |
| ------------------- | ----------------------------------------------------------------------------------------------------------------------------------------- |
| 水色の `M10`        | u-blox M10 を検出しています。                                                                                                             |
| 灰色の `M10`        | M10 を検出していません。`QZSS` の衛星数は表示されません。GPS モードを確認し、必要なら [M10 の再検出](#m10-を検出できないとき)を行います。 |
| `QZSS:WAIT`         | L1S 受信がオフ、または新しい衛星情報がまだありません。                                                                                    |
| `QZSS:0` / `QZSS:3` | 受信機が報告した一定の受信品質を持つ QZSS 衛星の数です。例では 0 機 / 3 機です。                                                          |
| `WAIT`              | L1S 受信がオフ、または直近 60 秒以内に有効な L1S 信号を受信していません。                                                                 |
| `Q1 2sec`           | 2 秒前に衛星 Q1 から有効な L1S 信号を受信しました。通報が配信されたときは `QZSS-DCR` に本文が表示されます。                               |

`M10` が水色で `QZSS:0` や `WAIT` が続くときは、`L1S Reception` がオンかを確認し、空が開けた場所で受信を待ちます。衛星番号と経過秒数が表示されてもチャットが空の場合は、通報が配信されていないか、すでに表示済みの通報を再受信した可能性があります。

### LoRa で近くの端末に届ける

この節は LoRa 転送を有効にしたビルド向けです。公開リリース 2.8.3.a698405 は LoRa 送信を無効にしているため、設定にかかわらず他の端末へ転送しません。

**受信と転送を行う端末**

1. [衛星から受信する手順](#衛星から受信する)に従い、`L1S Reception` をオンにします。
2. 同じ QZSS 設定で `LoRa Forwarding`（従来画面では `FWD`）をオンにします。新規設定の初期値はオンです。
3. 衛星から通報を受信すると、本文を `QZSS-DCR` のテキストとして送信します。転送はホップ数 0 で、送信元から LoRa が直接届く範囲が対象です。

**LoRa で受け取る端末**

1. 送信側と LoRa の地域、モデムプリセット、周波数スロットを合わせます。カスタム設定を使用している場合は、モデムの各設定と実際の周波数も合わせます。 [Meshtastic の LoRa 設定](https://meshtastic.org/docs/configuration/radio/lora/)
2. 受信側のチャンネルに同じ名前と共有鍵（PSK）で `QZSS-DCR` を設定します。このフォークが自動作成するチャンネルの共有鍵は空で、その設定では転送内容が暗号化されません。
3. 送信端末の LoRa が直接届く範囲で、`QZSS-DCR` のチャットを開いて待ちます。LoRa で受け取るだけなら M10 は不要です。長い通報は複数のメッセージに分かれます。

通報が受信側に出ない場合は、送信側のホーム画面と `QZSS-DCR` を見て衛星の通報を受信できているか確認します。次に、送信側で受信と転送が両方オンになっているか、受信側の周波数とチャンネル設定が一致しているかを順に確認します。

### M10 を検出できないとき

`M10` が灰色のままの場合は GPS が有効か確認します。外付け受信機を使う端末では、受信機の接続も確認してください。Pager と T-Deck の MUI では、次の手順で受信機をリセットして探し直せます。

1. `QZSS` を開き、`Reset M10` を選びます。M10 の設定と GNSS のバックアップデータの消去を確認する画面が開きます。
2. 実行する場合は `Reset`、確認画面を閉じる場合は `Cancel` を選びます。
3. `Searching M10 baud rates...` と表示されたら、ファームウェアが複数の通信速度を試しています。初回測位には通常より時間がかかることがあります。
4. 結果を確認し、`Done` を押したあと、ホーム画面で `M10` が水色になっていることを確認します。

| 結果                                 | 確認すること                                                                    |
| ------------------------------------ | ------------------------------------------------------------------------------- |
| `M10 reset complete at … baud`       | M10 の再検出に成功しました。ホーム画面で衛星情報と L1S の受信状態を確認します。 |
| `GPS unavailable`                    | 端末の GPS モードと受信機の接続を確認します。                                   |
| `M10 not found` / `M10 reset failed` | 端末に対応する M10 があるか、外付けの場合は電源と接続を確認します。             |

## T-LoRa Pager の操作

以下は `tlora-pager-tft` でビルドした MUI（Meshtastic UI）の操作です。画面左のアイコン列で画面を選び、右ペインでその画面の一覧や設定を操作します。このフォークでは、ロータリーで選択した項目が見えるよう、フォーカスの移動とスクロールを調整しています。QZSS-DCR の対象メッセージには [地図] が付き、押すと警報・注意報地図を開きます。

### 左右ペインを移動する

1. 画面が消えていたら、ロータリーを回すか押して点灯させます。
2. **左から右へ移るには**、左メニューでロータリーを回してホーム、ノード、グループ、メッセージ、地図、設定のいずれかを選び、短く押します。
3. 右ペインではロータリーを回して項目を選び、短く押して開きます。たとえば設定画面に入ったら、右ペインで `Screen Brightness` を選ぶと明るさのダイアログが開きます。
4. **右から左へ戻るには**、`SYM` を押してからロータリーを押します。文字入力欄の外では Backspace も使えます。設定ダイアログや地図の操作ボタンからは、最初の操作で一つ前の状態に戻ります。右ペインにとどまっている場合は、同じ操作を繰り返して左メニューに戻ります。

`SYM` を使う操作では、`SYM` を一度押して離してから、次のキーやロータリーを操作します。入力欄の Backspace は文字の削除です。

### 初回設定と表示設定

初回設定画面が出たら、`Region` で使用場所に合った地域を選びます。日本で使う場合は `JP` です。`Short Name` と `Long Name` を入力し、`OK` で確定します。すでに設定済みの端末では、左メニューの歯車を開き、右ペインの `Settings` タブで地域や名前を確認できます。 [Meshtastic の初期設定](https://meshtastic.org/docs/getting-started/initial-config/)

`Settings` タブでは次の項目も設定できます。

| 用途                           | 項目と操作                                                                                                                                                            |
| ------------------------------ | --------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 時刻を日本時間で表示する       | `Timezone` を開き、選択欄で `Japan (UTC+9)` を選んで `OK` を押します。衛星から直接受信した通報の発表時刻なども、変換できる場合は端末のタイムゾーンで表示します。      |
| 画面を明るくする               | `Screen Brightness` を開き、スライダーを選択します。ロータリーを押して調整に入り、回して明るさを変え、もう一度押して項目選択に戻ります。`OK` で確定します。           |
| 画面が消えるまでの時間を変える | `Screen Timeout` を開き、スライダーで時間を調整して `OK` を押します。同じ画面の `Tilt to wake` で、画面が消えているときに本体を傾けて点灯する機能を切り替えられます。 |
| キーボードの照明を調整する     | `Screen Brightness` 内の `Keyboard Backlight` スライダーで明るさを調整し、`OK` を押します。通常の操作中は `SYM` を押してから Enter を押して点灯・消灯できます。       |

### チャットの閲覧と送信

| 開きたい画面                       | 左メニューと右ペインの操作                                                                                                     |
| ---------------------------------- | ------------------------------------------------------------------------------------------------------------------------------ |
| チャンネルのチャット               | 左のグループ画面を開き、右ペインでチャンネル名を選んで短く押します。災危通報を読む場合は `QZSS-DCR` を選びます。               |
| 以前の会話                         | 左のメッセージ画面を開き、右ペインの会話一覧からチャンネルまたは相手を選びます。                                               |
| 特定の端末へのダイレクトメッセージ | 左のノード画面を開き、右ペインでメッセージを送れる相手を選んでロータリーを長押しします。短押しではノードの詳細を展開できます。 |

MUI の通常のチャットメッセージを長押しすると、送信元のノード画面を開きます。QZSS-DCR の [地図] 付きメッセージは、押すと地図を開きます。

1. 宛先やチャンネル名を画面上部で確認します。
2. `Enter Text ...` の入力欄にフォーカスを合わせ、物理キーボードで本文を入力します。Backspace で手前の文字を消せます。
3. Enter で送信します。日本語変換中の Enter は変換の確定に使います。`QZSS-DCR` は MUI で閲覧専用です。

本文の途中で改行するには、英数字入力でスペースを入れてから Enter を押します。

#### 日本語を入力する

このフォークはチャットに 14 ドットの日本語フォントを使い、物理キーボードからローマ字入力とかな漢字変換ができます。

1. メッセージ入力欄にフォーカスを合わせ、`SYM` を押してからスペースを押します。同じ操作で英数字入力に戻れます。
2. `konnichiha` のようにローマ字を入力します。変換したいときはスペースを押し、候補が複数あればスペースで切り替えます。
3. Enter で候補を確定します。続けて入力する場合は、次の語を入力して同様に確定します。
4. 本文を確認し、確定待ちの文字がなくなった状態で Enter を押して送信します。

### 地図を操作する

1. 左メニューの地図を選び、ロータリーを短く押して右ペインに入ります。
2. 物理キーで地図を移動・拡大縮小できます。ロータリーで画面上の矢印や拡大・縮小ボタンを選び、押して操作することもできます。
3. 地図のスタイルやタイルの明るさ・コントラストを変えるには、左メニューに戻って地図アイコンを長押しします。

| キー      | 動作               |
| --------- | ------------------ |
| `W` / `K` | 上へ移動           |
| `A` / `H` | 左へ移動           |
| `S` / `J` | 下へ移動           |
| `D` / `L` | 右へ移動           |
| `R` / `U` | 拡大               |
| `F` / `I` | 縮小               |
| `E` / `Y` | GPS 追従の切り替え |
| `C` / `O` | ホーム位置へ戻る   |

自分の位置に地図を追従させたいときは、測位後に地図上の GPS ボタンを切り替えます。地図を自由に動かすときは追従をオフにします。

通常の地図で詳細な背景タイルをオフライン表示するには、microSD カードに地図タイルを用意します。複数スタイル用のタイルは `/maps/<スタイル名>/` 以下のフォルダー構成を保って配置します。タイルがない場合は内蔵フォールバック地図を表示します。地図が空白なら、ホーム画面の SD カードアイコンでカードの認識を確認し、地図を縮小して収録範囲が表示されるか確かめます。 [Meshtastic UI の地図と SD カード](https://meshtastic.org/docs/configuration/device-uis/meshtasticui/#map)

### スマートフォンで設定する

1. 左メニューの歯車から `Settings` → `Reboot / Shutdown` を開きます。
2. Bluetooth アイコンを選ぶと端末が再起動し、`Programming mode` とペアリング用の 6 桁の PIN が表示されます。
3. スマートフォンの Meshtastic アプリで端末を選び、必要に応じて表示された PIN を入力します。アプリ側で無線や位置情報などの設定を確認・変更できます。
4. 本体画面に戻るときは、`Programming mode` 画面で選択されている Bluetooth ボタンをロータリーで長押しします。Bluetooth を無効にして再起動し、MUI に戻ります。

## ビルドと書き込み

このフォークの機能を使うには、対象機種向けにビルドしたファームウェアが必要です。ESP32 系の Pager、T-Deck、T-Deck Pro、T-Watch には、[Web Flasher](https://sake846.github.io/meshtastic/) または PlatformIO で書き込めます。Web Flasher はファームウェアファイルを別途用意して使います。 [Meshtastic 公式ビルド手順](https://meshtastic.org/docs/development/firmware/build/)

| 機種                          | PlatformIO 環境         |
| ----------------------------- | ----------------------- |
| LILYGO T-LoRa Pager（MUI）    | `tlora-pager-tft`       |
| LILYGO T-Deck Plus（MUI）     | `t-deck-tft`            |
| LILYGO T-Deck Pro（InkHUD）   | `t-deck-pro-inkhud`     |
| LILYGO T-Watch Ultra（MUI）   | `t-watch-ultra-tft`     |
| LILYGO T-Impulse Plus         | `t-impulse-plus`        |
| M5Stack Cardputer Advanced    | `m5stack-cardputer-adv` |
| M5Stack Unit C6L              | `m5stack-unitc6l`       |
| Seeed Studio SenseCAP T1000-E | `tracker-t1000-e`       |

T-Impulse Plus は nRF52 系のため、この ESP32 用 Web Flasher には対応していません。

### 公開リリースのイメージを書き込む

[2.8.3.a698405 リリース](https://github.com/sake846/meshtastic-firmware/releases/tag/2.8.3.a698405) の `Assets` から機種に合ったファイルをダウンロードします。T-1000E は必ず T-1000E 用のイメージを使用してください。

| 機種               | ダウンロードするファイル                           | チップ   |
| ------------------ | -------------------------------------------------- | -------- |
| T-Deck Plus        | `firmware-t-deck-tft-2.8.3.a698405.bin`            | ESP32-S3 |
| T-Deck Pro         | `firmware-t-deck-pro-inkhud-2.8.3.a698405.bin`     | ESP32-S3 |
| T-LoRa Pager       | `firmware-tlora-pager-tft-2.8.3.a698405.bin`       | ESP32-S3 |
| T-Watch Ultra      | `firmware-t-watch-ultra-tft-2.8.3.a698405.bin`     | ESP32-S3 |
| Cardputer Advanced | `firmware-m5stack-cardputer-adv-2.8.3.a698405.bin` | ESP32-S3 |
| Unit C6L           | `firmware-m5stack-unitc6l-2.8.3.a698405.bin`       | ESP32-C6 |
| SenseCAP T1000-E   | `firmware-tracker-t1000-e-2.8.3.a698405.uf2`       | nRF52840 |

ダウンロードしたファイルは、添付の `SHA256SUMS-2.8.3.a698405.txt` と照合できます。Windows では `Get-FileHash <ファイル名> -Algorithm SHA256` でハッシュを確認します。

ESP32 の `.bin` はアプリ領域用のイメージです。Web Flasher から書き込む場合は、Chrome または Edge で[Web Flasher](https://flasher.meshtastic.org/)を開きます。

1. データ通信対応の USB ケーブルで端末を接続し、Web Flasher で対象機種を選びます。
2. `Upload your own firmware release zip or bin` を選び、上の表にある機種別 `.bin` を指定します。
3. 通常の `Flash` / `Update` を実行し、ブラウザーのシリアルポート選択で端末を選びます。`Erase Flash` は選ばないでください。
4. 書き込み完了後、端末が再起動するまで待ちます。

通常の更新ではアプリ領域 `0x10000` に書き込み、設定を消去しません。Pager、T-Deck Pro、T-Watch、Cardputer、C6L でも同じ手順で、それぞれ表に記載したファイルを選びます。

### esptool で直接書き込む

Web Flasher を使わない場合は、esptool でアプリ領域 `0x10000` に書き込みます。`COM5` とファイル名を接続先・機種に合わせて変更します。`0x0` への書き込みや全消去は行わないでください。

```sh
python -m esptool --chip esp32s3 --port COM5 write-flash 0x10000 firmware-t-deck-tft-2.8.3.a698405.bin
python -m esptool --chip esp32s3 --port COM5 write-flash 0x10000 firmware-tlora-pager-tft-2.8.3.a698405.bin
python -m esptool --chip esp32c6 --port COM5 write-flash 0x10000 firmware-m5stack-unitc6l-2.8.3.a698405.bin
```

esptool が未導入なら `python -m pip install esptool` で導入します。Pager と Cardputer では表の機種別ファイル名に置き換えます。

T1000-E は USB データケーブルを接続し、ボタンを押したまま起動して約 3 秒保持します。`T1000-E` のドライブが表示されたら、ダウンロードした `.uf2` をドライブにコピーし、書き込みと再起動が終わるまでケーブルを抜かないでください。Seeed 版の旧ブートローダーではボタン操作でドライブが出ない場合があります。その場合は[Meshtastic の T1000-E 書き込み手順](https://meshtastic.org/docs/hardware/devices/seeed-studio/sensecap/card-tracker/#flashing)を確認してください。リリースに含まれる `.hex` と `.zip` はこのドラッグ＆ドロップ手順には使いません。 [Seeed の手順](https://wiki.seeedstudio.com/sensecap_t1000_e/#flash-firmware)

### Pager の MUI 版をビルドする

```sh
git clone --branch dev-qzss-l1s-wo-lora https://github.com/sake846/meshtastic-firmware.git
cd meshtastic-firmware
git submodule update --init
pio run -e tlora-pager-tft
```

### Web Flasher で書き込む

1. 上記の手順などで対象機種のファームウェアを用意します。Pager のビルドでは `.pio/build/tlora-pager-tft/firmware.factory.bin` が生成されます。
2. パソコンの Chrome または Edge で [Web Flasher](https://sake846.github.io/meshtastic/) を開き、データ通信対応の USB ケーブルで端末を接続します。
3. `ファイルを選択` から対象機種の `firmware.factory.bin` を選びます。ファイル一覧で対象と書き込みオフセット `0x0` を確認します。
4. `ポート選択` で端末を選び、`フラッシュ書き込み開始` を押します。完了後、端末が起動することを確認します。

`Erase All` を選ぶと端末の設定が消去されます。既存の設定が必要な場合は事前にバックアップしてください。ZIP も読み込めますが、複数のファームウェアが含まれる場合は対象外のファイルを一覧から取り除き、機種とオフセットを確認してください。

### USB で Pager に書き込む

1. Pager をデータ通信対応の USB ケーブルで接続し、`pio device list` で Pager のポートを確認します。
2. リポジトリのディレクトリで次のコマンドを実行します。`COM5` は Windows の例です。確認したポート名に置き換えてください。 [PlatformIO のアップロード手順](https://docs.platformio.org/en/latest/core/userguide/cmd_run.html#cmdoption-pio-run-upload-port)

   ```sh
   pio run -e tlora-pager-tft -t upload --upload-port COM5
   ```

3. 書き込みが完了したら、Pager が起動して MUI が表示されることを確認します。初回設定画面が出たら、[初回設定と表示設定](#初回設定と表示設定)へ進みます。

ポートが見つからない場合や接続に失敗する場合は、Pager の `BOOT` を押したまま `RESET` を押してダウンロードモードに入り、ポートを確認し直します。T-Deck や T-Impulse Plus は機種に対応する書き込み手順を参照してください。 [LILYGO の Pager 手順](https://wiki.lilygo.cc/products/t-lora-series/t-lora-pager/#faq) · [Meshtastic の書き込み手順](https://meshtastic.org/docs/getting-started/flashing-firmware/)

### 開発者向け

ファームウェア本体は `src/`、機種別のビルド設定は `variants/`、プロトコル定義は `protobufs/`、ネイティブテストは `test/` にあります。Linux では次のコマンドでテストを実行できます。

```sh
./bin/run-tests.sh
```

開発環境やコントリビュートについては、[CONTRIBUTING.md](CONTRIBUTING.md) と [Meshtastic 公式ドキュメント](https://meshtastic.org/docs/)を参照してください。
