#!/usr/bin/env bash
set -euo pipefail
project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
destination="$project/out/credentials"
if [[ -e "$destination" ]]; then
  echo "Credentials already exist at $destination; refusing to overwrite them." >&2
  exit 1
fi
umask 077
mkdir -p "$destination" "$project/out/deployment/central" "$project/out/deployment/edge"
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
  -keyout "$destination/key.pem" -out "$destination/cert.pem" -days 7 \
  -subj '/CN=localhost' -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1'
openssl rand -hex 32 > "$destination/reader.token"
openssl rand -hex 32 > "$destination/writer.token"
echo "Created seven-day LOCAL DEMO credentials. Do not use these as production PKI."
echo "Run Compose with RBC_UID=$(id -u) RBC_GID=$(id -g). Never commit out/credentials."
