#!/usr/bin/env bash
set -euo pipefail

# SSH is the only remote transport for this private management endpoint.
# Never bind the workstation listener to a non-loopback interface.
#
# Usage:
#   bash scripts/forge_management_tunnel.sh USER@VPS [docker|systemd]
#
# Docker mode connects to the host-local socat bridge on port 18081.
# Native systemd mode connects straight to the host-local Forge API on 8081.
# The local browser always uses http://127.0.0.1:8081/dashboard.

if [[ $# -lt 1 || $# -gt 2 ]]; then
    echo "Usage: $0 SSH_DESTINATION [docker|systemd]" >&2
    exit 2
fi

destination="$1"
mode="${2:-docker}"
case "$mode" in
    docker) remote_port=18081 ;;
    systemd) remote_port=8081 ;;
    *)
        echo "Invalid mode: $mode (expected docker or systemd)" >&2
        exit 2
        ;;
esac

if [[ "$destination" == -* ]]; then
    echo "SSH destination must not start with a dash." >&2
    exit 2
fi

echo "Opening SSH-only Forge management tunnel."
echo "Dashboard: http://127.0.0.1:8081/dashboard"
echo "Close with Ctrl+C. No management port is exposed publicly."

ssh_options=()
if [[ -n "${FORGE_SSH_CONFIG_FILE:-}" ]]; then
    # Optional operator-provided SSH config file; useful for CI and
    # custom SSH ports without weakening host-key verification.
    ssh_options+=(-F "$FORGE_SSH_CONFIG_FILE")
fi

exec ssh -N -T \
    "${ssh_options[@]}" \
    -o BatchMode=yes \
    -o StrictHostKeyChecking=yes \
    -o ExitOnForwardFailure=yes \
    -o ServerAliveInterval=30 \
    -o ServerAliveCountMax=3 \
    -o ForwardAgent=no \
    -o RequestTTY=no \
    -L "127.0.0.1:8081:127.0.0.1:${remote_port}" \
    "$destination"
