# DELL 0RX482 (GV-DTV030) 静的解析メモ

解析対象:
- DELL 公式ドライバ `R214187.exe`（v7.6.10.0, A03）内 `PhilMAS_D05210FC.inf` / `PhilMAS_D05210FC.sys` / `NXP7164F_D05210FC.bin`
- DELL 付属 ISO `080529_1206-DELL-TVTUNER-DRIVER.iso`（CyberLink TV Enhance v1.6.5131）

## 1. PCI ID とファームウェア

- `PCI\VEN_1131&DEV_7164&SUBSYS_D05210FC`（DeviceDesc: `GV-DTV030`、Provider: `I-O DATA DEVICE, INC.`）
- `NXP7164F_D05210FC.bin`: 3,249,840 B（先頭 32B ヘッダは GV-MVP/HZ の `NXP7164F_052204BB.bin` 3,262,000 B と同構造、`hdr[2] * 16 == filesize`）
- ドライバ本体は GV-MVP/VZ・HZ と同じ NXP SAA7164 汎用基盤（`CMissHudsonDevice` / `CMissHudsonDeviceUsb`）。

## 2. フロントエンド構成（`CTUNERID_8A_MOONFISH`）

GV-MVP/VZ（Sony LJ）や GV-MVP/HZ（`CTUNERID_8B_SAIGAWA`）とは異なり、0RX482 のドライバには **`CTUNERID_8A_MOONFISH`** のみ搭載されている。

- **チューナー**: NXP `TDA18271` / `TDA18271C1`（`CTDA18271::tmSetIsdbtFrequency`, `CTDA18271C1::tmSetIsdbtFrequency`）。INF にも `TDA18271C1_IFVoltageDevider = 0` のパラメータがある。
- **復調器**: `CTCOChannelDecoder`（東芝 TC9050x / TC90522 系のレジスタマップ）。

## 3. `CTCOChannelDecoder` 解析結果（`PhilMAS_D05210FC.sys`）

| メソッド | VA | 動作 |
|---|---|---|
| `Init` | `0x91950` | GPIO pin 0 を `0`（10ms）→ `1`（1ms）でリセット後、`.data` (`0x136228`/`0x136244`) の 25 レジスタを書き込み |
| `EnableAGC` | `0x91830` | ON: `0x04<-0x00, 0x03<-0x00, 0x1c<-0x2a` / OFF: `0x1c<-0x6a, 0x03<-0x70, 0x04<-0x20` |
| `Aqcuire` | `0x916c6` | `0x01<-0x40`、続けて 9 バイト（`b2 3d 25 8b 4b 3f ff ff fc`）を書き込み、100ms 間隔で最大 20 回ロック監視（`reg 0x80 & 0x80` で無信号早期終了） |
| `GetLockState` | `0x913e6` | `(reg 0x80 & 0x28) == 0` かつ `(reg 0xb0 & 0x0f) >= 8` |
| `GetSignalStrength` | `0x91622` | ロック時、`reg 0x8b..0x8d`（24bit BE）を `.data` (`0x136260..0x1363ec`) の 100 段階テーブルと比較して `0..100` を返す |
| `GetSignalQuality` | `0x91474` | `reg 0xb3..0xb6` の TMCC 変調情報から 64QAM（`== 3`）の階層（A=`0x9d`, B=`0xa0`, C=`0xa3`）の 24bit BER を読み、`val * 10000 / 0xcc000` が `<10` で `100`、`<52` で `50`、それ以外は `0` |

## 4. 実機検証結果（`192.168.1.37` / `0000:06:00.0`）

- **PCIe / ファームウェア**: `1131:7164 (rev d1)`、`subsys=10fc:d052`。オンボードフラッシュから自律起動済み（`DEVICE_VERSION=0x00011c4a`、`2ND_VERSION=0x00080000`、`SYSINIT_STATUS=0`）。
- **I2C 経路**: `unit 5` が `CTCOChannelDecoder`（`0x20`）。`TDA18271C1`（`0xC0`）は `CTCOChannelDecoder` の `0xFE` I2C リピータ配下に接続されている（書き込み `reg=0xFE, data={0xC0, ...}`、読み出し `reg={0xFE, 0xC1}`、`PhilMAS_D05210FC.sys` `0x91312`/`0x91376` で確認）。
- **選局・ロック**: `TDA18271C1`（`reg0=0x83`、`IF=4.0 MHz`、`std=0x19`）＋ `CTCOChannelDecoder` で UHF 19〜27ch がすべてロック成功（19〜26ch で **28〜32 dB / `quality=100/100`**、`tco_cn_raw_to_strength` の返り値は C/N の dB 値に一致）。
- **B-CAS / DRM（`unit 18`, `0xF4`）**:
  - `ISDBCASProp::GetCardStatus`（`SET_CUR`, `sel=0x1f`, 4B）で **`status=1`（B-CAS カード挿入）** を確認。
  - `ISDBCASProp::GetCardInfo`（`SET_CUR`, `sel=0x1e`, **262B**）は `ret=262` で成功し、`tmCardReaderLib InitUart()` → `tmmhIsdbCaDescr_CasCtrl;Activated card 1` まで完了。`ISDBTSetPID`（`sel=0x00`） / `ISDBTClearPID`（`sel=0x01`）も動作する。
  - 一方、`unit 18` には `tDRM_Cyberlink` が搭載されており、GV-MVP/VZ・HZ 用の `GetEvent(0x20)`・`CardAccessSetRequest(0x22)` は `tDRM_Cyberlink;Error: unsupported control selector`（`err=0200f03c`）となる。
  - ドライバ内部には `ISDBCASProp`・`IVDRMProp`・`CCLDRMProperty`（`SAA7164_CLDRM_PIN` = `"CLVP"`）が存在し、付属ソフト（CyberLink TV Enhance）は `CLDRM.dll` + `NXP_RR1_CL*.scd` を使用。
- **TS DMA 出力ポート（`unit 8` / `BAR0 + 0x2002c0`）**:
  - `port-check` 実機確認で `BAR0 + 0x2002c0..0x2002ff` は `ACQUIRE(1)` 前後とも未初期化番兵値（`bda0f00d bda0feed ... badfeed0..7`）。
  - `unit 8` `StateControl`（`sel=0x03`）は `ACQUIRE(1)`・`PAUSE(2)`・`STOP(0)` は成功（`ret=1`）し、`RUN(3)` のみ `ret=-2`（`flags=0x01`）で失敗。
  - **ファームウェアのデバッグログ（`unit 0, GET_CUR, sel=0x0c`）とカーネル DMA テストで原因を特定**:
    - 未設定時の `RUN(3)` エラーは DRM 拒否ではなく **`tmmhMmu, TM_ERR_BAD_PARAMETER (0x0088272009)`**（`tmmhMmuApi.cpp:1280`）。
    - 割り込み駆動ドライバ（[rx482_ts.c](file:///mnt/hdd02/claude-work/01_tuners/dell-0rx482/kmod/rx482_ts.c)）とユーザー空間録画コマンド（[recrx482.c](file:///mnt/hdd02/claude-work/01_tuners/dell-0rx482/src/recrx482.c)、PMT の映像 `0x02`/音声 `0x0f` のみ `ISDBTSetPID` 自動登録）により、**Mirakurun 4.3.0 Docker 上でのチャンネル切替（19/21/25/26ch）および 60 秒連続録画（19ch: 105.4 MB / 560,664 パケット、`sync_err=0`, `tei=0`, `cc_err=0`, `drop_bytes=0`）に成功**した。詳細は [experiment-log.md](file:///mnt/hdd02/claude-work/01_tuners/dell-0rx482/docs/experiment-log.md) を参照。
