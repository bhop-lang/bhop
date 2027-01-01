#!/usr/bin/env bash
# Run from any checkout. All builds, data and DB writes are disposable.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
cd "$here/../../.."
results=${RESULTS:-build/bench/vs_rust}
mkdir -p "$results"
work=$(mktemp -d "$results/.work.XXXXXX")
work=$(cd "$work" && pwd)
app=bhop-rust-$$
pg=$app-pg
cleanup() {
    docker rm -fv "$pg" "$app" >/dev/null 2>&1 || true
    rm -rf "$work"
}
trap cleanup EXIT
case $(docker info --format '{{.Architecture}}') in
    aarch64|arm64) platform=linux/arm64 ;;
    x86_64|amd64) platform=linux/amd64 ;;
    *) echo 'Needs a Linux ARM64 or x86-64 Docker engine' >&2; exit 1 ;;
esac

docker run -d --init --platform "$platform" --name "$app" -v "$here:/bench:ro" \
    -e QUICK -e ROUNDS -e SECS -e APP_CPUS --ulimit nofile=65536:65536 \
    rust:1.100-bookworm sleep infinity >/dev/null
git archive HEAD | docker exec -i "$app" sh -ec 'mkdir -p /repo /w/results; tar xf - -C /repo'
docker exec "$app" bash /bench/setup.sh >"$results/build.log" 2>&1 || {
    tail -40 "$results/build.log" >&2; exit 1;
}
docker network disconnect bridge "$app"
docker exec "$app" python3 -B /bench/cpu.py | tee "$results/cpu.log"
docker cp "$app:/w/results/." "$results"

# PostgreSQL and wrk share the app's isolated loopback. No published ports,
# persistent cluster, host database credentials or root access on the host.
docker cp "$app:/w/src/tfb/toolset/databases/postgres" "$work/pg"
POSTGRES_PASSWORD=$(openssl rand -hex 16)
export POSTGRES_PASSWORD
docker run -d --name "$pg" --network "container:$app" --cpuset-cpus=2-3 \
    --memory=2g --shm-size=512m -v "$work/pg:/docker-entrypoint-initdb.d:ro" \
    -e POSTGRES_DB=hello_world -e POSTGRES_USER=benchmarkdbuser -e POSTGRES_PASSWORD \
    postgres:18 -c listen_addresses=127.0.0.1 >/dev/null
for _ in {1..60}; do
    if docker exec "$pg" pg_isready -q -h 127.0.0.1 -U benchmarkdbuser -d hello_world; then break; fi
    sleep .5
done
docker exec "$pg" pg_isready -h 127.0.0.1 -U benchmarkdbuser -d hello_world
export POSTGRES_URL="postgres://benchmarkdbuser:${POSTGRES_PASSWORD}@127.0.0.1/hello_world"
docker exec -e POSTGRES_URL "$app" python3 -B /bench/web.py | tee "$results/web.log"
docker cp "$app:/w/results/web.csv" "$results/web.csv"
