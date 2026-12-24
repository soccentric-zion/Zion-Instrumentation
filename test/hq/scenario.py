"""One device and the real gateway. Run by run.sh inside the backend image."""

import asyncio
import contextlib
import hashlib
import os
import random
import signal
import subprocess
import sys
import time
import uuid
from datetime import timedelta

import boto3
import grpc
from app.config import get_settings
from app.db.base import get_session_factory
from app.models.backup import Backup
from app.models.config_push import ConfigPush
from app.models.device import Device
from app.models.device_credential import DeviceCredential
from app.models.device_report import DeviceEvent, DeviceHealth, DeviceUpdateProgress
from app.models.enums import CommandKind, CommandStatus, ConfigPushStatus
from app.models.frame_receipt import FrameReceipt
from app.models.pending_command import PendingCommand
from app.models.telemetry import TelemetrySample
from app.services.commands import queue_command
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.hazmat.primitives.serialization import load_pem_private_key
from google.protobuf import descriptor_pb2, descriptor_pool, message_factory
from sqlalchemy import delete, func, select
from tests.factories import make_pending_device_with_pairing_token, make_tenant
from zionhq import agent_pb2 as pb

DEVICE = "/device"
HQ = "hq:50051"
CA = open("/tls/ca.crt").read()
failures = 0


def check(what: str, ok, detail="") -> bool:
    global failures
    print(f"{'ok   ' if ok else 'FAIL '} {what}" + ("" if ok else f"  {detail}"), flush=True)
    failures += not ok
    return bool(ok)


async def until(probe, seconds: float = 30):
    """The first true value of probe(), or the last one when time is up."""
    end = time.monotonic() + seconds
    while True:
        value = probe()
        if asyncio.iscoroutine(value):
            value = await value
        if value or time.monotonic() > end:
            return value
        await asyncio.sleep(0.1)


class Ui:
    """The device's ConfigurationApi, as Zion-Configuration uses it."""

    def __init__(self) -> None:
        files = descriptor_pb2.FileDescriptorSet.FromString(open("/hq/istate.desc", "rb").read())
        pool = descriptor_pool.DescriptorPool()
        for f in files.file:
            pool.Add(f)
        self.service = pool.FindServiceByName("instr.istate.ConfigurationApi")
        self.channel = grpc.insecure_channel(f"unix:{DEVICE}/run/instrumentation/configuration.sock")

    def call(self, method: str, timeout: float = 60, **fields):
        m = self.service.methods_by_name[method]
        request = message_factory.GetMessageClass(m.input_type)(**fields)
        reply = message_factory.GetMessageClass(m.output_type)
        return self.channel.unary_unary(
            f"/{self.service.full_name}/{method}",
            request_serializer=lambda x: x.SerializeToString(),
            response_deserializer=reply.FromString,
        )(request, timeout=timeout, wait_for_ready=True)

    def link(self):
        while True:  # istate may just have been killed
            with contextlib.suppress(grpc.RpcError):
                return self.call("GetHqLink", 5)
            time.sleep(0.2)

    def config(self, daemon: str) -> str:
        return str(self.call("GetConfig", daemon=daemon))


class Gateway:
    process = None

    def start(self) -> None:
        self.process = subprocess.Popen([sys.executable, "-m", "gateway.server"], cwd="/app/agent-gateway", stdout=log, stderr=log)

    def kill(self) -> None:
        self.process.kill()
        self.process.wait()


def kill_istate() -> bool:
    for pid in filter(str.isdigit, os.listdir("/proc")):
        with contextlib.suppress(OSError):
            if open(f"/proc/{pid}/comm").read().strip() == "istate":
                os.kill(int(pid), signal.SIGKILL)
                return True
    return False


async def scalar(query):
    async with get_session_factory()() as s:
        return (await s.execute(query)).scalars().first()


async def rows(query):
    async with get_session_factory()() as s:
        return (await s.execute(query)).scalars().all()


async def add(row):
    async with get_session_factory()() as s:
        s.add(row)
        await s.commit()
        await s.refresh(row)
    return row


async def command(kind: CommandKind, seconds: float = 60, ref=None, valid_for=timedelta(hours=1), **payload) -> PendingCommand:
    async with get_session_factory()() as s:
        # HQ's own code makes the row, so its id is what a device really gets.
        device = await s.get(Device, device_id)
        command_id = queue_command(s, device, kind, ref=ref, payload=payload, valid_for=valid_for)
        await s.commit()
    row = await scalar(select(PendingCommand).where(PendingCommand.command_id == command_id))
    done = (CommandStatus.succeeded, CommandStatus.failed)
    query = select(PendingCommand).where(PendingCommand.id == row.id)
    return await until(lambda: _if(query, lambda c: c.status in done), seconds) or await scalar(query)


async def _if(query, test):
    row = await scalar(query)
    return row if row is not None and test(row) else None


async def push(revision: int, docs: dict, key: Ed25519PrivateKey) -> ConfigPush:
    payload = pb.ConfigPayload(device_id=str(device_id), revision=revision, daemon_yaml=docs).SerializeToString()
    row = await add(ConfigPush(device_id=device_id, revision=revision, payload=payload, signature=key.sign(payload)))
    query = select(ConfigPush).where(ConfigPush.id == row.id)
    return await until(lambda: _if(query, lambda p: p.reported_at), 60) or await scalar(query)


async def scenario() -> None:
    global device_id
    ui = Ui()
    gateway = Gateway()
    s3 = boto3.client(
        "s3", endpoint_url=get_settings().s3_endpoint_url, region_name="us-east-1",
        aws_access_key_id="zionhq", aws_secret_access_key=get_settings().s3_secret_key,
    )
    bucket = get_settings().s3_bucket

    def bucket_ready() -> bool:
        with contextlib.suppress(Exception):
            s3.create_bucket(Bucket=bucket)
            return True
        return False

    check("storage is up", await until(bucket_ready, 60))
    migrated = await until(lambda: subprocess.run([sys.executable, "-m", "alembic", "upgrade", "head"], stdout=log, stderr=log).returncode == 0, 60)
    check("database is migrated", migrated)
    async with get_session_factory()() as s:
        tenant = await make_tenant(s)
        device, token = await make_pending_device_with_pairing_token(s, tenant)
        device_id = device.id
        device.name = "device-under-test"  # the factory uses one name for all
        await s.commit()
        _, expired = await make_pending_device_with_pairing_token(s, tenant, expired=True)
    this_device = select(Device).where(Device.id == device_id)

    print("-- pairing")
    pair = lambda t, ca=CA: ui.call("PairHq", endpoint=HQ, pairing_token=t, ca_pem=ca, actor="test")  # noqa: E731
    check("a new device is unpaired", ui.link().state == "unpaired")
    check("no gateway: unreachable", (r := pair(token)).error_code == "unreachable", r)
    gateway.start()
    await until(lambda: pair("nonsense").error_code != "unreachable", 30)
    check("the gateway's certificate is verified", (r := pair(token, "")).error_code == "tls", r)
    check("unknown token", (r := pair("nonsense")).error_code == "token-invalid", r)
    check("expired token", (r := pair(expired)).error_code == "token-expired", r)
    check("good token", (r := pair(token)).ok and r.device_id == str(device_id), r)
    check("second pairing is refused", (r := pair(token)).error_code == "already-paired", r)
    check("online", await until(lambda: ui.link().state == "online"), ui.link())
    d = await until(lambda: _if(this_device, lambda x: x.identity_at))
    check("HQ knows the identity", d and d.os_version == "1.0.0" and d.serial and d.boot_id, d and (d.os_version, d.serial))

    print("-- reports")
    check("telemetry of the daemons arrives", await until(lambda: scalar(select(TelemetrySample).where(TelemetrySample.device_id == device_id)), 90))
    check("health arrives", await until(lambda: scalar(select(DeviceHealth).where(DeviceHealth.device_id == device_id)), 90))

    print("-- istate and the gateway are killed while events flow")
    marks, uncertain = [], set()
    stop = asyncio.Event()

    async def killer() -> None:
        while not stop.is_set():
            await asyncio.sleep(random.uniform(0.5, 2))
            if random.random() < 0.6:
                kills["istate"] += kill_istate()
            else:
                gateway.kill()
                await asyncio.sleep(random.uniform(0, 1))
                gateway.start()
                kills["gateway"] += 1

    kills = {"istate": 0, "gateway": 0}
    task = asyncio.create_task(killer())
    start = time.monotonic()
    enough = lambda: len(marks) > 100 and min(kills.values()) >= 3  # noqa: E731
    n = 0
    # At least 45 s, longer on a slow machine.
    while (spent := time.monotonic() - start) < 45 or (spent < 300 and not enough()):
        n += 1
        mark = f"mark-{n}"
        try:
            r = await asyncio.to_thread(ui.call, "SetConfig", 10, daemon="ota", yaml=f"min_version: 0.0.{n}\n", actor=mark)
            (marks.append if r.ok else uncertain.add)(mark)
        except grpc.RpcError:
            uncertain.add(mark)  # killed during the call: stored or not
        await asyncio.sleep(0.01)
    stop.set()
    await task
    print(f"     {len(marks)} events acknowledged, {len(uncertain)} uncertain, killed {kills}")
    check("enough of everything happened", enough())
    check("the spool empties", await until(lambda: ui.link().state == "online" and ui.link().spool_pending == 0, 90), ui.link())
    seen: dict[str, int] = {}
    for actor in await rows(select(DeviceEvent.actor).where(DeviceEvent.device_id == device_id, DeviceEvent.actor.like("mark-%"))):
        seen[actor] = seen.get(actor, 0) + 1
    lost = [m for m in marks if m not in seen]
    check("nothing is lost", not lost, lost[:10])
    check("nothing is stored twice", max(seen.values(), default=0) == 1, [m for m, c in seen.items() if c > 1][:10])
    refused = await rows(select(FrameReceipt.reject_reason).where(FrameReceipt.device_id == device_id, FrameReceipt.reject_reason.is_not(None)))
    check("HQ could store every frame", not refused, refused[:5])

    print("-- configuration")
    signing_key = load_pem_private_key(open("/hq/signing.key", "rb").read(), None)
    p = await push(1, {"monitord": "log_level: DEBUG\n"}, signing_key)
    check("a push is applied", p.status == ConfigPushStatus.applied and "DEBUG" in ui.config("monitord"), (p.status, p.error))
    p = await push(2, {"monitord": "log_level: ERROR\n"}, Ed25519PrivateKey.generate())
    check("another key is refused", p.status == ConfigPushStatus.rejected and "DEBUG" in ui.config("monitord"), (p.status, p.error))
    p = await push(3, {"monitord": "log_level: WARNING\n", "telemetry": "interval: -5\n"}, signing_key)
    check("one bad document refuses the push", p.status == ConfigPushStatus.rejected and "DEBUG" in ui.config("monitord"), (p.status, p.error))
    ui.call("SetConfig", daemon="ota", yaml="min_version: 0.1.0\n", actor="operator", origin=LOCAL(ui))
    p = await push(4, {"ota": "min_version: 9.0.0\nlog_level: DEBUG\n"}, signing_key)
    check("local settings stay and are named", p.status == ConfigPushStatus.partial and p.kept_local_paths == ["ota.min_version"], (p.status, p.error, p.kept_local_paths))
    check("the link shows the revision", ui.link().config_revision == 4, ui.link())

    print("-- backup and restore")
    c = await command(CommandKind.take_backup_now)
    backup = await scalar(select(Backup).where(Backup.device_id == device_id))
    if check("a backup is made and uploaded", c.status == CommandStatus.succeeded and backup, (c.status, c.error)):
        body = s3.get_object(Bucket=bucket, Key=backup.storage_url)["Body"].read()
        check("it is in the storage and encrypted", len(body) > 100 and b"min_version" not in body, len(body))
        ui.call("SetConfig", daemon="monitord", yaml="log_level: ERROR\n", actor="operator", origin=LOCAL(ui))
        c = await command(CommandKind.restore, ref=str(backup.id), backup_id=str(backup.id), storage_key=backup.storage_url)
        check("it is restored", c.status == CommandStatus.succeeded and "DEBUG" in ui.config("monitord"), (c.status, c.error))

    print("-- commands")
    c = await command(CommandKind.restore, 15, ref=str(backup.id), valid_for=timedelta(seconds=-5), storage_key="backups/none")
    check("an expired command does nothing", c.status not in (CommandStatus.succeeded, CommandStatus.sent), (c.status, c.error))
    package = b"SIGNED|2.0.0|" + b"x" * 5_000_000
    s3.put_object(Bucket=bucket, Key="updates/a", Body=package)
    fields = {"artifact_id": "a", "storage_key": "updates/a", "version": "2.0.0", "rollout_id": "", "size_bytes": len(package)}
    c = await command(CommandKind.apply_update, ref=str(uuid.uuid4()), checksum_sha256="0" * 64, **fields)
    check("a wrong checksum fails", c.status == CommandStatus.failed, (c.status, c.error))
    ui.call("SetConfig", daemon="ota", yaml="bandwidth_limit_bytes_per_s: 1000000\nmin_version: 0.0.0\n", actor="operator", origin=LOCAL(ui))
    start = time.monotonic()
    row = asyncio.create_task(command(CommandKind.apply_update, 90, ref=str(uuid.uuid4()), checksum_sha256=hashlib.sha256(package).hexdigest(), **fields))
    await asyncio.sleep(2.5)
    kill_istate()  # the download continues where it was
    c = await row
    check("an update is downloaded across a crash and accepted", c.status == CommandStatus.succeeded, (c.status, c.error))
    check("at the configured speed", time.monotonic() - start > 4, time.monotonic() - start)
    phases = lambda: rows(select(DeviceUpdateProgress.phase).where(DeviceUpdateProgress.device_id == device_id))  # noqa: E731
    check("HQ follows it up to the reboot", await until(lambda: _contains(phases, "rebooting"), 60), await phases())

    print("-- the end")
    c = await command(CommandKind.factory_reset)
    check("a reset during an update is refused", c.status == CommandStatus.failed and "update" in (c.error or ""), (c.status, c.error))
    async with get_session_factory()() as s:
        await s.execute(delete(DeviceCredential).where(DeviceCredential.device_id == device_id))
        await s.commit()
    gateway.kill()
    gateway.start()
    check("a revoked credential is reported", await until(lambda: ui.link().state == "rejected", 60), ui.link())
    check("unpairing works without HQ's help", ui.call("UnpairHq", actor="test").ok and ui.link().state == "unpaired")
    gateway.kill()


async def _contains(values, wanted) -> bool:
    return wanted in await values()


def LOCAL(ui: Ui) -> int:  # noqa: N802
    field = ui.service.methods_by_name["SetConfig"].input_type.fields_by_name["origin"]
    return next(v.number for v in field.enum_type.values if v.name.endswith("LOCAL"))


log = open("/tmp/gateway.log", "wb")
device_id = None
try:
    asyncio.run(scenario())
except Exception:
    failures += 1
    import traceback

    traceback.print_exc(limit=-4, chain=False)
if failures:
    print("--- last lines of the gateway")
    print(open("/tmp/gateway.log", errors="replace").read()[-4000:])
print(f"{failures} failed")
sys.exit(bool(failures))
