#!/usr/bin/env bash
set -euo pipefail

url="${FORGE_HEALTH_URL:-http://127.0.0.1:8081/api/status}"
curl --fail --silent --show-error --max-time 3 "$url" |
  python3 -c 'import json,sys; data=json.load(sys.stdin); assert data["status"] == "running" and data["service"] == "forge"; print("Forge healthy")'
