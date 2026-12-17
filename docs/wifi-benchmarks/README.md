# Wi-Fi benchmarks (UNO Q wlan0)

Run on the board: `scp wifitest.sh arduino@<host>:/tmp/ && ssh arduino@<host> /tmp/wifitest.sh <label>`.
It writes `/tmp/wifitest-<label>.txt` ending in `DONE` (the board's /tmp is cleared on reboot, so copy results off).

| Date | Place / network | Case | Signal | Link | Ping avg (loss) | Down (3 runs, Mbit/s) | Up (3 runs, Mbit/s) |
|---|---|---|---|---|---|---|---|
| 2026-12-09 | Home bench, SVGEORGIA_GUEST, 5 GHz ch149 | off | 79% | 270 | 19.4 ms (0%) | 51.4, 47.9, 15.9 | 5.7, 19.8, 9.9 |
| 2026-12-09 | Home bench, SVGEORGIA_GUEST, 5 GHz ch149 | on | 80% | 270 | 19.0 ms (0%) | 47.3, 50.4, 46.2 | 8.1, 19.9, 10.7 |
| earlier (marina, summary only) | Port Ludlow Marina 5g, ch40 | on/off | 22-35% | 130 | 7-22% loss | ~2.6 | ~0.4 |
| 2026-12-17 | Boat, Port Ludlow Marina 5g, 5 GHz ch40/44, **2.4 GHz bridge (ap0, ch6) ON** | on | 40 -> 29% | 130 | 40 ms avg, max 407 (3% loss) | 0.79, 1.03, 1.06 | 0.74, 0.82, 0.26 (timeout) |
| 2026-12-17 | Boat, Marina 5g ch40, A/B step 1 | bridge OFF | 42 -> 34% | 130 | 49.5 ms (2%) | 5.1, 11.7, 4.5 | 5.9, 5.3, 3.3 |
| 2026-12-17 | Boat, Marina 5g ch40, A/B step 2 | bridge ON (ch6) | 29 -> 37% | 130 | 58.8 ms (6%) | 0.8, 0.8, 0.8 | 1.1, 0.9, 0.5 |
| 2026-12-17 | Boat, Marina 5g ch40, A/B step 3 | bridge OFF | 35 -> 39% | 130 | 53.0 ms (2%) | 5.2, 5.0, 8.6 | 5.7, 1.3, 4.0 |
| 2026-12-17 | Boat, Marina 5g ch40, A/B step 4 | bridge ON (ch6) | 39 -> 44% | 130 | 26.1 ms (1%) | 1.2, 1.1, 1.0 | 0.8, 1.5, 1.3 |

**Bridge A/B (2026-12-17, same AP, same place):** download ~5-12 Mbit/s with the bridge off vs ~1 Mbit/s with it on (5-8x slower); upload ~1-6 vs ~0.5-1.5. Ping latency/loss and signal are not clearly different. Raw files: `2026-12-17-boat-ab*.txt`.

Home upload is limited by the home internet connection; gateway ping is the cleaner measure of the Wi-Fi hop.
Boat run to come: same script, label e.g. `boat-incase`.
