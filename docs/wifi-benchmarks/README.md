# Wi-Fi benchmarks (UNO Q wlan0)

Run on the board: `scp wifitest.sh arduino@<host>:/tmp/ && ssh arduino@<host> /tmp/wifitest.sh <label>`.
It writes `/tmp/wifitest-<label>.txt` ending in `DONE` (the board's /tmp is cleared on reboot, so copy results off).

| Date | Place / network | Case | Signal | Link | Ping avg (loss) | Down (3 runs, Mbit/s) | Up (3 runs, Mbit/s) |
|---|---|---|---|---|---|---|---|
| 2026-12-09 | Home bench, SVGEORGIA_GUEST, 5 GHz ch149 | off | 79% | 270 | 19.4 ms (0%) | 51.4, 47.9, 15.9 | 5.7, 19.8, 9.9 |
| 2026-12-09 | Home bench, SVGEORGIA_GUEST, 5 GHz ch149 | on | 80% | 270 | 19.0 ms (0%) | 47.3, 50.4, 46.2 | 8.1, 19.9, 10.7 |
| earlier (marina, summary only) | Port Ludlow Marina 5g, ch40 | on/off | 22-35% | 130 | 7-22% loss | ~2.6 | ~0.4 |

Home upload is limited by the home internet connection; gateway ping is the cleaner measure of the Wi-Fi hop.
Boat run to come: same script, label e.g. `boat-incase`.
