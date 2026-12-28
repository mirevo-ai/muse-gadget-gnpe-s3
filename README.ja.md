# GNPE Pocket-Dongle-S3でMuse Gadget

[English](README.md)

約1000円のESP32-S3ドングル（GNPE Pocket-Dongle-S3、flash 16MB /
PSRAM 8MB、ST7735 80x160表示、BOOTボタン1つ、LEDなし）で、
[Muse Gadgets SDK](https://github.com/meta/muse-gadget-sdk)
（Apache License 2.0）を動かすためのリポジトリです。

実機で確認済み: BLEペアリング、Wi-Fi接続、Muse側VMへのトンネル、
LAN内機器のdiscover、Muse側から表示へ短文を送る独自コマンド
`gnpe.notify`、80x160全面の画像・アニメーション・動画ストリーミング
（`gnpe.image`、`gnpe.anim`、`gnpe.fetch`、`gnpe.stream`、30fps）。

フォークではありません。固定したSDKコミットへ、ビルド時に
デバイスエントリ（overlay＋partition表＋表示バックエンド）を
適用する形で、上流に取り込まれやすい切り出しを目指しています。
ESP-IDF v6.1.1の警告修正パッチ（版条件付き、
[meta/muse-gadget-sdk#948](https://github.com/meta/muse-gadget-sdk/issues/948)）
も同梱しています。

詳しい作業記録はQiita記事に書く予定です（リンク未入力）。

## ハードウェアの注意: アンテナが致命的に弱い

GNPE Pocket-Dongle-S3のPCBアンテナは、正直に言ってかなり弱い
です。実機実測では、弱電波設定のアクセスポイントから2m未満でも
RSSIが-75〜-85dBm程度まで落ちました。`gnpe.stream`の動画の
ような持続スループットが要る用途では、ドングルをAPに近づける
（1m程度でも改善し、APの上に置けば再バッファリングなしで
一周再生できました）か、ビットレートを落としてください。
QUIC/HTTP/3はその損失の多いリンクでHTTP/2よりずっと持ち
ました（バッファ満タンで約300-350KB/s維持に対し、H2は約
200KB/sで枯渇。後述の通信方式を参照）が、物理層の弱さ自体は
プロトコルでは消えません。電波の悪い場所でたまに再バッファ
リングするのはコードではなくアンテナのせいです。通常の
`gnpe.notify`用途では問題になりません。

## 純正ビルドとの違い

・**状態表示の顔**: 起動アニメ、ペアリング待ち、WiFi/WS/TUNの
up/down、切断時のSAD顔、トークン未設定画面。状態が目で見えます
・**NVSを0x800000へ移動**: merged binを0x0へ焼き直しても
トークン・Wi-Fi・ペアリングが残ります。全消去すれば消えます
・**国設定は利用者側**: デバイスエントリは国中立で、日本では
`gnpe-device-entry/sdkconfig.user-jp.example`を後ろに足します
・**自前ビルドの硬化**: `net.forward`、error/bug report、OTAを
切っています
・**毎回ランダムな署名はなし**: 署名付きアプリ生成をoverlayで
切っているので、同一ソースでビルドしたら同一ハッシュになります
（「再現性」参照）。Secure Bootは無効のままで、有効化する場合は
自分の鍵での署名が必要です
・**`gnpe.notify`**: Museから短文（info / activity / approval）を
表示へ送れます。表示専用で、承認の実行はしません
・**保存時の難読化**（暗号化ではありません）: トークンとWi-Fi
パスワードを、デバイス固有値から導出した鍵ストリームでXORして
NVSへ保存します。ソース公開前提の気休めです

## 表示コマンドとファイル形式

どれも表示専用で、承認の実行や何かを実行することはありません。
ドングルはmp4（や標準の動画コーデック）を**デコードしません**。
動画は外部で下記の小さいフレーム形式へ変換し、ドングルは
raw／RLEのRGB565フレームを再生します。

・**`gnpe.image`**: 80x160の1フレームをトンネル経由で送ります。
raw RGB565ビッグエンディアン（25,600バイト）か、RLE
（`{count u8 (1-255), colour u16 BE}` の繰り返し）で、`hold_s`秒表示
・**`gnpe.anim`**: PSRAM上に1フレームずつchunkコマンドでクリップを
組み立てて（符号化は同上、最大90フレーム、fps 1〜60）、ローカル再生。
`gnpe.anim demo`は内蔵テストパターン
・**`gnpe.fetch {url, sha256?, loops?, fps?}`**: トンネルはURLだけを
運び、ドングルがWi-FiでGNPCクリップを取得してPSRAMへ展開・再生。
`loops: 0`で無限。ファイル全体のSHA-256を渡すと再生前に照合
・**`gnpe.stream {url, loops?, fps?}`**: HLS風ストリーミング。URLは
m3u8風プレイリストで、各セグメント行がGNPCファイルです。PSRAMの
リングバッファ（120フレーム）から再生しながら次を先読みするので、
長さは1クリップに制限されず、サーバーは静的配信で十分です。
`#EXT-X-ENDLIST`があればVOD（`loops: 0`で無限）、なければ
プレイリストを再取得して新しいセグメント
（`#EXT-X-MEDIA-SEQUENCE`で判定）を再生し続けるライブ方式。
BOOT短押しで停止

### GNPCクリップ形式（v1）

整数はすべてリトルエンディアンです。

・ヘッダ16バイト: magic `GNPC`、version u8 = 1、fps u8（1〜60）、
frames u16（最大90）、width u16 = 80、height u16 = 160、
reserved u32 = 0
・フレーム毎: payload長 u32、encoding u8、payload。
encoding 0 = raw565（RGB565ビッグエンディアン25,600バイト、
ワイヤ順）、encoding 1 = rle565
（`{count u8 (1-255), colour u16 BE}` の繰り返し、count合計12,800
ピクセル）。1フレームpayload上限38,400バイト、クリップ／
セグメント全体のダウンロード上限3.5MB

### ストリームプレイリスト形式

m3u8の部分集合です: `#EXTM3U`、`#EXT-X-MEDIA-SEQUENCE`、`#EXTINF`、
`#EXT-X-ENDLIST`。タグ以外の行がGNPCセグメント1つ（最大90
フレーム）で、絶対http/https URLかプレイリスト相対パスで書きます。
上限はプレイリスト64KB、1プレイリスト512セグメント、読み取り
タイムアウト10秒。セグメント毎のハッシュはないので、完全性が
要る場合はhttps（か信頼できるLAN）で配信してください。署名付き
プレイリストURLは相対セグメントURLを署名しない点にも注意。

`tools/make_stream.py`が変換側です。ffmpegで任意の入力を
80x160 RGB565BEフレームへ縮小／切り抜きし、小さい方でRLE符号化
してGNPCセグメントと`index.m3u8`を書きます（VOD、または`--live`で
ローリングウィンドウのライブプレイリスト。`--check`でドングルの
規則に対して再検証）。出力フォルダを静的HTTPサーバーや
オブジェクトストレージで配信すれば、MuseはプレイリストURLだけを
送ります。RLE前の素のレートは30fpsで768KB/s。Wi-Fiが追いつかない
場合はまずfpsを下げてください。

### 通信方式: HTTP/3優先

`gnpe.fetch`／`gnpe.stream`のhttpsは、まずQUIC/HTTP/3を試します
（[78/esp-http3](https://github.com/78/esp-http3) 1.6.5、
Apache License 2.0、ビルド時に取得して`dependencies.lock`で固定。
[NOTICE](NOTICE)参照）。失敗したらHTTP/1.1（keep-alive、
リダイレクト最大3回、httpsからhttpへの降格は禁止）へ落ちます。
素のhttp（LAN配信）は最初からHTTP/1.1です。セグメント先読みは
1接続上のHTTP/3ストリーム多重化で行います。どちらの方式でも
認証情報・Cookie・トークンは送りません。

QUICにする理由は実機実測（2026-12-28）です。弱電波リンク
（RSSI約-78dBm）でHTTP/2は約200KB/sしか出ずリングが枯れましたが、
同じリンクでQUICは300〜350KB/sを維持してリング満タンでした。
そのためHTTP/2対応は削除しました。経緯は
[CHANGELOG.md](CHANGELOG.md)に全部残してあります。

注意点が2つあります。証明書の日付検証に壁時計が要るので、最初の
HTTP/3試行前にSNTP一回同期（pool.ntp.org、同期後は停止、定期
ポーリングなし）を走らせます。またesp-http3は接続毎にDERの
トラストアンカーを1枚だけ取るので、短いルート一覧
（DigiCert G2/G3、ISRG Root X1、GTS Root R1、Amazon Root CA 1）を
順に試します。そこへ繋がらないチェーン、QUIC非対応、443以外の
ポートではHTTP/1.1へ落ちます。ルートのローテーション時は
ファーム更新が要り、HTTP/1.1のCAバンドルより脆い点は正直に
書いておきます。esp-http3自体も若いライブラリ（2025-11-29開始）
なので、版固定＋更新時は差分監査が前提です。

## ビルド

CIがpushごとにESP-IDF v6.1.1（公式`espressif/idf:v6.1.1`
コンテナ）でjp版とneutral版の両変種をビルドし、merged binと
`SHA256SUMS`をartifactにします。自力でビルドできない人のために、
ビルド済みイメージはReleaseにも添付します。なお表示文には
日本語が含まれています。英語表示がよければ、自分で直して
使ってください（文字列は見つけやすいはずです）。

手元ではESP-IDF v6.1.1を読み込んだ状態で:

```sh
VARIANT=jp bash scripts/build.sh        # neutral版は VARIANT=neutral
```

イメージにトークンは入っていません。merged binを**0x0**へ焼いて
直後に`verify-flash 0x0`、その後
<https://gadgets.muse.ai/install> からトークンを送り、
Museアプリでペアリングします。手順書: [docs/setup.ja.md](docs/setup.ja.md)

## 再現性

なぜ再現性を気にするかというと、2つの確認のためです。1つは、
手元でビルドしたものとGitHub側（CI）でビルドしたものに相違が
ないか。もう1つは、このツリーをコピーして使う人が、まず同じ
バイナリを作れるかです。同じものができれば、CIのartifactを
そのまま焼いても、手元でビルドし直しても、同じファームウェア
だとSHA256で確かめられます。逆に一致しなければ、ツールチェーン
や入力のどこかがずれている合図になります。


SDKコミット、ESP-IDF v6.1.1、`SOURCE_DATE_EPOCH`、`ZERO_AR_DATE`、
`CONFIG_APP_REPRODUCIBLE_BUILD=y`（説明子へのビルド日時埋め込み
なし、パス prefix-map あり）を固定しています。同じコミットを同じ
コンテナでビルドすれば、merged binはバイト単位で一致するはずです。
CI同士、あるいはCIと手元コンテナで`SHA256SUMS`を比べて確認して
ください。この断片を入れる前のイメージはビルド日時が埋まって
いるので一致しません。

もう1つ必要だったのが、署名付きアプリ生成を切ることです。
GNPEのoverlayで
`CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT=n`、
`CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT=n`、
`CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES=n`
にしています。純正の`sdkconfig.defaults`は同梱の開発鍵でアプリに
署名しますが、espsecureのRSA-PSS署名はsaltが毎回ランダムなので、
同一ソースでもmerged binのハッシュが変わってしまいました
（違っていたのは署名ブロックだけでした）。同一ソースでビルド
したら同一ハッシュになるよう、毎回ランダムな署名はやめています。
Secure Boot自体は無効のままです。Secure Bootを有効化する場合は
自分の鍵で別途署名が必要で、その場合はハッシュも署名手順に
依存します。純正プロファイルからは外れるので、実機での起動確認が
必要です。

生成系（make）も効きます。GitHub側（CI）でビルドすると
`espressif/idf`コンテナの`export.sh`で同梱CMake／Ninjaが先頭に
来るため、ninjaが使われます。手元でPATHを部分的に組んだ状態だと
ninja不在で黙ってUnix Makefilesに落ち（idf.pyはninjaがPATHに
ある場合だけNinjaを選ぶ）、生成系の違いでイメージ内の配置順序が
変わり、同一ソース・同一ツールチェーンでもmerged binのハッシュが
変わります。そこで手元でもninjaを使うことにしました。
`scripts/build.sh`は`ninja`と`cmake`がPATHにあることを確認し、
`-G Ninja`を明示して、黙って別バイナリを作る代わりにエラーで
止まります。同一ハッシュを再現したい人は、ESP-IDFの
`export.sh`を通して同梱CMake／Ninjaを使うか、同じ版のninjaを
自分で作ってPATHに入れて使ってください。全部をGNU Makeに
揃える手もありますが、CIはIDF同梱の道具を使うので、それに
依存するよりビルド環境の内蔵make（ninja）に合わせる方が
前提が小さくなります。

## 通信路の安全性

平文ではありません。外側はCA検証付きTLS、内側はNoise XX
（X25519＋AES-256-GCM）、BLEペアリングはアプリ層でP-256 ECDH＋
AES-256-GCMです。弱いのは保存側で、秘密はNVS内（難読化済み）に
あります。ドングルは鍵と同じ扱いにし、紛失したらトークンを
失効させてください。

## テスト

実機確認に加えて、merged binをEspressif版ESP32-S3 QEMUでも
起動テストしました。VMがrunningのままPCがアプリIRAM領域に
入っており、ブートローダーからアプリへ到達することを確認して
います。表示・無線・USB Serial JTAGコンソールの文字はQEMUでは
確認できないので、そこは実機確認が必要です。

## 購入リンク

購入先はこちらです（私が買ったのと同じ販売ページ）

※本リポジトリの購入リンクには、アフィリエイトリンクと紹介リンクを含みます（広告）。内容は実測と実作業にもとづきます。

- 販売ページ： https://s.click.aliexpress.com/e/_c4Vwa4Jj
    - お勧めは「With-Case No-SD」のバリエーションです。売り切れていたら、こちらの販売ページもどうぞ： https://s.click.aliexpress.com/e/_c3AyCzHL
    - どうせ買うなら、最初から2〜3個買っておくのがいいと思います
    - 到着までは、だいたい1週間程度でした
    - アリエクの支払いはPayPay払い（使えない店舗もある）やコンビニ払い（手数料1決済あたり150円ほど）も可能で、クレカは必須ではありません。店舗の返金対応なども考えるとPayPay払い推奨です

バリエーションは「ケースの有無 × microSD の有無」の4種です。写真はお勧めの With-Case No-SD です。

![With-Case No-SD（お勧め）](https://qiita-image-store.s3.ap-northeast-1.amazonaws.com/0/4527038/165b21e6-50cc-4498-a51d-76c6cbe489ef.jpeg)

なお、AliExpressで買うときは楽天リーベイツ経由で買うと楽天ポイントも付きます。私はこのドングルもその経路で買っています。ただ、ポイント付与は2〜3か月後で忘れた頃にほんのちょっとです。

楽天IDをお持ちの方へ。ぜひ下の紹介リンクから楽天リーベイツに登録して、リーベイツ経由で買ってください。紹介としてカウントされます。登録のあとは、リーベイツ経由でAliExpressを開いてから買うだけで、ポイントが付くようになります。

紹介リンクはこちら： https://www.rebates.jp/referrer?referrerid=uI2VCa%2BLf%2BQ%3D

※上記リンクはアフィリエイトリンクです。リンク経由で購入されると、紹介料が作者に入ることがあります。価格が上がることはありません。

## Issueとサポートについて

Issueは歓迎します。ただし個人プロジェクトで、対応の保証は
ありません。応答がなかったら、自分で直して使ってくださいｗ
Pull Requestも歓迎ですが、同じ扱いです。

## ライセンス

Apache License 2.0（SDKと同じ）。[LICENSE](LICENSE)と
[NOTICE](NOTICE)を参照。Meta公式プロジェクトではありません。
