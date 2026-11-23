"""Greengrass V2 component that archives inference results as Firehose records."""

from contextlib import closing
import logging
import os
from queue import Queue

import boto3
from botocore.config import Config
from awsiot.greengrasscoreipc.clientv2 import GreengrassCoreIPCClientV2


def main():
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")
    prefix = os.environ["LAB_TOPIC_PREFIX"]
    stream = os.environ["LAB_FIREHOSE_STREAM"]
    firehose = boto3.client(
        "firehose",
        region_name=os.environ["AWS_DEFAULT_REGION"],
        config=Config(retries={"mode": "standard", "total_max_attempts": 8}),
    )
    events = Queue()
    with closing(firehose), closing(GreengrassCoreIPCClientV2()) as ipc:
        _, subscription = ipc.subscribe_to_topic(
            topic=f"{prefix}/+/result",
            on_stream_event=lambda event: events.put(event.binary_message),
            on_stream_closed=lambda: events.put(None),
        )
        logging.info("Archiving %s/+/result to %s", prefix, stream)
        with closing(subscription):
            for event in iter(events.get, None):
                response = firehose.put_record(DeliveryStreamName=stream, Record={"Data": event.message})
                logging.info("Archived %s as %s", event.context.topic, response["RecordId"])
    raise RuntimeError("Greengrass result subscription closed")


if __name__ == "__main__":
    main()
