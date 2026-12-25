# GNPE Pocket-Dongle-S3でMuse Gadget

[English](README.md)

約1000円のESP32-S3ドングル（GNPE Pocket-Dongle-S3、flash 16MB /
PSRAM 8MB、ST7735 80x160表示、BOOTボタン1つ、LEDなし）で、
[Muse Gadgets SDK](https://github.com/meta/muse-gadget-sdk)
（Apache License 2.0）を動かすためのリポジトリです。

実機で確認済み: BLEペアリング、Wi-Fi接続、Muse側VMへのトンネル、
LAN内機器のdiscover、Muse側から表示へ短文を送る独自コマンド
`gnpe.notify`。

フォークではありません。固定したSDKコミットへ、ビルド時に
デバイスエントリ（overlay＋partition表＋表示バックエンド）を
適用する形で、上流に取り込まれやすい切り出しを目指しています。
ESP-IDF v6.1.1の警告修正パッチ（版条件付き、
[meta/muse-gadget-sdk#948](https://github.com/meta/muse-gadget-sdk/issues/948)）
も同梱しています。

詳しい作業記録はQiita記事に書く予定です（リンク未入力）。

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
