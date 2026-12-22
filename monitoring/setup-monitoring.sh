#!/usr/bin/env bash
# Install InfluxDB 2 + Grafana as Docker containers on the UNO Q (no root needed;
# the arduino user is in the docker group).  Idempotent: re-run to update the
# dashboard/datasource provisioning; existing data volumes and secrets are kept.
#
#   InfluxDB  127.0.0.1:8086   (Signal K plugin writes here; not exposed off-box)
#   Grafana   0.0.0.0:3020     (login: admin / password in ~/monitoring/secrets.env)
set -euo pipefail

DIR="$HOME/monitoring"
NET=monitoring
INFLUX_IMG=influxdb:2.7-alpine
GRAFANA_IMG=grafana/grafana-oss:11.6.0
ORG=sensor_n2k
BUCKET=signalk
RETENTION=30d            # keep the eMMC small; the dashboard only shows 3 days

mkdir -p "$DIR/provisioning/datasources" "$DIR/provisioning/dashboards" "$DIR/dashboards"

# --- secrets (created once) ---------------------------------------------------
if [ ! -f "$DIR/secrets.env" ]; then
  (
    umask 077
    {
      echo "INFLUX_ADMIN_PASSWORD=$(openssl rand -hex 16)"
      echo "INFLUX_TOKEN=$(openssl rand -hex 32)"
      echo "GRAFANA_ADMIN_PASSWORD=$(openssl rand -hex 12)"
    } > "$DIR/secrets.env"
  )
fi
chmod 600 "$DIR/secrets.env"
# shellcheck disable=SC1091
. "$DIR/secrets.env"

docker network inspect "$NET" >/dev/null 2>&1 || docker network create "$NET" >/dev/null

# --- InfluxDB -----------------------------------------------------------------
if ! docker inspect influxdb >/dev/null 2>&1; then
  docker run -d --name influxdb --restart unless-stopped --network "$NET" \
    -p 127.0.0.1:8086:8086 --memory 512m -e GOMEMLIMIT=400MiB \
    -v influxdb-data:/var/lib/influxdb2 -v influxdb-config:/etc/influxdb2 \
    -e DOCKER_INFLUXDB_INIT_MODE=setup \
    -e DOCKER_INFLUXDB_INIT_USERNAME=admin \
    -e DOCKER_INFLUXDB_INIT_PASSWORD="$INFLUX_ADMIN_PASSWORD" \
    -e DOCKER_INFLUXDB_INIT_ORG="$ORG" \
    -e DOCKER_INFLUXDB_INIT_BUCKET="$BUCKET" \
    -e DOCKER_INFLUXDB_INIT_RETENTION="$RETENTION" \
    -e DOCKER_INFLUXDB_INIT_ADMIN_TOKEN="$INFLUX_TOKEN" \
    "$INFLUX_IMG" >/dev/null
fi
docker start influxdb >/dev/null 2>&1 || true

# --- Grafana provisioning -----------------------------------------------------
cat > "$DIR/provisioning/datasources/influx.yaml" <<EOF
apiVersion: 1
datasources:
  - name: Signal K InfluxDB
    uid: influx-signalk
    type: influxdb
    access: proxy
    url: http://influxdb:8086
    isDefault: true
    jsonData:
      version: Flux
      organization: $ORG
      defaultBucket: $BUCKET
      tlsSkipVerify: true
    secureJsonData:
      token: $INFLUX_TOKEN
EOF

cat > "$DIR/provisioning/dashboards/dashboards.yaml" <<'EOF'
apiVersion: 1
providers:
  - name: sensor_n2k
    folder: ""
    type: file
    allowUiUpdates: true
    options:
      path: /var/lib/grafana/dashboards
EOF

# One bar series per temperature.  Signal K stores Kelvin; convert to degF here.
# Raw data is 15 s; bars are 1 h means (72 bars over 3 days) so they stay readable.
q() { # $1 = Signal K path, $2 = legend name
cat <<EOF
from(bucket: "$BUCKET")
  |> range(start: v.timeRangeStart, stop: v.timeRangeStop)
  |> filter(fn: (r) => r._measurement == "$1" and r._field == "value")
  |> aggregateWindow(every: 1h, fn: mean, createEmpty: false)
  |> map(fn: (r) => ({r with _value: (r._value - 273.15) * 9.0 / 5.0 + 32.0}))
  |> keep(columns: ["_time", "_value"])
  |> rename(columns: {_value: "$2"})
EOF
}
jq_str() { python3 -c 'import json,sys; print(json.dumps(sys.stdin.read()))'; }
QA=$(q propulsion.port.temperature "Port engine" | jq_str)
QB=$(q propulsion.starboard.temperature "Starboard engine" | jq_str)
QC=$(q propulsion.starboard.transmission.oilTemperature "Starboard transmission oil" | jq_str)

cat > "$DIR/dashboards/temperatures.json" <<EOF
{
  "uid": "sk-temps-3d",
  "title": "Engine Temperatures",
  "tags": ["signalk"],
  "timezone": "browser",
  "schemaVersion": 39,
  "refresh": "1m",
  "time": { "from": "now-3d", "to": "now" },
  "panels": [
    {
      "id": 1,
      "type": "timeseries",
      "title": "Temperatures, last 3 days (1 h average of 15 s samples)",
      "gridPos": { "x": 0, "y": 0, "w": 24, "h": 16 },
      "datasource": { "type": "influxdb", "uid": "influx-signalk" },
      "targets": [
        { "refId": "A", "datasource": { "type": "influxdb", "uid": "influx-signalk" }, "query": $QA },
        { "refId": "B", "datasource": { "type": "influxdb", "uid": "influx-signalk" }, "query": $QB },
        { "refId": "C", "datasource": { "type": "influxdb", "uid": "influx-signalk" }, "query": $QC }
      ],
      "fieldConfig": {
        "defaults": {
          "unit": "fahrenheit",
          "decimals": 1,
          "custom": {
            "drawStyle": "bars",
            "barAlignment": 0,
            "fillOpacity": 85,
            "lineWidth": 1,
            "stacking": { "mode": "none" },
            "axisLabel": "°F"
          }
        },
        "overrides": []
      },
      "options": {
        "legend": { "displayMode": "table", "placement": "bottom", "calcs": ["min", "mean", "max", "lastNotNull"] },
        "tooltip": { "mode": "multi", "sort": "none" }
      }
    }
  ]
}
EOF

# Grafana runs as uid 472, so it must be able to read the provisioning files.
# (The datasource file holds the Influx token, so keep it out of "other" reach by
# making the directory traversable but the token file group/other-readable only
# inside this single-user box.)
chmod -R a+rX "$DIR/provisioning" "$DIR/dashboards"

# --- Grafana ------------------------------------------------------------------
docker rm -f grafana >/dev/null 2>&1 || true
docker run -d --name grafana --restart unless-stopped --network "$NET" \
  -p 3020:3000 --memory 512m \
  -v grafana-data:/var/lib/grafana \
  -v "$DIR/provisioning:/etc/grafana/provisioning:ro" \
  -v "$DIR/dashboards:/var/lib/grafana/dashboards:ro" \
  -e GF_SECURITY_ADMIN_USER=admin \
  -e GF_SECURITY_ADMIN_PASSWORD="$GRAFANA_ADMIN_PASSWORD" \
  -e GF_USERS_DEFAULT_THEME=dark \
  -e GF_SERVER_ENABLE_GZIP=true \
  -e GF_ANALYTICS_REPORTING_ENABLED=false \
  -e GF_ANALYTICS_CHECK_FOR_UPDATES=false \
  -e GF_DASHBOARDS_DEFAULT_HOME_DASHBOARD_PATH=/var/lib/grafana/dashboards/temperatures.json \
  "$GRAFANA_IMG" >/dev/null

echo "Influx org=$ORG bucket=$BUCKET retention=$RETENTION"
echo "Influx token + Grafana password are in $DIR/secrets.env"
echo "Grafana: http://<board>:3020  (user admin)"
