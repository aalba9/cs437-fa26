"""Greengrass V2 component that returns a running CO₂ maximum per vehicle and run."""

from contextlib import closing
import json
import logging
import math
import os
from queue import Queue
import sqlite3

from awsiot.greengrasscoreipc.clientv2 import GreengrassCoreIPCClientV2
from awsiot.greengrasscoreipc.model import BinaryMessage, PublishMessage


def calculate_result(db, topic, payload):
    message = json.loads(payload)
    if not isinstance(message, dict):
        raise ValueError("Expected a telemetry object")
    device = topic.split("/")[-2]
    if message.get("device_id") != device:
        raise ValueError("Vehicle identity does not match its topic")
    run_id = message["run_id"]
    sequence = message["sequence"]
    co2 = float(message["data"]["vehicle_CO2"])
    if not isinstance(run_id, str) or not run_id or type(sequence) is not int:
        raise ValueError("Invalid run ID or sample number")
    if not math.isfinite(co2) or co2 < 0:
        raise ValueError("Invalid CO₂ reading")
    with db:
        maximum, = db.execute(
            """INSERT INTO maxima (run_id, device_id, max_co2) VALUES (?, ?, ?)
               ON CONFLICT (run_id, device_id) DO UPDATE
               SET max_co2 = max(maxima.max_co2, excluded.max_co2)
               RETURNING max_co2""",
            (run_id, device, co2),
        ).fetchone()
    return {
        "device_id": device,
        "run_id": run_id,
        "sequence": sequence,
        "data": message["data"],
        "max_co2": maximum,
    }


def main():
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")
    prefix = os.environ["LAB_TOPIC_PREFIX"]
    events = Queue()
    with closing(sqlite3.connect("vehicle_maxima.sqlite3")) as db, closing(GreengrassCoreIPCClientV2()) as ipc:
        db.execute(
            """CREATE TABLE IF NOT EXISTS maxima (
               run_id TEXT, device_id TEXT, max_co2 REAL NOT NULL,
               PRIMARY KEY (run_id, device_id)
            )"""
        )
        _, subscription = ipc.subscribe_to_topic(
            topic=f"{prefix}/+/telemetry",
            on_stream_event=lambda event: events.put(event.binary_message),
            on_stream_closed=lambda: events.put(None),
        )
        logging.info("Listening on %s/+/telemetry", prefix)
        with closing(subscription):
            for event in iter(events.get, None):
                topic = event.context.topic
                try:
                    result = calculate_result(db, topic, event.message)
                except (IndexError, KeyError, TypeError, ValueError) as exc:
                    logging.warning("Invalid telemetry on %s: %s", topic, exc)
                    continue
                result_topic = f"{prefix}/{result['device_id']}/result"
                payload = PublishMessage(binary_message=BinaryMessage(message=json.dumps(result).encode()))
                ipc.publish_to_topic(topic=result_topic, publish_message=payload)
                logging.info("%s sample %d max CO2 = %.2f", result["device_id"], result["sequence"], result["max_co2"])
    raise RuntimeError("Greengrass telemetry subscription closed")


if __name__ == "__main__":
    main()
