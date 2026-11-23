"""Replay the Lab 4 CSVs over mTLS MQTT using one AWS IoT thing per vehicle."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
import csv
import json
from pathlib import Path
from queue import Empty, Queue
from uuid import uuid4

from awscrt import io, mqtt
from awsiot import greengrass_discovery, mqtt_connection_builder

TEXT_COLUMNS = {"vehicle_eclass", "vehicle_id", "vehicle_lane", "vehicle_route", "vehicle_type"}


def read_rows(path):
    with path.open(newline="", encoding="utf-8-sig") as source:
        for row in csv.DictReader(source):
            yield {key: val if key in TEXT_COLUMNS else float(val) for key, val in row.items()}


class Vehicle:
    def __init__(self, thing, row_file, config, directory, transport):
        self.name = thing
        self.rows = iter(read_rows(row_file))
        self.sequence = 0
        self.acks = Queue()
        self.topic = f"{config['prefix']}/{thing}"
        self.reply = "result" if transport == "edge" else "ack"
        ca = directory / "AmazonRootCA1.pem"
        cert = directory / f"{thing}.crt"
        key = directory / f"{thing}.key"
        host, port = config["data_endpoint"], 443
        if transport == "edge":
            tls = io.TlsContextOptions.create_client_with_mtls_from_path(str(cert), str(key))
            tls.override_default_trust_store_from_path(ca_filepath=str(ca))
            discovery = greengrass_discovery.DiscoveryClient(
                io.ClientBootstrap.get_or_create_static_default(),
                io.SocketOptions(),
                io.ClientTlsContext(tls),
                config["region"],
            )
            found = discovery.discover(thing).result(20)
            group, core = next(
                (group, core) for group in found.gg_groups for core in group.cores
                if core.thing_arn.endswith(f":thing/{config['core_thing']}")
            )
            address = next(address for address in core.connectivity if address.id == "lab4-local")
            ca = directory / f"{thing}-broker-ca.pem"
            ca.write_text("\n".join(group.certificate_authorities))
            host, port = address.host_address, address.port

        self.connection = mqtt_connection_builder.mtls_from_path(
            endpoint=host, port=port, cert_filepath=str(cert), pri_key_filepath=str(key),
            ca_filepath=str(ca), client_id=thing, clean_session=True, keep_alive_secs=30,
        )

    @contextmanager
    def connected(self):
        self.connection.connect().result(20)
        with ExitStack() as stack:
            stack.callback(lambda: self.connection.disconnect().result(15))
            future, _ = self.connection.subscribe(
                topic=f"{self.topic}/{self.reply}",
                qos=mqtt.QoS.AT_LEAST_ONCE,
                callback=lambda topic, payload, **_: self.acks.put(json.loads(payload)),
            )
            future.result(15)
            yield self

    def send(self, run_id):
        row = next(self.rows, None)
        if row is None:
            return None
        sequence = self.sequence
        self.sequence += 1
        record = {"device_id": self.name, "run_id": run_id, "sequence": sequence, "data": row}
        future, _ = self.connection.publish(
            topic=f"{self.topic}/telemetry", payload=json.dumps(record, allow_nan=False),
            qos=mqtt.QoS.AT_LEAST_ONCE,
        )
        future.result(15)
        try:
            while True:
                reply = self.acks.get(timeout=20)
                if reply["run_id"] == run_id and reply["sequence"] == sequence:
                    if reply["device_id"] != self.name:
                        raise RuntimeError("Received a different vehicle's response")
                    return reply
        except Empty as exc:
            raise RuntimeError(f"No {self.reply} received for {self.name} sample {sequence}") from exc


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path, default=Path("/opt/lab4/runtime.json"))
    parser.add_argument("--credentials", type=Path, default=Path("/opt/lab4/client-credentials"))
    parser.add_argument("--data", type=Path, default=Path("/opt/lab4/vehicles"))
    parser.add_argument("--transport", choices=("edge", "cloud"), default="edge")
    parser.add_argument("--count", type=int, help="Send this many rows per vehicle and exit")
    args = parser.parse_args()
    if args.count is not None and args.count < 1:
        parser.error("--count must be positive")
    config = json.loads(args.config.read_text())
    run_id = uuid4().hex
    print(f"Run {run_id} over {args.transport} MQTT", flush=True)
    with ExitStack() as stack:
        vehicles = [
            stack.enter_context(Vehicle(
                device, args.data / f"vehicle{index}.csv", config, args.credentials, args.transport,
            ).connected())
            for index, device in enumerate(config["clients"])
        ]
        workers = stack.enter_context(ThreadPoolExecutor(max_workers=len(vehicles)))
        sent = 0
        while args.count is None or sent < args.count:
            if args.count is None:
                command = input("Enter s to send one sample per vehicle, or d to disconnect. ").strip().lower()
                if command == "d":
                    break
                if command != "s":
                    continue
            replies = list(workers.map(lambda vehicle: vehicle.send(run_id), vehicles))
            if all(reply is None for reply in replies):
                break
            for reply in (reply for reply in replies if reply is not None):
                print(json.dumps(reply), flush=True)
            sent += 1


if __name__ == "__main__":
    main()
