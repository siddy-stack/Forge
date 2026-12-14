#!/usr/bin/env bash
set -euo pipefail

# Generate a unique deployment-only management token, never a committed example.
# The output file is not overwritten, and the secret is never printed.
destination="${1:-.env}"

if [[ -e "$destination" || -L "$destination" ]]; then
    echo "Refusing to overwrite existing token file: $destination" >&2
    exit 1
fi

umask 077
token="$(openssl rand -hex 32)"
if [[ ${#token} -ne 64 ]]; then
    echo "Could not generate a 256-bit management token." >&2
    exit 1
fi

printf 'FORGE_MANAGEMENT_TOKEN=%s\n' "$token" > "$destination"
chmod 600 "$destination"
echo "Created restricted management token file: $destination"
echo "Keep it private. Never commit, print, or reuse it across deployments."
