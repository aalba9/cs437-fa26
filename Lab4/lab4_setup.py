"""Provision the Lab 4 certificates and Greengrass components for aalba9-lab4."""

import argparse
from contextlib import suppress
from hashlib import sha256
import json
from pathlib import Path
import shlex
import subprocess
from time import monotonic, sleep

import boto3
from botocore.config import Config
from botocore.exceptions import ClientError


STACK = "aalba9-lab4"
REGION = "us-east-2"
PREFIX = "aalba9/lab4"
GROUP = f"{STACK}-vehicles"
CORE = f"{STACK}-core"
ALIAS = f"{STACK}-token"
CLIENTS = [f"{STACK}-vehicle-{index}" for index in range(5)]
AUTH = "aws.greengrass.clientdevices.Auth"
BROKER = "aws.greengrass.clientdevices.mqtt.Moquette"
BRIDGE = "aws.greengrass.clientdevices.mqtt.Bridge"
EMISSION = "com.aalba9.lab4.Emission"
ARCHIVE = "com.aalba9.lab4.Firehose"
ROOT = Path(__file__).resolve().parent


def retry_until(check, detail, timeout=180, interval=5):
    end = monotonic() + timeout
    while monotonic() < end:
        value = check()
        if value is not None:
            return value
        sleep(interval)
    raise TimeoutError(detail)


def assume_iot_permissions(action, resource):
    return {"Effect": "Allow", "Action": action, "Resource": resource}


def public_key(pem, form):
    return subprocess.run(
        ["openssl", form, "-noout", "-pubkey"], input=pem, text=True,
        check=True, capture_output=True,
    ).stdout


class Lab:
    def __init__(self):
        session = boto3.Session(region_name=REGION)
        config = Config(connect_timeout=5, read_timeout=20, retries={"mode": "standard", "total_max_attempts": 4})
        self.cfn = session.client("cloudformation", config=config)
        self.iot = session.client("iot", config=config)
        self.gg = session.client("greengrassv2", config=config)
        self.s3 = session.client("s3", config=config)
        self.ssm = session.client("ssm", config=config)
        ec2 = session.client("ec2", config=config)
        identity = session.client("sts", config=config).get_caller_identity()
        self.account = identity["Account"]
        stack = self.cfn.describe_stacks(StackName=STACK)["Stacks"][0]
        outputs = {item["OutputKey"]: item["OutputValue"] for item in stack.get("Outputs", [])}
        self.bucket = outputs["Bucket"]
        self.instance = outputs["InstanceId"]
        self.stream = outputs["FirehoseStream"]
        self.role = outputs["TokenRoleArn"]
        self.service_role = outputs["GreengrassServiceRoleArn"]
        self.iot_arn = f"arn:aws:iot:{REGION}:{self.account}"
        reservation = ec2.describe_instances(InstanceIds=[self.instance])["Reservations"][0]
        self.private_ip = reservation["Instances"][0]["PrivateIpAddress"]

    def host_command(self, args, description, timeout=480):
        command = self.ssm.send_command(
            InstanceIds=[self.instance], DocumentName="AWS-RunShellScript", Comment=description,
            Parameters={"commands": [shlex.join(args)], "executionTimeout": [str(timeout)]},
        )["Command"]["CommandId"]
        print(f"{description} · {command}", flush=True)
        return self.host_result(command, timeout + 60)

    def host_result(self, command, timeout=540):
        def check():
            with suppress(self.ssm.exceptions.InvocationDoesNotExist):
                record = self.ssm.get_command_invocation(CommandId=command, InstanceId=self.instance)
                status = record["Status"]
                if status not in {"Pending", "InProgress", "Delayed", "Cancelling"}:
                    if status != "Success":
                        raise RuntimeError(f"Host command {status}: {record['StandardErrorContent'][-5000:]}")
                    return record["StandardOutputContent"].strip()

        return retry_until(check, f"Timed out waiting for SSM command {command}", timeout)

    def prepare_host(self):
        files = {
            "host/lab4-host.sh": ROOT / "lab4-host.sh",
            "host/lab4_emulator_client.py": ROOT / "lab4_emulator_client.py",
        }
        files.update({f"vehicles/vehicle{i}.csv": ROOT / f"data/vehicle{i}.csv" for i in range(5)})
        for key, filename in files.items():
            self.s3.upload_file(str(filename), self.bucket, f"artifacts/{key}")

        def online():
            records = self.ssm.describe_instance_information(
                Filters=[{"Key": "InstanceIds", "Values": [self.instance]}],
            )["InstanceInformationList"]
            return True if any(record["PingStatus"] == "Online" for record in records) else None

        retry_until(online, "The core host did not register with Systems Manager")
        script = (
            f"aws s3 cp --only-show-errors s3://{self.bucket}/artifacts/host/lab4-host.sh /tmp/lab4-host.sh"
            f" && bash /tmp/lab4-host.sh prepare {self.bucket} {CORE} {' '.join(CLIENTS)}"
        )
        return self.host_command(["bash", "-c", script], "Prepare EC2 and generate private keys on the host")

    def configure_role_alias(self):
        try:
            current = self.iot.describe_role_alias(roleAlias=ALIAS)["roleAliasDescription"]
        except self.iot.exceptions.ResourceNotFoundException:
            self.iot.create_role_alias(roleAlias=ALIAS, roleArn=self.role, credentialDurationSeconds=3600)
        else:
            if current["roleArn"] != self.role:
                raise RuntimeError(f"IoT role alias {ALIAS} is owned by another IAM role")
        try:
            role = self.gg.get_service_role_for_account().get("roleArn")
        except ClientError as exc:
            if exc.response["ResponseMetadata"]["HTTPStatusCode"] != 404:
                raise
            role = None
        if not role:
            self.gg.associate_service_role_to_account(roleArn=self.service_role)

    def core_policy(self):
        arn = self.iot_arn
        return [
            assume_iot_permissions("iot:Connect", f"{arn}:client/{CORE}*"),
            assume_iot_permissions(["iot:Publish", "iot:Receive"], [
                f"{arn}:topic/$aws/things/{CORE}/jobs/*",
                f"{arn}:topic/$aws/things/{CORE}/shadow/*",
                f"{arn}:topic/$aws/things/{CORE}-gci/shadow/*",
                f"{arn}:topic/$aws/things/{CORE}/greengrassv2/health/json",
                f"{arn}:topic/{PREFIX}/*/telemetry",
            ]),
            assume_iot_permissions("iot:Subscribe", [
                f"{arn}:topicfilter/$aws/things/{CORE}/jobs/*",
                f"{arn}:topicfilter/$aws/things/{CORE}/shadow/*",
                f"{arn}:topicfilter/$aws/things/{CORE}-gci/shadow/*",
            ]),
            assume_iot_permissions("iot:AssumeRoleWithCertificate", f"{arn}:rolealias/{ALIAS}"),
            assume_iot_permissions([
                "greengrass:GetComponentVersionArtifact", "greengrass:ResolveComponentCandidates",
                "greengrass:GetDeploymentConfiguration", "greengrass:ListThingGroupsForCoreDevice",
                "greengrass:PutCertificateAuthorities", "greengrass:VerifyClientDeviceIdentity",
            ], "*"),
            assume_iot_permissions("greengrass:GetConnectivityInfo", f"{arn}:thing/{CORE}"),
            assume_iot_permissions(
                "greengrass:VerifyClientDeviceIoTCertificateAssociation",
                [f"{arn}:thing/{client}" for client in CLIENTS],
            ),
        ]

    def client_policy(self, client):
        arn = self.iot_arn
        topic = f"{PREFIX}/{client}"
        return [
            assume_iot_permissions("iot:Connect", f"{arn}:client/{client}"),
            assume_iot_permissions("iot:Publish", f"{arn}:topic/{topic}/telemetry"),
            assume_iot_permissions("iot:Subscribe", f"{arn}:topicfilter/{topic}/ack"),
            assume_iot_permissions("iot:Receive", f"{arn}:topic/{topic}/ack"),
            assume_iot_permissions("greengrass:Discover", f"{arn}:thing/{client}"),
        ]

    def register_device(self, name, csr, statements):
        self.iot.create_thing(thingName=name, attributePayload={"attributes": {"project": STACK}})
        name_policy = f"{name}-access"
        document = {"Version": "2012-10-17", "Statement": statements}
        try:
            self.iot.create_policy(policyName=name_policy, policyDocument=json.dumps(document))
        except self.iot.exceptions.ResourceAlreadyExistsException:
            current = self.iot.get_policy(policyName=name_policy)["policyDocument"]
            if json.loads(current) != document:
                self.iot.create_policy_version(
                    policyName=name_policy, policyDocument=json.dumps(document), setAsDefault=True,
                )
        key = public_key(csr, "req")
        certs = self.iot.get_paginator("list_thing_principals").paginate(thingName=name)
        for arn in certs.search("principals[]"):
            if ":cert/" not in arn:
                continue
            cert = self.iot.describe_certificate(certificateId=arn.split("/")[-1])["certificateDescription"]
            if public_key(cert["certificatePem"], "x509") == key:
                if cert["status"] != "ACTIVE":
                    self.iot.update_certificate(certificateId=cert["certificateId"], newStatus="ACTIVE")
                pem = cert["certificatePem"]
                break
        else:
            cert = self.iot.create_certificate_from_csr(certificateSigningRequest=csr, setAsActive=True)
            arn, pem = cert["certificateArn"], cert["certificatePem"]
            self.iot.attach_thing_principal(thingName=name, principal=arn, thingPrincipalType="EXCLUSIVE_THING")
        self.iot.attach_policy(policyName=name_policy, target=arn)
        return pem

    def configure_devices(self, csrs):
        self.configure_role_alias()
        self.iot.create_thing_group(thingGroupName=GROUP)
        certs = {CORE: self.register_device(CORE, csrs[CORE], self.core_policy())}
        for client in CLIENTS:
            certs[client] = self.register_device(client, csrs[client], self.client_policy(client))
            self.iot.add_thing_to_thing_group(thingGroupName=GROUP, thingName=client)
        response = self.gg.batch_associate_client_device_with_core_device(
            coreDeviceThingName=CORE, entries=[{"thingName": client} for client in CLIENTS],
        )
        if response.get("errorEntries"):
            raise RuntimeError(f"Client association failed: {response['errorEntries']}")
        self.gg.update_connectivity_info(
            thingName=CORE, connectivityInfo=[{"id": "lab4-local", "hostAddress": self.private_ip, "portNumber": 8883}],
        )
        runtime = {
            "region": REGION, "prefix": PREFIX, "core_thing": CORE, "clients": CLIENTS, "role_alias": ALIAS,
            "data_endpoint": self.iot.describe_endpoint(endpointType="iot:Data-ATS")["endpointAddress"],
            "credentials_endpoint": self.iot.describe_endpoint(endpointType="iot:CredentialProvider")["endpointAddress"],
        }
        for name, body in (("runtime", runtime), ("certificates", certs)):
            self.s3.put_object(
                Bucket=self.bucket, Key=f"artifacts/host/{name}.json",
                Body=json.dumps(body).encode(), ContentType="application/json",
            )
        print(f"Registered {len(CLIENTS)} vehicles and their Greengrass core, with per-device MQTT permissions.", flush=True)

    def component(self, name, filename, subscribe, version, publish=None):
        source = (ROOT / filename).read_bytes()
        digest = sha256(source).hexdigest()[:16]
        key = f"artifacts/components/{version}/{digest}/{filename}"
        self.s3.put_object(Bucket=self.bucket, Key=key, Body=source)
        authorization = {
            f"{name}:subscribe": {
                "operations": ["aws.greengrass#SubscribeToTopic"], "resources": [f"{PREFIX}/+/{subscribe}"],
            },
        }
        deps = {"aws.greengrass.Nucleus": {"VersionRequirement": ">=2.6.0 <3.0.0", "DependencyType": "HARD"}}
        if publish:
            authorization[f"{name}:publish"] = {
                "operations": ["aws.greengrass#PublishToTopic"], "resources": [f"{PREFIX}/*/{publish}"],
            }
        else:
            deps["aws.greengrass.TokenExchangeService"] = {"VersionRequirement": ">=2.0.0 <3.0.0", "DependencyType": "HARD"}
        recipe = {
            "RecipeFormatVersion": "2020-01-25", "ComponentName": name, "ComponentVersion": version,
            "ComponentPublisher": "aalba9", "ComponentDependencies": deps,
            "ComponentConfiguration": {"DefaultConfiguration": {"accessControl": {"aws.greengrass.ipc.pubsub": authorization}}},
            "Manifests": [{
                "Platform": {"os": "linux"},
                "Lifecycle": {
                    "Setenv": {"LAB_TOPIC_PREFIX": PREFIX, "AWS_DEFAULT_REGION": REGION, "LAB_FIREHOSE_STREAM": self.stream},
                    "Run": f"/opt/lab4/venv/bin/python -u {{artifacts:path}}/{filename}",
                },
                "Artifacts": [{"URI": f"s3://{self.bucket}/{key}"}],
            }],
        }
        arn = f"arn:aws:greengrass:{REGION}:{self.account}:components:{name}:versions:{version}"
        try:
            arn = self.gg.create_component_version(inlineRecipe=json.dumps(recipe).encode())["arn"]
        except self.gg.exceptions.ConflictException:
            live = json.loads(self.gg.get_component(arn=arn, recipeOutputFormat="JSON")["recipe"])
            if live["Manifests"][0]["Artifacts"][0]["URI"] != f"s3://{self.bucket}/{key}":
                raise RuntimeError(f"{name} {version} already exists with different code")

        def deployable():
            status = self.gg.describe_component(arn=arn)["status"]
            if status["componentState"] == "FAILED":
                raise RuntimeError(f"{name} component build failed: {status}")
            return version if status["componentState"] == "DEPLOYABLE" else None

        return retry_until(deployable, f"{name} was not marked deployable")

    def deploy(self, version):
        managed = self.gg.get_paginator("list_components").paginate(scope="PUBLIC")
        versions = {c["componentName"]: c["latestVersion"]["componentVersion"] for c in managed.search("components[]")}
        components = {name: {"componentVersion": versions[name]} for name in (AUTH, BROKER, BRIDGE)}
        definitions, policies = {}, {}
        for client in CLIENTS:
            topic = f"{PREFIX}/{client}"
            definitions[client] = {"selectionRule": f"thingName: {client}", "policyName": client}
            policies[client] = {
                "Connect": {"operations": ["mqtt:connect"], "resources": ["*"]},
                "PublishTelemetry": {"operations": ["mqtt:publish"], "resources": [f"mqtt:topic:{topic}/telemetry"]},
                "SubscribeResult": {"operations": ["mqtt:subscribe"], "resources": [f"mqtt:topicfilter:{topic}/result"]},
            }
        components[AUTH]["configurationUpdate"] = {"merge": json.dumps({
            "deviceGroups": {"formatVersion": "2021-03-05", "definitions": definitions, "policies": policies},
        })}
        bridge = {
            "TelemetryToComponents": {"topic": f"{PREFIX}/+/telemetry", "source": "LocalMqtt", "target": "Pubsub"},
            "TelemetryToCloud": {"topic": f"{PREFIX}/+/telemetry", "source": "LocalMqtt", "target": "IotCore"},
            "ResultsToVehicles": {"topic": f"{PREFIX}/+/result", "source": "Pubsub", "target": "LocalMqtt"},
        }
        components[BRIDGE]["configurationUpdate"] = {"merge": json.dumps({"mqttTopicMapping": bridge})}
        components[EMISSION] = {"componentVersion": self.component(
            EMISSION, "process_emission.py", "telemetry", version, publish="result",
        )}
        components[ARCHIVE] = {"componentVersion": self.component(
            ARCHIVE, "publish_firehose.py", "result", version,
        )}
        result = self.gg.create_deployment(
            targetArn=f"{self.iot_arn}:thing/{CORE}", deploymentName=f"{STACK}-{version}", components=components,
            deploymentPolicies={"failureHandlingPolicy": "ROLLBACK",
                "componentUpdatePolicy": {"timeoutInSeconds": 60, "action": "SKIP_NOTIFY_COMPONENTS"}},
        )
        deployment = result["deploymentId"]
        print(f"Started Greengrass deployment {deployment} ({version}).", flush=True)
        self.wait_deployment(deployment)

    def wait_deployment(self, deployment):
        def ready():
            with suppress(self.gg.exceptions.ResourceNotFoundException):
                response = self.gg.list_effective_deployments(coreDeviceThingName=CORE)
                entry = next((item for item in response.get("effectiveDeployments", [])
                              if item["deploymentId"] == deployment), {})
                status = entry.get("coreDeviceExecutionStatus")
                if status in {"FAILED", "CANCELED", "REJECTED", "TIMED_OUT"}:
                    raise RuntimeError(f"Greengrass deployment {status}: {entry.get('statusDetails', {})}")
                return True if status in {"SUCCEEDED", "COMPLETED"} else None

        retry_until(ready, "The core did not complete deployment", timeout=300, interval=10)
        print("Greengrass deployment succeeded on the core.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prepare-command", help="Reuse a completed host preparation command")
    parser.add_argument("--version", default="1.0.1", help="Greengrass component release version")
    parser.add_argument("--deploy-only", action="store_true", help="Publish an updated deployment to the configured core")
    parser.add_argument("--deployment", help="Wait for an existing deployment without changing it")
    parser.add_argument("--smoke", action="store_true", help="Run the cloud and edge MQTT checkpoints")
    args = parser.parse_args()
    lab = Lab()
    if not (args.deploy_only or args.deployment):
        prepared = lab.host_result(args.prepare_command) if args.prepare_command else lab.prepare_host()
        lab.configure_devices(json.loads(prepared))
        print(lab.host_command(
            ["bash", "/tmp/lab4-host.sh", "start", lab.bucket], "Install and start Greengrass V2",
        ), flush=True)
    if args.deployment:
        lab.wait_deployment(args.deployment)
    else:
        lab.deploy(args.version)
    if args.smoke:
        for transport, count in (("cloud", "1"), ("edge", "25")):
            output = lab.host_command([
                "sudo", "-u", "lab4", "/opt/lab4/venv/bin/python", "/opt/lab4/lab4_emulator_client.py",
                "--transport", transport, "--count", count,
            ], f"Verify {transport} MQTT with all course vehicle inputs")
            lines = output.splitlines()
            print(lines[0], flush=True)
            print(f"Sample response: {lines[1]}", flush=True)


if __name__ == "__main__":
    main()
