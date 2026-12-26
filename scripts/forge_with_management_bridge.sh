#!/bin/sh
set -eu

# M12: Run the private management proxy in the same container and network
# namespace as Forge. Docker restarts this process together with Forge,
# avoiding the stale namespace left by the old network_mode: service:forge
# sidecar after an independent 'docker restart forge-forge-1'.
#
# Port 18081 is published only to the EC2 host's 127.0.0.1 by Compose.
# The real management listener stays on container 127.0.0.1:8081.
socat TCP-LISTEN:18081,bind=0.0.0.0,reuseaddr,fork TCP:127.0.0.1:8081 &

# Replace this shell with Forge so SIGTERM and health handling remain
# consistent with the original container entrypoint.
exec /usr/local/bin/forge
