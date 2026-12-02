# Changelog

## tune22b — source only, not released yet (2026-12-02)

Contributed patch from an outside review, built and checked by the author. Chip-link and PLL details taken
from [bm13xx-rs](https://github.com/GPTechinno/bm13xx-rs) by GPTechinno (MIT OR Apache-2.0; ideas and
constants only, no code copied; compared at 8de5f56). In test on two of the author's Gammas since
2026-12-02 (the same source ran on one Gamma for ~8 h before that: 0 rejects, 0 CRC failures, 0 duplicate
nonces in 17,470 chip nonces). On top of tune21:

1. Hash counting number (register 0x10) at 80 % of a core's share of the nonce range, the value Bitmain's
   own firmware uses (bm13xx-rs `hash_counting.rs`, checked against S21 / S21 Pro / S21 XP dumps); ESP-Miner
   used 100 % (BM1368) or 100 % minus 268 cycles (BM1370). Too long lets a core run past its range (repeated
   work); too short only moves it to the next version a little earlier. Before a clock ramp up it is set for
   the new, higher clock first.
2. PLL search (BM1366/BM1368/BM1370) keeps the VCO at or under 3200 MHz, and at or under 3125 MHz with
   refdiv 1 (bm13xx-rs `pll.rs`). The old search picked refdiv 1 for some targets, putting the VCO at
   4.3-4.5 GHz; e.g. on a BM1370 869 MHz now gives 870.8 MHz (VCO 2612) and 906 gives 904.2 (VCO 2712). Most
   targets are unchanged; falls back to the old search if nothing fits.
3. ESP32 UART at the chip's real fast rate: the drivers set BT8D = 2 in register 0x28, so the chip runs at
   25 MHz / 24 = 1,041,667 baud, while the ESP32 side was set to 1,000,000 (4 % apart). New setting
   `solo45UartExact` (1 = match the chip, default; 0 = 1,000,000 as before).
4. `/api/system/info` gets `solo45Link` (since boot): `uartBaud`, `crcFail`, `resync`, `partial`,
   `dupNonces` (same job/nonce/version returned twice within the last 64 results) and `chipNonces`, plus
   `solo45UartExact`.

The same change for the TinyChipHub BitaxeHex 703 is on the `hex703` branch (tag `hex703-tune22b`); it has
not run on a Hex yet.

## tune21 — beta 2 release (2026-11-30)

Released as **tune21 beta 2** (files in `releases/tune21-beta2`): it includes every change below since
tune9 beta 1 (tune15 to tune21).


Fixes from the outside recheck of tune20. Runs on all 9 of the author's Gammas since 2026-11-30 (one from
13:49 UTC, two more from 14:35, the other six from 18:02-18:18 UTC; settings unchanged, 0 rejects). An outside
recheck of tune21 found nothing new. On top of tune20:

1. Version mask: cleared at every V1 connect, before mining.configure, and set again only when this pool
   grants rolling (an accepted configure or mining.set_version_mask). tune19's "refused configure turns
   rolling off" never ran: an error reply to mining.configure arrives as a plain result, and
   `{"version-rolling":false}` fails to parse. So after a pool switch or an SV2 -> V1 failover the miner kept
   rolling bits the new pool never agreed to. An error reply to the configure id is now logged as
   "Version rolling off for this pool".
2. `/api/system/info` now reports `solo45TuneMode`, `solo45TuneMaxMv`, `solo45TuneMaxW`, `solo45TuneMaxErr`,
   `solo45TuneMaxErr100`, `solo45FlushMode`, `solo45VrProbe` and `solo45SagMv` under the names PATCH takes.
   They were saved but never shown, so the tuner page filled its form with defaults and "Start tune" wrote
   those back over saved power, mV and error caps.
3. Every write the V1 stratum task makes itself (configure, subscribe, authorize, pong, client.get_version
   reply, suggest_difficulty, extranonce.subscribe) now holds the same tx lock as share writes (matters on
   TLS, where mbedTLS contexts are not thread-safe, and for split writes).
4. `version_roll.h`: the comment now records the silicon check (replace rule confirmed, see tune20).

## tune20 — source only, not released yet (2026-11-30)

Contributed patch from an outside review of tune19 (which found tune19's version rolling correct for real
mainnet blocks). In a one-day test on one of the author's Gammas since 2026-11-30 (the other 8 run tune17b).
On top of tune19:

1. `components/stratum/include/version_roll.h`: every BIP-320 / BIP-310 version-rolling rule in one header of
   pure, host-testable functions. The BM1370 driver and asic_result_task use it; tune19's rule is unchanged.
2. Rule check: when a nonce fails the chip's ticket difficulty, also try the OR, all-16-bit and XOR ways of
   combining the chip's rolled field with the job version. A match (odds about 2^-40 by chance) is the version
   the chip really hashed, and is used if the pool can rebuild it from the masked field. With today's
   0x20000000 templates all rules give the same version, so this costs no extra hashing. Counters are logged
   every 600 nonces as `Version check: ...`.
3. Stratum V2 extended channels: NewExtendedMiningJob.version_rolling_allowed is honoured (it was parsed and
   ignored, so a pool that forbids rolling would have got only invalid shares).
4. The chip's version mask is written right before each job from that job's own mask
   (ASIC_ensure_version_mask) and again after a chip re-init, so the chip and the result side never use
   different masks.
5. Diagnostic setting `solo45VrProbe` (0 = off, 1..16 = set version bit 12+N in the base version, only inside
   the job's mask) to check the chip's rolling rule on silicon without changing what pools accept.

Probe result on a BM1370 Gamma (2026-11-30, mining on the author's own pool): with the probe off, 600/600
nonces matched the replace rule; with bit 23 set in the base version for 20 minutes, 1200, 1800 and 2400 of
1200/1800/2400 matched it (OR, all-16, XOR and "no match" all 0) and the pool accepted every share (0 rejects);
off again, 3000/3000. So the chip's rolled field replaces the bits inside the mask, as tune19 assumes.

## tune19 — source only, not released yet (2026-11-30)

Fixes from an outside review of tune16. In a one-day test on one of the author's Gammas since 2026-11-30 (the
other 8 run tune17b). On top of tune18:

1. Version rolling (upstream bitaxe #2041): the chip's rolled field now replaces the job's bits inside the
   negotiated mask (BM1366/1368/1370/1373), and mining.submit sends `rolled_version & version_mask` (BIP-310)
   instead of the XOR with the job version. With a template version that has any bit inside 0x1FFFE000 (a
   future soft-fork signal, a regtest -vbparams deployment, a pool that pre-sets bits) every share was invalid
   and a real block nonce scored low and was never sent. No change while the version is 0x20000000.
2. V1 submit: a write that sends nothing before the timeout is no longer counted as sent; it returns
   STRATUM_V1_SUBMIT_NOT_SENT and is retried on the same socket. A transport error or a cut-off message now
   reconnects at once instead of retrying 12 x 500 ms on a dead socket (the share can't go out on a new
   connection anyway).
3. Submit timing (upstream bitaxe #2085): the response-time stamp and the watchdog's "share in flight" mark
   are set before the write, so a fast pool reply is never missed (no uncounted accepted share, no false 45 s
   reconnect).
4. UART: after a CRC failure on a falsely matched preamble, continue from the next preamble in the buffer
   instead of dropping it, so a good nonce frame right behind a cut-off one is kept.
5. A refused mining.configure turns version rolling off instead of keeping the previous pool's mask.
6. SV2 Noise (upstream bitaxe #2128): no ECDH shared secret, chaining key or temp key in the log any more.
7. A nonce at network difficulty is logged at ERROR with job id, extranonce1/2, ntime, nonce and version, so a
   block that never reaches the pool can be rebuilt by hand.

Host tests of the changed functions (cut from the sources, built with gcc + ASan/UBSan): version round trip
0/65536 wrong for base versions 0x20000000, 0x20002000, 0x3fffe000 and a refused mask (tune18: 65536/65536
wrong whenever a bit is inside the mask); UART 2 of 2 good frames after a cut-off frame (tune18: 1 of 2);
submit "nothing sent", "cut off" and "socket error" never counted as sent, timing stamped before the write.

## tune18 — source only, not released yet (2026-11-30)

In a one-day test on one of the author's Gammas since 2026-11-29 (the other 8 run tune17b). On top of tune17b:

1. Whole stratum messages: esp_transport_write can return after sending only part of a message when the TCP
   send buffer stays full. V1 messages now go through a write_all() loop and SV2 frames through
   noise_send_all(), until the whole message is out, the transport fails or the timeout is used up. A cut-off
   message returns -1 so the connection is replaced instead of sending the pool half a line or a broken
   encrypted frame. (Same idea as upstream bitaxe #2035.)
2. Auto-tuner ranks points by good hashrate: ghs * (1 - err%/100) for the power tune and J per good TH for the
   efficiency tune (was raw hashrate / raw J/TH, so a point near the error limit could beat a cleaner one).
   The 0.5% tie band and the saved NVS layout are unchanged. (Contributed patch.)

## tune17b — source only (2026-11-28)

What the author's 9 Gammas run now (rolled out 2026-11-29 after a one-day test on one Gamma).

1. tune17: the share-submit task and the stratum task can run at the same time; closing the transport (and the
   SV2 Noise context) while a share was being written could crash the miner. Writes now hold a tx lock, and
   close/destroy waits for an in-flight write. The V1 transport is destroyed on reconnect (stock leaked it), the
   connection session is bumped at disconnect so queued shares are never retried on a dead socket, and the V1
   retry delay is skipped when another share is already waiting. (Contributed patch.)
2. tune17b: SV2 jobs now record reaching the chip, so solo45Flush timing is measured on SV2 too (tune16 showed
   every SV2 clean job as "replaced before its first nonce"; display only, mining was fine).

## tune16 — source only, not released yet (2026-11-28)

What the author's 9 Bitaxe Gammas run now (rolled out 2026-11-28 after a one-day test on one Gamma; no Hex
build yet). No download: build it yourself with ESP-IDF v6.0.2 and install with Settings → Update. On top of
tune15 (5 more patches, in order). Every tune10–tune15 feature stays as it was.

1. New-block work goes to the chip right away, even if the pool leaves clean_jobs off: on a real prevhash
   change the old block's queued jobs are dropped, and a job still being built is thrown away if a newer
   block arrived meanwhile (each job is checked against its own block). Same-block clean jobs still only
   clear the queue and keep the chip's jobs valid. Stratum V2 follows the same rules and records flush
   timing too. Also: all 128 valid_jobs slots are cleared (was every 4th), the flush mode setting is read
   outside a critical section (reading it inside could deadlock), and a nonce that loses a race with a
   new block is counted in droppedBetween.
2. Dead-connection watchdog: reconnect when a share has had no answer for 45 s, when a submit fails, or
   after 15 minutes of total silence (a quiet solo pool is not bounced between blocks). V1 receive no longer
   spins on 0-byte reads; SV2 receive is read in 5 s slices so the watchdog can stop it.
3. Shares go through their own queue and task, so a slow or broken socket can no longer hold up reading
   nonces from the chip. Shares at or above network difficulty (or 100× the pool difficulty) get more
   retries. A share is only ever sent on the connection it was found on: V1 retries on the same socket
   first and reconnects when its retries run out; an SV2 send failure reconnects at once (the encrypted
   stream can't continue). A share left over from an old connection is dropped and logged, never re-sent.
4. UART: after a bad frame, resync on the 0xAA55 preamble instead of flushing the receive buffer, so a good
   nonce queued behind it (possibly a block) is not thrown away. Gives up after 512 bytes.
5. Hashrate numbers are no longer reset at every new block (tune15 behaviour kept).

## tune15 — source only, not released yet (2026-11-27)

This is the firmware the author's own Bitaxe Gammas run now. No download yet: build it yourself, or
wait for a release. On top of tune9 beta 1 (8 more patches, in order):

1. Overheat safe mode: a hot power-stage (TPS546) reading must also last 3 s, like a chip reading (one bad
   read tripped a cool Bitaxe); recover 100 MHz slower at the same voltage instead of also cutting 100 mV,
   which stopped a hash domain.
2. Auto-tuner fine refine: around the best sweep point try 5 mV less, then +/-6 and +/-12 MHz (the PLL
   reaches ~4-6 MHz steps); clean points join the usual pick and 10-minute check.
3. Clean-job flush latency (measurement only): time each clean_jobs notify from the socket read to its first
   job written to the chip and the first nonce back; last 20 events in /api/system/info as solo45Flush.
4. Flush diagnostics: how long the chip had been on its previous job and how many nonces it returned before
   the clean job's first nonce; optional solo45FlushMode 0-3 sends extra copies of a clean job (default 0 = off).
5. Count nonces dropped as old work (droppedBetween per flush event). A same-block clean job clears the
   queue but keeps the chip's jobs valid (shares for the same block are still good); a new block still
   invalidates everything.
6. Domain watchdog: also catch a chip that goes completely silent.
7. Auto-tuner error limit 0.65 % by default, settable in hundredths (solo45TuneMaxErr100); the 10-minute
   check also fails if its last 3 minutes go over the limit.
8. Heat throttle steps back up ~5x faster while the fan is under 60 %; power-sag guard (input voltage) and
   a power log.

Web page source: solo45/webui/index.html is now solo45-ui-10.

## tune9 — beta 1 (2026-11-13)

On top of ESP-Miner v2.15.3 (12 patches, in order):

1. Require 3 s of high chip readings before overheat safe mode (one bad read no longer trips it).
2. Heat throttle: step 25 MHz below the setting while the auto fan is maxed and the chip is over target.
3. Auto-tuner: find the lowest clean voltage per frequency and keep the best point.
4. Drop late results from the previous block's jobs.
5. Auto fan also watches the regulator: fan floor from 0 % at VR 75 °C to 100 % at 95 °C.
6. Fan control: retry failed writes; fault only after 5 s, and clear it when the fan responds again.
7. Heat throttle steps back up after mostly-cool minutes; a blip no longer restarts the clock.
8. Auto-tuner watches every hash domain: a stopped domain ends the trial, sets a voltage floor and re-inits the chip.
9. Auto-tuner check: skip points the voltage margin would push over the power cap; on a power or heat fail,
   fall back to the next best point; say why a check failed.
10. Stalled-domain watchdog: when no tune runs and a hash domain sits under 25 % for 2 min, re-init the chip;
    restart only if that fails and uptime > 30 min; at most 3 re-inits per 6 h.
11. Keep the last tune result and the watchdog's lifetime counts in flash (own NVS namespace, written only
    when a tune ends or the watchdog acts), so they survive a restart.
12. Do those flash reads/writes in a small internal-RAM task (flash operations from a PSRAM stack crash the miner).

Web page solo45-ui-4: Overview, Chips & domains, Auto-tune (with the domain watchdog card), Pool,
Miner setup and Logs tabs.

Tested: 10 Bitaxes (Gamma 601/602 and a Hex) for 3+ days, 0 crashes from the firmware.
Next (not in this release): tune10 — the power-stage temperature must also stay high for 3 s before
safe mode, and safe mode comes back at the same voltage instead of 100 mV lower.
