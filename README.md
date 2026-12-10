# DELL 0RX482 (I-O DATA GV-DTV030) Linux 調査・プロトタイプ

DELL OEM PCIe 地デジチューナー **0RX482**（I-O DATA `GV-DTV030` / GV-MVP/HS 系 OEM）の公式 Windows ドライバ（`R214187.exe` / `PhilMAS_D05210FC.sys`）の静的解析および実機検証の結果と、Linux カーネルモジュール（`rx482_ts.ko`）・ユーザー空間録画ツール（`recrx482`）のプロトタイプをまとめたリポジトリです。

## ハードウェア構成

| 項目 | 内容 |
|---|---|
| PCI ID | `1131:7164`（NXP SAA7164 rev d1）、Subsystem `10fc:d052`（I-O DATA `GV-DTV030`） |
| 放送波 | 地上デジタル（ISDB-T）1 チューナー |
| フロントエンド | `CTUNERID_8A_MOONFISH`（**NXP TDA18271C1** `0xC0` behind `unit 5` `0xFE` I2C リピータ + **東芝系 `CTCOChannelDecoder`**） |
| TS DMA / 制御 | `unit 8`（PCIe DMA / `PROBE_CONTROL` + `COMMIT_CONTROL`）、`unit 18`（`0xF4` / `tDRM_Cyberlink` + `ISDBTSetPID`） |
| 付属ソフト | CyberLink TV Enhance v1.6.5131（`CLDRM.dll` + `NXP_RR1_CL*.scd`） |

## 実機検証で判明したこと（Exp-1 〜 Exp-10）

### 動作するもの
- **フロントエンド選局**: `TDA18271C1` + `CTCOChannelDecoder` により UHF 19〜27ch を 28〜32 dB（`quality=100/100`）でロック可能。
- **IRQ 駆動 PCIe DMA**: [rx482_ts.c](kmod/rx482_ts.c)（`IRQF_SHARED` + 4 MiB `kfifo`）と [recrx482.c](src/recrx482.c) により、Mirakurun 4.3.0 Docker 上で多チャンネル切替および 60 秒・5 分連続録画を **`drop_bytes=0 / sync_err=0 / tei=0 / cc_err=0`** で受信可能。
- **平文ストリーム**: ワンセグ（映像・音声）および SI/PSI/EPG パケットは平文のまま欠損なく取得可能。

### フルセグ TS の暗号化状態（実測結果）
- 内蔵 B-CAS カード（`unit 18` `GetCardInfo`: `Activated card 1`）により、オンボード側で ARIB STD-B25 復号が既に行われています。
- `rx482-p3-ch26-30s.ts` の実測では、`0x0100`（映像）・`0x0110`（音声）ともに `pusi=1` パケットはすべて `tsc=0`（平文、復号済み PES / MPEG-2 Sequence Header / ADTS AAC ヘッダを確認）、`pusi=0` パケットは `tsc=1`（`0b01`）となっており、ARIB STD-B25 の `tsc=2` / `tsc=3` は 0 パケットでした。
- `unit 18`（`tDRM_Cyberlink`）によって PCIe バス上の後続パケットが独自暗号（`tsc=1`）で再暗号化されているため、外部の `recisdb decode` では ES 本体を復号できず、`ffmpeg` でデコードするとエラー（exit 234）になります。
- 現時点で平文のまま取得・デコード確認できているのはワンセグおよび SI/PSI/EPG ストリームです。

### 既知の未解決事項・残課題
- `unit 18`（`tDRM_Cyberlink`）によるフルセグ ES 本体（`pusi=0`, `tsc=1`）の独自暗号は未対応です。
- 連続実行・チャンネル切替時にフルセグ音声 PID（`0x0110`/`0x0112`）のみ通過し、映像 PID（`0x0100`/`0x0111`）が欠落する現象が断続的に発生します（`unit 18` の PID スロットがプロセス終了後も残存している可能性、`RX482_IOC_START` / 終了時の全クリア未実装）。
- カーネル標準 `saa7164` との競合回避設定（modprobe blacklist 等の整理）。

## ドキュメント

- [docs/static-analysis.md](docs/static-analysis.md): ドライバ静的解析メモ（ユニット構成・I2C・`MOONFISH` レジスタ）
- [docs/experiment-log.md](docs/experiment-log.md): Exp-1 〜 Exp-10 の実機検証ログ・なぜなぜ分析

## ビルドとテスト（実機不要の単体テスト含む）

```bash
make
make test
./rx482-probe mock-tune 25
```

カーネルモジュール（`kmod/rx482_ts.ko`）をビルドする場合:

```bash
make -C kmod
```
