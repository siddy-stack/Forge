# Forge deployment (M10)

Forge is a long-running Linux C TCP server. Vercel is not a suitable deployment target for its raw TCP listener.

## Ports and security boundaries

- **8080/tcp**: Forge binary TCP protocol. It binds to all interfaces **inside** its network namespace. Docker Compose publishes it on the host's 127.0.0.1 only by default.
- **8081/tcp**: management HTTP API and embedded dashboard. It binds to 127.0.0.1 **inside** the Forge process network namespace. Never publish it directly to the internet. Docker CI asserts both the container-local binding and the absence of a host port mapping.
- API is plaintext HTTP. Admin POST operations require a management token. GET status/metrics/connections/logs are unauthenticated on localhost. Use a trusted authenticated TLS gateway in the next milestone, not public port forwarding.

## Docker Compose staging (recommended)

Prerequisites: Linux host with Docker Engine and Docker Compose V2. From the Forge repository root:

```bash
# Writes a new 256-bit random token into .env without displaying it.
# Refuses to overwrite an existing deployment token.
bash scripts/generate_management_env.sh .env
docker compose config --quiet
docker compose up --build -d
docker compose ps
docker compose logs --tail=100 forge
docker inspect --format '{{json .State.Health}}' "$(docker compose ps -q forge)"
```

The image is multi-stage, runs as a non-root user, includes a local HTTP health probe, and has no host mapping for the management port. The `.env` file is mandatory: deployment startup fails if it is missing or its management token is shorter than 32 characters. Each environment (staging, production, local CI) must use a different randomly generated token. Never commit, print, or reuse the real `.env` file. To allow remote game clients in a later stage, explicitly change the 8080 host mapping and configure a network firewall.

**Stop**: `docker compose down`. **Rollback**: redeploy a known-good tagged image or a known-good Git commit; avoid relying on mutable `latest` tags. Client sessions are in memory and are lost on restart.

## systemd alternative (not alongside Docker)

On a Linux host with a C compiler and CMake:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target forge
sudo useradd --system --home /nonexistent --shell /usr/sbin/nologin forge
sudo install -d -m 0755 /opt/forge/bin /etc/forge
sudo install -m 0755 build/forge /opt/forge/bin/forge
sudo install -m 0644 deploy/systemd/forge.service /etc/systemd/system/forge.service
# Create an independent 256-bit random token for this native deployment.
sudo bash scripts/generate_management_env.sh /etc/forge/forge.env
sudo chown root:root /etc/forge/forge.env
sudo chmod 600 /etc/forge/forge.env
sudo systemctl daemon-reload
sudo systemctl enable --now forge
sudo systemctl status forge
sudo journalctl -u forge -n 100 --no-pager
bash scripts/healthcheck.sh
```

The example file deliberately has an empty token. The systemd unit **requires** `/etc/forge/forge.env` and sets `FORGE_REQUIRE_MANAGEMENT_TOKEN=1`; Forge refuses startup if its deployment token is absent or too short. Use the generator above; the unit drops privileges and restarts failures automatically.

## Readiness and health

```bash
curl --fail http://127.0.0.1:8081/api/status
bash scripts/healthcheck.sh
```

These probes must run **in the same network namespace** as the Forge process; on a standard Docker deployment, use `docker inspect ... State.Health` or `docker exec` rather than running host-side curls on 8081.

Expected JSON includes `"status":"running"` and `"service":"forge"`. CI additionally tests a binary PING/PONG round trip. A successful health check does not establish that 10,000 active connections are supported or that public deployment is secure.

## Known limitations

- Current maximum: 1,024 concurrent active multiplayer connections; higher counts were tested for graceful rejection.
- Binary listener 8080 and management listener 8081 are currently hardcoded.
- No TLS for raw TCP or management endpoints; no publicly exposed admin interface is supported by this staging setup.
- No persistent client state on disk.
- Remote dashboard hosting, metrics/log storage, rollout and rollback automation, and a public HTTPS API gateway remain future milestones.

## Credential rotation and verification

Generate a **new** token separately for every environment. Do not copy CI test credentials or checked-in examples into real deployments. The generator writes a private file without printing the token and will not overwrite an existing token. To rotate credentials, stop the service, securely replace its environment file with a freshly generated file, restart the service, and reconfigure any authorized local clients using the new token. Avoid recording a token in the shell history or CI logs.

Deployment validation checks that the management HTTP listener is bound to container loopback and cannot be connected to on host TCP 8081. This protects the default staging topology; a future authenticated HTTPS management gateway must be reviewed separately before adding remote access. Do not add `-p 8081:8081` to Docker commands or expose host TCP 8081 via a firewall.


## M11 — Remote administration using SSH

The M10 deployment keeps the management API private by default. To access
the embedded dashboard on a remote Linux VPS without making its HTTP port
public, use the opt-in Docker bridge and SSH-only tunnel documented in
[Remote Management](remote-management.md). This keeps the management API
at container loopback `127.0.0.1:8081` and exposes only a separate
host-loopback bridge `127.0.0.1:18081` for authorized SSH users.
Do not publish either management port on an internet-facing interface.
