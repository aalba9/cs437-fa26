#!/usr/bin/env bash
set -euo pipefail

action=$1
bucket=$2
shift 2
home_dir=/opt/lab4
core_dir=/greengrass/v2
client_dir=$home_dir/client-credentials

case "$action" in
  prepare)
    core_name=$1
    shift
    dnf install -y java-17-amazon-corretto-headless python3.12 python3.12-pip unzip >&2
    if ! id lab4 >/dev/null 2>&1; then
      useradd --system --no-create-home lab4
    fi
    install -d -m 0755 "$home_dir" "$home_dir/vehicles"
    install -d -m 0700 "$core_dir"
    install -d -m 0700 -o lab4 -g lab4 "$client_dir"

    if [ ! -x "$home_dir/venv/bin/python" ]; then
      python3.12 -m venv "$home_dir/venv"
    fi
    "$home_dir/venv/bin/python" -m pip install --disable-pip-version-check --no-cache-dir \
      awsiotsdk==1.31.0 boto3==1.44.9 >&2
    curl --fail --silent --show-error --location https://www.amazontrust.com/repository/AmazonRootCA1.pem \
      -o "$core_dir/AmazonRootCA1.pem"
    install -o lab4 -g lab4 -m 0644 "$core_dir/AmazonRootCA1.pem" "$client_dir/AmazonRootCA1.pem"

    for index in 0 1 2 3 4; do
      aws s3 cp --only-show-errors "s3://$bucket/artifacts/vehicles/vehicle$index.csv" \
        "$home_dir/vehicles/vehicle$index.csv"
    done
    aws s3 cp --only-show-errors "s3://$bucket/artifacts/host/lab4_emulator_client.py" "$home_dir/lab4_emulator_client.py"

    umask 077
    if [ ! -s "$core_dir/core.key" ]; then
      openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$core_dir/core.key" 2>/dev/null
    fi
    openssl req -new -key "$core_dir/core.key" -subj "/CN=$core_name" -out "$core_dir/core.csr"
    for client in "$@"; do
      if [ ! -s "$client_dir/$client.key" ]; then
        openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$client_dir/$client.key" 2>/dev/null
        chown lab4:lab4 "$client_dir/$client.key"
      fi
      openssl req -new -key "$client_dir/$client.key" -subj "/CN=$client" -out "$client_dir/$client.csr"
    done
    python3.12 - "$core_name" "$@" <<'PY'
import json
from pathlib import Path
import sys

core, *clients = sys.argv[1:]
requests = {core: Path("/greengrass/v2/core.csr").read_text()}
for client in clients:
    requests[client] = Path(f"/opt/lab4/client-credentials/{client}.csr").read_text()
print(json.dumps(requests))
PY
    ;;
  start|reconfigure)
    runtime_dir=$(mktemp -d)
    trap 'rm -rf "$runtime_dir"' EXIT
    aws s3 cp --only-show-errors "s3://$bucket/artifacts/host/runtime.json" "$runtime_dir/runtime.json"
    aws s3 cp --only-show-errors "s3://$bucket/artifacts/host/certificates.json" "$runtime_dir/certificates.json"
    python3.12 - "$runtime_dir" <<'PY'
import json
from pathlib import Path
import sys

temp = Path(sys.argv[1])
runtime = json.loads((temp / "runtime.json").read_text())
certs = json.loads((temp / "certificates.json").read_text())
root = Path("/greengrass/v2")
(root / "core.crt").write_text(certs[runtime["core_thing"]])
for client in runtime["clients"]:
    (temp / f"{client}.crt").write_text(certs[client])
config = {
    "system": {
        "certificateFilePath": str(root / "core.crt"),
        "privateKeyPath": str(root / "core.key"),
        "rootCaPath": str(root / "AmazonRootCA1.pem"),
        "rootpath": str(root),
        "thingName": runtime["core_thing"],
    },
    "services": {
        "aws.greengrass.Nucleus": {
            "componentType": "NUCLEUS",
            "configuration": {
                "awsRegion": runtime["region"],
                "iotRoleAlias": runtime["role_alias"],
                "iotDataEndpoint": runtime["data_endpoint"],
                "iotCredEndpoint": runtime["credentials_endpoint"],
                "mqtt": {"port": 443},
                "greengrassDataPlanePort": 443,
                "telemetry": {"enabled": False},
                "jvmOptions": "-Xmx384m",
            },
        },
    },
}
(temp / "config.yaml").write_text(json.dumps(config, indent=2))
PY
    install -m 0644 "$runtime_dir/runtime.json" "$home_dir/runtime.json"
    for certificate in "$runtime_dir"/*.crt; do
      install -o lab4 -g lab4 -m 0644 "$certificate" "$client_dir/"
    done
    if [ "$action" = reconfigure ] || [ ! -f /etc/systemd/system/greengrass.service ]; then
      curl --fail --silent --show-error --location \
        https://d2s8p88vqu9w66.cloudfront.net/releases/greengrass-nucleus-latest.zip \
        -o "$runtime_dir/greengrass.zip"
      unzip -q "$runtime_dir/greengrass.zip" -d "$runtime_dir/installer"
      if [ "$action" = reconfigure ]; then
        systemctl stop greengrass
        mv "$core_dir/config" "/greengrass/lab4-config-$(date +%s)"
      fi
      java -Droot="$core_dir" -Dlog.store=FILE -jar "$runtime_dir/installer/lib/Greengrass.jar" \
        --init-config "$runtime_dir/config.yaml" --component-default-user ggc_user:ggc_group \
        --setup-system-service true --start true
    else
      systemctl restart greengrass
    fi
    systemctl is-active greengrass
    ;;
  *)
    printf 'Unknown host setup action %s\n' "$action" >&2
    exit 2
    ;;
esac
