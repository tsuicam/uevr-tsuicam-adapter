# uevr-tsuicam-adapter

[UEVR](https://github.com/praydog/UEVR) で VR 化した Unreal Engine のゲームを tsuicam のカメラに対応させるプラグインです。ゲームの中にカメラを足して 1920x1080 で描き、Spout2 で送ります。

## ビルド

Visual Studio の「C++ によるデスクトップ開発」と CMake を使います。

```
cmake -S . -B build -A x64
cmake --build build --config Release
```

## 入れ方

UEVR のゲームごとのフォルダー（`%APPDATA%\UnrealVRMod\<exe 名>\`）に入れます。`TsuicamKit.dll` は [tsuicam-adapter-kit](https://github.com/tsuicam/tsuicam-adapter-kit) のもので、`kit/` にサブモジュールとして入っています（取得には `git clone --recursive` を使います）。`kit/README.md` の手順でビルドしてください。

- `plugins\TsuicamUEVR.dll`
- `plugins\tsuicam\TsuicamKit.dll`
- `plugins\tsuicam\tsuicam_uevr.properties`（なくても動きます）

設定はゲーム中に書き換えても反映されます。

| 項目 | 内容 |
|---|---|
| `port` | 受信ポート（初期値 39570）。変えたらゲームを起動し直す |
| `showAvatar` | `false` で自分のキャラクターを消す |
| `srgb` | 映像が明るすぎるときは `false` |
| `exposureBias` | 明るさの補正（段） |
| `exposureMethod` | 露出の方式（0: ヒストグラム、1: 基本、2: 手動） |
| `exposureMin`, `exposureMax` | 自動露出の下限と上限 |

## ライセンス

MIT（`LICENSE`）。`third_party/uevr/` は praydog 氏による UEVR のプラグイン API で、こちらも MIT です（各ファイルの先頭に記載）。
