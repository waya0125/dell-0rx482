# DELL 0RX482 (GV-DTV030) 実機検証・なぜなぜ解析ログ

検証機: `intel-server-2026` (`192.168.1.37`, Linux `6.8.0-155-generic`, IOMMU group 16)
対象デバイス: `0000:06:00.0` (`1131:7164` rev d1, `subsys=10fc:d052`)

---

## Exp-1: フロントエンド（`CTUNERID_8A_MOONFISH`）選局・ロック確認
- **仮説**: `TDA18271C1` (`0xC0`) は `CTCOChannelDecoder` (`unit 5`, `0x20`) の `0xFE` I2C リピータ配下にあり、`tmInitTuner` の初期化と `IF=4.0 MHz / std=0x19` 設定でロックする。
- **実施**: `rx482-probe tune 0000:06:00.0 <ch>` を UHF 19〜27ch で実行。
- **結果**:
  - `TDA18271C1` (`reg0=0x83`) 認識成功。
  - 19〜26ch で **`locked=1`, strength=28..32 (dB), quality=100/100`**。27ch も `locked=1` (17 dB)。
  - `unit 18` `GetCardStatus` (`SET_CUR`, `sel=0x1f`, 4B) が **`status=1` (B-CAS 挿入)** を返した。

## Exp-2: `unit 8` TS 出力ポートと `unit 18` 初回プローブ
- **仮説**: GV-MVP/VZ・HZ と同様に `unit 8` `StateControl` (`sel=0x03`) の `RUN(3)` は `unit 18` (`0xF4`) DRM ゲートで拒否されるはず。
- **実施**: `rx482-probe port-check 0000:06:00.0` で `BAR0+0x2002c0..0x2002ff` をダンプし、`StateControl` を `ACQUIRE(1) -> PAUSE(2) -> RUN(3) -> ACQUIRE(1) -> STOP(0)` の順に遷移。
- **結果**:
  - `BAR0+0x2002c0`: `bda0affe bda0f00d bda0feed 0eff0eff / badfeed0..7`（未初期化番兵値）。
  - `ACQUIRE(1)`・`PAUSE(2)`・`STOP(0)` は `ret=1`、`RUN(3)` のみ `ret=-2` (`flags=0x01`)。
  - `unit 18` `GetCardInfo` (`sel=0x1e`, 64B) も `ret=-2`。
- **疑問**: `RUN(3)` の `flags=0x01` は (a) DMA MMU 未設定なのか (b) DRM ゲートなのか区別できない。

## Exp-3: ファームウェア内部デバッグログ (`GET_DEBUG_DATA`) と 262B `GetCardInfo`
- **仮説**: `PhilMAS_D05210FC.sys` (`VA 0x11b40`) で確認した `unit 0, GET_CUR, sel=0x0c` (260B) を使えばファームウェアの拒否理由が直接読める。また `GetCardInfo` は 262B で通るはず。
- **実施**: `rx482-probe port-check 0000:06:00.0` に `dump_fw_debug()` と 262B `GetCardInfo` を追加して実行。
- **結果**:
  - `unit 8 RUN(3)` 拒否時のファームウェアログ:
    `tmmhMmu, TM_ERR_BAD_PARAMETER (0x0088272009)` (`tmmhMmuApi.cpp:1280` / `tmMse_pcs.c:3861` / `tmmhStreamHdl.cpp:713, 3776`)。
  - **判明した事実**: `RUN(3)` が落ちた理由は DRM ではなく、**DMA MMU ページテーブル (`BAR0+0x2002c0`) が未設定**だったため。
  - `unit 18 GetCardInfo` (262B) は **`ret=262` で成功**し、`tmCardReaderLib InitUart()` → `tmmhIsdbCaDescr_CasCtrl;Activated card 1` まで完了。

## Exp-4: カーネル空間での安全な DMA ページテーブル設定 (`rx482_dma_test.ko`)
- **目的**: `dma_alloc_coherent` で IOMMU 配下の正しい 32bit DMA バッファ（8 本 × 64 KiB）とページテーブル（8 本 × 4 KiB）を確保して `BAR0+0x2002c0` に書き込み、その状態で `unit 8 RUN(3)` が通るか、あるいは初めて DRM ゲートエラーが出るかを切り分ける。
- **実施手順**:
  1. `192.168.1.37` に `make` / `gcc` を導入し、[rx482_dma_test.c](file:///mnt/hdd02/claude-work/01_tuners/dell-0rx482/kmod/rx482_dma_test.c) を `6.8.0-155-generic` 向けにビルド。
  2. `rx482-probe tune 0000:06:00.0 19` で 19ch をロック（`locked=1`, 32 dB）。
  3. `saa7164` を `unbind` し、`insmod rx482_dma_test.ko` を実行して `dmesg` を確認後、`rmmod` して `saa7164` を `bind`。
- **結果（`dmesg` 実測）**:
  - `programmed hwcfg bufcounter=0 pitch=188 bufsize=58656 pt0=0x00000000fffef000`
  - `unit 8 ACQUIRE(1) -> 1`
  - `unit 8 PAUSE(2) -> 1`
  - **`unit 8 RUN(3) -> 1`（エラーなしで成功！）**
  - `[fw-dbg]: Received SET_CUR DMA State to RUN`（`tmmhMmu` エラーも DRM エラーも発生せず）
  - ただし 500ms 待機後のバッファ確認では `post-500ms bufcounter=0 off0=0x0 off1=0x0`, `buf0[0..7]=aa aa aa aa aa aa aa aa`（センチネル値のまま、TS パケットは未到達）。
- **なぜなぜ分析（この時点の結論）**:
  1. **なぜ `RUN(3)` が今まで失敗していたのか**: DRM ゲートではなく、`BAR0+0x2002c0` の DMA ページテーブルが未設定だったため `tmmhMmuApi.cpp:1280` が `TM_ERR_BAD_PARAMETER` を返していた。
  2. **なぜ `RUN(3)` は DRM 認証なしで通ったのか**: 少なくとも `unit 8` の `StateControl RUN(3)` 自体は `unit 18`（`0xF4`）の `IVDRM` / `CLDRM` 認証無しで成功する（GV-MVP/VZ のように `RUN(3)` 自体を弾く仕様ではないか、あるいは別の条件がある）。
  3. **なぜ 500ms 待っても `bufcounter=0` のままだったのか（次の検証課題）**:
     - `saa7164` を `unbind` → `rx482_dma_test` を `probe`（`pci_enable_device`）した際に、復調器 TS 出力設定・`unit 8` の `PROBE/COMMIT`・あるいは `unit 6`/`7`/`18` の経路/ストリーム有効化が必要だった可能性がある。
     - 次回は `rx482_dma_test` 内で選局状態・復調器出力・`unit 8` の `PROBE/COMMIT`（または TS クロック/極性設定）を確認し、実際に `0x47` 同期パケットが DMA バッファへ届くかを検証する。

## Exp-5: `unit 8 PROBE_CONTROL / COMMIT_CONTROL` 追加による TS DMA 受信確認
- **仮説**: `recgvmvp` の `PrepareStreamUnit()` と同じく、`ACQUIRE` 前に `unit 8` `PROBE_CONTROL(0x01)` / `COMMIT_CONTROL(0x02)` へ `{0x00, 0x00, 0x01, 0x01}` を送れば、TS ストリームが DMA バッファへ流れ始めるはず。
- **実施**: [rx482_dma_test.c](file:///mnt/hdd02/claude-work/01_tuners/dell-0rx482/kmod/rx482_dma_test.c) に `saa_i2c_read1()`（`r80`/`rb0` 確認）、`PROBE_CONTROL(0x01)`・`COMMIT_CONTROL(0x02)` 送信、および `RUN(3)` 1 秒後の `buf0` 全走査（`!= 0xAA` バイト数・188B 境界 `0x47` 数）を追加して 19ch ロック後に実行。
- **結果（`dmesg` 実測）**:
  - `demod lock check r80=0x02 rb0=0xa8`（`saa7164` unbind 後もロック維持）
  - `unit 8 PROBE_CONTROL(0x01) -> 4` / `COMMIT_CONTROL(0x02) -> 4`
  - `unit 8 ACQUIRE(1) -> 1` / `PAUSE(2) -> 1` / **`RUN(3) -> 1`**
  - ファームウェア内部では `RUN(3)` 時に `tmCardReaderLib; InitUart()` も自動実行された。
  - 1 秒後の DMA バッファ:
    `post-1s bufcounter=1 unk04=0xbda0f00d pitch=188 bufsize=58656 off0=0x0 ...`
    **`buf0 changed=58587/58656 sync47=312/312 buf0[0..7]=47 05 83 1f 86 2f 23 d5`**
- **なぜなぜ分析**:
  1. **なぜ Exp-4 で `bufcounter=0` のままだったのか**: `unit 8` に `PROBE_CONTROL(0x01)` / `COMMIT_CONTROL(0x02)` を送っていなかったため、DMA ポートのフォーマットネゴシエーションが完了していなかった。
  2. **なぜ `IVDRM` / `CLDRM` なしで `sync47=312/312` が取れたのか**: DELL 0RX482（`GV-DTV030`）のファームウェア（`0x00011c4a`）は、GV-MVP/VZ（`0x00011d07`）と異なり、`PROBE/COMMIT`＋DMA ページテーブル設定＋`RUN(3)` だけで **DRM 認証なしに `0x47` 同期 TS パケットを DMA 出力する**。
  3. **次の確認**: 得られた TS が平文/標準 ARIB B25 か（PAT `0x0000` が読めるか）、また複数バッファ連続受信（`bufcounter` が連続で回るか）と `rec` / `saa7164` ドライバ統合の可能性を確認する。

## Exp-6: 割り込み ACK (`0x183f80` -> `0x183f90`) による連続 TS キャプチャと `tsdiag.py` 検証
- **仮説**: Linux `saa7164-core.c` と同様に `BAR0 + 0x183f80` (`int_status`) を読んで `0x183f90` (`int_ack`) に書き戻せば、`bufcounter` が `0 -> 1 -> 2 -> ...` と連続進行し、PAT (`0x0000`) を含む完全な TS が取得できるはず。
- **実施**: [rx482_dma_test.c](file:///mnt/hdd02/claude-work/01_tuners/dell-0rx482/kmod/rx482_dma_test.c) に最大 32 バッファ連続コピーと `/dev/rx482_ts0` 出力を追加し、19ch で実行・キャプチャした `rx482_ch19.ts` を `tsdiag.py` で解析。
- **結果（実測）**:
  - `int_status[3]=0x00200000`（`intid = 3*32 + 21 = 0x75`、unit 8 デスクリプタの `interruptid=0x75` と完全一致）を検出・ACK しながら `completed_bufs=3`, `cap_len=175968`, `final_wp=3` まで連続進行。
  - `tsdiag.py`:
    `file=rx482_ch19.ts bytes=175968 pkts=936 sync_err=0 tei=0 cc_err=0 scrambled=0 null=0 pat=23 sdt=1 eit=136 unique_pids=24`
  - 主要 PID（いずれも **`scrambled=0`**）:
    - `0x0581` (303 pkts, NHK 総合映像), `0x0012` (136 pkts, EIT), `0x0583` (88 pkts, 音声), `0x0900` (75 pkts), `0x0580` (68 pkts), `0x0000` (23 pkts, PAT)
- **なぜなぜ分析**:
  1. **なぜ `scrambled=0` なのか**: `RUN(3)` 時にファームウェアが `tmCardReaderLib; InitUart()` で本体内蔵 B-CAS カードを自動有効化し、**ハードウェア側で B25 スクランブルを復号した平文 TS を DMA へ流している**（PT1 等ではスクランブル済みの `0x0581`/`0x0583` がそのまま `scrambled=0` で出力された）。
  2. **なぜ `cc_err=0` で PAT/SDT/EIT/映像/音声が揃ったか**: `buf0 -> buf1 -> buf2` の 3 バッファ（936 パケット）に欠損・同期外れ・破損が一切なく、完全な ARIB ISDB-T TS が取得できている。
  3. **残る疑問（なぜ 2 秒で 3 バッファ＝約 176 KB だったか）**: 19ch フルセグの通常ビットレート（~16.8 Mbps）なら 2 秒で ~4 MB になるはずだが、3 バッファ（~84 ms 分）しか進まなかった理由（`tmCardReaderLib` 初期化待ち、あるいは `saa7164` ポーリング周期/`int_status` ACK のタイミング）を次に確認する。
     - **PID 比較による原因判明（HDP 10s vs RX482 Exp-6）**: HDP で録った 19ch は `0x0100`（フルセグ映像, 70,888 pkts）や `0x0110`（音声, 1,441 pkts）が大半だったのに対し、RX482 Exp-6 は **ワンセグ（`0x0581`, `0x0583`, `0x0900`）＋ SI/PSI（`0x0000`, `0x0012` 等）のみ**で、フルセグ PID（`0x0100` 等）が 1 パケットも入っていなかった。つまり `unit 18`（`0xF4`）がデフォルトでスクランブル済み PID をハードウェアフィルタで落としていたため、約 600 kbps のワンセグ分しか DMA に流れていなかった。

## Exp-7: `unit 18 ISDBTSetPID` (`sel=0x00`) によるフルセグ PID 透過確認
- **仮説**: `PhilMAS_D05210FC.sys` (`VA 0x41a34`) で確認した非 DRM コマンド `ISDBCASProp::ISDBTSetPID`（`unit 18, SET_CUR, sel=0x00`, 4B LE）で 19ch のフルセグ PID（`0x0100`, `0x0110`, `0x01fc`）を登録すれば、フルセグ TS が DMA へ流れ始めるはず。
- **実施**: [rx482_dma_test.c](file:///mnt/hdd02/claude-work/01_tuners/dell-0rx482/kmod/rx482_dma_test.c) に `GetCardInfo`（262B）＋ `ISDBTSetPID(0x0100, 0x0110, 0x01fc)`（終了時に `ISDBTClearPID`）を追加し、19ch で実行して `/dev/rx482_ts0` を `rx482_ch19_exp7.ts` に保存、`tsdiag.py` で解析。
- **結果（実測）**:
  - `unit 18 GetCardInfo 262B -> 262`（`Activated card 1`）
  - `unit 18 ISDBTSetPID(0x0100) -> 4` / `(0x0110) -> 4` / `(0x01fc) -> 4`
  - **約 1.2 秒で 32 バッファ上限（1,876,992 B / 9,984 パケット）まで連続受信**（`completed_bufs=32`, `final_wp=0`, `irq_acks=34`）。
  - `tsdiag.py`:
    `file=rx482_ch19_exp7.ts bytes=1876992 pkts=9984 sync_err=0 tei=0 cc_err=0 scrambled=9432 null=0 pat=12 sdt=1 eit=56 unique_pids=24`
  - 主要 PID:
    - `0x0100`: **9,317 pkts**（`scrambled=9285`、フルセグ映像）
    - `0x0110`: **193 pkts**（`scrambled=147`、フルセグ音声）
    - `0x0581` / `0x0012` / `0x0000` 等は `scrambled=0`
- **なぜなぜ分析**:
  1. **なぜ Exp-6 で 176 KB しか来なかったのか**: `unit 18` の PID フィルタが未登録のスクランブル PID を落としていたため（ワンセグと SI/PSI だけ通過）。
  2. **なぜ `ISDBTSetPID` でフルセグが `cc_err=0` で取れたのか**: `unit 18` に PID を通す指示を出したことで、約 12 Mbps 超のフルセグ映像・音声が欠損ゼロ（`sync_err=0, tei=0, cc_err=0`）で DMA 出力された。
  3. **なぜ `0x0100`/`0x0110` が `scrambled` のままなのか**: ハードウェア復号は自動では行われず、通常のチューナーと同じく **標準の ARIB STD-B25 スクランブルのまま** 出力される（あるいは `CardAccessSetRequest` で ECM を B-CAS へ渡す前提）。したがって Linux 側では通常の `b25`（PC/SC リーダーまたは `unit 18` の `ISDBCASProp` 内蔵 B-CAS 経由）で復号できる見込みが高い。
  4. **次の検証**: `rx482_ch19_exp7.ts`（または ECM/PAT/PMT/CAT/NIT/EMM も通した全 PID 版）を標準のソフト `b25` で復号し、完全な平文映像 TS になるかを確認する。

## Exp-8: `unit 18` `InitInternalBCAS` (`sel=0x20/0x22`) 検証と `tDRM_Cyberlink` 確認
- **仮説**: `recgvmvp` の `InitInternalBCAS()`（`GetCardStatus` → `GetCardInfo` → `GetEvent(0x20)` → `CardAccessSetRequest(0x22)`）を `unit 18` に送れば、内蔵 B-CAS で `0x0100`/`0x0110` がハードウェア復号される可能性がある。
- **実施**: [rx482_dma_test.c](file:///mnt/hdd02/claude-work/01_tuners/dell-0rx482/kmod/rx482_dma_test.c) に `init_internal_bcas()` を実装し、`ISDBTSetPID(0x0100, 0x0110, 0x01f0, 0x0901)` と合わせて 19ch で実行、`rx482_ch19_exp8.ts` を `tsdiag.py` で解析。
- **結果（実測）**:
  - `unit 18 GetCardStatus -> 4 status=1` / `GetCardInfo 262B -> 262`（`Activated card 1`）
  - `sel=0x20` (`GetEvent`) / `sel=0x22` (`CardAccessSetRequest`) は **`err=0200f03c`** で失敗。
  - ファームウェア内部ログ: **`tDRM_Cyberlink;Error: unsupported control selector`**
  - `ISDBTSetPID` と `unit 8 RUN(3)` は引き続き成功し、`rx482_ch19_exp8.ts`（1,876,992 B / 9,984 pkts, `sync_err=0, tei=0, cc_err=0`, `0x0100` 9,306 pkts `scrambled=9275`）を取得。
- **なぜなぜ分析**:
  1. **なぜ `sel=0x20/0x22` が `unsupported control selector` になったか**: GV-MVP/VZ・HZ のファームウェア（`IVDRM` 系）とは異なり、0RX482 の `unit 18`（`0xF4`）は **`tDRM_Cyberlink`** が実装されているため、`GetCardStatus(0x1f)`・`GetCardInfo(0x1e)`・`ISDBTSetPID(0x00)`・`ISDBTClearPID(0x01)` までは共通だが、APDU 送信セレクタは `0x20/0x22` ではない（または CyberLink 側の別セレクタ）。
  2. **結論（Linux での実用性）**:
     - `unit 8`（TS DMA）と `unit 18`（`ISDBTSetPID` ハードウェア PID フィルタ）は **DRM セッション無しで完全に動作** し、標準の ARIB STD-B25 スクランブル TS を欠損ゼロで取得できる。
     - 復号は Linux 側の既存 PC/SC B-CAS リーダー（`b25` / `recisdb` / `Mirakurun`）に任せる設計にすれば、**CyberLink DRM 認証を一切触らずに通常の Linux DVB / Mirakurun チューナーとして成立する**。
     - （補足: 並行稼働中の SKNET HDP 30 分録画は 01:51 JST 時点で 2.4 GB まで順調に継続中）

## Exp-9: 割り込み駆動ストリーミング (`rx482_ts.ko` + `recrx482`) と Mirakurun 4.3.0 Docker 録画検証
- **目的**: 実割り込み（`request_irq`, `IRQF_SHARED`）＋ `kfifo` 構成の [rx482_ts.c](file:///mnt/hdd02/claude-work/01_tuners/dell-0rx482/kmod/rx482_ts.c) と、PAT/PMT から `ISDBTSetPID` を自動登録する [recrx482.c](file:///mnt/hdd02/claude-work/01_tuners/dell-0rx482/src/recrx482.c) を作成し、main 環境と同じ Mirakurun 4.3.0 Docker で多チャンネル切替・60 秒連続録画を検証する。
- **判明した重要仕様（PID フィルタスロット制限）**:
  - 当初、PAT/PMT 内の全 PID（DSM-CC データカルーセル `0x0d` や SI/PSI・ワンセグ PID を含む 35 個）を `ISDBTSetPID` に登録したところ、先に登録したフルセグ映像 PID（`0x0100`）が欠落する現象が発生。
  - **なぜなぜ分析**: `unit 18` のハードウェア PID フィルタはスロット数が有限（16〜32 スロット程度で上書き/溢れ）であり、SI/PSI やワンセグ・DSM-CC は未登録でも平文通過する。そこで PMT の `stream_type == 0x02`（MPEG-2 映像）と `0x0f`（AAC 音声）のみを `ISDBTSetPID` に登録するよう絞ったところ、全チャンネルで映像・音声とも欠落なく通るようになった。
- **結果（単体 5 秒 + Mirakurun 4.3.0 Docker `rx482-trial` 実測）**:
  - **単体 5 秒（19ch）**: `7,742,592 B / 41,184 pkts / sync_err=0 / tei=0 / cc_err=0`（`0x0100`: 38,429 pkts, `0x0110`: 777 pkts）
  - **Mirakurun チャンネル切替（各 10 秒）**:
    - 19ch: `14,898,624 B / 79,248 pkts / sync_err=0 / tei=0 / cc_err=0`
    - 21ch: `13,960,128 B / 74,256 pkts / sync_err=0 / tei=0 / cc_err=0`
    - 25ch: `14,488,032 B / 77,064 pkts / sync_err=0 / tei=0 / cc_err=0`
    - 26ch: `4,340,544 B / 23,088 pkts / sync_err=0 / tei=0 / cc_err=0`
  - **Mirakurun 60 秒連続録画（19ch）**:
    - **`105,404,832 B (100.5 MB) / 560,664 pkts / sync_err=0 / tei=0 / cc_err=0`**（`pat=583, sdt=30, eit=3224, unique_pids=30`）
  - **カーネル・Mirakurun ログ**:
    - `rx482_ts` 全実行で **`drop_bytes=0`**。
    - チャンネル切替ごとの `recrx482` 終了はすべて `exit code=0` でクリーン解放。

## Exp-10: SKNET HDP V1 との同時録画・5分連続録画・B25復号 / ffmpeg デコード検証
- **目的**:
  1. SKNET MonsterTV HDP V1（`mtvhdp-trial-mirakurun-mtvhdp-1`）と DELL 0RX482（`rx482-trial-mirakurun-rx482-1`）を同時稼働させ、30秒×3チャンネル切替＋5分連続録画（`~/claude-work/tuner-trial-both/out/`）を実施する。
  2. 録画 TS を `recisdb decode`（B25復号）＋ `ffprobe` / `ffmpeg` に通し、実際に映像・音声としてデコード可能か検証する。
- **同時録画結果（`~/claude-work/tuner-trial-both/out/`）**:
  - **SKNET MonsterTV HDP V1**:
    - 事前単体 30 分連続（GR 19ch）: `3,609,149,176 B (3.4 GB) / 19,197,602 pkts / sync_err=0 / tei=0 / cc_err=0 / scrambled=0`
    - 同時 `p1`（19ch 30s）: `56.6 MB / sync_err=0 / tei=0 / cc_err=0 / scrambled=0`
    - 同時 `p2`（21ch 30s）: `59.0 MB / sync_err=0 / tei=0 / cc_err=0 / scrambled=0`
    - 同時 `p3`（22ch 30s）: `58.6 MB / sync_err=0 / tei=0 / cc_err=0 / scrambled=0`
    - 同時 `soak5m`（19ch 300s）: `613.6 MB / sync_err=0 / tei=0 / cc_err=0 / scrambled=0`
    - `ffprobe` / `ffmpeg` 検証（`hdp-p1-ch19-30s.ts`）: `mpeg2video (1440x1080)` + `aac (48kHz, stereo)` をエラー無しでデコード完了（`HDP ffmpeg decode OK`）。
  - **DELL 0RX482**:
    - 同時 `p1`（19ch 30s）: `3.1 MB / sync_err=0 / tei=0 / cc_err=0`（映像 PID `0x0100` が欠落、音声 `0x0110` 5,236 pkts とワンセグは通過）
    - 同時 `p2`（25ch 30s）: `3.3 MB / sync_err=0 / tei=0 / cc_err=0`（映像 PID `0x0111` が欠落、音声 `0x0112` 4,848 pkts とワンセグは通過）
    - 同時 `p3`（26ch 30s）: `16.0 MB / sync_err=0 / tei=0 / cc_err=0`（映像 `0x0100`: 67,726 pkts、音声 `0x0110`: 5,129 pkts、ECM `0x0901`: 282 pkts が通過）
    - 同時 `soak5m`（25ch 300s）: `35.2 MB / sync_err=0 / tei=0 / cc_err=0 / drop_bytes=0`（映像 PID `0x0111` が欠落）
- **重大発見（DELL 0RX482 フルセグ TS の B25 / `ffmpeg` 検証と根本原因）**:
  - `rx482-p3-ch26-30s.ts`（16,013,088 B）を `recisdb decode` に通すと `16013088B received, 16013088B converted`・`scrambled=0 / cc_err=0` となり、`ffprobe` でも `mpeg2video 1440x1080`・`aac 48000Hz 2ch` が検出される。
  - しかし `ffmpeg` で実デコードすると exit code 234 で失敗し、`aac: channel element X.Y is not allocated` / `mpeg2video: 00 motion_type` / `concealing 6030 DC, 6030 AC, 6030 MV errors` が大量発生する。
  - **なぜなぜ分析（生 TS パケットの `TSC` とペイロード実測）**:
    - `rx482-p3-ch26-30s.ts` の `0x0100`（映像）と `0x0110`（音声）の `TSC`（Transport Scrambling Control）を PUSI 有無別に集計した結果：
      - `pusi=1`: `0x0100` は **44/44 が `tsc=0`**（平文）、`0x0110` は **68/68 が `tsc=0`**（平文）。ペイロード先頭には復号済みの PES ヘッダ + MPEG-2 Sequence Header（`000001e0...000001b35a`）および ADTS AAC ヘッダ（`000001c0...fff84ca0`）が既に入っている。
      - `pusi=0`: `0x0100` は **3705/3705 が `tsc=1`（`0b01`）**、`0x0110` は **205/206 が `tsc=1`（`0b01`）**。標準 ARIB STD-B25 で使われる **`tsc=2`・`tsc=3` は共に 0 パケット**。
    - **結論**: 0RX482 は内蔵 B-CAS カード（`Activated card 1`）を使って **オンボード側で ARIB STD-B25 復号を既に完了** しており、その後 `unit 18`（`tDRM_Cyberlink`）が PUSI パケット（ヘッダ部）だけを平文（`tsc=0`）のまま残し、**後続パケット（`pusi=0`）を PCIe バス保護用の独自暗号（`tsc=1`）で再暗号化** している。
    - そのため外部の `recisdb` では `tsc=1` の独自暗号ペイロードを復号できず、`ffprobe` は平文の PUSI ヘッダだけを読んでストリーム情報を表示できるが、`ffmpeg` は本体デコードで破綻する。
    - 現時点で外部 B25 復号器（`recisdb`）でそのまま復号・デコードできるのは平文通過するワンセグ・SI/PSI・EPG までであり、フルセグ ES 本体は `unit 18`（`tDRM_Cyberlink`）による `tsc=1` の独自暗号のため未復号のままとなる。
- **副次バグ記録（連続実行時の映像 PID 欠落）**:
  - `p1`/`p2`/`soak5m` で映像 PID（`0x0100`/`0x0111`）のみが欠落し、音声 PID（`0x0110`/`0x0112`）が通過した現象は、`unit 18` ファームウェア側の PID スロットがプロセス終了後も残存し、スロット溢れ／上書きが起きている可能性が高い。

