#!/bin/bash
L=${1:-test}; O=/tmp/wifitest-$L.txt
GW=$(ip route | awk '/default/{print $3; exit}')
{
echo "== $L  $(date)  gw=$GW"
echo "-- link (fresh scan)"; nmcli -t -f ACTIVE,SSID,BSSID,CHAN,FREQ,RATE,SIGNAL dev wifi list --rescan yes | grep '^yes'
echo "-- counters before"; for f in rx_bytes tx_bytes rx_errors tx_errors tx_dropped; do echo "$f $(cat /sys/class/net/wlan0/statistics/$f)"; done
echo "-- ping gateway x100"; ping -c 100 -i 0.2 -W 2 $GW | tail -2
echo "-- download 10MB x3 (Mbit/s)"
for i in 1 2 3; do curl -s -m 60 -o /dev/null -w "%{speed_download} B/s  http=%{http_code} t=%{time_total}\n" "https://speed.cloudflare.com/__down?bytes=10000000" | awk '{printf "%.2f Mbit/s  %s %s\n",$1*8/1e6,$3,$4}'; done
head -c 3000000 /dev/urandom > /tmp/up.bin
echo "-- upload 3MB x3 (Mbit/s)"
for i in 1 2 3; do curl -s -m 60 -o /dev/null -w "%{speed_upload} B/s  http=%{http_code} t=%{time_total}\n" -X POST --data-binary @/tmp/up.bin "https://speed.cloudflare.com/__up" | awk '{printf "%.2f Mbit/s  %s %s\n",$1*8/1e6,$3,$4}'; done
echo "-- link after"; nmcli -t -f ACTIVE,SSID,BSSID,CHAN,FREQ,RATE,SIGNAL dev wifi list --rescan no | grep '^yes'
echo "-- counters after"; for f in rx_bytes tx_bytes rx_errors tx_errors tx_dropped; do echo "$f $(cat /sys/class/net/wlan0/statistics/$f)"; done
echo DONE
} > $O 2>&1
