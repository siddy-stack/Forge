# Forge deployment (M10)

Forge is a long-running Linux C TCP server. Vercel is not a suitable deployment target for its raw TCP listener.

## Ports and security boundaries

- **8080/tcp**: Forge binary TCP protocol. It binds to all interfaces **inside** its network namespace. Docker Compose publishes it on the host's 127.0.0.1 only by default.
- **8081/tcp**: management HTTP API and embedded dashboard. It binds to 127.0.0.1 **inside** the Forge process network namespace. Never publish it directly to the internet.
- API is plaintext HTTP. Admin POST operations require a management token. GET status/metrics/connections/logs are unauthenticated on localhost. Use a trusted authenticated TLS gateway in the next milestone, not public port forwarding.

## Docker Compose staging (recommended)

Prerequisites: Linux host with Docker Engine and Docker Compose V2. From the Forge repository root:

```bash
cp .env.example .env
openssl rand -hex 32
# Replace the sample FORGE_MANAGEMENT_TOKEN value in .env with the random output.
chmod 600 .env
docker compose config --quiet
docker compose up --build -d
docker compose ps
docker compose logs --tail=100 forge
docker inspect --format '{{json .State.Health}}' "$(docker compose ps -q forge)"
```

The image is multi-stage, runs as a non-root user, includes a local HTTP health probe, and has no host mapping for the management port. Never commit the real `.env` file. To allow remote game clients in a later stage, explicitly change the 8080 host mapping and configure a network firewall.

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
sudo install -m 0600 deploy/systemd/forge.env.example /etc/forge/forge.env
# Set a strong random secret in /etc/forge/forge.env.
sudo systemctl daemon-reload
sudo systemctl enable --now forge
sudo systemctl status forge
sudo journalctl -u forge -n 100 --no-pager
bash scripts/healthcheck.sh
```

Create `/etc/forge/forge.env` using the supplied example and `openssl rand -hex 32`; change the placeholder before starting. Ensure root owns that file and it has mode 0600. The unit drops privileges and restarts failures automatically.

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
